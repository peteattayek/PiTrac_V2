/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * test_v4_pipeline.cpp -- Native C++20 M1/M2/M3 verification & offline replay suite.
 */

#include "camera_backend.hpp"
#include "shot_joiner.hpp"
#include "stereo_reconstructor.hpp"
#include "v2_pulse_matcher.hpp"
#include "v2_shot_pipeline.hpp"
#include "v2_spin_estimator.hpp"
#include "v4_ball_refiner.hpp"
#include "v4_board_client.hpp"
#include "v4_bounds_checks.hpp"
#include "v4_classical_ball_detector.hpp"
#include "v4_hardware_profile.hpp"
#include "v4_rig_loader.hpp"
#include "v4_dataset_archive.hpp"
#include "v4_shot_session.hpp"
#include "v4l2_mira220_backend.hpp"
#ifdef PITRAC_HAVE_OPENCV
#include "spin_surface.hpp"
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace golf_sim::v4;

namespace {

constexpr double kPi = 3.14159265358979323846;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            throw std::runtime_error(std::string("FAIL [") + __func__ + ":" +                      \
                                     std::to_string(__LINE__) + "] " + (msg));                     \
        }                                                                                          \
    } while (0)

#define CHECK_NEAR(a, b, tol, msg)                                                                 \
    CHECK(std::abs((a) - (b)) <= (tol),                                                            \
          std::string(msg) + " (got=" + std::to_string(a) + ", want=" + std::to_string(b) + ")")

// ---------------------------------------------------------------------------
// Fake V4L2 / I2C / Lock / Board fixtures for deterministic M2 & M3 tests
// ---------------------------------------------------------------------------

V4L2BufferMeta MakeValidMeta(uint32_t seq, int64_t ts_ns,
                             CapturePixelFormat fmt = CapturePixelFormat::kGrey8,
                             uint32_t height = kMira220Height,
                             uint32_t roi_y = 0) {
    V4L2BufferMeta m{};
    m.width = kMira220Width;
    m.height = height;
    m.roi_y = roi_y;
    m.format = fmt;
    m.bytes_per_line = (fmt == CapturePixelFormat::kRaw12P) ? 2400u : 1600u;
    m.bytes_used = m.bytes_per_line * m.height;
    m.sequence = seq;
    m.timestamp_monotonic_ns = ts_ns;
    m.has_monotonic_flag = true;
    m.has_error_flag = false;
    m.payload.assign(m.bytes_used, static_cast<uint8_t>(seq & 0xFF));
    return m;
}

class FakeLockOps final : public ICameraLockOps {
public:
    bool busy = false;
    bool held = false;
    bool AcquireExclusive(const std::string&, std::string& err) override {
        if (busy) {
            err = "lock held by another process";
            return false;
        }
        held = true;
        return true;
    }
    void Release() override { held = false; }
};

class FakeI2COps final : public II2CDeviceOps {
public:
    uint8_t status_reg = 0x00;  // (0x00 & 0x41) == 0 confirms slave mode
    int slave_writes = 0;

    bool WriteMira220SlaveSequence(int, uint8_t, std::string&) override {
        ++slave_writes;
        return true;
    }
    bool ReadReg16(int, uint8_t, uint16_t, uint8_t& val_out, std::string&) override {
        val_out = status_reg;
        return true;
    }
};

class FakeV4L2Ops final : public IV4L2DeviceOps {
public:
    std::map<std::string, std::deque<V4L2BufferMeta>> queues;
    std::function<void(const std::string&, int)> on_empty_poll;
    std::map<std::string, CapturePixelFormat> open_formats;
    std::map<std::string, uint32_t> open_heights;
    std::map<std::string, uint32_t> last_vblank;
    std::map<std::string, uint32_t> last_exp_lines;
    std::map<std::string, uint32_t> media_roi_y;
    std::map<std::string, uint32_t> media_height;
    std::map<std::string, SubdevCropRect> requested_crops;
    std::map<std::string, uint32_t> warmup_roi_y;
    std::vector<std::string> call_log;
    int stream_on_count = 0;
    int stream_off_count = 0;
    bool auto_warmup_on_streamon = true;
    uint32_t next_warmup_seq = 1;
    int selection_errno = 0;
    std::optional<SubdevCropRect> selection_override_rect;

    int SetSensorCropSelection(const std::string& media_dev, SubdevCropRect& rect_inout) override {
        call_log.push_back("sel:" + media_dev);
        requested_crops[media_dev] = rect_inout;
        if (selection_errno != 0) return selection_errno;
        if (selection_override_rect.has_value()) {
            rect_inout = *selection_override_rect;
        }
        return 0;
    }
    bool ConfigureMediaGraph(const std::string& media_dev, CapturePixelFormat,
                             uint32_t width, uint32_t height, uint32_t roi_y, std::string&) override {
        CHECK(width == kMira220Width, "Mira220 ConfigureMediaGraph width must be 1600");
        media_height[media_dev] = height;
        media_roi_y[media_dev] = roi_y;
        call_log.push_back("media:" + media_dev);
        return true;
    }
    bool OpenStream(const std::string& dev, CapturePixelFormat fmt, uint32_t w, uint32_t h,
                    uint32_t& stride_out, std::string&) override {
        open_formats[dev] = fmt;
        open_heights[dev] = h;
        stride_out = (fmt == CapturePixelFormat::kRaw12P) ? (w * 3u / 2u) : w;
        call_log.push_back("open:" + dev);
        return true;
    }
    bool SetFreeRunningExposure(const std::string& dev, uint32_t vblank, uint32_t exp, uint32_t, std::string&) override {
        const uint32_t h = open_heights.count(dev) ? open_heights[dev] : kMira220Height;
        last_vblank[dev] = vblank;
        last_exp_lines[dev] = exp;
        // Mira220 sensor frame length is (roi_h + vblank) lines, which must cover exp + 11 with vblank >= 18.
        CHECK(vblank >= 18u && (h + vblank) >= (exp + 11u),
              "Mira220 frame length (roi_h + vblank) must cover exposure_lines + 11 margin");
        call_log.push_back("exp:" + dev);
        return true;
    }
    bool StreamOn(const std::string& dev, std::string&) override {
        ++stream_on_count;
        call_log.push_back("streamon:" + dev);
        if (auto_warmup_on_streamon) {
            const auto fmt = open_formats.count(dev) ? open_formats[dev] : CapturePixelFormat::kGrey8;
            const uint32_t h = open_heights.count(dev) ? open_heights[dev] : kMira220Height;
            queues[dev].push_back(MakeValidMeta(next_warmup_seq++, 1000000LL, fmt, h, warmup_roi_y[dev]));
        }
        return true;
    }
    bool StreamOff(const std::string& dev) override {
        ++stream_off_count;
        call_log.push_back("streamoff:" + dev);
        queues[dev].clear();
        return true;
    }
    bool DequeueFrame(const std::string& dev, int timeout_ms, V4L2BufferMeta& out) override {
        auto& q = queues[dev];
        if (q.empty() && on_empty_poll) on_empty_poll(dev, timeout_ms);
        if (q.empty()) return false;
        out = std::move(q.front());
        q.pop_front();
        return true;
    }
    void CloseStream(const std::string& dev) override {
        StreamOff(dev);
    }
};

class FakeBoardClient final : public IBoardControlClient {
public:
    uint32_t next_gen = 1;
    int64_t arm_ack_ns = 1000000000LL;
    uint32_t ticket_session = 0x5EED0001u;
    std::function<void()> on_status;
    bool lease_lost = false;
    bool IsLeaseLost() const override { return lease_lost; }
    bool mcu_armed = false;
    bool cameras_ready = false;
    bool detected_dry_pass_arm = true;
    bool live_strobe_attestation = true;
    bool live_attested = true;
    std::string fw_version_str = "1.64";
    int arm_calls = 0;
    int disarm_calls = 0;
    int set_cameras_ready_calls = 0;
    int set_beam_duty_calls = 0;
    int disarm_live_for_sleep_calls = 0;
    int rearm_live_from_sleep_calls = 0;
    bool rearm_live_succeeds = true;
    bool dry_beam_owned = false;
    std::string rearm_live_fail_err = "WARM_CAL_UNAVAILABLE: test failure";
    double last_rearm_target_amps = 0.0;
    int last_rearm_beam_duty_pct = 0;
    std::optional<uint8_t> strobe_live_exit;
    std::optional<uint8_t> shot_disarm_reason;
    std::string once_phase;
    int beam_duty_pct = 25;
    std::optional<int> live_applied_beam_duty_pct;
    bool last_arm_live = false;
    int last_arm_beam_duty_pct = 25;
    bool disarm_succeeds = true;
    uint32_t transport_epoch = 1;
    int fault_code = 0;
    std::deque<BoardShotReport> reports;
    std::function<void(bool, uint32_t)> on_arm;
    int set_trigger_mode_calls = 0;
    LiveTriggerMode last_trigger_mode = LiveTriggerMode::kOpticalShort;
    bool set_trigger_mode_succeeds = true;
    bool shot_obligation = false;  // boardd holds this beyond MCU auto-idle until disarm_shot
    int probe_calls = 0;
    uint32_t probe_rate_limit_wait_ms = 0;
    std::function<void(uint32_t, uint32_t)> on_probe;

    bool AcquireShotSessionLease(std::string& lease_id_out, std::string&) override {
        lease_id_out = "shot-1";
        return true;
    }
    bool ReleaseShotSessionLease(const std::string&, std::string&) override { return true; }
    bool SetCamerasReady(bool ready, std::string&) override {
        cameras_ready = ready;
        ++set_cameras_ready_calls;
        return true;
    }
    bool VerifyLiveReadiness(bool& attested_out, std::string& detail_out) override {
        attested_out = live_attested;
        detail_out = live_attested ? "" : "strobe live is OFF";
        return true;
    }
    bool last_once_require_ready_ball = true;
    bool RegisterLiveOnce(int, bool req_ready, std::string&) override {
        last_once_require_ready_ball = req_ready;
        once_phase = "waiting";
        return cameras_ready;
    }
    bool SetBeamDutyPct(int duty_pct, std::string& err_out) override {
        if (duty_pct < 2 || duty_pct > 25) {
            err_out = "beam_duty_pct out of range";
            return false;
        }
        beam_duty_pct = duty_pct;
        ++set_beam_duty_calls;
        return true;
    }
    bool DisarmLiveForSleep(std::string& err_out) override {
        ++disarm_live_for_sleep_calls;
        live_attested = false;
        return DisarmAndVerifyIdle(err_out);
    }
    bool RearmLiveFromSleep(double target_amps, int duty_pct, std::string* err_out) override {
        ++rearm_live_from_sleep_calls;
        if (dry_beam_owned) {
            if (err_out) *err_out = "BOARD_NOT_READY: dry generation not retired";
            return false;
        }
        last_rearm_target_amps = target_amps;
        last_rearm_beam_duty_pct = duty_pct;
        if (!rearm_live_succeeds) {
            live_attested = false;
            if (err_out) *err_out = rearm_live_fail_err;
            return false;
        }
        beam_duty_pct = duty_pct;
        live_applied_beam_duty_pct = duty_pct;
        live_attested = true;
        strobe_live_exit.reset();
        shot_disarm_reason.reset();
        if (err_out) err_out->clear();
        return true;
    }
    bool ArmOneShot(bool live, uint32_t& gen_out, int64_t& ack_ns_out, std::string&) override {
        ++arm_calls;
        last_arm_live = live;
        last_arm_beam_duty_pct = beam_duty_pct;
        shot_obligation = true;
        mcu_armed = true;
        gen_out = next_gen++;
        ack_ns_out = arm_ack_ns;
        if (on_arm) on_arm(live, gen_out);
        return true;
    }
    bool ArmOneShotWithBeamDuty(bool live, int duty_pct, uint32_t& gen_out, int64_t& ack_ns_out,
                                std::string& err_out) override {
        if (duty_pct != 0 && (duty_pct < 2 || duty_pct > 25)) {
            err_out = "beam_duty_pct out of range";
            return false;
        }
        ++arm_calls;
        last_arm_live = live;
        last_arm_beam_duty_pct = duty_pct;
        shot_obligation = true;
        if (!live && duty_pct > 0) beam_duty_pct = duty_pct;
        if (!live && duty_pct > 0) dry_beam_owned = true;  // Survives a clean join until boardd's disarm_shot.
        mcu_armed = true;
        gen_out = next_gen++;
        ack_ns_out = arm_ack_ns;
        if (on_arm) on_arm(live, gen_out);
        return true;
    }
    bool SetLiveTriggerMode(LiveTriggerMode mode, std::string& err_out) override {
        ++set_trigger_mode_calls;
        if (shot_obligation || !set_trigger_mode_succeeds) {
            err_out = "set_live_trigger_mode refused";
            return false;
        }
        last_trigger_mode = mode;
        err_out.clear();
        return true;
    }
    bool FireShotProbe(uint32_t width_us, uint32_t& gen_out, int64_t& ack_ns_out,
                       uint32_t& wait_ms_out, std::string& err_out) override {
        ++probe_calls;
        wait_ms_out = 0;
        if (shot_obligation) {
            err_out = "BOARD_NOT_READY: previous shot not retired";
            return false;
        }
        if (probe_rate_limit_wait_ms > 0u) {
            wait_ms_out = probe_rate_limit_wait_ms;
            err_out = "RATE_LIMITED: probe rate-limited";
            return false;
        }
        gen_out = next_gen++;
        ack_ns_out = arm_ack_ns;
        if (on_probe) on_probe(width_us, gen_out);
        err_out.clear();
        return true;
    }
    bool DisarmAndVerifyIdle(std::string& err_out) override {
        ++disarm_calls;
        if (!disarm_succeeds) {
            err_out = "UART lost during disarm verify";
            return false;
        }
        dry_beam_owned = false;
        shot_obligation = false;
        mcu_armed = false;
        return true;
    }
    bool PollFreshStatus(BoardStatusSnapshot& status_out) override {
        if (on_status) on_status();
        status_out.ticket_session = ticket_session;
        status_out.reachable = true;
        status_out.stale = false;
        status_out.fault_code = fault_code;
        status_out.mcu_armed = mcu_armed;
        status_out.live_applied_beam_duty_pct = live_applied_beam_duty_pct;
        status_out.live_trigger_mode = last_trigger_mode == LiveTriggerMode::kMicPutter ? "mic_putter" : "optical_short";
        status_out.strobe_live_exit = strobe_live_exit;
        status_out.shot_disarm_reason = shot_disarm_reason;
        status_out.live_once_phase = once_phase;
        status_out.transport_epoch = transport_epoch;
        status_out.detected_dry_pass_arm = detected_dry_pass_arm;
        status_out.live_strobe_attestation = live_strobe_attestation;
        status_out.binary_shot_report = detected_dry_pass_arm;
        status_out.can_arm_dry = cameras_ready && detected_dry_pass_arm && fault_code == 0;
        status_out.can_arm_live = status_out.can_arm_dry && live_strobe_attestation && live_attested;
        status_out.fw_version_str = fw_version_str;
        return true;
    }
    bool FetchRetainedReport(std::optional<BoardShotReport>& report_out, std::string&) override {
        if (reports.empty()) {
            report_out.reset();
            return true;
        }
        report_out = reports.front();
        reports.pop_front();
        return true;
    }
};

BoardShotReport MakeCleanReport(uint32_t session, uint32_t seq, StrobeMode sm = StrobeMode::kLive,
                                TriggerKind tk = TriggerKind::kDetected) {
    BoardShotReport r{};
    r.mcu_session = session;
    r.shot_seq = seq;
    r.trigger_kind = tk;
    r.strobe_mode = sm;
    r.cam_outcome = CamHandshakeOutcome::kDone;
    r.completion_state = BurstCompletionState::kComplete;
    r.t_cam_combined_us = 0.22;
    r.overcurrent_or_clamp_fault = false;
    return r;
}

// ---------------------------------------------------------------------------
// Test 1: M0/M1 C++ Fail-Closed Hardware Profile
// ---------------------------------------------------------------------------
void TestHardwareProfileFailClosed() {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "pitrac_v4_profile_test";
    fs::create_directories(dir);
    const auto prof = dir / "hardware-profile.conf";
    const auto marker = dir / "v4-provisioned";
    fs::remove(prof);
    fs::remove(marker);

    // Missing profile + config=4 -> FAIL CLOSED!
    auto r1 = ResolveRuntimeHardwareProfile(4, prof.string(), marker.string());
    CHECK(!r1.ok, "Missing profile with board_version=4 must fail closed");

    // Valid board_v4 profile + config=3 -> mismatch FAIL CLOSED!
    {
        std::ofstream f(prof);
        f << "HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n";
    }
    auto r2 = ResolveRuntimeHardwareProfile(3, prof.string(), marker.string());
    CHECK(!r2.ok, "Profile=board_v4 with config=3 must fail closed");

    // Valid board_v4 profile + config=4 -> OK and latches IsBoardV4Active()
    auto r3 = ResolveRuntimeHardwareProfile(4, prof.string(), marker.string());
    CHECK(r3.ok && r3.IsBoardV4(), "Valid board_v4 profile should succeed");
    SetActiveHardwareProfile(r3);
    CHECK(IsBoardV4Active(), "IsBoardV4Active() must report true");

    // Corrupt profile -> FAIL CLOSED!
    {
        std::ofstream f(prof);
        f << "INVALID_GARBAGE_LINE\n";
    }
    auto r4 = ResolveRuntimeHardwareProfile(4, prof.string(), marker.string());
    CHECK(!r4.ok, "Corrupt profile must fail closed");

    fs::remove_all(dir);
}

// ---------------------------------------------------------------------------
// Test 2: M2 V4L2Mira220Backend Fake-V4L2 / Fake-I2C / 50-Trigger Soak
// ---------------------------------------------------------------------------
void TestV4L2Mira220BackendFakeIO() {
    auto v4l2_raw = std::make_unique<FakeV4L2Ops>();
    auto* v4l2 = v4l2_raw.get();
    auto i2c_raw = std::make_unique<FakeI2COps>();
    auto* i2c = i2c_raw.get();
    auto lock_raw = std::make_unique<FakeLockOps>();
    auto* lock = lock_raw.get();

    V4L2Mira220Backend backend(std::move(v4l2_raw), std::move(i2c_raw), std::move(lock_raw));

    PhysicalCameraWitness cam0{CameraRole::kCam0, 10, 0x54, "/dev/video0", "/dev/media0", "m0", "l0", "F1", true};
    PhysicalCameraWitness cam1{CameraRole::kCam1, 11, 0x54, "/dev/video8", "/dev/media1", "m1", "l1", "F1", true};

    // Unverified physical witness must be rejected!
    std::string err;
    PhysicalCameraWitness bad_cam1 = cam1;
    bad_cam1.witness_verified = false;
    CHECK(!backend.OpenAndCommission(cam0, bad_cam1, err), "Unverified witness must fail commissioning");

    // Busy lock must fail cleanly!
    lock->busy = true;
    CHECK(!backend.OpenAndCommission(cam0, cam1, err), "Contended camera lock must fail");
    lock->busy = false;

    CHECK(backend.OpenAndCommission(cam0, cam1, err), "Commissioning should succeed: " + err);
    CHECK(backend.EnterSlaveTriggeredMode(err), "EnterSlaveTriggeredMode should succeed: " + err);
    CHECK(i2c->slave_writes == 2, "Both cameras must receive I2C slave sequence");

    // Frame integrity rejections: bad stride, missing monotonic flag, error flag
    V4L2BufferMeta bad_err = MakeValidMeta(100, 2000000LL);
    bad_err.has_error_flag = true;
    CHECK(!V4L2Mira220Backend::ValidateBufferMeta(bad_err, CapturePixelFormat::kGrey8, false, 0, err),
          "V4L2_BUF_FLAG_ERROR must be rejected");

    V4L2BufferMeta bad_mono = MakeValidMeta(100, 2000000LL);
    bad_mono.has_monotonic_flag = false;
    CHECK(!V4L2Mira220Backend::ValidateBufferMeta(bad_mono, CapturePixelFormat::kGrey8, false, 0, err),
          "Missing TIMESTAMP_MONOTONIC must be rejected");

    V4L2BufferMeta bad_stride = MakeValidMeta(100, 2000000LL);
    bad_stride.bytes_per_line = 1604;  // not 16-byte aligned!
    CHECK(!V4L2Mira220Backend::ValidateBufferMeta(bad_stride, CapturePixelFormat::kGrey8, false, 0, err),
          "Unaligned bytesperline must be rejected");

    // 50/50 paired trigger soak!
    for (uint32_t i = 0; i < 50; ++i) {
        const uint32_t seq = 200 + i;
        const int64_t ts = 5000000000LL + static_cast<int64_t>(i) * 100000000LL;
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(seq, ts));
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq, ts + 250000LL));
        RawFrame f0{}, f1{};
        CHECK(backend.PollAndDequeue(CameraRole::kCam0, 10, f0) && f0.valid, "Soak CAM0 frame must be valid");
        CHECK(backend.PollAndDequeue(CameraRole::kCam1, 10, f1) && f1.valid, "Soak CAM1 frame must be valid");
    }

    // Mode switch to free-running RAW12 cal and clean recovery back to slave RAW8
    CHECK(backend.EnterFreeRunningMode(CapturePixelFormat::kRaw12P, 11000, 1, err), "RAW12 mode failed: " + err);
    CHECK(backend.GetMode() == CameraOperatingMode::kFreeRunningRaw12Cal, "Expected RAW12 mode");
    CHECK(backend.EnterSlaveTriggeredMode(err), "Slave recovery after RAW12 failed: " + err);
    CHECK(backend.GetMode() == CameraOperatingMode::kSlaveTriggeredRaw8, "Expected slave RAW8 mode");
    backend.Close();
    CHECK(!lock->held, "Camera lock must release on Close()");
}

// ---------------------------------------------------------------------------
// Test 3: M3 DECISIVE Cross-Generation ShotJoiner & Missed-IRQ Heartbeat Tests
// ---------------------------------------------------------------------------
void TestShotJoinerDecisiveCrossGenAndHeartbeat() {
    auto v4l2_raw = std::make_unique<FakeV4L2Ops>();
    auto* v4l2 = v4l2_raw.get();
    auto i2c_raw = std::make_unique<FakeI2COps>();
    auto lock_raw = std::make_unique<FakeLockOps>();
    V4L2Mira220Backend backend(std::move(v4l2_raw), std::move(i2c_raw), std::move(lock_raw));

    PhysicalCameraWitness cam0{CameraRole::kCam0, 10, 0x54, "/dev/video0", "/dev/media0", "m0", "l0", "F1", true};
    PhysicalCameraWitness cam1{CameraRole::kCam1, 11, 0x54, "/dev/video8", "/dev/media1", "m1", "l1", "F1", true};
    std::string err;
    CHECK(backend.OpenAndCommission(cam0, cam1, err), err);
    CHECK(backend.EnterSlaveTriggeredMode(err), err);

    FakeBoardClient board{};
    int64_t fake_ms = 1000;
    ShotJoinerConfig jcfg{};
    jcfg.join_deadline_ms = 200;
    jcfg.heartbeat_interval_ms = 100;
    jcfg.max_idle_wait_ms = 600;
    jcfg.poll_step_ms = 1;

    ShotJoiner joiner(backend, board, jcfg, [&]() {
        fake_ms += 50;
        return fake_ms;
    });

    // DECISIVE SCENARIO 1:
    // Generation A arms at t=1.0s, only CAM0 arrives -> A TIMES OUT!
    uint32_t genA = 0;
    board.arm_ack_ns = 1000000000LL;
    board.live_applied_beam_duty_pct = 15;
    CHECK(joiner.ArmNextGeneration(true, genA, err), err);
    board.live_applied_beam_duty_pct.reset();
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(50, 1005000000LL));
    auto resA = joiner.WaitAndJoinGeneration();
    CHECK(resA.outcome == JoinOutcome::kTimeoutMissingInputs, "A must time out with missing CAM1 & report");
    CHECK(resA.strobe_mode == StrobeMode::kLive && resA.live_applied_beam_duty_pct == 15,
          "Failed attempt must retain its own post-arm duty snapshot without a report");
    CHECK(!resA.publish_eligible, "Timed-out A must NEVER be publish_eligible");
    CHECK(!resA.cam0_frame.has_value() && !resA.cam1_frame.has_value(), "Failed join must not leak partial frames");
    CHECK(joiner.IsRecoveryRequired(), "Ambiguous A must latch recovery_required");

    // Immediate rearm of B WITHOUT RecoverAfterAmbiguity() MUST BE BLOCKED!
    uint32_t genB = 0;
    CHECK(!joiner.ArmNextGeneration(true, genB, err), "Immediate rearm after timeout must be blocked!");

    // Perform verified disarm + camera resync, then arm B at t=5.0s!
    CHECK(joiner.RecoverAfterAmbiguity(false, err), "RecoverAfterAmbiguity failed: " + err);
    CHECK(board.disarm_calls >= 1, "RecoverAfterAmbiguity must explicitly disarm & verify MCU");

    board.arm_ack_ns = 5000000000LL;
    CHECK(joiner.ArmNextGeneration(true, genB, err), "Arm B failed: " + err);

    // DECISIVE INJECTION: A's late frame pair (timestamped at 1.05s < B's 5.0s arm_ack) arrives alongside B's valid report!
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(51, 1050000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(51, 1050100000LL));
    board.reports.push_back(MakeCleanReport(0x5EED0001, 2, StrobeMode::kLive, TriggerKind::kDetected));

    auto resB = joiner.WaitAndJoinGeneration();
    CHECK(resB.outcome == JoinOutcome::kStaleOrOutOfEpochFrame,
          "A's late frames arriving with B's report MUST be rejected as out-of-epoch!");
    CHECK(!resB.publish_eligible, "Zero hit may be published when A's late frames arrive during B!");
    CHECK(!resB.cam0_frame.has_value() && !resB.cam1_frame.has_value(),
          "Zero A images may be attached to B!");
    CHECK(joiner.IsRecoveryRequired() && joiner.IsFullStreamResetRequired(),
          "Out-of-epoch frame must force full stream reset recovery");

    // After verified full-stream resync recovery, valid generation B' succeeds cleanly!
    CHECK(joiner.RecoverAfterAmbiguity(true, err), "Full stream resync failed: " + err);
    uint32_t genBprime = 0;
    board.arm_ack_ns = 9000000000LL;
    CHECK(joiner.ArmNextGeneration(true, genBprime, err), "Arm B' failed: " + err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(100, 9010000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(100, 9010200000LL));
    board.reports.push_back(MakeCleanReport(0x5EED0001, 3, StrobeMode::kLive, TriggerKind::kDetected));
    auto resBp = joiner.WaitAndJoinGeneration();
    CHECK(resBp.outcome == JoinOutcome::kJoinedClean, "Clean B' after recovery must join cleanly");
    CHECK(!resBp.live_applied_beam_duty_pct, "A previous generation's duty must not leak into a new arm");
    CHECK(resBp.publish_eligible, "Clean LIVE DETECTED B' must be publish_eligible");

    // DECISIVE SCENARIO 2: Missed IRQ_OUT + zero frames delivered -> reconciliation heartbeat catches disarmed MCU!
    uint32_t genC = 0;
    board.arm_ack_ns = 12000000000LL;
    CHECK(joiner.ArmNextGeneration(false, genC, err), err);
    board.mcu_armed = false;  // MCU fired silently; IRQ_OUT lost AND 0 frames arrived!
    auto resC = joiner.WaitAndJoinGeneration();
    CHECK(resC.outcome == JoinOutcome::kBoardDisarmedWithoutFrames,
          "Reconciliation heartbeat must catch missed IRQ + zero frames");
    CHECK(!resC.publish_eligible, "Missed-IRQ zero-frame generation must publish zero hit");
    CHECK(joiner.RecoverAfterAmbiguity(false, err), err);

    // DECISIVE SCENARIO 3: Frames arrive despite MCU reporting CAM_TIMEOUT -> rejected!
    uint32_t genD = 0;
    board.arm_ack_ns = 15000000000LL;
    CHECK(joiner.ArmNextGeneration(true, genD, err), err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(110, 15010000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(110, 15010200000LL));
    auto timeout_rep = MakeCleanReport(0x5EED0001, 4, StrobeMode::kLive, TriggerKind::kDetected);
    timeout_rep.cam_outcome = CamHandshakeOutcome::kTimeout;
    board.reports.push_back(timeout_rep);
    auto resD = joiner.WaitAndJoinGeneration();
    CHECK(resD.outcome == JoinOutcome::kCameraTimeoutReported, "CAM_TIMEOUT report must reject delivered frames");
    CHECK(!resD.publish_eligible, "CAM_TIMEOUT must never publish");

    // DECISIVE SCENARIO 4: Clean DRY DETECTED pass joins cleanly, but publish_eligible == false!
    CHECK(joiner.RecoverAfterAmbiguity(true, err), err);
    uint32_t genE = 0;
    board.arm_ack_ns = 18000000000LL;
    CHECK(joiner.ArmNextGeneration(false, genE, err), err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(120, 18010000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(120, 18010100000LL));
    board.reports.push_back(MakeCleanReport(0x5EED0001, 5, StrobeMode::kDry, TriggerKind::kDetected));
    auto resE = joiner.WaitAndJoinGeneration();
    CHECK(resE.outcome == JoinOutcome::kJoinedClean, "Dry detected pass must join cleanly");
    CHECK(resE.trigger_kind == TriggerKind::kDetected && resE.strobe_mode == StrobeMode::kDry,
          "Dry detected pass must preserve independent trigger_kind and strobe_mode");
    CHECK(!resE.publish_eligible, "Dry detected pass must NEVER be publish_eligible for sims");
}

// ---------------------------------------------------------------------------
// Test 4: M3 V2PulseMatcher (Nominal Midpoints, Disabled LUT Slots, Tie Rule)
// ---------------------------------------------------------------------------
void TestV2PulseMatcherPhysicalAndTieRule() {
    // Non-uniform LUT pattern with disabled slot 2 (skips from 1.2 ms to 3.7 ms) & upstream-like gaps
    std::vector<ScheduledPulse> lut_pulses = {
        {0, 0.0,    9.0, true},
        {1, 1200.0, 12.0, true},
        {3, 3700.0, 14.0, true},  // slot 2 disabled!
        {4, 5900.0, 14.0, true},
        {5, 9100.0, 14.0, true},
        {6, 13400.0, 14.0, true},
    };
    // True ball trajectory (missing leading pulse 0 and trailing pulse 6 -> observed pulses 1, 3, 4, 5!)
    const Vec3d p0_true = {0.10, 0.65, 0.05};
    const Vec3d v0_true = {52.0, 2.5, 11.5};  // speed ~ 53.31 m/s
    const double g = 9.80665;
    std::vector<Vec3d> obs;
    for (size_t idx : {1u, 2u, 3u, 4u}) {
        const double t_s = (lut_pulses[idx].NominalMidpointUs() - lut_pulses[1].NominalMidpointUs()) * 1e-6;
        obs.push_back({
            p0_true[0] + v0_true[0] * t_s,
            p0_true[1] + v0_true[1] * t_s,
            p0_true[2] + v0_true[2] * t_s - 0.5 * g * t_s * t_s,
        });
    }
    auto res = MatchPulsesPhysical3D(obs, lut_pulses, {}, 53.0);
    CHECK(res.status == PulseMatchStatus::kMatchedExact, "Non-uniform LUT with missing leading/trailing must match exact");
    CHECK(res.kinematics_valid && res.absolute_slot_resolved, "Expected resolved absolute slot");
    CHECK((*res.matched_pulse_indices)[0] == 1 && (*res.matched_pulse_indices)[3] == 4, "Wrong matched slot indices");
    const double true_speed = VecNorm(v0_true);
    CHECK_NEAR(res.speed_mps, true_speed, 0.02, "Matched speed mismatch");

    // Uniform-interval shift tie (contiguous detections, max_interior_skips=0):
    // ALL competing shifts {(0,1,2), (1,2,3), (2,3,4)} share identical dt_ij -> retain kinematics WITHOUT fabricating k0!
    std::vector<ScheduledPulse> uniform_pulses = {
        {0, 0.0,    10.0, true},
        {1, 1000.0, 10.0, true},
        {2, 2000.0, 10.0, true},
        {3, 3000.0, 10.0, true},
        {4, 4000.0, 10.0, true},
    };
    std::vector<Vec3d> u_obs;
    for (int k = 0; k < 3; ++k) {
        const double t_s = k * 0.001;
        u_obs.push_back({0.0 + 40.0 * t_s, 0.65, 0.05 + 8.0 * t_s - 0.5 * g * t_s * t_s});
    }
    PulseMatchConfig contig_cfg{};
    contig_cfg.max_interior_skips = 0;
    auto res_u = MatchPulsesPhysical3D(u_obs, uniform_pulses, contig_cfg);
    CHECK(res_u.status == PulseMatchStatus::kMatchedRelativeOnly,
          "Contiguous uniform shift tie must return kMatchedRelativeOnly");
    CHECK(res_u.kinematics_valid && !res_u.absolute_slot_resolved && !res_u.matched_pulse_indices.has_value(),
          "Uniform shift tie must keep kinematics without fabricating absolute slot k0");
    CHECK_NEAR(res_u.speed_mps, std::hypot(40.0, 8.0), 0.05, "Relative speed must be accurate");

    // With interior skips allowed on a uniform pulse train, (0,1,2) vs (0,2,4) is a genuine 2x harmonic alias
    // (different dt_ij with indistinguishable residuals) -> MUST reject as kAmbiguousTiming!
    auto res_harmonic = MatchPulsesPhysical3D(u_obs, uniform_pulses);
    CHECK(res_harmonic.status == PulseMatchStatus::kAmbiguousTiming && !res_harmonic.kinematics_valid,
          "2x harmonic alias (0,1,2) vs (0,2,4) with differing dt_ij MUST be rejected as kAmbiguousTiming");

    // Ambiguous differing-dt tie: only 2 observations with two unequal intervals -> MUST reject AMBIGUOUS_TIMING!
    std::vector<ScheduledPulse> ambig_pulses = {
        {0, 0.0,    10.0, true},
        {1, 1000.0, 10.0, true},
        {2, 2600.0, 10.0, true},
    };
    std::vector<Vec3d> two_obs = {{0.0, 0.65, 0.05}, {0.05, 0.65, 0.06}};
    auto res_amb = MatchPulsesPhysical3D(two_obs, ambig_pulses);
    CHECK(res_amb.status == PulseMatchStatus::kAmbiguousTiming && !res_amb.kinematics_valid,
          "Competing assignments with differing dt_ij MUST be rejected as kAmbiguousTiming");
}

// ---------------------------------------------------------------------------
// Test 5: M3 StereoReconstructor (Consistent Pairings & Stage-1 MONO_ESTIMATE)
// ---------------------------------------------------------------------------
void TestStereoReconstructorAndStage1Mono() {
    // Native coordinate inversion check (POINT_COORDINATES.md)
    const Vec2d nat = DisplayRotated180ToNative({123.5, 456.25}, 1600, 1400);
    CHECK_NEAR(nat[0], 1475.5, 1e-9, "x_native inversion");
    CHECK_NEAR(nat[1], 942.75, 1e-9, "y_native inversion");

    StereoRigCalibration rig{};
    rig.cam0 = {1600, 1400, 2380.0, 2380.0, 800.0, 700.0, {-0.12, 0.04, 0.001, -0.001, 0.0}, true};
    rig.cam1 = {1600, 1400, 2365.0, 2365.0, 795.0, 705.0, {-0.11, 0.03, -0.001, 0.001, 0.0}, true};

    // Realistic V2 stereo rig: CAM1 translated +0.28 m along +X_cam0 and toed inward by 15 deg about Y_cam0
    const double toe = -15.0 * kPi / 180.0;
    rig.R_10 = {{
        {std::cos(toe), 0.0, std::sin(toe)},
        {0.0, 1.0, 0.0},
        {-std::sin(toe), 0.0, std::cos(toe)},
    }};
    // Camera 1 center in cam0 frame is (+0.28, -0.02, 0.04) -> t_10 = -R_10 * C1
    const Vec3d C1_in_0 = {0.28, -0.02, 0.04};
    const Vec3d rc = MatMulVec(rig.R_10, C1_in_0);
    rig.t_10 = {-rc[0], -rc[1], -rc[2]};

    // Independent world registration: camera optical (+x right=+X_world, +y down=-Z_world, +z forward=+Y_world)
    rig.R_world_from_cam0 = {{
        {1.0,  0.0, 0.0},
        {0.0,  0.0, 1.0},
        {0.0, -1.0, 0.0},
    }};
    rig.t_world_cam0 = {0.0, 0.0, 0.25};
    rig.world_registered = true;

    // Test static 3D balls across multiple positions and heights (< 3 mm release criterion; expect < 0.01 mm noiseless)
    const std::vector<Vec3d> world_pts = {
        {0.05, 0.65, 0.05},
        {0.25, 0.72, 0.20},
        {0.40, 0.58, 0.35},
    };
    const Mat3d R_cam0_from_world = MatTranspose(rig.R_world_from_cam0);
    for (const auto& Pw : world_pts) {
        const Vec3d d = {Pw[0] - rig.t_world_cam0[0], Pw[1] - rig.t_world_cam0[1], Pw[2] - rig.t_world_cam0[2]};
        const Vec3d P0 = MatMulVec(R_cam0_from_world, d);
        const Vec3d r0 = MatMulVec(rig.R_10, P0);
        const Vec3d P1 = {r0[0] + rig.t_10[0], r0[1] + rig.t_10[1], r0[2] + rig.t_10[2]};

        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, P0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, P1);

        // Both consistent pairings must recover Pw to sub-millimeter precision and agree with each other!
        auto tri_ray = TriangulateStereoPoint(rig, uv0, uv1, TriangulationMode::kNormalizedRay);
        auto tri_pix = TriangulateStereoPoint(rig, uv0, uv1, TriangulationMode::kIdealPixel);
        CHECK(tri_ray.valid && tri_pix.valid, "Both stereo triangulation pairings must succeed");
        CHECK(tri_ray.sampson_px < 0.01 && tri_pix.sampson_px < 0.01, "Noiseless Sampson residual must be ~0 px");
        for (int a = 0; a < 3; ++a) {
            CHECK_NEAR(tri_ray.point_world_m[a], Pw[a], 1e-4, "Normalized-ray 3D accuracy");
            CHECK_NEAR(tri_pix.point_world_m[a], Pw[a], 1e-4, "Ideal-pixel 3D accuracy");
        }

        // Epipolar outlier (> 2.5 px vertical error) must be rejected!
        auto tri_bad = TriangulateStereoPoint(rig, uv0, {uv1[0], uv1[1] + 8.0}, TriangulationMode::kIdealPixel);
        CHECK(!tri_bad.valid && tri_bad.sampson_px > 2.5, "Epipolar outlier must fail pixel-space Sampson gate");
    }

    // Stage-1 Monocular fallback: accurate speed & VLA on nominal plane, HLA MUST BE UNAVAILABLE (never 0.0)!
    std::vector<Vec2d> mono_uvs;
    std::vector<double> mono_dts = {0.0, 2000.0, 4000.0};
    for (double dt_us : mono_dts) {
        const double t = dt_us * 1e-6;
        const Vec3d Pw = {0.05 + 45.0 * t, 0.65, 0.05 + 10.0 * t - 0.5 * 9.80665 * t * t};
        const Vec3d d = {Pw[0] - rig.t_world_cam0[0], Pw[1] - rig.t_world_cam0[1], Pw[2] - rig.t_world_cam0[2]};
        const Vec3d P0 = MatMulVec(R_cam0_from_world, d);
        mono_uvs.push_back(ProjectDistortedPixel(rig.cam0, P0));
    }
    auto mono = ReconstructMonocularStage1(rig.cam0, rig.R_world_from_cam0, rig.t_world_cam0, mono_uvs, mono_dts, 0.65);
    CHECK(mono.valid && mono.mode == ReconstructionMode::kMonoEstimate, "Expected valid MONO_ESTIMATE");
    CHECK(mono.speed_valid && mono.vla_valid, "Speed & VLA should be valid");
    CHECK(!mono.hla_valid && !mono.hla_deg.has_value(), "Stage-1 MONO MUST withhold HLA (never fabricate 0.0!)");
    CHECK_NEAR(*mono.speed_mps, std::hypot(45.0, 10.0), 0.05, "Monocular speed");
    CHECK_NEAR(*mono.vla_deg, std::atan2(10.0, 45.0) * 180.0 / kPi, 0.05, "Monocular VLA");
}

// ---------------------------------------------------------------------------
// Test 6: M3 DECISIVE Same-Camera Spin (Off-Axis Stationary & Off-Axis Nonzero Rotation!)
// ---------------------------------------------------------------------------
void TestSameCameraSpinOffAxisNonzeroRotation() {
    // Verify SpinSurfaceToOpticalBasis is a proper right-handed rotation (det=+1, R^T R = I)
    const Mat3d R_cs = SpinSurfaceToOpticalBasis();
    const Mat3d I_chk = MatMul(MatTranspose(R_cs), R_cs);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            CHECK_NEAR(I_chk[i][j], (i == j ? 1.0 : 0.0), 1e-12, "SpinSurfaceToOpticalBasis orthogonal");

    // Verify continuous view-offset calculation preserves fractional angles (NO integer truncation!)
    auto [v1, v2] = ComputeContinuousMidpointViewOffsetsDeg({0.20, -0.10, 0.70}, {0.31, -0.16, 0.74});
    CHECK(std::abs(v1[0] - std::round(v1[0])) > 0.05, "Continuous view offsets must retain fractional degrees");

    // Tilted camera calibration R_world_from_camera (pitched 12 deg, yawed -18 deg, rolled 5 deg)
    const Mat3d R_base = {{
        {1.0,  0.0, 0.0},
        {0.0,  0.0, 1.0},
        {0.0, -1.0, 0.0},
    }};
    const Mat3d R_tilt = RodriguesExp({0.21, -0.31, 0.09});
    const Mat3d R_wc = MatMul(R_tilt, R_base);

    // Ball positions WELL OFF THE OPTICAL AXIS in camera optical frame!
    const Vec3d pos_cam_1 = {0.26, -0.17, 0.71};
    const Vec3d pos_cam_2 = {0.33, -0.21, 0.74};
    const double dt = 0.0018;  // 1.8 ms

    // Helper: synthesize exact ground-truth R_mid from world angular velocity omega_world
    auto make_synthetic_input = [&](CameraRole role, const Vec3d& flight_dir,
                                    double true_back_rpm, double true_side_rpm, double true_rifle_rpm) {
        static constexpr Vec3d kUp = {0.0, 0.0, 1.0};
        const Vec3d v_hat = VecNormalize(flight_dir);
        const Vec3d right = VecNormalize(VecCross(v_hat, kUp));
        const double rpm_to_rad = (2.0 * kPi) / 60.0;

        const Vec3d omega_world = {
            (true_back_rpm * right[0] - true_side_rpm * kUp[0] + true_rifle_rpm * v_hat[0]) * rpm_to_rad,
            (true_back_rpm * right[1] - true_side_rpm * kUp[1] + true_rifle_rpm * v_hat[1]) * rpm_to_rad,
            (true_back_rpm * right[2] - true_side_rpm * kUp[2] + true_rifle_rpm * v_hat[2]) * rpm_to_rad,
        };
        const Vec3d theta_world = {omega_world[0] * dt, omega_world[1] * dt, omega_world[2] * dt};
        const Mat3d R_world_true = RodriguesExp(theta_world);

        // Invert R_world_from_mid to obtain exact R_mid seen by SpinPredictor::PredictContinuous
        const Mat3d R_wm = MatMul(R_wc, BuildCameraFromMidSpinBasis(pos_cam_1, pos_cam_2));
        const Mat3d R_mid_true = MatMul(MatMul(MatTranspose(R_wm), R_world_true), R_wm);

        SameCameraSpinInput inp{};
        inp.role_1 = role;
        inp.role_2 = role;
        inp.R_world_from_camera = R_wc;
        inp.ball_pos_cam_1_m = pos_cam_1;
        inp.ball_pos_cam_2_m = pos_cam_2;
        inp.dt_sec = dt;
        inp.R_mid = R_mid_true;
        inp.flight_dir_horiz_world = flight_dir;
        inp.quality = {0.92f, 0.85, 0.0, false, 1.2};
        return inp;
    };

    // 1. Cross-camera pair MUST be rejected!
    auto cross = make_synthetic_input(CameraRole::kCam0, {1.0, 0.0, 0.0}, 3000.0, 0.0, 0.0);
    cross.role_2 = CameraRole::kCam1;
    CHECK(!EstimateSameCameraSpin(cross).valid, "Cross-camera CAM0+CAM1 spin pair must be rejected");

    // 2. Stationary off-axis ball -> ~0 RPM!
    auto zero = EstimateSameCameraSpin(make_synthetic_input(CameraRole::kCam0, {1.0, 0.0, 0.0}, 0.0, 0.0, 0.0));
    CHECK(zero.valid, "Stationary off-axis spin should be valid");
    CHECK_NEAR(zero.total_spin_rpm, 0.0, 1e-6, "Stationary off-axis must be 0 RPM");

    // 3. DECISIVE OFF-AXIS NONZERO ROTATIONS: pure backspin, pure sidespin, mixed spin, RH & LH, CAM0 & CAM1!
    struct Case { CameraRole cam; Vec3d dir; double back; double side; double rifle; };
    const std::vector<Case> cases = {
        {CameraRole::kCam0, { 1.0, 0.0, 0.0}, 3200.0,    0.0,    0.0},   // RH pure backspin
        {CameraRole::kCam0, { 1.0, 0.0, 0.0},    0.0, 1800.0,    0.0},   // RH pure sidespin
        {CameraRole::kCam0, { 1.0, 0.0, 0.0}, 4100.0, -1250.0,  450.0},  // RH mixed 3D spin
        {CameraRole::kCam1, { 1.0, 0.1, 0.0}, 2850.0,  950.0,  -300.0},  // CAM1 off-axis mixed
        {CameraRole::kCam0, {-1.0, 0.0, 0.0}, 3600.0, -700.0,   200.0},  // LH golfer (-X target)
        {CameraRole::kCam1, {-1.0,-0.1, 0.0}, 5200.0, 1100.0,  -150.0},  // LH CAM1 high wedge spin
    };
    for (const auto& c : cases) {
        auto r = EstimateSameCameraSpin(make_synthetic_input(c.cam, c.dir, c.back, c.side, c.rifle));
        CHECK(r.valid, "Off-axis nonzero spin case must succeed");
        CHECK_NEAR(r.back_spin_rpm, c.back, 1e-3, "Off-axis backspin mismatch");
        CHECK_NEAR(r.side_spin_rpm, c.side, 1e-3, "Off-axis sidespin mismatch");
        CHECK_NEAR(r.rifle_spin_rpm, c.rifle, 1e-3, "Off-axis riflespin mismatch");
        const double want_tot = std::sqrt(c.back * c.back + c.side * c.side + c.rifle * c.rifle);
        CHECK_NEAR(r.total_spin_rpm, want_tot, 1e-3, "Total RPM conservation failed");
    }

    // 4. Quality & wrap-ambiguity rejection gates (SW-2 widened max_step_angle_deg to 115 deg)!
    auto high_wedge = make_synthetic_input(CameraRole::kCam0, {1.0, 0.0, 0.0}, 8500.0, 0.0, 0.0);  // 91.8 deg in 1.8 ms
    auto hw_res = EstimateSameCameraSpin(high_wedge);
    CHECK(hw_res.valid && std::abs(hw_res.back_spin_rpm - 8500.0) < 1e-3,
          "91.8 deg/step (<= 115 deg) high-spin wedge must pass under SW-2");
    auto wrap = make_synthetic_input(CameraRole::kCam0, {1.0, 0.0, 0.0}, 11000.0, 0.0, 0.0);  // 118.8 deg in 1.8 ms!
    CHECK(!EstimateSameCameraSpin(wrap).valid, "Wrap ambiguity (> 115 deg/step) must be rejected");

    auto low_score = make_synthetic_input(CameraRole::kCam0, {1.0, 0.0, 0.0}, 2500.0, 0.0, 0.0);
    low_score.quality.match_score = 0.25f;
    CHECK(!EstimateSameCameraSpin(low_score).valid, "Low match_score must be rejected");

    auto clipped = make_synthetic_input(CameraRole::kCam0, {1.0, 0.0, 0.0}, 2500.0, 0.0, 0.0);
    clipped.quality.clipped = true;
    CHECK(!EstimateSameCameraSpin(clipped).valid, "Clipped crop must be rejected");
}

void TestEndToEndV2ShotPipelineStereoAndMonoWithholding() {
    // Calibrated dual-Mira220 rig looking along +Y (world: +X target, +Y depth, +Z up)
    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 2380.0;
    rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
    rig.cam0.dist = {-0.08, 0.02, 0.0, 0.0, 0.0};
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;

    // CAM0 at (0, -0.70, 0.20) looking toward +Y; CAM1 shifted +0.18 m along +X (cam0 +x = world +X)
    // R_world_from_cam0: cam +x -> world +X, cam +y -> world -Z, cam +z -> world +Y
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.70, 0.20};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {-0.18, 0.0, 0.0};
    rig.world_registered = true;

    // Synthesize a 4-pulse golf shot: 55 m/s, VLA = 14 deg, HLA = +3 deg (right of target).
    // In PiTrac V2 right-handed world (+X target, +Y away from LM, +Z up), right = fwd x up = -Y.
    const double speed = 55.0;
    const double vla = 14.0 * 3.14159265358979323846 / 180.0;
    const double hla = 3.0 * 3.14159265358979323846 / 180.0;
    const Vec3d v0 = {
        speed * std::cos(vla) * std::cos(hla),
        -speed * std::cos(vla) * std::sin(hla),
        speed * std::sin(vla),
    };
    const Vec3d p0 = {-0.05, 0.0, 0.05};
    // Non-uniform schedule (disabled slot 2) so pulse matching resolves uniquely!
    const std::vector<double> t_us = {0.0, 1500.0, 4200.0, 6200.0};
    BoardShotReport rep{};
    rep.mcu_session = 0xBEEF0001u;
    rep.shot_seq = 9;
    rep.host_generation = 1;
    rep.trigger_kind = TriggerKind::kDetected;
    rep.strobe_mode = StrobeMode::kLive;
    rep.cam_outcome = CamHandshakeOutcome::kDone;
    rep.completion_state = BurstCompletionState::kComplete;
    for (size_t k = 0; k < t_us.size(); ++k) {
        rep.scheduled_pulses.push_back(ScheduledPulse{static_cast<uint8_t>(k), t_us[k] - 20.0, 40.0, true});
    }

    const Mat3d R_cam0_from_world = MatTranspose(rig.R_world_from_cam0);
    std::vector<BallDetection2D> det0, det1;
    for (double tu : t_us) {
        const double t = tu * 1e-6;
        const Vec3d pw = {p0[0] + v0[0] * t, p0[1] + v0[1] * t, p0[2] + v0[2] * t - 0.5 * 9.80665 * t * t};
        const Vec3d pc0 = MatMulVec(R_cam0_from_world, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec3d pc1 = {pc0[0] + rig.t_10[0], pc0[1] + rig.t_10[1], pc0[2] + rig.t_10[2]};
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        det0.push_back(BallDetection2D{uv0[0], uv0[1], 60.0, 0.96f, false, false, 1.0, 0.5});
        det1.push_back(BallDetection2D{uv1[0], uv1[1], 60.0, 0.96f, false, false, 1.0, 0.5});
    }

    JoinedShotBundle bundle{};
    bundle.outcome = JoinOutcome::kJoinedClean;
    bundle.generation = 1;
    bundle.event_key = rep.BuildEventKey();
    bundle.trigger_kind = TriggerKind::kDetected;
    bundle.strobe_mode = StrobeMode::kLive;
    bundle.publish_eligible = true;
    bundle.report = rep;

    // 1) Full calibrated stereo + same-camera spin prediction (no spin callback -> spin_valid=false, JSON null!)
    V2ProcessedShot stereo_no_spin = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, nullptr, {"c0.png", "c1.png"});
    CHECK(stereo_no_spin.admissible, "Calibrated stereo shot must be admissible");
    CHECK(stereo_no_spin.reconstruction_mode == ReconstructionMode::kStereo, "Must use STEREO mode");
    CHECK(stereo_no_spin.publish_eligible, "Clean LIVE DETECTED STEREO shot must be publish_eligible");
    CHECK(stereo_no_spin.validity.speed && stereo_no_spin.validity.vla && stereo_no_spin.validity.hla, "Speed/VLA/HLA must be valid");
    CHECK(!stereo_no_spin.validity.spin, "Without spin prediction, spin_valid must be false");
    CHECK_NEAR(*stereo_no_spin.speed_mps, 55.0, 0.25, "Stereo speed recovery error");
    CHECK_NEAR(*stereo_no_spin.vla_deg, 14.0, 0.15, "Stereo VLA recovery error");
    CHECK_NEAR(*stereo_no_spin.hla_deg, 3.0, 0.15, "Stereo HLA recovery error");
    const std::string json_str = SerializeShotResultJson(stereo_no_spin);
    CHECK(json_str.find("\"reconstruction_mode\":\"STEREO\"") != std::string::npos, "JSON missing STEREO");
    CHECK(json_str.find("\"back_spin\":null") != std::string::npos, "JSON must emit null for invalid spin, not 0");

    // 2) Uncalibrated rig -> Stage-1 MONO_ESTIMATE with HLA strictly withheld & publish_eligible = false!
    StereoRigCalibration uncal = rig;
    uncal.cam1.validated = false;
    V2ProcessedShot mono_shot = ProcessJoinedShotBundle(bundle, uncal, det0, det1);
    CHECK(mono_shot.admissible, "Stage-1 mono shot should be admissible for diagnostics");
    CHECK(mono_shot.reconstruction_mode == ReconstructionMode::kMonoEstimate, "Uncalibrated rig must use MONO_ESTIMATE");
    CHECK(!mono_shot.validity.hla && !mono_shot.hla_deg.has_value(), "MONO_ESTIMATE must withhold HLA");
    CHECK(!mono_shot.publish_eligible, "MONO_ESTIMATE must NEVER be publish_eligible for simulators");
    const std::string mono_json = SerializeShotResultJson(mono_shot);
    CHECK(mono_json.find("\"side_angle\":null") != std::string::npos, "MONO JSON must emit side_angle:null");
    CHECK(mono_json.find("\"publish_eligible\":false") != std::string::npos, "MONO JSON must set publish_eligible:false");
}

// ---------------------------------------------------------------------------
// 8. P6 Ready-for-Hit Geometric Gate & Session Mode Parsing
// ---------------------------------------------------------------------------
void TestReadyBallGateGeometryAndModes() {
    CHECK(ParseSessionMode("") == SessionMode::kStandby, "Empty mode defaults to standby");
    CHECK(ParseSessionMode("standby") == SessionMode::kStandby, "standby parses");
    CHECK(ParseSessionMode("DRY") == SessionMode::kDry, "DRY parses");
    CHECK(ParseSessionMode("live") == SessionMode::kLive, "live parses");
    CHECK(ParseSessionMode("bogus") == SessionMode::kStandby, "Unknown mode fails safe to standby");

    ReadyBallGateConfig g{};
    g.min_confidence = 0.55f;
    g.min_radius_px = 20.0;
    g.max_radius_px = 180.0;
    g.sheet_x_boundary_px = 800.0;
    g.tee_side_is_left = true;

    BallDetection2D ok_ball{638.0, 900.0, 60.0, 0.95f, false, false, 1.0, 0.0};
    CHECK(IsBallInReadyZone(ok_ball, g), "Valid ball behind left tee-side sheet must pass");

    BallDetection2D low_conf = ok_ball;
    low_conf.confidence = 0.40f;
    CHECK(!IsBallInReadyZone(low_conf, g), "Low confidence ball must fail");

    BallDetection2D clipped_edge = ok_ball;
    clipped_edge.cx_px = 30.0;
    CHECK(!IsBallInReadyZone(clipped_edge, g), "Ball clipped by left FOV edge must fail");

    BallDetection2D crossed_sheet = ok_ball;
    crossed_sheet.cx_px = 760.0;  // 760 + 60 = 820 > 800
    CHECK(!IsBallInReadyZone(crossed_sheet, g), "Ball crossing sheet X boundary must fail");

    g.tee_side_is_left = false;
    BallDetection2D rh_ball{950.0, 900.0, 60.0, 0.95f, false, false, 1.0, 0.0};
    CHECK(IsBallInReadyZone(rh_ball, g), "Ball on right tee side must pass when tee_side_is_left=false");
    CHECK(!IsBallInReadyZone(ok_ball, g), "Ball on wrong side of sheet must fail");

    // 3D physical hitting-zone gate & diagonal mat-polygon projection on a 12-deg yawed stereo rig
    StereoRigCalibration rig12{};
    rig12.cam0.fx = 1230.0; rig12.cam0.fy = 1230.0;
    rig12.cam0.cx = 800.0;  rig12.cam0.cy = 700.0;
    rig12.cam0.width = 1600; rig12.cam0.height = 1400;
    rig12.cam0.validated = true;
    rig12.cam1 = rig12.cam0;
    const double yaw = 12.0 * kPi / 180.0;
    // CAM0 yawed +12 deg toward +X (optical +z = (sin yaw, cos yaw, 0), +x = (cos yaw, -sin yaw, 0), +y = (0,0,-1))
    rig12.R_world_from_cam0 = {{
        { std::cos(yaw), 0.0, std::sin(yaw)},
        {-std::sin(yaw), 0.0, std::cos(yaw)},
        { 0.0,          -1.0, 0.0},
    }};
    rig12.t_world_cam0 = {0.0, -0.37, 0.0616};
    rig12.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig12.t_10 = {0.0, 0.23, 0.0};
    rig12.world_registered = true;

    ReadyBallGateConfig g3{};
    g3.use_3d_physical_zone = true;
    g3.sheet_x_boundary_px = 538.0;  // 0-deg light sheet is 12 deg left of optical center
    g3.tee_side_is_left = true;
    g3.min_depth_m = 0.27;
    g3.max_depth_m = 0.53;
    g3.min_behind_sheet_m = 0.042;
    g3.max_behind_sheet_m = 0.22;

    auto make_det_at_world = [&](const Vec3d& pw) {
        const Mat3d R_cw = MatTranspose(rig12.R_world_from_cam0);
        const Vec3d pc = MatMulVec(R_cw, {pw[0] - rig12.t_world_cam0[0], pw[1] - rig12.t_world_cam0[1], pw[2] - rig12.t_world_cam0[2]});
        const Vec2d uv = ProjectDistortedPixel(rig12.cam0, pc);
        const double dist = VecNorm(pc);
        const double cos_a = pc[2] / dist;
        const double r_px = (1230.0 * g3.ball_radius_m) / (dist * cos_a);
        return BallDetection2D{uv[0], uv[1], r_px, 0.95f, false, false, 1.0, 0.0};
    };

    ReadyBall3DInfo info{};
    // Ball cleanly in hitting zone (d=0.39 m, 85 mm behind sheet, resting on mat z=0.0213 m)
    const BallDetection2D b_in = make_det_at_world({-0.085, 0.02, 0.021335});
    CHECK(IsBallInReadyZone3D(b_in, CameraRole::kCam0, rig12, g3, &info),
          "Ball inside 3D hitting zone must pass (reason=" + info.reason + ")");
    // Stray ball far across the garage (d=0.95 m -> r~27 px) MUST be rejected as TOO FAR!
    const BallDetection2D b_far = make_det_at_world({-0.085, 0.58, 0.021335});
    CHECK(!IsBallInReadyZone3D(b_far, CameraRole::kCam0, rig12, g3, &info) && info.reason == "TOO FAR",
          "Distant stray ball must be rejected as TOO FAR (got " + info.reason + ")");
    // Ball past the diagonal light sheet (10 mm behind center < 42 mm margin) MUST be rejected!
    const BallDetection2D b_sheet = make_det_at_world({-0.010, 0.02, 0.021335});
    CHECK(!IsBallInReadyZone3D(b_sheet, CameraRole::kCam0, rig12, g3, &info) && info.reason == "PAST SHEET",
          "Ball inside/past light sheet must be rejected as PAST SHEET (got " + info.reason + ")");

    std::vector<Vec2d> sheet_seg;
    const auto poly = ProjectReadyZoneMatPolygon(CameraRole::kCam0, rig12, g3, &sheet_seg);
    CHECK(poly.size() == 4 && sheet_seg.size() == 2, "3D ready polygon and sheet segment must project cleanly");
    CHECK(std::abs(poly[1][0] - poly[0][0]) > 20.0,
          "Yawed light-sheet front edge must be a true diagonal trapezoid edge (not vertical)");
}

// ---------------------------------------------------------------------------
// 9. M4/M5 Session Controller: cameras_ready, P6 Ready Gate, Dry/Live Loop & Recovery
// ---------------------------------------------------------------------------
void TestSessionControllerDryLiveAndRecoveryLoop() {
    auto v4l2 = std::make_unique<FakeV4L2Ops>();
    auto* v4l2_raw = v4l2.get();
    auto i2c = std::make_unique<FakeI2COps>();
    auto lock = std::make_unique<FakeLockOps>();
    V4L2Mira220Backend backend(std::move(v4l2), std::move(i2c), std::move(lock));

    PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
    PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
    std::string err;
    CHECK(backend.OpenAndCommission(c0, c1, err), "Commission must succeed: " + err);
    backend.SetShotAnalogueGain(4);

    // Build a calibrated stereo rig + synthetic 50 m/s detections (non-uniform pulse times)
    StereoRigCalibration rig{};
    rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0; rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.70, 0.20};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {-0.18, 0.0, 0.0};
    rig.world_registered = true;

    const std::vector<double> t_us = {0.0, 1500.0, 4200.0, 6200.0};
    const Vec3d p0 = {-0.05, 0.0, 0.05};
    const Vec3d v0 = {50.0 * std::cos(12.0 * kPi / 180.0), 0.0, 50.0 * std::sin(12.0 * kPi / 180.0)};
    const Mat3d R_cam0_from_world = MatTranspose(rig.R_world_from_cam0);
    std::vector<BallDetection2D> shot_det0, shot_det1;
    for (double tu : t_us) {
        const double t = tu * 1e-6;
        const Vec3d pw = {p0[0] + v0[0] * t, p0[1] + v0[1] * t, p0[2] + v0[2] * t - 0.5 * 9.80665 * t * t};
        const Vec3d pc0 = MatMulVec(R_cam0_from_world, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec3d pc1 = {pc0[0] + rig.t_10[0], pc0[1] + rig.t_10[1], pc0[2] + rig.t_10[2]};
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        shot_det0.push_back(BallDetection2D{uv0[0], uv0[1], 60.0, 0.96f, false, false, 1.0, 0.5});
        shot_det1.push_back(BallDetection2D{uv1[0], uv1[1], 60.0, 0.96f, false, false, 1.0, 0.5});
    }

    // 1) LIVE controller with P6 ready ball gate: fail-closed when not attested, then live shot + CAM_TIMEOUT recovery!
    FakeBoardClient board;
    board.ticket_session = 77;
    board.live_attested = false;
    int64_t fake_now_ms = 1000;
    uint32_t next_seq = 50;
    bool inject_cam_timeout = false;

    board.on_arm = [&](bool live, uint32_t gen) {
        board.arm_ack_ns = fake_now_ms * 1000000LL;
        const int64_t frame_ts = board.arm_ack_ns + 5000000LL;
        const auto shot_fmt = backend.IsSlaveRaw12UnpackActive() ? CapturePixelFormat::kRaw12P : CapturePixelFormat::kGrey8;
        v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq, frame_ts, shot_fmt));
        v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(next_seq, frame_ts + 200000LL, shot_fmt));
        ++next_seq;
        BoardShotReport rep = MakeCleanReport(77, gen, live ? StrobeMode::kLive : StrobeMode::kDry);
        for (size_t k = 0; k < t_us.size(); ++k) {
            rep.scheduled_pulses.push_back(ScheduledPulse{static_cast<uint8_t>(k), t_us[k] - 10.0, 20.0, live});
        }
        if (inject_cam_timeout) {
            rep.cam_outcome = CamHandshakeOutcome::kTimeout;
            rep.completion_state = BurstCompletionState::kAborted;
        }
        board.reports.push_back(rep);
        board.mcu_armed = false;
    };

    BoardV4SessionConfig cfg{};
    cfg.mode = SessionMode::kLive;
    cfg.ready_gate.require_ready_ball = true;
    cfg.ready_gate.consecutive_hits_required = 2;
    cfg.ready_gate.sheet_x_boundary_px = 800.0;
    cfg.ready_gate.tee_side_is_left = true;
    cfg.joiner_cfg.join_deadline_ms = 50;
    cfg.joiner_cfg.max_idle_wait_ms = 200;

    std::vector<V2ProcessedShot> published;
    BoardV4SessionHooks hooks{};
    bool wrong_side_phase = true;
    hooks.detect_balls = [&](CameraRole role, const RawFrame&) -> std::vector<BallDetection2D> {
        if (backend.GetMode() == CameraOperatingMode::kFreeRunningPreview) {
            if (wrong_side_phase) {
                // Wrong side of sheet on both cameras -> must NOT advance ready streak
                return {BallDetection2D{900.0, 900.0, 60.0, 0.96f, false, false, 1.0, 0.0}};
            }
            return {BallDetection2D{638.0, 900.0, 60.0, 0.96f, false, false, 1.0, 0.0}};
        }
        return role == CameraRole::kCam0 ? shot_det0 : shot_det1;
    };
    hooks.publish_result = [&](const V2ProcessedShot& s, const std::string&) {
        published.push_back(s);
        return true;
    };

    BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() { fake_now_ms += 5; return fake_now_ms; });
    CHECK(ctrl.Start(err), "Controller Start() failed: " + err);
    CHECK(board.cameras_ready, "Start() must notify pitrac-boardd cameras_ready=true");
    CHECK(ctrl.State() == SessionState::kWaitingForReadyBall, "Must begin in WAITING_FOR_BALL");

    // Preview step 1: wrong side on both cameras -> stays WAITING
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, fake_now_ms * 1000000LL));
    auto r1 = ctrl.StepOnce();
    CHECK(!r1.ready_ball_seen && ctrl.State() == SessionState::kWaitingForReadyBall, "Wrong-side ball must not ready");

    // Preview steps 2 & 3: 2 consecutive tee-side hits -> transitions to ARMED
    wrong_side_phase = false;
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, fake_now_ms * 1000000LL));
    auto r2 = ctrl.StepOnce();
    CHECK(r2.ready_ball_seen && ctrl.State() == SessionState::kWaitingForReadyBall, "Need 2 consecutive ready hits");
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, fake_now_ms * 1000000LL));
    auto r3 = ctrl.StepOnce();
    CHECK(r3.ready_ball_seen && ctrl.State() == SessionState::kArmed, "2nd hit must transition to ARMED");

    // Live arm MUST be blocked while live_attested == false AND expire ready-ball observation!
    auto r_blk = ctrl.StepOnce();
    CHECK(!r_blk.armed_this_step && board.arm_calls == 0, "Unattested live mode must NOT arm MCU");
    CHECK(ctrl.State() == SessionState::kWaitingForReadyBall,
          "Blocked/failed arm MUST expire ready-ball observation back to WAITING_FOR_BALL");

    // Re-confirm ready ball after blocked arm, attest live -> arm, join, compute stereo 50 m/s!
    board.live_attested = true;
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, fake_now_ms * 1000000LL));
    (void)ctrl.StepOnce();
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, fake_now_ms * 1000000LL));
    (void)ctrl.StepOnce();
    CHECK(ctrl.State() == SessionState::kArmed, "Re-confirmed ready ball must transition to ARMED");

    auto r_live = ctrl.StepOnce();
    CHECK(r_live.armed_this_step && r_live.shot_processed && r_live.shot_published, "Attested live shot must succeed");
    CHECK(published.size() == 1 && published[0].publish_eligible, "Live stereo shot must be publish_eligible");
    CHECK_NEAR(*published[0].speed_mps, 50.0, 0.3, "Session live stereo speed");
    CHECK(ctrl.State() == SessionState::kWaitingForReadyBall, "Must return to WAITING_FOR_BALL for next shot");

    // Next cycle: trigger CAM_TIMEOUT -> ZERO hit published, automatic full recovery, next shot succeeds!
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, fake_now_ms * 1000000LL));
    (void)ctrl.StepOnce();
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, fake_now_ms * 1000000LL));
    (void)ctrl.StepOnce();
    CHECK(ctrl.State() == SessionState::kArmed, "Re-entered ARMED for shot 2");

    inject_cam_timeout = true;
    auto r_to = ctrl.StepOnce();
    CHECK(!r_to.shot_processed && published.size() == 1, "CAM_TIMEOUT must NEVER publish a hit");
    CHECK(r_to.join_outcome == JoinOutcome::kCameraTimeoutReported, "Expected kCameraTimeoutReported");
    CHECK(r_to.recovered_this_step, "Controller must auto-recover after CAM_TIMEOUT");
    CHECK(ctrl.State() == SessionState::kWaitingForReadyBall, "After recovery, return to WAITING_FOR_BALL");

    // Clean stop must disarm and clear cameras_ready=false
    ctrl.Stop();
    CHECK(!board.cameras_ready, "Stop() must clear cameras_ready=false on pitrac-boardd");

    enum class SingleOutcome { clean, timeout, off_unverified, disconnected };
    for (const auto outcome : {SingleOutcome::clean, SingleOutcome::timeout, SingleOutcome::off_unverified,
                               SingleOutcome::disconnected}) {
        const bool timeout = outcome == SingleOutcome::timeout;
        const bool off_failed = outcome == SingleOutcome::off_unverified;
        auto single = cfg;
        single.mode = ParseSessionMode("live_once");
        single.ready_gate.require_ready_ball = false;
        single.beam_duty_pct = 15;
        const int arms = board.arm_calls;
        const int offs = board.disarm_live_for_sleep_calls;
        inject_cam_timeout = timeout;
        board.live_attested = true;
        auto single_hooks = hooks;
        int images = 0, publishes = 0, shot_events = 0;
        single_hooks.save_images = [&](const JoinedShotBundle&) {
            ++images;
            return std::vector<std::string>{};
        };
        single_hooks.on_power_event = [&](const std::string& ev, const std::string&) {
            if (ev == "shot") ++shot_events;
        };
        single_hooks.publish_result = [&](const V2ProcessedShot&, const std::string&) {
            ++publishes;
            CHECK(!board.live_attested, "One-shot must verify LIVE OFF before publishing");
            return true;
        };
        BoardV4SessionController once(backend, board, rig, single, single_hooks, [&]() { fake_now_ms += 5; return fake_now_ms; });
        CHECK(once.Start(err), "One-shot startup failed: " + err);
        for (const char* phase : {"waiting", "calibrating", "confirm"}) {
            board.once_phase = phase;
            CHECK(once.StepOnce().state == SessionState::kWaitingForHandover && board.arm_calls == arms,
                  "Calibration and strobe readiness must not grant a shot");
        }
        if (outcome == SingleOutcome::disconnected) {
            board.lease_lost = true;
            const auto lost = once.StepOnce();
            CHECK(lost.lease_lost && lost.state == SessionState::kDegraded &&
                  SessionFailureExitCode(once.RequestedMode()) == 78 && SessionFailureExitCode(cfg.mode) == 2,
                  "Lost one-shot lease must select the LM unit's non-restarting failure status");
            once.Stop();
            board.lease_lost = false;
            continue;
        }
        board.once_phase = "approved";
        board.disarm_succeeds = !off_failed;
        const auto done = once.StepOnce();
        CHECK(done.shot_processed == !timeout && done.state == (off_failed ? SessionState::kDegraded : SessionState::kStandby) &&
              board.disarm_live_for_sleep_calls == offs + 1, "Every terminal join must retire LIVE");
        if (off_failed) {
            CHECK(done.processed_shot && !done.processed_shot->publish_eligible && !done.shot_published,
                  "Failed OFF can only retain a non-publishable diagnostic result");
        }
        CHECK(board.last_arm_live && board.last_arm_beam_duty_pct == 15, "Explicit one-shot duty required");
        board.live_attested = true;
        (void)once.StepOnce();
        CHECK(board.arm_calls == arms + 1, "No automatic retry/rearm, even after camera timeout");
        once.Stop();
        const int expected = outcome == SingleOutcome::clean ? 1 : 0;
        CHECK(images == expected && publishes == expected && shot_events == expected,
              "Only a clean join with verified OFF may announce images, a hit or a power event");
        board.disarm_succeeds = true;
    }

    // 2) Verify retained non-destructive LINK_SHOT_REPORT register (stale pre-arm report
    //    stays readable on every poll until a new shot fires and must NEVER trigger false join/abort!)
    struct RetainedRegisterBoard final : public IBoardControlClient {
        BoardShotReport retained = MakeCleanReport(99, 1, StrobeMode::kDry);
        bool armed = false;
        int polls = 0;
        bool AcquireShotSessionLease(std::string& id, std::string&) override { id = "s"; return true; }
        bool ReleaseShotSessionLease(const std::string&, std::string&) override { return true; }
        bool ArmOneShot(bool, uint32_t& g, int64_t& ts, std::string&) override {
            armed = true; g = 1; ts = 10000000LL; return true;
        }
        bool DisarmAndVerifyIdle(std::string&) override { armed = false; return true; }
        bool PollFreshStatus(BoardStatusSnapshot& st) override {
            st.reachable = true; st.stale = false; st.fault_code = 0; st.mcu_armed = armed; st.transport_epoch = 1; st.ticket_session = 99;
            return true;
        }
        bool FetchRetainedReport(std::optional<BoardShotReport>& out, std::string&) override {
            ++polls;
            out = retained;  // Non-destructive: always returns last shot report!
            return true;
        }
    } reg_board;
    reg_board.retained.cam_outcome = CamHandshakeOutcome::kTimeout;  // Stale old CAM_TIMEOUT before arm!
    CHECK(backend.EnterSlaveTriggeredMode(err), "Slave mode for retained-register test: " + err);
    int64_t t_reg = 0;
    ShotJoinerConfig jcfg{};
    jcfg.max_idle_wait_ms = 60;
    jcfg.join_deadline_ms = 50;
    jcfg.heartbeat_interval_ms = 25;
    ShotJoiner reg_joiner(backend, reg_board, jcfg, [&]() { t_reg += 10; return t_reg; });
    uint32_t rgen = 0;
    CHECK(reg_joiner.ArmNextGeneration(false, rgen, err), "Arm with pre-existing retained report must succeed");
    auto rb = reg_joiner.WaitAndJoinGeneration();
    CHECK(rb.outcome == JoinOutcome::kIdleWaitSliceExpired &&
          reg_joiner.IsArmed() && !reg_joiner.IsRecoveryRequired(),
          "Pre-existing retained report must be ignored until idle wait slice expires (staying cleanly armed), got: " + rb.reason);
    CHECK(reg_board.polls >= 4, "Must have polled retained report repeatedly without false duplicate abort");

    backend.Close();
}

// ---------------------------------------------------------------------------
// 10. Sub-Pixel Bright-Limb Ball Circle Refiner & Square Crop Extractor (D2/D5)
// ---------------------------------------------------------------------------
void TestSubpixelBallRefinerAndCrop() {
    RawFrame f{};
    f.valid = true;
    f.width = 1600;
    f.height = 1400;
    f.bytes_per_line = 1600;
    f.data.assign(static_cast<size_t>(f.width) * static_cast<size_t>(f.height), 14u);

    const double true_cx = 512.37;
    const double true_cy = 633.82;
    const double true_r = 44.65;

    // Synthesize an anti-aliased bright IR golf ball with subtle dimple texture.
    for (int y = 550; y <= 720; ++y) {
        uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.bytes_per_line;
        for (int x = 430; x <= 600; ++x) {
            const double d = std::hypot(static_cast<double>(x) - true_cx, static_cast<double>(y) - true_cy);
            const double alpha = std::clamp(0.5 + (true_r - d) / 1.2, 0.0, 1.0);
            const double dimple = 16.0 * std::sin(0.55 * static_cast<double>(x)) * std::cos(0.55 * static_cast<double>(y));
            const double fg = std::clamp(180.0 + dimple, 120.0, 225.0);
            const double val = 14.0 + alpha * (fg - 14.0);
            row[x] = static_cast<uint8_t>(std::clamp(std::llround(val), 0LL, 255LL));
        }
    }

    // Coarse noisy YOLO box offset by (+2.4, -1.9, r + 3.1)
    BallDetection2D coarse{true_cx + 2.4, true_cy - 1.9, true_r + 3.1, 0.95f, false, false, 0.0, 0.0};
    RefinedBallCircle res = RefineBallCircleSubpixel(f, coarse);
    CHECK(res.refined, "Sub-pixel refiner must succeed on high-contrast golf ball");
    CHECK_NEAR(res.detection.cx_px, true_cx, 0.20, "Sub-pixel cx error too large");
    CHECK_NEAR(res.detection.cy_px, true_cy, 0.20, "Sub-pixel cy error too large");
    CHECK_NEAR(res.detection.radius_px, true_r, 0.25, "Sub-pixel radius error too large");
    CHECK(!res.detection.clipped, "Interior unsaturated ball must not be marked clipped");
    CHECK(res.detection.texture_score > 0.15, "Dimpled ball must yield nonzero texture_score");
    CHECK(res.rms_radial_residual_px < 0.30, "Radial residual must be sub-pixel");

    // Extract centered square ball crop matching spin_surface::kCropPadding = 1.05
    int side = 0;
    float crop_r = 0.0f;
    std::vector<uint8_t> crop;
    CHECK(ExtractSquareBallCrop(f, res.detection.cx_px, res.detection.cy_px, res.detection.radius_px, side, crop_r, crop),
          "Square ball crop extraction must succeed");
    CHECK(side >= 80 && (side % 2) == 0 && crop.size() == static_cast<size_t>(side) * static_cast<size_t>(side),
          "Crop must be even-sized square");
    const uint8_t center_px = crop[static_cast<size_t>(side / 2) * static_cast<size_t>(side) + static_cast<size_t>(side / 2)];
    CHECK(center_px > 120, "Center of extracted crop must be bright ball interior");

    // Border-clipped ball must flag clipped=true
    BallDetection2D edge_ball{1582.0, 700.0, 40.0, 0.90f, false, false, 0.0, 0.0};
    RefinedBallCircle edge_res = RefineBallCircleSubpixel(f, edge_ball);
    CHECK(edge_res.detection.clipped, "Border-clipped ball must be flagged clipped");

    // Saturated interior (>15% pixels >= 252 DN) must flag clipped=true
    for (int y = 610; y <= 660; ++y) {
        uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.bytes_per_line;
        for (int x = 490; x <= 535; ++x) row[x] = 255u;
    }
    RefinedBallCircle sat_res = RefineBallCircleSubpixel(f, coarse);
    CHECK(sat_res.detection.clipped && sat_res.saturated_fraction > 0.15,
          "Over-saturated ball must be flagged clipped");
}

// ---------------------------------------------------------------------------
// 11. Fail-Closed Board v4 Calibration & Session Config JSON Loader
// ---------------------------------------------------------------------------
void TestBoardV4RigAndSessionConfigLoader() {
    const std::string valid_json = R"({
      "gs_config": {
        "player": { "kGolferOrientation": "left_handed" },
        "board_v4": {
          "session": {
            "mode": "live",
            "require_ready_ball": "0",
            "shot_analogue_gain": "4",
            "sheet_x_boundary_px": "740.5",
            "tee_side_is_left": "0",
            "preview_exposure_us": "30000"
          },
          "calibration": {
            "cam0": {
              "intrinsics": {
                "status": "validated",
                "image_size": [1600, 1400],
                "camera_matrix": [[2385.5, 0.0, 801.2], [0.0, 2384.0, 699.5], [0.0, 0.0, 1.0]],
                "dist_coeffs": [-0.075, 0.018, 0.0001, -0.0002, 0.0],
                "holdout_rms_px": 0.29
              }
            },
            "cam1": {
              "intrinsics": {
                "status": "validated",
                "image_size": [1600, 1400],
                "camera_matrix": [[2379.0, 0.0, 798.0], [0.0, 2381.0, 702.0], [0.0, 0.0, 1.0]],
                "dist_coeffs": [-0.081, 0.022, 0.0, 0.0, 0.0],
                "holdout_rms_px": 0.34
              }
            },
            "stereo": {
              "status": "validated",
              "holdout_rms_px": 0.31,
              "world_3d_rms_mm": 0.85,
              "strobe_world_m": [0.125, -0.625, 0.25],
              "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
              "t_10": [-0.24, 0.0, 0.0],
              "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
              "t_world_cam0": [0.0, -0.70, 0.20]
            }
          }
        }
      }
    })";

    StereoRigCalibration rig{};
    BoardV4CalibrationLoadStatus st = LoadBoardV4CalibrationFromJson(valid_json, rig);
    CHECK(st.cam0_loaded && st.cam1_loaded && st.stereo_world_loaded, "Valid rig JSON must load fully: " + st.summary);
    CHECK(rig.cam0.validated && rig.cam1.validated && rig.world_registered, "Rig flags must be set");
    CHECK_NEAR(rig.cam0.fx, 2385.5, 1e-6, "CAM0 fx mismatch");
    CHECK_NEAR(rig.cam1.cx, 798.0, 1e-6, "CAM1 cx mismatch");
    CHECK_NEAR(rig.t_10[0], -0.24, 1e-6, "Stereo baseline mismatch");
    {
        const Vec3d light{0.125, -0.625, 0.25};
        CHECK(rig.strobe_world_m == light, "Live rig must load configured strobe position");
        const auto snapshot = SerializeRigCalibrationJson(rig, {}, {}, st);
        StereoRigCalibration replay{};
        std::string sha, error;
        CHECK(LoadRigCalibrationSnapshotJson(snapshot, "", replay, sha, error) &&
              replay.strobe_world_m == light, "Replay must use the same world-space light as live");
        auto legacy = rig;
        legacy.strobe_world_m.reset();
        const auto old_snapshot = SerializeRigCalibrationJson(legacy, {}, {}, st);
        CHECK(old_snapshot.find("strobe_world_m") == std::string::npos &&
              LoadRigCalibrationSnapshotJson(old_snapshot, "", replay, sha, error) &&
              !replay.strobe_world_m, "Legacy rig must still use the camera midpoint fallback");
        auto bad = snapshot;
        const auto light_start = bad.find('[', bad.find("\"strobe_world_m\""));
        bad.replace(light_start, bad.find(']', light_start) - light_start + 1u, "[1,2]");
        CHECK(!LoadRigCalibrationSnapshotJson(bad, "", replay, sha, error),
              "Malformed archived light must not silently change the spin optics");
    }

    BoardV4SessionConfig scfg{};
    CHECK(LoadBoardV4SessionConfigFromJson(valid_json, scfg), "Session config JSON must parse");
    CHECK(scfg.mode == SessionMode::kLive, "Session mode should be live");
    CHECK(!scfg.ready_gate.require_ready_ball, "require_ready_ball should be false");
    CHECK(scfg.shot_analogue_gain == 4, "shot_analogue_gain should be 4");
    CHECK_NEAR(scfg.ready_gate.sheet_x_boundary_px, 740.5, 1e-6, "sheet_x_boundary_px mismatch");
    CHECK(!scfg.ready_gate.tee_side_is_left, "tee_side_is_left should be false");
    CHECK(scfg.ready_gate.preview_exposure_us == 30000, "preview_exposure_us mismatch");
    CHECK_NEAR(scfg.pipeline_cfg.flight_dir_horiz_world[0], -1.0, 1e-6, "LH golfer must flip flight_dir to -X");

    // Fail-closed: invalidated or high-RMS (>0.50) intrinsics MUST NOT validate!
    const std::string bad_json = R"({
      "gs_config": {
        "board_v4": {
          "calibration": {
            "cam0": {
              "intrinsics": {
                "status": "invalidated",
                "image_size": [1600, 1400],
                "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
                "dist_coeffs": [0.0, 0.0, 0.0, 0.0, 0.0],
                "holdout_rms_px": 0.25
              }
            },
            "cam1": {
              "intrinsics": {
                "status": "validated",
                "image_size": [1600, 1400],
                "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
                "dist_coeffs": [0.0, 0.0, 0.0, 0.0, 0.0],
                "holdout_rms_px": 0.68
              }
            },
            "stereo": {
              "status": "validated",
              "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
              "t_10": [0.0, 0.0, 0.0],
              "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
              "t_world_cam0": [0.0, -0.70, 0.20]
            }
          }
        }
      }
    })";
    StereoRigCalibration bad_rig{};
    BoardV4CalibrationLoadStatus bad_st = LoadBoardV4CalibrationFromJson(bad_json, bad_rig);
    CHECK(!bad_st.cam0_loaded && !bad_st.cam1_loaded && !bad_st.stereo_world_loaded,
          "Invalidated / high-RMS / zero-baseline rig MUST fail closed");
    CHECK(!bad_rig.cam0.validated && !bad_rig.cam1.validated && !bad_rig.world_registered,
          "Fail-closed rig flags must all remain false");
}

// ---------------------------------------------------------------------------
// 12. Same-Camera Best-View Spin Selection (CAM1 Fallback When CAM0 Clipped)
// ---------------------------------------------------------------------------
void TestBestSameCameraSpinSelection() {
    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 2380.0;
    rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.70, 0.20};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {-0.18, 0.0, 0.0};
    rig.world_registered = true;

    const std::vector<double> t_us = {0.0, 1500.0, 4200.0};
    const Vec3d p0 = {-0.05, 0.0, 0.05};
    const Vec3d v0 = {45.0 * std::cos(12.0 * kPi / 180.0), 0.0, 45.0 * std::sin(12.0 * kPi / 180.0)};
    const Mat3d R_cam0_from_world = MatTranspose(rig.R_world_from_cam0);
    std::vector<BallDetection2D> det0, det1;
    std::vector<Vec3d> cam1_pts;
    for (double tu : t_us) {
        const double t = tu * 1e-6;
        const Vec3d pw = {p0[0] + v0[0] * t, p0[1] + v0[1] * t, p0[2] + v0[2] * t - 0.5 * 9.80665 * t * t};
        const Vec3d pc0 = MatMulVec(R_cam0_from_world, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec3d pc1 = {pc0[0] + rig.t_10[0], pc0[1] + rig.t_10[1], pc0[2] + rig.t_10[2]};
        cam1_pts.push_back(pc1);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        // Mark CAM0 clipped so spin MUST fall back cleanly to CAM1-CAM1!
        det0.push_back(BallDetection2D{uv0[0], uv0[1], 50.0, 0.96f, false, true, 1.0, 0.5});
        det1.push_back(BallDetection2D{uv1[0], uv1[1], 50.0, 0.96f, false, false, 1.0, 0.5});
    }

    BoardShotReport rep{};
    rep.mcu_session = 1;
    rep.shot_seq = 77;
    rep.trigger_kind = TriggerKind::kDetected;
    rep.strobe_mode = StrobeMode::kLive;
    rep.cam_outcome = CamHandshakeOutcome::kDone;
    rep.completion_state = BurstCompletionState::kComplete;
    for (size_t k = 0; k < t_us.size(); ++k) {
        rep.scheduled_pulses.push_back(ScheduledPulse{static_cast<uint8_t>(k), t_us[k] - 10.0, 20.0, true});
    }
    JoinedShotBundle bundle{};
    bundle.outcome = JoinOutcome::kJoinedClean;
    bundle.event_key = rep.BuildEventKey();
    bundle.trigger_kind = TriggerKind::kDetected;
    bundle.strobe_mode = StrobeMode::kLive;
    bundle.publish_eligible = true;
    bundle.report = rep;

    // Synthesize exact 3000 RPM pure backspin in CAM1 midpoint frame
    const double dt = 0.0015;
    const Vec3d omega_world = {0.0, -3000.0 * (2.0 * kPi / 60.0), 0.0};  // right = (1,0,0)x(0,0,1) = (0,-1,0)
    const Vec3d theta_world = {omega_world[0] * dt, omega_world[1] * dt, omega_world[2] * dt};
    const Mat3d R_world_true = RodriguesExp(theta_world);
    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    const Mat3d R_wm1 = MatMul(R_wc1, BuildCameraFromMidSpinBasis(cam1_pts[0], cam1_pts[1]));
    const Mat3d R_mid1 = MatMul(MatMul(MatTranspose(R_wm1), R_world_true), R_wm1);

    int cam0_calls = 0;
    int cam1_calls = 0;
    SameCameraSpinPredictFn spin_cb = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                          const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
        SpinPredictionOutput out{};
        out.ok = true;
        out.match_score = 0.94f;
        out.peak_margin = 0.20f;
        if (role == CameraRole::kCam0) {
            ++cam0_calls;
        } else if (role == CameraRole::kCam1) {
            ++cam1_calls;
            out.R_mid = R_mid1;
        }
        return out;
    };

    V2ProcessedShot shot = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, spin_cb);
    CHECK(shot.admissible && shot.validity.spin, "CAM1 fallback must recover valid spin when CAM0 is clipped");
    CHECK(cam0_calls == 0, "C1-pregate must skip SpinPredictor calls on clipped CAM0 pair");
    CHECK(cam1_calls == 2, "Pass 1 must evaluate all pairs without early-breaking on solo (got " + std::to_string(cam1_calls) + ")");
    CHECK(shot.back_spin_rpm.has_value() && std::abs(*shot.back_spin_rpm - 3000) <= 5,
          "Expected ~3000 RPM backspin from CAM1 fallback");

    // Verify all remaining O(1) pre-gates (excessive blur, unknown NaN blur, low/NaN texture,
    // and circle overlap) trigger ZERO SpinPredictor calls while clean fallback pairs stay identical.
    auto check_zero_calls = [&](const std::string& label,
                                std::vector<BallDetection2D> d0,
                                std::vector<BallDetection2D> d1) {
        int total_calls = 0;
        SameCameraSpinPredictFn cb = [&](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                         const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            ++total_calls;
            SpinPredictionOutput out{};
            out.ok = true;
            out.match_score = 0.95f;
            out.R_mid = R_mid1;
            return out;
        };
        V2ProcessedShot s = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, cb);
        CHECK(s.admissible && !s.validity.spin, label + ": shot kinematics stay admissible without spin");
        CHECK(total_calls == 0, label + ": C1-pregate must make 0 predictor calls (got " + std::to_string(total_calls) + ")");
    };

    {   // Blur > max_blur_px (10.0) on middle ball invalidates both consecutive pairs
        auto d0 = det1;
        auto d1 = det1;
        for (size_t i = 0; i < d0.size(); ++i) {
            d0[i].cx_px = det0[i].cx_px;
            d0[i].cy_px = det0[i].cy_px;
        }
        d0[1].blur_px = 11.5;
        d1[1].blur_px = std::numeric_limits<double>::quiet_NaN();
        check_zero_calls("High/NaN blur", d0, d1);
    }
    {   // Feature 2: blur_px = 7.5 (between old 6.0 and new 10.0) now PASSES spin pre-gate
        auto d0 = det1;
        auto d1 = det1;
        for (size_t i = 0; i < d0.size(); ++i) {
            d0[i].cx_px = det0[i].cx_px;
            d0[i].cy_px = det0[i].cy_px;
        }
        d0[1].blur_px = 7.5;
        d1[1].blur_px = 7.5;
        int pass_calls = 0;
        SameCameraSpinPredictFn cb_ok = [&](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                            const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            ++pass_calls;
            SpinPredictionOutput out{};
            out.ok = true;
            out.match_score = 0.95f;
            out.R_mid = R_mid1;
            return out;
        };
        V2ProcessedShot s_ok = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, cb_ok);
        CHECK(s_ok.admissible && pass_calls > 0,
              "blur_px = 7.5 must pass raised max_blur_px (10.0) pre-gate (got " +
                  std::to_string(pass_calls) + " calls)");
    }
    {   // Low / NaN texture_score on middle ball invalidates both consecutive pairs
        auto d0 = det1;
        auto d1 = det1;
        for (size_t i = 0; i < d0.size(); ++i) {
            d0[i].cx_px = det0[i].cx_px;
            d0[i].cy_px = det0[i].cy_px;
        }
        d0[1].texture_score = 0.05;
        d1[1].texture_score = std::numeric_limits<double>::quiet_NaN();
        check_zero_calls("Low/NaN texture", d0, d1);
    }
    {   // Overlapping consecutive circles (> 10% overlap) on both cameras
        auto d0 = det1;
        auto d1 = det1;
        for (size_t i = 0; i < d0.size(); ++i) {
            d0[i].cx_px = det0[i].cx_px;
            d0[i].cy_px = det0[i].cy_px;
            d0[i].radius_px = 400.0;
            d1[i].radius_px = 400.0;
        }
        check_zero_calls("Overlapping balls", d0, d1);
    }
}

// ---------------------------------------------------------------------------
// 13. Slave-Mode Native RAW12 (Y12P) Digital Gain Unpack + Lambertian Refiner
// ---------------------------------------------------------------------------
void TestSlaveRaw12DigitalGainUnpackAndLambertianRefiner() {
    // 13a. Verify Y12P slave capture negotiates kRaw12P when gain >= 2 and unpacks
    // cleanly into kGrey8 with dark-pedestal subtraction and linear 4x digital gain.
    auto fake_v4l2 = std::make_unique<FakeV4L2Ops>();
    auto* v4l2_raw = fake_v4l2.get();
    auto fake_i2c = std::make_unique<FakeI2COps>();
    auto fake_lock = std::make_unique<FakeLockOps>();

    V4L2Mira220Backend backend(std::move(fake_v4l2), std::move(fake_i2c), std::move(fake_lock));
    PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "mira220 10-0054", "", "", true};
    PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "mira220 11-0054", "", "", true};

    std::string err;
    CHECK(backend.OpenAndCommission(c0, c1, err), "Commission failed: " + err);
    backend.SetShotAnalogueGain(4);

    // Push 1 warmup Y12P frame per camera before EnterSlaveTriggeredMode
    auto make_y12_frame = [](uint32_t seq, uint16_t bg12, uint16_t ball12) {
        V4L2BufferMeta m = MakeValidMeta(seq, 1000000000LL + static_cast<int64_t>(seq) * 10000000LL, CapturePixelFormat::kRaw12P);
        m.payload.assign(m.bytes_per_line * m.height, 0u);
        for (uint32_t y = 0; y < m.height; ++y) {
            uint8_t* dst = m.payload.data() + static_cast<size_t>(y) * m.bytes_per_line;
            for (uint32_t x = 0; x < m.width; x += 2) {
                const bool in0 = (x >= 700 && x <= 780 && y >= 650 && y <= 730);
                const bool in1 = (x + 1 >= 700 && x + 1 <= 780 && y >= 650 && y <= 730);
                const uint16_t p0 = in0 ? ball12 : bg12;
                const uint16_t p1 = in1 ? ball12 : bg12;
                dst[0] = static_cast<uint8_t>((p0 >> 4) & 0xFFu);
                dst[1] = static_cast<uint8_t>((p1 >> 4) & 0xFFu);
                dst[2] = static_cast<uint8_t>((p0 & 0x0Fu) | ((p1 & 0x0Fu) << 4));
                dst += 3;
            }
        }
        return m;
    };

    CHECK(backend.EnterSlaveTriggeredMode(err), "EnterSlaveTriggeredMode Y12P failed: " + err);
    CHECK(backend.IsSlaveRaw12UnpackActive(), "Slave Y12P unpack must be active for gain=4");

    // Triggered shot frame: pedestal 232, bright ball patch at 232 + 220 = 452 (+220 12-bit codes)
    // At 4x gain: expected ball DN = round(220 * 4 / 16) + 12 = 55 + 12 = 67; background = 12.
    v4l2_raw->queues["/dev/video8"].push_back(make_y12_frame(10, 232, 452));
    RawFrame shot0{};
    CHECK(backend.PollAndDequeue(CameraRole::kCam0, 50, shot0) && shot0.valid, "Slave Y12P shot dequeue failed");
    CHECK(shot0.format == CapturePixelFormat::kGrey8, "Unpacked slave frame must expose kGrey8");
    CHECK(shot0.bytes_per_line == 1600 && shot0.data.size() == 1600u * 1400u, "Unpacked frame size mismatch");
    const uint8_t bg_px = shot0.data[100u * 1600u + 100u];
    const uint8_t ball_px = shot0.data[690u * 1600u + 740u];
    CHECK(bg_px == 12u, "Expected black-subtracted floor 12 DN, got " + std::to_string(bg_px));
    CHECK(ball_px == 67u, "Expected 4x scaled ball 67 DN, got " + std::to_string(ball_px));
    backend.Close();

    // 13b. Real-physics Lambertian dimpled golf ball with 35% bottom tee occlusion
    RawFrame lf{};
    lf.valid = true;
    lf.width = 1600;
    lf.height = 1400;
    lf.bytes_per_line = 1600;
    lf.bytes_used = 1600u * 1400u;
    lf.format = CapturePixelFormat::kGrey8;
    lf.data.assign(lf.bytes_used, 16u);

    const double lcx = 640.65;
    const double lcy = 1031.25;
    const double lr = 59.15;
    for (int y = 940; y <= 1120; ++y) {
        uint8_t* row = lf.data.data() + static_cast<size_t>(y) * lf.bytes_per_line;
        for (int x = 550; x <= 730; ++x) {
            const double dx = static_cast<double>(x) - lcx;
            const double dy = static_cast<double>(y) - lcy;
            const double d = std::hypot(dx, dy);
            // Soft 3.5-px limb rolloff + Lambertian cos(theta) shading + sharp interior dimples
            const double alpha = std::clamp(0.5 + (lr - d) / 3.2, 0.0, 1.0);
            const double rho = std::clamp(d / lr, 0.0, 1.0);
            const double lambert = 0.35 + 0.65 * std::sqrt(std::max(0.0, 1.0 - 0.85 * rho * rho));
            const double dimple = 12.0 * std::sin(0.50 * static_cast<double>(x)) * std::cos(0.50 * static_cast<double>(y));
            double val = 16.0 + alpha * std::max(18.0, 92.0 * lambert + dimple);
            // Simulate a lit rubber tee/mat disturbing the bottom 30% arc (+Y below center)
            if (y > static_cast<int>(lcy + 0.72 * lr) && std::abs(dx) < 0.70 * lr) {
                val = std::max(val, 44.0);
            }
            row[x] = static_cast<uint8_t>(std::clamp(std::llround(val), 0LL, 255LL));
        }
    }
    BallDetection2D yolo_box{lcx + 0.2, lcy + 1.0, lr + 3.1, 0.96f, false, false, 0.0, 0.0};
    RefinedBallCircle lref = RefineBallCircleSubpixel(lf, yolo_box);
    CHECK(lref.refined, "Lambertian dimpled ball with bottom tee occlusion must refine");
    CHECK_NEAR(lref.detection.cx_px, lcx, 0.35, "Lambertian refined cx error too large");
    CHECK_NEAR(lref.detection.cy_px, lcy, 0.35, "Lambertian refined cy error too large");
    CHECK_NEAR(lref.detection.radius_px, lr, 0.45, "Lambertian refined radius error too large");
}

// ---------------------------------------------------------------------------
// 14. Wave 3 (W3-2): Stereo Permutation Invariance, Ambiguity Rejection & Monocular Order
// ---------------------------------------------------------------------------
void TestWave3StereoPermutationInvarianceAndAmbiguityRejection() {
    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 2380.0;
    rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
    rig.cam0.dist = {-0.08, 0.02, 0.0, 0.0, 0.0};
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.70, 0.20};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {-0.18, 0.0, 0.0};
    rig.world_registered = true;
    const Mat3d R_cam0_from_world = MatTranspose(rig.R_world_from_cam0);

    // 14a. Non-degenerate stereo shot (VLA=14 deg): MUST produce identical speed/VLA/HLA
    //      under arbitrary permutations of CAM0 and CAM1 detection lists!
    const std::vector<double> t_us = {0.0, 1500.0, 4200.0, 6200.0};
    const double spd = 55.0;
    const double vla = 14.0 * kPi / 180.0;
    const double hla = 3.0 * kPi / 180.0;
    const Vec3d v0 = {spd * std::cos(vla) * std::cos(hla), spd * std::cos(vla) * std::sin(hla), spd * std::sin(vla)};
    const Vec3d p0 = {-0.05, 0.0, 0.05};

    BoardShotReport rep = MakeCleanReport(0xBEEF0001u, 11, StrobeMode::kLive, TriggerKind::kDetected);
    for (size_t k = 0; k < t_us.size(); ++k) {
        rep.scheduled_pulses.push_back(ScheduledPulse{static_cast<uint8_t>(k), t_us[k] - 10.0, 20.0, true});
    }
    JoinedShotBundle bundle{};
    bundle.outcome = JoinOutcome::kJoinedClean;
    bundle.generation = 1;
    bundle.event_key = rep.BuildEventKey();
    bundle.trigger_kind = TriggerKind::kDetected;
    bundle.strobe_mode = StrobeMode::kLive;
    bundle.publish_eligible = true;
    bundle.report = rep;

    std::vector<BallDetection2D> det0, det1;
    for (double tu : t_us) {
        const double t = tu * 1e-6;
        const Vec3d pw = {p0[0] + v0[0] * t, p0[1] + v0[1] * t, p0[2] + v0[2] * t - 0.5 * 9.80665 * t * t};
        const Vec3d pc0 = MatMulVec(R_cam0_from_world, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec3d pc1 = {pc0[0] + rig.t_10[0], pc0[1] + rig.t_10[1], pc0[2] + rig.t_10[2]};
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        det0.push_back(BallDetection2D{uv0[0], uv0[1], 55.0, 0.95f, false, false, 1.0, 0.5});
        det1.push_back(BallDetection2D{uv1[0], uv1[1], 55.0, 0.95f, false, false, 1.0, 0.5});
    }

    auto ref_shot = ProcessJoinedShotBundle(bundle, rig, det0, det1);
    CHECK(ref_shot.admissible && ref_shot.validity.speed, "Reference stereo shot must succeed");

    // Reverse CAM1 and shuffle CAM0 -> exact same speed, VLA, HLA!
    std::vector<BallDetection2D> det0_perm = {det0[2], det0[0], det0[3], det0[1]};
    std::vector<BallDetection2D> det1_rev(det1.rbegin(), det1.rend());
    auto perm_shot = ProcessJoinedShotBundle(bundle, rig, det0_perm, det1_rev);
    CHECK(perm_shot.admissible && perm_shot.validity.speed, "Permuted stereo shot must succeed");
    CHECK_NEAR(*perm_shot.speed_mps, *ref_shot.speed_mps, 1e-6, "Stereo speed must be permutation-invariant");
    CHECK_NEAR(*perm_shot.vla_deg, *ref_shot.vla_deg, 1e-6, "Stereo VLA must be permutation-invariant");
    CHECK_NEAR(*perm_shot.hla_deg, *ref_shot.hla_deg, 1e-6, "Stereo HLA must be permutation-invariant");

    auto clutter = ProcessJoinedShotBundle(bundle, rig, std::vector<BallDetection2D>(33), std::vector<BallDetection2D>(33));
    CHECK(!clutter.admissible && !clutter.publish_eligible && clutter.reason.find("Too many") != std::string::npos,
          "Clutter must be withheld before quadratic stereo allocation");

    // 14b. Ambiguous epipolar-aligned 8.00 m/s level putt (VLA = 0 deg, horizontal baseline):
    //      Both original order AND reversed CAM1 MUST reject as ambiguous (NEVER flip 8.00 -> 66.12 m/s!).
    const std::vector<double> putt_t_us = {0.0, 6000.0};
    BoardShotReport putt_rep = MakeCleanReport(0xBEEF0001u, 12, StrobeMode::kLive, TriggerKind::kDetected);
    for (size_t k = 0; k < putt_t_us.size(); ++k) {
        putt_rep.scheduled_pulses.push_back(ScheduledPulse{static_cast<uint8_t>(k), putt_t_us[k] - 10.0, 20.0, true});
    }
    JoinedShotBundle putt_bundle = bundle;
    putt_bundle.event_key = putt_rep.BuildEventKey();
    putt_bundle.report = putt_rep;

    std::vector<BallDetection2D> pdet0, pdet1;
    for (double tu : putt_t_us) {
        const double t = tu * 1e-6;
        // Pure horizontal motion along +X (constant Z, zero vertical separation -> identical epipolar line!)
        const Vec3d pw = {-0.02 + 8.00 * t, 0.0, 0.05};
        const Vec3d pc0 = MatMulVec(R_cam0_from_world, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec3d pc1 = {pc0[0] + rig.t_10[0], pc0[1] + rig.t_10[1], pc0[2] + rig.t_10[2]};
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        pdet0.push_back(BallDetection2D{uv0[0], uv0[1], 55.0, 0.95f, false, false, 1.0, 0.5});
        pdet1.push_back(BallDetection2D{uv1[0], uv1[1], 55.0, 0.95f, false, false, 1.0, 0.5});
    }
    std::vector<BallDetection2D> pdet1_rev(pdet1.rbegin(), pdet1.rend());
    auto putt_fwd = ProcessJoinedShotBundle(putt_bundle, rig, pdet0, pdet1);
    auto putt_rev = ProcessJoinedShotBundle(putt_bundle, rig, pdet0, pdet1_rev);
    CHECK(!putt_fwd.admissible && !putt_fwd.publish_eligible,
          "Ambiguous epipolar-aligned 8.00 m/s putt (fwd) must be rejected/withheld");
    CHECK(!putt_rev.admissible && !putt_rev.publish_eligible,
          "Ambiguous epipolar-aligned 8.00 m/s putt (reversed CAM1) must be rejected/withheld (never 66.12 m/s!)");

    // 14c. Monocular fallback: confidence-sorted (shuffled) NMS detections MUST still recover
    //      exact speed/VLA via spatial ordering + physical pulse matching, and zero CAM0 origin MUST reject!
    StereoRigCalibration uncal = rig;
    uncal.cam1.validated = false;
    uncal.world_registered = false;
    // Construct a 4-pulse straight shot (HLA = 0) and shuffle det0 as NMS confidence-sorted output!
    std::vector<BallDetection2D> mono_det0;
    const Vec3d v_mono = {45.0 * std::cos(12.0 * kPi / 180.0), 0.0, 45.0 * std::sin(12.0 * kPi / 180.0)};
    for (double tu : t_us) {
        const double t = tu * 1e-6;
        const Vec3d pw = {-0.05 + v_mono[0] * t, 0.0, 0.05 + v_mono[2] * t - 0.5 * 9.80665 * t * t};
        const Vec3d pc0 = MatMulVec(R_cam0_from_world, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        mono_det0.push_back(BallDetection2D{uv0[0], uv0[1], 55.0, 0.90f, false, false, 1.0, 0.5});
    }
    // Simulate confidence-sorted NMS returning [pulse 3, pulse 1, pulse 0, pulse 2]
    std::vector<BallDetection2D> mono_shuffled = {mono_det0[3], mono_det0[1], mono_det0[0], mono_det0[2]};
    auto mono_res = ProcessJoinedShotBundle(bundle, uncal, mono_shuffled, {});
    CHECK(mono_res.admissible && mono_res.reconstruction_mode == ReconstructionMode::kMonoEstimate,
          "Shuffled monocular detections must solve cleanly via spatial ordering + pulse matching");
    CHECK(!mono_res.publish_eligible && !mono_res.validity.hla, "Monocular must withhold HLA and publish_eligible");
    CHECK_NEAR(*mono_res.speed_mps, 45.0, 0.15, "Shuffled monocular speed mismatch");
    CHECK_NEAR(*mono_res.vla_deg, 12.0, 0.15, "Shuffled monocular VLA mismatch");

    // Zero CAM0 world origin MUST be rejected fail-closed!
    StereoRigCalibration zero_origin = uncal;
    zero_origin.t_world_cam0 = {0.0, 0.0, 0.0};
    auto zero_res = ProcessJoinedShotBundle(bundle, zero_origin, mono_det0, {});
    CHECK(!zero_res.admissible, "Monocular fallback with zero CAM0 origin MUST be rejected");
    auto direct_zero = ReconstructMonocularStage1(
        rig.cam0, rig.R_world_from_cam0, {0.0, 0.0, 0.0},
        {{800.0, 700.0}, {850.0, 690.0}}, {0.0, 1500.0}, 0.65);
    CHECK(!direct_zero.valid, "ReconstructMonocularStage1 MUST reject zero CAM0 origin");
}

// ---------------------------------------------------------------------------
// 15. Wave 3 (W3-2): Left-Handed HLA & Full Spin View-Compensation Sign Path
// ---------------------------------------------------------------------------
void TestWave3LeftHandedHlaAndSpinViewCompensation() {
    // 15a. Left-handed HLA: straight LH (-50, 0, 0) with flight_dir=(-1,0,0) -> 0.0 deg (NOT +/-180 deg!)
    std::vector<ScheduledPulse> lut = {
        {0, 0.0, 10.0, true},
        {1, 1200.0, 10.0, true},
        {3, 3700.0, 10.0, true},
        {4, 5900.0, 10.0, true},
    };
    const double g = 9.80665;
    PulseMatchConfig lh_cfg{};
    lh_cfg.flight_dir_horiz_world = {-1.0, 0.0, 0.0};

    std::vector<Vec3d> lh_straight_obs;
    for (const auto& p : lut) {
        const double t = p.NominalMidpointUs() * 1e-6;
        lh_straight_obs.push_back({0.10 - 50.0 * t, 0.0, 0.05 + 10.0 * t - 0.5 * g * t * t});
    }
    auto pm_lh = MatchPulsesPhysical3D(lh_straight_obs, lut, lh_cfg);
    CHECK(pm_lh.kinematics_valid, "LH straight pulse match must succeed");
    CHECK_NEAR(pm_lh.hla_deg, 0.0, 1e-6, "Straight LH (-50, 0, 0) HLA must be 0 deg, NOT +/-180 deg");
    CHECK_NEAR(pm_lh.speed_mps, std::hypot(50.0, 10.0), 1e-3, "LH speed mismatch");

    // Surveyed right-of-target HLA sign verification for RH (+X), LH (-X), and rotated target:
    // In right-handed world (+X target, +Y away from LM, +Z up), physically right = fwd x up:
    //   - RH fwd=(+1,0,0) -> right=(0,-1,0) (-Y is toward LM / push right)
    //   - LH fwd=(-1,0,0) -> right=(0,+1,0) (+Y is away from LM / push right)
    //   - Rotated 30 deg  -> right=(sin 30, -cos 30, 0)
    struct HlaCase {
        const char* label;
        Vec3d fwd;
        Vec3d right_surveyed;
    };
    const double rot30 = 30.0 * kPi / 180.0;
    const HlaCase hla_cases[] = {
        {"RH(+X)", {1.0, 0.0, 0.0}, {0.0, -1.0, 0.0}},
        {"LH(-X)", {-1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}},
        {"ROT30", {std::cos(rot30), std::sin(rot30), 0.0}, {std::sin(rot30), -std::cos(rot30), 0.0}},
    };
    for (const auto& hc : hla_cases) {
        PulseMatchConfig hcfg{};
        hcfg.flight_dir_horiz_world = hc.fwd;
        for (double expected_hla_deg : {0.0, 10.0, -10.0, 3.0}) {
            const double rad = expected_hla_deg * kPi / 180.0;
            const double vh = 50.0;
            const double vx = vh * (std::cos(rad) * hc.fwd[0] + std::sin(rad) * hc.right_surveyed[0]);
            const double vy = vh * (std::cos(rad) * hc.fwd[1] + std::sin(rad) * hc.right_surveyed[1]);
            std::vector<Vec3d> obs;
            for (const auto& p : lut) {
                const double t = p.NominalMidpointUs() * 1e-6;
                obs.push_back({0.10 + vx * t, vy * t, 0.05 + 8.0 * t - 0.5 * g * t * t});
            }
            const auto pm = MatchPulsesPhysical3D(obs, lut, hcfg);
            CHECK(pm.kinematics_valid, std::string(hc.label) + " HLA pulse match must succeed");
            CHECK_NEAR(pm.hla_deg, expected_hla_deg, 1e-3,
                       std::string(hc.label) + " HLA sign mismatch for expected " + std::to_string(expected_hla_deg));
        }
    }

    // 15b. Translating non-spinning textured sphere through FULL view-compensation composition path:
    //      view1 = Euler(v1), view2 = Euler(v2), R_mid = view2 * R_refined * view1^T -> EstimateSameCameraSpin!
    auto build_local_spin_basis = [](const Vec3d& pos_cam) -> Mat3d {
        const Vec3d z = VecNormalize(pos_cam);
        Vec3d ref_x = {1.0, 0.0, 0.0};
        if (std::abs(VecDot(ref_x, z)) > 0.99) ref_x = {0.0, 1.0, 0.0};
        const double d = VecDot(ref_x, z);
        const Vec3d x = VecNormalize({ref_x[0] - d * z[0], ref_x[1] - d * z[1], ref_x[2] - d * z[2]});
        const Vec3d y = VecCross(z, x);
        const Mat3d B_opt = {{{x[0], y[0], z[0]}, {x[1], y[1], z[1]}, {x[2], y[2], z[2]}}};
        return MatMul(B_opt, SpinSurfaceToOpticalBasis());
    };

    // Synthesize a rich dimple/logo texture function on the 3D sphere in world/camera space.
    auto sphere_texture = [](const Vec3d& q) -> double {
        return 0.5 * std::sin(7.0 * q[0] + 2.3 * q[1])
             + 0.3 * std::cos(9.0 * q[1] - 5.1 * q[2])
             + 0.2 * std::sin(11.0 * q[2] + 3.7 * q[0]);
    };

    const Mat3d R_wc = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    // Large horizontal + off-axis diagonal translation (~34 deg viewing angle change!)
    const Vec3d pos1 = {-0.20, -0.06, 0.65};
    const Vec3d pos2 = {+0.25, -0.15, 0.72};
    const double dt = 0.0020;

    // Verify horizontal offset sign: ball2 is to the RIGHT (+x_opt) of midpoint -> x_deg < 0!
    const auto [v1_deg, v2_deg] = ComputeContinuousMidpointViewOffsetsDeg(pos1, pos2);
    CHECK(v1_deg[0] > 5.0 && v2_deg[0] < -5.0,
          "Horizontal view-compensation sign must have v1.x > 0 (left) and v2.x < 0 (right)");

    // Non-spinning sphere: R_phys_cam = I -> apparent crop-to-crop rotation R_refined = R_cam_from_S2^T * R_cam_from_S1
    const Mat3d R_cam_from_S1 = build_local_spin_basis(pos1);
    const Mat3d R_cam_from_S2 = build_local_spin_basis(pos2);
    const Mat3d R_refined_zero = MatMul(MatTranspose(R_cam_from_S2), R_cam_from_S1);

    // Verify actual textured-sphere surface correlation == 1.0 under R_refined_zero (matches spin_surface::MatchScore)
    double sum_a = 0, sum_b = 0, sum_aa = 0, sum_bb = 0, sum_ab = 0;
    int n_pts = 0;
    for (int ir = -6; ir <= 6; ++ir) {
        for (int ic = -6; ic <= 6; ++ic) {
            const double sx = ir * 0.12;
            const double sy = ic * 0.12;
            const double rr = sx * sx + sy * sy;
            if (rr > 0.72) continue;
            const Vec3d p_s2 = {sx, sy, std::sqrt(1.0 - rr)};
            const Vec3d p_s1 = MatMulVec(MatTranspose(R_refined_zero), p_s2);
            if (p_s1[2] <= 0.4) continue;
            const Vec3d q_cam_2 = MatMulVec(R_cam_from_S2, p_s2);
            const Vec3d q_cam_1 = MatMulVec(R_cam_from_S1, p_s1);
            const double va = sphere_texture(q_cam_1);
            const double vb = sphere_texture(q_cam_2);
            sum_a += va; sum_b += vb; sum_aa += va * va; sum_bb += vb * vb; sum_ab += va * vb;
            ++n_pts;
        }
    }
    const double ma = sum_a / n_pts, mb = sum_b / n_pts;
    const double corr = (sum_ab - n_pts * ma * mb) /
                        (std::sqrt((sum_aa - n_pts * ma * ma) * (sum_bb - n_pts * mb * mb)) + 1e-12);
    CHECK(corr > 0.999999, "Textured sphere surface correlation under R_refined must be ~1.0");

    // Full SpinPredictor::PredictContinuous composition: R_mid = view2 * R_refined * view1^T
    const Mat3d R_mid_zero = ComposeSpinAtMidpoint(R_refined_zero, v1_deg, v2_deg);

    SameCameraSpinInput sp_zero{};
    sp_zero.role_1 = CameraRole::kCam0;
    sp_zero.role_2 = CameraRole::kCam0;
    sp_zero.R_world_from_camera = R_wc;
    sp_zero.ball_pos_cam_1_m = pos1;
    sp_zero.ball_pos_cam_2_m = pos2;
    sp_zero.dt_sec = dt;
    sp_zero.R_mid = R_mid_zero;
    sp_zero.flight_dir_horiz_world = {1.0, 0.0, 0.0};
    sp_zero.quality = {0.99f, 0.85, 0.0, false, 1.0};

    auto est_zero = EstimateSameCameraSpin(sp_zero);
    CHECK(est_zero.valid, "Translating non-spinning sphere must yield valid spin estimate");
    CHECK_NEAR(est_zero.total_spin_rpm, 0.0, 1e-3, "Translating non-spinning sphere must report 0 RPM!");

    // Also verify translating + spinning sphere (3500 RPM backspin, 800 RPM sidespin) through full composition!
    const double rpm_to_rad = (2.0 * kPi) / 60.0;
    // right = (1,0,0) x (0,0,1) = (0,-1,0); omega = back*right - side*up = (0, -3500, -800)*rpm_to_rad
    const Vec3d theta_world = {0.0, -3500.0 * rpm_to_rad * dt, -800.0 * rpm_to_rad * dt};
    const Mat3d R_phys_world = RodriguesExp(theta_world);
    const Mat3d R_phys_cam = MatMul(MatMul(MatTranspose(R_wc), R_phys_world), R_wc);
    const Mat3d R_refined_spin = MatMul(MatMul(MatTranspose(R_cam_from_S2), R_phys_cam), R_cam_from_S1);
    const Mat3d R_mid_spin = ComposeSpinAtMidpoint(R_refined_spin, v1_deg, v2_deg);

    SameCameraSpinInput sp_spin = sp_zero;
    sp_spin.R_mid = R_mid_spin;
    auto est_spin = EstimateSameCameraSpin(sp_spin);
    CHECK(est_spin.valid, "Translating + spinning sphere must succeed");
    CHECK_NEAR(est_spin.back_spin_rpm, 3500.0, 1e-2, "Composed backspin mismatch");
    CHECK_NEAR(est_spin.side_spin_rpm, 800.0, 1e-2, "Composed sidespin mismatch");
    CHECK_NEAR(est_spin.rifle_spin_rpm, 0.0, 1e-2, "Composed riflespin mismatch");
}

// ---------------------------------------------------------------------------
// 16. Wave 3 (W3-2): > 10 px Blur Rejection (13.5 px) & Missing Crossing = Unknown Blur
// ---------------------------------------------------------------------------
void TestWave3BlurWindowRejectionAndUnknownBlur() {
    auto make_blurred_ball_frame = [](double true_cx, double true_cy, double true_r, double width_10_90_px) {
        RawFrame f{};
        f.valid = true;
        f.width = 1600;
        f.height = 1400;
        f.bytes_per_line = 1600;
        f.bytes_used = 1600u * 1400u;
        f.data.assign(f.bytes_used, 14u);
        // Gaussian erf edge: 10%->90% width = 2.5631 * sigma
        const double sigma = width_10_90_px / 2.563103;
        const int pad = static_cast<int>(std::ceil(true_r + 3.5 * sigma + 10.0));
        const int y0 = std::max(0, static_cast<int>(true_cy) - pad);
        const int y1 = std::min(1399, static_cast<int>(true_cy) + pad);
        const int x0 = std::max(0, static_cast<int>(true_cx) - pad);
        const int x1 = std::min(1599, static_cast<int>(true_cx) + pad);
        for (int y = y0; y <= y1; ++y) {
            uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.bytes_per_line;
            for (int x = x0; x <= x1; ++x) {
                const double d = std::hypot(static_cast<double>(x) - true_cx, static_cast<double>(y) - true_cy);
                const double alpha = 0.5 * std::erfc((d - true_r) / (std::sqrt(2.0) * sigma));
                const double val = 14.0 + alpha * (190.0 - 14.0);
                row[x] = static_cast<uint8_t>(std::clamp(std::llround(val), 0LL, 255LL));
            }
        }
        return f;
    };

    // 16a. 13.5 px blurred ball MUST measure blur_px > 10.0 and be REJECTED by EstimateSameCameraSpin!
    RawFrame f_blur = make_blurred_ball_frame(800.0, 700.0, 52.0, 13.5);
    BallDetection2D init_b{800.5, 699.5, 52.0, 0.95f, false, false, 0.5, 0.0};
    RefinedBallCircle ref_blur = RefineBallCircleSubpixel(f_blur, init_b);
    CHECK(ref_blur.refined, "13.5 px blurred ball should still locate circle");
    CHECK(std::isfinite(ref_blur.detection.blur_px) && ref_blur.detection.blur_px > 10.5,
          "13.5 px blurred ball must measure > 10.5 px blur (got " + std::to_string(ref_blur.detection.blur_px) + ")");

    SameCameraSpinInput spin_in{};
    spin_in.role_1 = CameraRole::kCam0;
    spin_in.role_2 = CameraRole::kCam0;
    spin_in.dt_sec = 0.002;
    spin_in.quality = {0.95f, 0.85, 0.0, false, ref_blur.detection.blur_px};
    auto est_blur = EstimateSameCameraSpin(spin_in);
    CHECK(!est_blur.valid, "13.5 px blurred detection MUST be rejected by EstimateSameCameraSpin");

    // 16b. Missing crossing (unrefined / flat low-contrast / extreme blur) MUST report NaN (unknown blur),
    //      NOT sharp 0.0, and MUST be rejected fail-closed by EstimateSameCameraSpin!
    RawFrame f_flat{};
    f_flat.valid = true;
    f_flat.width = 1600;
    f_flat.height = 1400;
    f_flat.bytes_per_line = 1600;
    f_flat.bytes_used = 1600u * 1400u;
    f_flat.data.assign(f_flat.bytes_used, 20u);
    RefinedBallCircle ref_flat = RefineBallCircleSubpixel(f_flat, init_b);
    CHECK(!ref_flat.refined && std::isnan(ref_flat.detection.blur_px),
          "Unrefined/missing-crossing ball MUST report NaN (unknown) blur, never sharp 0.0");

    // Extreme blur (~45 px ramp wider than search window) -> unknown blur (NaN) or > 10 px, never sharp!
    RawFrame f_extreme = make_blurred_ball_frame(800.0, 700.0, 52.0, 45.0);
    RefinedBallCircle ref_ext = RefineBallCircleSubpixel(f_extreme, init_b);
    CHECK(std::isnan(ref_ext.detection.blur_px) || ref_ext.detection.blur_px > 10.0,
          "Extreme blur beyond search window must report unknown (NaN) or > 10 px, never sharp");

    spin_in.quality.blur_px = std::numeric_limits<double>::quiet_NaN();
    auto est_nan = EstimateSameCameraSpin(spin_in);
    CHECK(!est_nan.valid, "NaN (unknown) blur MUST fail closed in EstimateSameCameraSpin");
}

// ---------------------------------------------------------------------------
// 17. Wave 3 (W3-1 & W3-4): ShotJoiner Baseline/Mode/Session/Deadline/Epoch/Dups,
//     Idle Wait > 15s, HTTP Retry Same event_key, RPC Framing & V4L2/Profile Guards
// ---------------------------------------------------------------------------
void TestWave3ShotJoinerBaselineModeDeadlineDupsAndIdleRetry() {
    // 17a. RPC line framing & structural JSON parsing (v4_board_client.cpp)
    {
        std::string rx = "{\"ok\":true,\"data\":{\"reachable\":true";
        std::string line;
        CHECK(ExtractBoundedRpcLine(rx, line, 1024) == RpcFrameExtractStatus::kIncomplete,
              "Unterminated RPC frame must return kIncomplete (never accepted as complete!)");

        std::string rx_over(2048, 'a');
        CHECK(ExtractBoundedRpcLine(rx_over, line, 1024) == RpcFrameExtractStatus::kOversize,
              "Oversize line without newline must return kOversize");

        std::string rx_ok = "{\"ok\":false,\"message\":\"spoofed \\\"ok\\\":true\"}\r\nnext";
        CHECK(ExtractBoundedRpcLine(rx_ok, line, 1024) == RpcFrameExtractStatus::kComplete,
              "CRLF-terminated frame must return kComplete");
        CHECK(rx_ok == "next", "Remaining bytes after newline must stay buffered");
        BoardStatusSnapshot spoof_st{};
        CHECK(!ParseBoardStatusResponseJson(line, spoof_st),
              "Structural JSON parser must reject ok:false even if message contains '\"ok\":true'");

        const std::string status_json =
            R"({"ok":true,"data":{"reachable":true,"stale":false,"transport_epoch":7,"ticket_session":424242,"fault_code":0,"shot_armed":true,"gates":{"can_arm_dry":true,"can_arm_live":true,"reconcile_required":false},"capabilities":{"detected_dry_pass_arm":true,"live_strobe_attestation":true,"binary_shot_report":true,"fw_version_str":"1.65"}}})";
        std::optional<BoardShotReport> parsed;
        std::string perr;
        CHECK(!ParseShotReportResponseJson(R"({"ok":true,"data":{}})", parsed, perr),
              "Missing shot register cannot establish an empty pre-arm baseline");
        CHECK(ParseShotReportResponseJson(R"({"ok":true,"data":{"seq":0,"end_name":"NONE"}})", parsed, perr) && !parsed,
              "An explicit empty register is a valid baseline");

        // Protocol 5 optional optical/planner telemetry fields parse cleanly (including null lut_bin).
        const std::string p5_json =
            R"({"ok":true,"data":{"seq":6,"t_ms":10312068,"mcu_session":59607795,"host_generation":1,"live":false,"test":false,"end_name":"FIRED","t_cam_ns":1942000,"speed_valid":false,"speed_mps":0.0,"cmp_transit_us":8365,"adc_transit_ns":3767456,"adc_peak":4035,"adc_baseline":60,"adc_sat_samples":255,"quality":1,"lut_bin":null,"used_fallback":true,"interval_uncertain":true,"late":false,"observed_monotonic_ns":999000,"pulses":[{"t_rise_us":0,"width_us":40,"peak_ma":0}]}})";
        CHECK(ParseShotReportResponseJson(p5_json, parsed, perr) && parsed.has_value(),
              "Protocol 5 shot report with optical telemetry must parse: " + perr);
        CHECK(parsed->cmp_transit_us.has_value() && *parsed->cmp_transit_us == 8365u, "cmp_transit_us mismatch");
        CHECK(parsed->adc_transit_ns.has_value() && *parsed->adc_transit_ns == 3767456u, "adc_transit_ns mismatch");
        CHECK(parsed->adc_peak.has_value() && *parsed->adc_peak == 4035u, "adc_peak mismatch");
        CHECK(parsed->adc_baseline.has_value() && *parsed->adc_baseline == 60u, "adc_baseline mismatch");
        CHECK(parsed->adc_sat_samples.has_value() && *parsed->adc_sat_samples == 255u, "adc_sat_samples mismatch");
        CHECK(parsed->detect_quality.has_value() && *parsed->detect_quality == 0x0001u, "detect_quality mismatch");
        CHECK(!parsed->lut_bin.has_value(), "null lut_bin must remain std::nullopt");
        CHECK(parsed->used_fallback && parsed->interval_uncertain && !parsed->late_trigger,
              "Protocol 5 boolean flags mismatch");

        const std::string p5_lut_json =
            R"({"ok":true,"data":{"seq":7,"t_ms":10320000,"mcu_session":59607795,"host_generation":2,"live":true,"test":false,"end_name":"FIRED","t_cam_ns":1850000,"speed_valid":true,"speed_mps":44.25,"adc_transit_ns":1120000,"quality":0,"lut_bin":18,"used_fallback":false,"interval_uncertain":false,"late":true,"pulses":[{"t_rise_us":0,"width_us":10,"peak_ma":9000}]}})";
        CHECK(ParseShotReportResponseJson(p5_lut_json, parsed, perr) && parsed.has_value(),
              "Protocol 5 live shot report with numeric lut_bin must parse: " + perr);
        CHECK(parsed->v_beam_mps.has_value() && std::abs(*parsed->v_beam_mps - 44.25) < 1e-6, "v_beam_mps mismatch");
        CHECK(parsed->lut_bin.has_value() && *parsed->lut_bin == 18u, "numeric lut_bin mismatch");
        CHECK(!parsed->used_fallback && !parsed->interval_uncertain && parsed->late_trigger,
              "Protocol 5 live boolean flags mismatch");

        const std::string fired = R"({"ok":true,"data":{"seq":8,"mcu_session":42,"live":true,"test":false,"end_name":"FIRED",)";
        for (const char* invalid : {
                 R"("pulses":[])", R"("pulses":[null])", R"("pulses":[{"width_us":10}])",
                 R"("pulses":[{"t_rise_us":0,"width_us":10},{"t_rise_us":820,"peak_ma":9000}])",
                 R"("pulses":[{"t_rise_us":0,"width_us":0}])", R"("pulses":[{"t_rise_us":0,"width_us":-1}])",
                 R"("pulses":[{"t_rise_us":-1,"width_us":10}])", R"("pulses":[{"t_rise_us":0,"width_us":"10"}])",
                 R"("pulses":[{"t_rise_us":1e999,"width_us":10}])", R"("pulses":[{"t_rise_us":0,"width_us":1e999}])",
                 R"("pulses":[{"t_rise_us":0,"width_us":10},{"t_rise_us":9,"width_us":10}])",
                 R"("first_delay_us":25)"}) {
            CHECK(!ParseShotReportResponseJson(fired + invalid + "}}", parsed, perr) && !parsed && !perr.empty(),
                  std::string("Malformed schedule must reject the entire report: ") + invalid);
        }
        CHECK(ParseShotReportResponseJson(
                  R"({"ok":true,"data":{"seq":9,"mcu_session":42,"live":true,"test":false,"end_name":"CAM_TIMEOUT","pulses":[]}})",
                  parsed, perr) && parsed && parsed->scheduled_pulses.empty(),
              "An abort before a burst may legitimately have no pulses");
        const std::string timing =
            R"("pulses":[{"t_rise_us":0,"width_us":10,"peak_ma":65535},{"t_rise_us":29980,"width_us":20,"peak_ma":9000},)"
            R"({"t_rise_us":34860,"width_us":10,"peak_ma":9000},{"t_rise_us":145000,"width_us":35,"peak_ma":65535}]}})";
        for (int count : {0, 256, 1119, 65535}) {
            CHECK(ParseShotReportResponseJson(fired + "\"adc_sat_samples\":" + std::to_string(count) + "," + timing,
                                              parsed, perr, "1.74") && parsed && parsed->adc_sat_samples == count,
                  "Full uint16 saturation count must survive Protocol 5 parsing");
            const auto& p = parsed->scheduled_pulses;
            CHECK(parsed->adc_watch_window_us == 30000.0 &&
                  p.size() == 4 && !p[0].current_verified && p[1].current_verified &&
                  !p[2].current_verified && !p[3].current_verified && p[3].NominalMidpointUs() == 145017.5,
                  "Preserve long tails, legacy 1.74 30 ms watch boundary, sentinel and variable-width midpoints");
        }
        CHECK(ParseShotReportResponseJson(fired + "\"adc_sat_samples\":0," + timing, parsed, perr) && parsed,
              "Default (FW 1.75+) Protocol 5 shot report must parse");
        CHECK(parsed->adc_watch_window_us == 28000.0 && !parsed->scheduled_pulses[1].current_verified,
              "Default FW 1.75+ 28 ms watch window must fail closed on 29980..30000 us pulse");

        BoardStatusSnapshot good_st{};
        CHECK(ParseBoardStatusResponseJson(
                  R"({"ok":true,"data":{"reachable":true,"transport_epoch":7,"beam_duty_pct":10,"live_applied_beam_duty_pct":15}})", good_st)
                  && good_st.beam_duty_pct == 10 && good_st.live_applied_beam_duty_pct == 15,
              "Applied LIVE duty is distinct from the configured duty");
        CHECK(ParseBoardStatusResponseJson(status_json, good_st), "Valid status JSON must parse");
        CHECK(!good_st.live_applied_beam_duty_pct, "Missing applied duty must not inherit an old or configured duty");
        CHECK(good_st.ticket_session.has_value() && *good_st.ticket_session == 424242u,
              "ticket_session must be extracted from status JSON");
        CHECK(good_st.transport_epoch == 7u && good_st.fw_version_str == "1.65", "Status fields mismatch");
        CHECK(!good_st.shot_mic_telemetry && good_st.mic_tap_seq == 0u,
              "Pre-1.72 status must default shot_mic_telemetry=false and mic_tap_seq=0");

        // Firmware 1.72+ LINK_STATUS (mic_tap_seq/last_tap_ms) + LINK_SHOT_MIC + probe non-admission guard
        const std::string status_172_json =
            R"({"ok":true,"data":{"reachable":true,"stale":false,"transport_epoch":8,"ticket_session":9001,"fault_code":0,"shot_armed":false,"mic_tap_seq":5,"last_tap_ms":12345,"gates":{"can_arm_dry":true,"can_arm_live":false,"reconcile_required":false},"capabilities":{"detected_dry_pass_arm":true,"live_strobe_attestation":true,"binary_shot_report":true,"shot_mic_telemetry":true,"fw_version_str":"1.72"}}})";
        BoardStatusSnapshot st172{};
        CHECK(ParseBoardStatusResponseJson(status_172_json, st172), "1.72 status JSON must parse");
        CHECK(st172.shot_mic_telemetry && st172.mic_tap_seq == 5u && st172.last_tap_ms == 12345u,
              "1.72 mic_tap_seq / last_tap_ms / shot_mic_telemetry mismatch");

        const std::string p5_172_mic_json =
            R"({"ok":true,"data":{"seq":12,"t_ms":99000,"mcu_session":9001,"host_generation":3,"live":true,"test":false,"mic_backup":true,"probe":false,"end_name":"FIRED","t_cam_ns":1850000,"speed_valid":false,"speed_mps":0.0,"quality":64,"lut_bin":null,"used_fallback":true,"interval_uncertain":false,"late":false,"mic":{"seq":12,"valid":true,"onset_valid":true,"conv_err":false,"mic_backup":true,"backup_pat":"driver","baseline":2048,"peak_dev":910,"rms":12.5,"onset_thresh":350,"mic_onset_lead_us":1820},"pulses":[{"t_rise_us":0,"width_us":10,"peak_ma":9000},{"t_rise_us":1500,"width_us":10,"peak_ma":9000}]}})";
        CHECK(ParseShotReportResponseJson(p5_172_mic_json, parsed, perr) && parsed.has_value(),
              "1.72 mic_backup report must parse: " + perr);
        CHECK(parsed->mic_backup && !parsed->is_probe && parsed->IsLiveEligibleByReport(),
              "1.72 mic_backup live report must be live-eligible");
        CHECK(parsed->mic.has_value() && parsed->mic->valid && parsed->mic->onset_valid &&
              parsed->mic->backup_pat == "driver" && parsed->mic->peak_dev == 910u &&
              parsed->mic->mic_onset_lead_us == 1820 && std::abs(parsed->mic->rms - 12.5) < 1e-6,
              "1.72 ShotMicTelemetry fields mismatch");

        const std::string p5_172_probe_json =
            R"({"ok":true,"data":{"seq":13,"t_ms":101000,"mcu_session":9001,"host_generation":3,"live":true,"test":false,"mic_backup":false,"probe":true,"end_name":"FIRED","t_cam_ns":1500000,"speed_valid":false,"speed_mps":0.0,"quality":0,"lut_bin":null,"used_fallback":false,"interval_uncertain":false,"late":false,"pulses":[{"t_rise_us":0,"width_us":10,"peak_ma":9000}]}})";
        std::optional<BoardShotReport> probe_rep;
        CHECK(ParseShotReportResponseJson(p5_172_probe_json, probe_rep, perr) && probe_rep.has_value(),
              "1.72 probe report must parse: " + perr);
        CHECK(probe_rep->is_probe && !probe_rep->IsLiveEligibleByReport(),
              "1.72 probe report MUST NEVER be live-eligible for golf shot admission");
        JoinedShotBundle probe_bundle{};
        probe_bundle.outcome = JoinOutcome::kJoinedClean;
        probe_bundle.publish_eligible = true;
        probe_bundle.report = *probe_rep;
        const V2ProcessedShot probe_shot = ProcessJoinedShotBundle(probe_bundle, StereoRigCalibration{}, {}, {});
        CHECK(!probe_shot.admissible && !probe_shot.publish_eligible &&
              probe_shot.reason.find("probe") != std::string::npos,
              "ProcessJoinedShotBundle MUST fail closed on 1.72 probe frames");
    }

    // 17b. ShotJoiner strict pre-arm baseline, session=0->ticket_session transition,
    //      strobe_mode mismatch, session mismatch, deadline before commit,
    //      epoch heartbeat before commit, extra queued frame before commit!
    struct ControlledBoard final : public IBoardControlClient {
        bool status_ok = true;
        bool status_stale = false;
        bool report_rpc_ok = true;
        bool lease_lost = false;
        uint32_t epoch = 1;
        std::optional<uint32_t> ticket_session;
        std::optional<uint32_t> post_arm_ticket_session;
        bool mcu_armed = false;
        int arm_calls = 0;
        int disarm_calls = 0;
        uint32_t next_gen = 1;
        int64_t arm_ack_ns = 1000000000LL;
        std::optional<BoardShotReport> retained;
        std::function<void()> on_poll_status;
        std::function<void()> on_arm;

        bool AcquireShotSessionLease(std::string& id, std::string&) override { id = "l1"; return true; }
        bool ReleaseShotSessionLease(const std::string&, std::string&) override { return true; }
        bool IsLeaseLost() const override { return lease_lost; }
        bool ArmOneShot(bool, uint32_t& g, int64_t& ts, std::string&) override {
            ++arm_calls;
            mcu_armed = true;
            g = next_gen++;
            ts = arm_ack_ns;
            if (post_arm_ticket_session.has_value()) {
                ticket_session = post_arm_ticket_session;
                if (retained.has_value() && retained->mcu_session == 0) {
                    retained->mcu_session = *ticket_session;
                }
            }
            if (on_arm) on_arm();
            return true;
        }
        bool DisarmAndVerifyIdle(std::string&) override { ++disarm_calls; mcu_armed = false; return true; }
        bool PollFreshStatus(BoardStatusSnapshot& st) override {
            if (on_poll_status) on_poll_status();
            if (!status_ok) { st.reachable = false; st.stale = true; st.error = "rpc fail"; return false; }
            st.reachable = true;
            st.stale = status_stale;
            st.fault_code = 0;
            st.mcu_armed = mcu_armed;
            st.transport_epoch = epoch;
            st.ticket_session = ticket_session;
            st.detected_dry_pass_arm = true;
            st.live_strobe_attestation = true;
            st.binary_shot_report = true;
            st.can_arm_dry = true;
            st.can_arm_live = true;
            st.fw_version_str = "1.65";
            return true;
        }
        bool FetchRetainedReport(std::optional<BoardShotReport>& out, std::string& err) override {
            if (!report_rpc_ok) { err = "report rpc fail"; return false; }
            out = retained;
            return true;
        }
    };

    auto v4l2_raw = std::make_unique<FakeV4L2Ops>();
    auto* v4l2 = v4l2_raw.get();
    V4L2Mira220Backend backend(std::move(v4l2_raw), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
    PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video0", "/dev/media0", "m0", "l0", "F1", true};
    PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video8", "/dev/media1", "m1", "l1", "F1", true};
    std::string err;
    CHECK(backend.OpenAndCommission(c0, c1, err), err);
    CHECK(backend.EnterSlaveTriggeredMode(err), err);

    ControlledBoard board;
    int64_t now_ms = 1000;
    ShotJoinerConfig jcfg{};
    jcfg.join_deadline_ms = 200;
    jcfg.heartbeat_interval_ms = 500;
    jcfg.max_idle_wait_ms = 100;
    jcfg.poll_step_ms = 1;
    ShotJoiner joiner(backend, board, jcfg, [&]() { now_ms += 25; return now_ms; });

    uint32_t gen = 0;
    // Fail pre-arm retained report RPC -> MUST fail closed!
    board.report_rpc_ok = false;
    CHECK(!joiner.ArmNextGeneration(false, gen, err), "ArmNextGeneration must fail closed if FetchRetainedReport fails");
    board.report_rpc_ok = true;

    // Stale status -> MUST fail closed!
    board.status_stale = true;
    CHECK(!joiner.ArmNextGeneration(false, gen, err), "ArmNextGeneration must fail closed on stale status");
    board.status_stale = false;

    // Stale pre-arm retained report with mcu_session=0 before first ticket, then stamped 0x5EED after arm!
    board.retained = MakeCleanReport(0, 7, StrobeMode::kDry, TriggerKind::kDetected);
    board.ticket_session = std::nullopt;
    board.post_arm_ticket_session = 0x5EEDu;
    CHECK(joiner.ArmNextGeneration(false, gen, err), "Arm with session=0 pre-arm baseline must succeed: " + err);
    // Idle slice expires: stale (0x5EED, 7) MUST be recognized as unchanged pre-arm baseline, NOT joined!
    auto r_idle = joiner.WaitAndJoinGeneration();
    CHECK(r_idle.outcome == JoinOutcome::kIdleWaitSliceExpired && joiner.IsArmed() && !joiner.IsRecoveryRequired(),
          "Stale 0->0x5EED baseline report must stay ignored and leave healthy armed shot armed");

    // Now on slice 2 (WITHOUT re-arming or disarming!), a real shot (0x5EED, 8) arrives and joins cleanly!
    CHECK(board.disarm_calls == 0 && board.arm_calls == 1, "Idle wait > slice must NOT disarm or re-arm");
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(50, 1005000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(50, 1005100000LL));
    board.retained = MakeCleanReport(0x5EEDu, 8, StrobeMode::kDry, TriggerKind::kDetected);
    auto r_after_idle = joiner.WaitAndJoinGeneration();
    CHECK(r_after_idle.outcome == JoinOutcome::kJoinedClean, "Shot arriving after idle wait slice must join cleanly");

    // Mismatched strobe_mode (armed DRY, report says LIVE) -> MUST reject!
    CHECK(joiner.ArmNextGeneration(false, gen, err), err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(60, 1006000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(60, 1006100000LL));
    board.retained = MakeCleanReport(0x5EEDu, 9, StrobeMode::kLive, TriggerKind::kDetected);
    auto r_mode = joiner.WaitAndJoinGeneration();
    CHECK(r_mode.outcome == JoinOutcome::kBoardFaultOrSessionReset && !r_mode.publish_eligible,
          "Mismatched strobe_mode (armed DRY, report LIVE) MUST be rejected");
    CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

    // Mismatched session (ticket_session=0x5EED, report says 0x9999) -> MUST reject!
    CHECK(joiner.ArmNextGeneration(true, gen, err), err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(70, 1007000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(70, 1007100000LL));
    board.retained = MakeCleanReport(0x9999u, 10, StrobeMode::kLive, TriggerKind::kDetected);
    auto r_sess = joiner.WaitAndJoinGeneration();
    CHECK(r_sess.outcome == JoinOutcome::kBoardFaultOrSessionReset && !r_sess.publish_eligible,
          "Mismatched mcu_session MUST be rejected");
    CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

    // The board's ticket session is authoritative; repair the injected bad report for later scenarios.
    board.retained->mcu_session = *board.ticket_session;

    // Extra queued frame sitting in CAM0 BEFORE kJoinedClean -> MUST reject as kExtraFrameAnomaly!
    CHECK(joiner.ArmNextGeneration(true, gen, err), err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(80, 1008000000LL));
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(81, 1008050000LL));  // extra queued frame!
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(80, 1008100000LL));
    board.retained = MakeCleanReport(0x5EEDu, 11, StrobeMode::kLive, TriggerKind::kDetected);
    auto r_dup_frame = joiner.WaitAndJoinGeneration();
    CHECK(r_dup_frame.outcome == JoinOutcome::kExtraFrameAnomaly && !r_dup_frame.publish_eligible,
          "Extra queued frame before commit MUST reject as kExtraFrameAnomaly");
    CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

    // Epoch change BEFORE kJoinedClean (faster than heartbeat_interval_ms = 500 ms) -> MUST reject!
    CHECK(joiner.ArmNextGeneration(true, gen, err), err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(90, 1009000000LL));
    v4l2->queues["/dev/video8"].push_back(MakeValidMeta(90, 1009100000LL));
    board.retained = MakeCleanReport(0x5EEDu, 12, StrobeMode::kLive, TriggerKind::kDetected);
    board.epoch = 2;  // boardd restarted during the 5 ms window!
    auto r_epoch = joiner.WaitAndJoinGeneration();
    CHECK(r_epoch.outcome == JoinOutcome::kBoardFaultOrSessionReset && !r_epoch.publish_eligible,
          "Pre-commit epoch change MUST be caught before kJoinedClean");
    CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

    // Absolute deadline exceeded BEFORE kJoinedClean -> MUST reject even when 3rd input arrives!
    {
        int64_t jump_ms = 1000;
        int tick = 0;
        ShotJoinerConfig dcfg = jcfg;
        dcfg.join_deadline_ms = 100;
        ShotJoiner djoiner(backend, board, dcfg, [&]() {
            ++tick;
            // tick 1: start_ms=1000; tick 2: first arrival sets deadline=1100;
            // tick 3: commit_now_ms jumps to 1500 >= 1100!
            if (tick >= 3) jump_ms = 1500;
            return jump_ms;
        });
        CHECK(djoiner.ArmNextGeneration(true, gen, err), err);
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(100, 1010000000LL));
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(100, 1010100000LL));
        board.retained = MakeCleanReport(0x5EEDu, 13, StrobeMode::kLive, TriggerKind::kDetected);
        auto r_dl = djoiner.WaitAndJoinGeneration();
        CHECK(r_dl.outcome == JoinOutcome::kTimeoutMissingInputs && !r_dl.publish_eligible,
              "Expired absolute deadline before commit MUST reject kJoinedClean");
        CHECK(djoiner.RecoverAfterAmbiguity(false, err), err);
    }

    // Slow commit heartbeat: all inputs arrived on time, but the final RPC did not.
    {
        int64_t commit_ms = 1000;
        ShotJoiner delayed(backend, board, jcfg, [&]() { return commit_ms; });
        CHECK(delayed.ArmNextGeneration(true, gen, err), err);
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(101, 1011000000LL));
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(101, 1011100000LL));
        board.retained = MakeCleanReport(0x5EEDu, 14, StrobeMode::kLive);
        board.on_poll_status = [&]() { commit_ms += jcfg.join_deadline_ms; };
        auto late = delayed.WaitAndJoinGeneration();
        CHECK(late.outcome == JoinOutcome::kTimeoutMissingInputs && !late.publish_eligible,
              "Slow final status RPC must not commit beyond the absolute deadline");
        board.on_poll_status = nullptr;
        CHECK(delayed.RecoverAfterAmbiguity(false, err), err);
    }
    // An arm ACK without a verifiable ticket identity must latch recovery, even on the first arm.
    {
        ControlledBoard anonymous;
        ShotJoiner fresh(backend, anonymous);
        CHECK(!fresh.ArmNextGeneration(false, gen, err) && fresh.IsRecoveryRequired(),
              "An unidentified post-arm session must require verified disarm");
        CHECK(fresh.RecoverAfterAmbiguity(true, err), err);
    }

    // 17c. Transient HTTP publish failure retries with IDENTICAL event_key + lease loss degrades cleanly!
    {
        StereoRigCalibration rig{};
        rig.cam0.fx = rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0; rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {-0.18, 0.0, 0.0};
        rig.world_registered = true;

        BoardV4SessionConfig scfg{};
        scfg.mode = SessionMode::kDry;
        scfg.ready_gate.require_ready_ball = false;
        scfg.joiner_cfg.max_idle_wait_ms = 50;
        scfg.joiner_cfg.join_deadline_ms = 100;

        std::vector<std::string> attempted_keys;
        int fail_attempts_left = 2;
        BoardV4SessionHooks hooks{};
        hooks.publish_result = [&](const V2ProcessedShot& s, const std::string&) {
            attempted_keys.push_back(s.event_key);
            if (fail_attempts_left > 0) {
                --fail_attempts_left;
                return false;  // transient HTTP 503/connection-refused!
            }
            return true;
        };

        int64_t sclock = 2000;
        uint32_t sseq = 200;
        board.on_arm = [&]() {
            board.arm_ack_ns = 2000000000LL;
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(sseq, 2005000000LL));
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(sseq, 2005100000LL));
            ++sseq;
            auto r = MakeCleanReport(0x5EEDu, sseq, StrobeMode::kDry, TriggerKind::kDetected);
            r.scheduled_pulses = {{0, 0.0, 10.0, false}, {1, 1500.0, 10.0, false}};
            board.retained = r;
        };

        BoardV4SessionController ctrl(backend, board, rig, scfg, hooks, [&]() { sclock += 5; return sclock; });
        CHECK(ctrl.Start(err), "Controller Start failed: " + err);
        auto st1 = ctrl.StepOnce();
        CHECK(st1.shot_processed && !st1.shot_published && ctrl.PendingPublishCount() == 1,
              "Transient HTTP failure must retain shot in pending publish queue");

        // Next idle step retries publish (2nd attempt fails), then 3rd attempt succeeds with IDENTICAL event_key!
        board.on_arm = nullptr;
        (void)ctrl.StepOnce();
        CHECK(ctrl.PendingPublishCount() == 1, "Still pending after 2nd transient failure");
        (void)ctrl.StepOnce();
        CHECK(ctrl.PendingPublishCount() == 0 && ctrl.ShotsPublished() == 1,
              "Pending shot must publish on transient recovery");
        CHECK(attempted_keys.size() == 3 &&
              attempted_keys[0] == attempted_keys[1] && attempted_keys[1] == attempted_keys[2],
              "All HTTP retry attempts MUST carry the identical event_key");

        // Lease loss transitions immediately to DEGRADED with lease_lost=true!
        board.lease_lost = true;
        auto st_lost = ctrl.StepOnce();
        CHECK(st_lost.lease_lost && ctrl.State() == SessionState::kDegraded,
              "Lease loss must immediately report lease_lost=true and DEGRADED");
        ctrl.Stop();
    }

    // 17d. V4L2 Close() clears commissioned_, bytes_used > payload.size() rejected,
    //      stream restart resets last_seq_ & increments StreamEpoch(), DequeueStatus::kError
    //      surfaces as invalid frame (not timeout), Start() refuses cameras_ready on dead CAM1,
    //      delayed arm expires ready-ball TTL, and hardware_profile rejects legacy+v4-marker conflict!
    {
        struct ErroringV4L2Ops final : public IV4L2DeviceOps {
            bool fail_cam1_warmup = false;
            bool corrupt_warmup = false;
            bool inject_err_cam0 = false;
            std::map<std::string, std::deque<V4L2BufferMeta>> q;
            int SetSensorCropSelection(const std::string&, SubdevCropRect&) override { return ENOTTY; }
            bool ConfigureMediaGraph(const std::string&, CapturePixelFormat, uint32_t, uint32_t, uint32_t, std::string&) override { return true; }
            bool OpenStream(const std::string&, CapturePixelFormat, uint32_t w, uint32_t, uint32_t& s, std::string&) override { s = w; return true; }
            bool SetFreeRunningExposure(const std::string&, uint32_t, uint32_t, uint32_t, std::string&) override { return true; }
            bool StreamOn(const std::string& dev, std::string&) override {
                if (fail_cam1_warmup && dev == "/dev/video8") return true;  // CAM1 produces 0 frames!
                q[dev].push_back(MakeValidMeta(1, 1000000LL));
                q[dev].back().has_error_flag = corrupt_warmup;
                return true;
            }
            bool StreamOff(const std::string& dev) override { q[dev].clear(); return true; }
            bool DequeueFrame(const std::string&, int, V4L2BufferMeta&) override { return false; }
            DequeueStatus DequeueFrameEx(const std::string& dev, int, V4L2BufferMeta& out, std::string& err_out) override {
                if (inject_err_cam0 && dev == "/dev/video0") {
                    err_out = "VIDIOC_QBUF requeue failed: EIO";
                    return DequeueStatus::kError;
                }
                auto& dq = q[dev];
                if (dq.empty()) return DequeueStatus::kTimeout;
                out = std::move(dq.front());
                dq.pop_front();
                return DequeueStatus::kFrame;
            }
            void CloseStream(const std::string& dev) override { StreamOff(dev); }
        };

        auto ev_raw = std::make_unique<ErroringV4L2Ops>();
        auto* ev = ev_raw.get();
        V4L2Mira220Backend eb(std::move(ev_raw), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        CHECK(eb.OpenAndCommission(c0, c1, err), err);

        // Start() MUST NOT assert cameras_ready=true when CAM1 delivers no valid frame!
        ev->fail_cam1_warmup = true;
        FakeBoardClient fb;
        BoardV4SessionController dead_cam_ctrl(eb, fb, StereoRigCalibration{}, BoardV4SessionConfig{});
        CHECK(!dead_cam_ctrl.Start(err), "Start() MUST fail if CAM1 produces no valid probe frame");
        CHECK(fb.set_cameras_ready_calls == 0 && !fb.cameras_ready,
              "cameras_ready MUST NOT be asserted when CAM1 probe fails");
        ev->fail_cam1_warmup = false;

        ev->corrupt_warmup = true;
        CHECK(!eb.EnterSlaveTriggeredMode(err), "Invalid slave-stream warmup must block arm");
        ev->corrupt_warmup = false;

        // Stream restart MUST reset last_seq_ & increment StreamEpoch() so low seq=2 after seq=500 succeeds!
        CHECK(eb.EnterSlaveTriggeredMode(err), err);
        const uint64_t ep1 = eb.StreamEpoch();
        ev->q["/dev/video0"].push_back(MakeValidMeta(500, 5000000LL));
        RawFrame fhi{};
        CHECK(eb.PollAndDequeue(CameraRole::kCam0, 10, fhi) && fhi.valid && fhi.sequence == 500u,
              "High seq 500 must dequeue");
        CHECK(eb.EnterSlaveTriggeredMode(err), err);
        CHECK(eb.StreamEpoch() == ep1 + 1u, "Stream restart must increment StreamEpoch()");
        ev->q["/dev/video0"].push_back(MakeValidMeta(2, 6000000LL));
        RawFrame flo{};
        CHECK(eb.PollAndDequeue(CameraRole::kCam0, 10, flo) && flo.valid && flo.sequence == 2u,
              "Low seq 2 after stream restart must succeed (last_seq_ reset)");

        // DequeueStatus::kError MUST surface as valid==false (NOT silent timeout)!
        ev->inject_err_cam0 = true;
        RawFrame ferr{};
        CHECK(eb.PollAndDequeue(CameraRole::kCam0, 10, ferr) && !ferr.valid &&
              ferr.error.find("VIDIOC_QBUF") != std::string::npos,
              "V4L2 DequeueStatus::kError must surface as invalid frame with error text");
        ev->inject_err_cam0 = false;

        // Delayed arm past ready_observation_ttl_ms MUST expire ready-ball observation!
        int64_t ttl_clock = 1000;
        BoardV4SessionConfig ttl_cfg{};
        ttl_cfg.mode = SessionMode::kDry;
        ttl_cfg.ready_gate.require_ready_ball = true;
        ttl_cfg.ready_gate.consecutive_hits_required = 1;
        ttl_cfg.ready_gate.ready_observation_ttl_ms = 500;
        BoardV4SessionHooks ttl_hooks{};
        ttl_hooks.detect_balls = [](CameraRole, const RawFrame&) {
            return std::vector<BallDetection2D>{{638.0, 900.0, 60.0, 0.96f, false, false, 1.0, 0.5}};
        };
        BoardV4SessionController ttl_ctrl(eb, fb, StereoRigCalibration{}, ttl_cfg, ttl_hooks, [&]() { return ttl_clock; });
        CHECK(ttl_ctrl.Start(err), err);
        ev->q["/dev/video0"].push_back(MakeValidMeta(10, ttl_clock * 1000000LL));
        auto tr1 = ttl_ctrl.StepOnce();
        CHECK(tr1.ready_ball_seen && ttl_ctrl.State() == SessionState::kArmed, "Ready ball transitions to ARMED");
        ttl_clock += 1000;  // Delayed arm > 500 ms TTL!
        auto tr2 = ttl_ctrl.StepOnce();
        CHECK(!tr2.armed_this_step && ttl_ctrl.State() == SessionState::kWaitingForReadyBall &&
              tr2.detail == "ready_ball_expired",
              "Delayed arm past ready_observation_ttl_ms MUST expire ready-ball observation");
        // Expire during the pre-arm baseline RPC, not just between two StepOnce calls.
        ev->q["/dev/video0"].push_back(MakeValidMeta(11, ttl_clock * 1000000LL));
        CHECK(ttl_ctrl.StepOnce().ready_ball_seen, "Second ready observation required");
        fb.on_status = [&]() { ttl_clock += 1000; };
        const int prior_arms = fb.arm_calls;
        CHECK(!ttl_ctrl.StepOnce().armed_this_step && fb.arm_calls == prior_arms,
              "An observation expiring during baseline collection must never reach arm_shot");
        // A daemon disconnect with an empty tee must not keep camera.lock indefinitely.
        fb.on_status = [&]() { fb.lease_lost = true; };
        ttl_clock += 5000;
        CHECK(ttl_ctrl.StepOnce().lease_lost, "Waiting-for-ball must notice lease loss without a detection");
        ttl_ctrl.Stop();
        eb.Close();
    }

    backend.Close();
    CHECK(!backend.IsCommissioned(), "Close() MUST clear commissioned_");
    CHECK(!backend.EnterSlaveTriggeredMode(err), "EnterSlaveTriggeredMode after Close() MUST fail closed");

    V4L2BufferMeta bad_used = MakeValidMeta(500, 3000000LL);
    bad_used.bytes_used = static_cast<uint32_t>(bad_used.payload.size()) + 16u;
    CHECK(!V4L2Mira220Backend::ValidateBufferMeta(bad_used, CapturePixelFormat::kGrey8, false, 0, err),
          "bytes_used > payload.size() MUST be rejected");

    namespace fs = std::filesystem;
    const auto pdir = fs::temp_directory_path() / "pitrac_w3_prof_conflict";
    fs::create_directories(pdir);
    const auto pconf = pdir / "hardware-profile.conf";
    const auto pmark = pdir / "v4-provisioned";
    { std::ofstream f(pconf); f << "HARDWARE_PROFILE=legacy\nBOARD_VERSION=3\n"; }
    { std::ofstream f(pmark); f << "1\n"; }
    auto conflict = ResolveRuntimeHardwareProfile(3, pconf.string(), pmark.string());
    CHECK(!conflict.ok, "HARDWARE_PROFILE=legacy with v4-provisioned marker MUST fail closed");
    fs::remove(pmark);
    CHECK(!ResolveRuntimeHardwareProfile(1, pconf.string(), pmark.string()).ok,
          "Conflicting legacy polarity versions must not choose the HTTP value silently");
    { std::ofstream f(pconf); f << "HARDWARE_PROFILE=board_v4\nHARDWARE_PROFILE=legacy\n"; }
    CHECK(!ResolveRuntimeHardwareProfile(3, pconf.string(), pmark.string()).ok,
          "Duplicate profile declarations must not select legacy GPIO");
    fs::remove_all(pdir);
}

// ---------------------------------------------------------------------------
// 18. Wave 3 (W3-3 & W3-4): Rig-Loader RMS Bounds, Physical Witnesses & Tensor/Config Bounds
// ---------------------------------------------------------------------------
void TestWave3RigLoaderRmsWitnessesAndBoundsChecks() {
    auto make_rig_json = [](const std::string& stereo_fields) {
        return std::string(R"({
          "gs_config": {
            "board_v4": {
              "calibration": {
                "cam0": {
                  "intrinsics": {
                    "status": "validated",
                    "image_size": [1600, 1400],
                    "camera_matrix": [[2385.0, 0.0, 800.0], [0.0, 2385.0, 700.0], [0.0, 0.0, 1.0]],
                    "dist_coeffs": [-0.07, 0.02, 0.0, 0.0, 0.0],
                    "holdout_rms_px": 0.28,
                    "physical_witness": {"i2c_bus": 10, "module_id": "mira220 10-0054", "lens_id": "6mm", "focus_mark": "F3"}
                  }
                },
                "cam1": {
                  "intrinsics": {
                    "status": "validated",
                    "image_size": [1600, 1400],
                    "camera_matrix": [[2380.0, 0.0, 798.0], [0.0, 2380.0, 702.0], [0.0, 0.0, 1.0]],
                    "dist_coeffs": [-0.08, 0.02, 0.0, 0.0, 0.0],
                    "holdout_rms_px": 0.31,
                    "physical_witness": {"i2c_bus": 11, "module_id": "mira220 11-0054", "lens_id": "6mm", "focus_mark": "F3"}
                  }
                },
                "stereo": {
                  "status": "validated",
                  "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
                  "t_10": [-0.22, 0.0, 0.0],
                  "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
                  "t_world_cam0": [0.0, -0.70, 0.20],
                  "cam0_physical_witness": {"i2c_bus": 10, "module_id": "mira220 10-0054", "lens_id": "6mm", "focus_mark": "F3"},
                  "cam1_physical_witness": {"i2c_bus": 11, "module_id": "mira220 11-0054", "lens_id": "6mm", "focus_mark": "F3"},
                  )") + stereo_fields + R"(
                }
              }
            }
          }
        })";
    };

    // Missing stereo holdout_rms_px -> MUST fail closed (rms_ok starts false)!
    {
        StereoRigCalibration rig{};
        auto st = LoadBoardV4CalibrationFromJson(make_rig_json(R"("world_3d_rms_mm": 0.85)"), rig);
        CHECK(st.cam0_loaded && st.cam1_loaded && !st.stereo_world_loaded && !rig.world_registered,
              "Missing stereo holdout_rms_px MUST fail closed");
    }
    // Missing world_3d_rms_mm -> MUST fail closed!
    {
        StereoRigCalibration rig{};
        auto st = LoadBoardV4CalibrationFromJson(make_rig_json(R"("holdout_rms_px": 0.30)"), rig);
        CHECK(!st.stereo_world_loaded && !rig.world_registered,
              "Missing world_3d_rms_mm MUST fail closed");
    }
    // Out-of-bound world_3d_rms_mm (> 3.0 mm) -> MUST fail closed!
    {
        StereoRigCalibration rig{};
        auto st = LoadBoardV4CalibrationFromJson(
            make_rig_json(R"("holdout_rms_px": 0.30, "world_3d_rms_mm": 4.20)"), rig);
        CHECK(!st.stereo_world_loaded && !rig.world_registered,
              "Out-of-bound world_3d_rms_mm > 3.0 mm MUST fail closed");
    }
    // Provisional monocular PnP world pose -> MUST fail closed!
    {
        StereoRigCalibration rig{};
        auto st = LoadBoardV4CalibrationFromJson(
            make_rig_json(R"("holdout_rms_px": 0.30, "world_3d_rms_mm": 0.50, "world_method": "cam0_pnp")"), rig);
        CHECK(!st.stereo_world_loaded && !rig.world_registered,
              "Provisional cam0_pnp world registration MUST fail closed");
    }
    for (const std::string field : {"R_10", "R_world_from_cam0"}) {
        auto json = make_rig_json(R"("holdout_rms_px": 0.30, "world_3d_rms_mm": 0.85)");
        const auto row = json.find("[1.0, 0.0, 0.0]", json.find("\"" + field + "\""));
        json.replace(row, std::string("[1.0, 0.0, 0.0]").size(), "[1.0, 0.045, 0.0]");
        StereoRigCalibration rig{};
        const auto st = LoadBoardV4CalibrationFromJson(json, rig);
        CHECK(st.cam0_loaded && st.cam1_loaded && !st.stereo_world_loaded && !rig.world_registered,
              field + " with determinant-one 0.045 shear must not register the rig");
    }
    // Valid stereo + world RMS + physical witness cross-check!
    {
        StereoRigCalibration rig{};
        auto st = LoadBoardV4CalibrationFromJson(
            make_rig_json(R"("holdout_rms_px": 0.30, "world_3d_rms_mm": 0.85, "world_method": "stereo_kabsch")"), rig);
        CHECK(st.cam0_loaded && st.cam1_loaded && st.stereo_world_loaded && rig.world_registered,
              "Valid finite stereo & world RMS must load cleanly");

        PhysicalCameraWitness disc0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "mira220 10-0054", "", "", true};
        PhysicalCameraWitness disc1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "mira220 11-0054", "", "", true};
        std::string werr;
        CHECK(VerifyAndApplyPhysicalWitnesses(st, disc0, disc1, rig, werr),
              "Matching discovered witnesses must pass: " + werr);
        CHECK(rig.cam0.validated && rig.cam1.validated && rig.world_registered,
              "Matching witnesses must keep rig registered");

        // Swapped CAM0/CAM1 buses -> MUST disable registered metrics fail-closed!
        PhysicalCameraWitness swapped0 = disc0; swapped0.i2c_bus = 11;
        PhysicalCameraWitness swapped1 = disc1; swapped1.i2c_bus = 10;
        auto stored_st = st;
        stored_st.stereo_cam0_witness.lens_id = "old-lens";
        auto stale_rig = rig;
        CHECK(!VerifyAndApplyPhysicalWitnesses(stored_st, disc0, disc1, stale_rig, werr) && !stale_rig.world_registered,
              "Stored stereo lens witness must match the active mono lens witness");
        stored_st.stereo_cam0_witness.present = false;
        stale_rig = rig;
        CHECK(!VerifyAndApplyPhysicalWitnesses(stored_st, disc0, disc1, stale_rig, werr),
              "Missing stereo witness must not be skipped");
        CHECK(!VerifyAndApplyPhysicalWitnesses(st, swapped0, swapped1, rig, werr),
              "Swapped physical camera buses MUST fail witness verification");
        CHECK(!rig.cam0.validated && !rig.cam1.validated && !rig.world_registered,
              "Witness mismatch MUST disable validated & world_registered flags fail-closed");
    }

    // 18b. Config & NCNN inference tensor bounds validators (v4_bounds_checks.hpp)
    {
        std::vector<float> buf(5u * 100u, 0.0f);
        auto ok_lay = golf_sim::bounds::ValidateYoloOutputTensor(buf.data(), 2, 100, 5, 1, sizeof(float), buf.size(), 1, true);
        CHECK(ok_lay.valid && ok_lay.num_preds == 100 && ok_lay.num_feats == 5 && !ok_lay.transposed,
              "Valid channel-first YOLO tensor must pass");

        auto ok_tr = golf_sim::bounds::ValidateYoloOutputTensor(buf.data(), 2, 5, 100, 1, sizeof(float), buf.size(), 1, true);
        CHECK(ok_tr.valid && ok_tr.num_preds == 100 && ok_tr.num_feats == 5 && ok_tr.transposed,
              "Valid row-major YOLO tensor must pass");

        CHECK(!golf_sim::bounds::ValidateYoloOutputTensor(nullptr, 2, 100, 5, 1, sizeof(float), 500, 1, true).valid,
              "Null YOLO tensor must fail");
        CHECK(!golf_sim::bounds::ValidateYoloOutputTensor(buf.data(), 2, 100, 4, 1, sizeof(float), 400, 1, true).valid,
              "YOLO tensor missing confidence channel (n_feats=4 < 5) must fail");
        CHECK(!golf_sim::bounds::ValidateYoloOutputTensor(buf.data(), 2, 100, 5, 1, sizeof(float), 499, 1, true).valid,
              "Truncated YOLO tensor (total < n_preds*n_feats) must fail");
        CHECK(!golf_sim::bounds::ValidateYoloOutputTensor(buf.data(), 2, 100, 5, 2, sizeof(float), 1000, 1, true).valid,
              "Multi-channel YOLO tensor (c=2 != 1) must fail");

        CHECK(!golf_sim::bounds::ValidateYoloOutputTensor(buf.data(), 4, 100, 5, 1, sizeof(float), 1000, 1, true).valid,
              "Depth-stacked YOLO tensor must fail");
        CHECK(!golf_sim::bounds::ValidateSpin6DOutputTensor(buf.data(), sizeof(float), 8, 1, 5, 1, 1, 1),
              "A five-value spin vector with alignment padding is not a 6D prediction");
        float r6_ok[6] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
        float r6_nan[6] = {1.0f, 0.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f, 1.0f, 0.0f};
        CHECK(golf_sim::bounds::ValidateSpin6DOutputTensor(r6_ok, sizeof(float), 6, 1, 6, 1, 1, 1), "Valid 6D spin tensor must pass");
        CHECK(!golf_sim::bounds::ValidateSpin6DOutputTensor(r6_ok, sizeof(float), 5, 1, 6, 1, 1, 1), "Short 5-float spin tensor must fail");
        CHECK(!golf_sim::bounds::ValidateSpin6DOutputTensor(r6_nan, sizeof(float), 6, 1, 6, 1, 1, 1), "NaN spin tensor must fail");
        CHECK(!golf_sim::bounds::ValidateSpin6DOutputTensor(nullptr, sizeof(float), 6, 1, 6, 1, 1, 1), "Null spin tensor must fail");

        CHECK(golf_sim::bounds::ValidateFixedConfigArrayCount(3, 3), "Exact Vec3 count must pass");
        CHECK(!golf_sim::bounds::ValidateFixedConfigArrayCount(4, 3), "Overflow Vec3 count must fail");
        CHECK(!golf_sim::bounds::ValidateDynamicConfigVectorCount(300, 256), "Excess dynamic vector count must fail");
        CHECK(golf_sim::bounds::ValidateMatrixIndex(2, 2, 3, 3), "In-bound matrix index must pass");
        CHECK(!golf_sim::bounds::ValidateMatrixIndex(3, 0, 3, 3), "Out-of-bound matrix index must fail");
    }
}

// ---------------------------------------------------------------------------
// 19. Wave 3 (F1): Capture-Timestamp Ready-Ball Freshness vs Queued Stale Frames
// ---------------------------------------------------------------------------
void TestWave3ReadyBallFrameTimestampFreshness() {
    auto run_probe = [](int64_t pre_dequeue_heartbeat_delay_ms,
                        bool test_fresh_recovery_and_idle_after_arm) -> int {
        auto v4l2_raw = std::make_unique<FakeV4L2Ops>();
        auto* v4l2 = v4l2_raw.get();
        V4L2Mira220Backend backend(std::move(v4l2_raw), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());

        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), err);

        FakeBoardClient board;
        board.live_attested = true;
        int64_t now_ms = 10000;
        bool inject_hb_delay_once = false;
        board.on_status = [&]() {
            if (inject_hb_delay_once) {
                inject_hb_delay_once = false;
                now_ms += pre_dequeue_heartbeat_delay_ms;
            }
        };

        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kLive;
        cfg.ready_gate.require_ready_ball = true;
        cfg.ready_gate.consecutive_hits_required = 2;
        cfg.ready_gate.ready_observation_ttl_ms = 5000;
        cfg.joiner_cfg.heartbeat_interval_ms = 250;
        cfg.joiner_cfg.max_idle_wait_ms = 5000;
        cfg.joiner_cfg.join_deadline_ms = 500;

        BoardV4SessionHooks hooks{};
        hooks.detect_balls = [](CameraRole, const RawFrame&) {
            return std::vector<BallDetection2D>{{638.0, 900.0, 60.0, 0.96f, false, false, 1.0, 0.5}};
        };

        // Clock ticks +1000 ms per call during armed wait so idle slices advance deterministically.
        bool auto_tick_idle = false;
        BoardV4SessionController ctrl(backend, board, StereoRigCalibration{}, cfg, hooks, [&]() {
            if (auto_tick_idle) now_ms += 1000;
            return now_ms;
        });
        CHECK(ctrl.Start(err), err);

        // Two successive CAM0 preview frames captured 25 ms apart (t = 10000 ms, t = 10025 ms)
        // queued in V4L2 BEFORE the pre-dequeue heartbeat runs!
        uint32_t seq = 50;
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq++, 10000LL * 1000000LL));
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq++, 10025LL * 1000000LL));
        now_ms = 10031;  // 6 ms after latest queued frame (6006 ms after if pre-dequeue heartbeat delays 6000 ms)
        inject_hb_delay_once = (pre_dequeue_heartbeat_delay_ms > 0);

        auto s1 = ctrl.StepOnce();
        auto s2 = ctrl.StepOnce();
        if (pre_dequeue_heartbeat_delay_ms == 0) {
            CHECK(s1.ready_ball_seen && s2.ready_ball_seen && ctrl.State() == SessionState::kArmed,
                  "Fresh control (6 ms old frames) must transition to ARMED");
            auto_tick_idle = true;
            auto s3 = ctrl.StepOnce();
            CHECK(s3.armed_this_step && board.arm_calls == 1,
                  "Fresh control must arm live once");
            CHECK(s3.join_outcome == JoinOutcome::kIdleWaitSliceExpired && ctrl.IsJoinerArmed(),
                  "Armed idle wait must stay armed");
            // Healthy golfer address > 15 s (3 additional 5 s slices = 20 s total) must NOT disarm!
            for (int k = 0; k < 3; ++k) {
                auto si = ctrl.StepOnce();
                CHECK(si.join_outcome == JoinOutcome::kIdleWaitSliceExpired &&
                      ctrl.IsJoinerArmed() && board.disarm_calls == 0 && board.arm_calls == 1,
                      "Healthy >15 s golfer address after arm must NOT disarm or re-arm");
            }
        } else {
            CHECK(!s1.ready_ball_seen && !s2.ready_ball_seen &&
                  ctrl.State() == SessionState::kWaitingForReadyBall,
                  "Expired queued frames (6006 ms old > 5000 ms TTL) MUST be rejected");
            auto s3 = ctrl.StepOnce();
            CHECK(!s3.armed_this_step && board.arm_calls == 0,
                  "Expired queued frames MUST produce zero live arm calls");

            if (test_fresh_recovery_and_idle_after_arm) {
                // Invalid (0 ns) and far-future timestamps MUST also be rejected!
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq++, 0LL));
                CHECK(!ctrl.StepOnce().ready_ball_seen && board.arm_calls == 0,
                      "Zero capture timestamp must be rejected");
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq++, (now_ms + 10000LL) * 1000000LL));
                CHECK(!ctrl.StepOnce().ready_ball_seen && board.arm_calls == 0,
                      "Far-future capture timestamp must be rejected");

                // Single fresh hit followed by > TTL gap MUST expire streak before hit 2!
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq++, now_ms * 1000000LL));
                CHECK(ctrl.StepOnce().ready_ball_seen && ctrl.State() == SessionState::kWaitingForReadyBall,
                      "Fresh hit 1 must count");
                now_ms += 6000;
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq++, now_ms * 1000000LL));
                CHECK(ctrl.StepOnce().ready_ball_seen && ctrl.State() == SessionState::kWaitingForReadyBall,
                      "Hit 2 after >TTL gap must reset expired streak to 1/2 (not arm)");

                // Second consecutive fresh hit 25 ms later -> transitions to ARMED and arms once!
                now_ms += 25;
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq++, now_ms * 1000000LL));
                CHECK(ctrl.StepOnce().ready_ball_seen && ctrl.State() == SessionState::kArmed,
                      "Two consecutive fresh hits must transition to ARMED");
                auto_tick_idle = true;
                auto s_arm = ctrl.StepOnce();
                CHECK(s_arm.armed_this_step && board.arm_calls == 1,
                      "Fresh post-expiry evidence must authorize live arm once");
            }
        }

        ctrl.Stop();
        backend.Close();
        return board.arm_calls;
    };

    CHECK(run_probe(0, false) == 1, "Fresh control must arm once");
    CHECK(run_probe(6000, false) == 0, "Stale 6006 ms queued frames MUST produce 0 arm calls");
    CHECK(run_probe(6000, true) == 1, "Fresh evidence after stale rejection must recover and arm once");
}

void TestSwapCamerasRoleAssignmentAndConfig() {
    PhysicalCameraWitness low_w{};
    low_w.i2c_bus = 10;
    low_w.i2c_addr = 0x54;
    low_w.video_device = "/dev/video8";
    low_w.media_device = "/dev/media0";
    low_w.module_id = "mira220 10-0054";
    low_w.witness_verified = true;

    PhysicalCameraWitness high_w{};
    high_w.i2c_bus = 11;
    high_w.i2c_addr = 0x54;
    high_w.video_device = "/dev/video0";
    high_w.media_device = "/dev/media1";
    high_w.module_id = "mira220 11-0054";
    high_w.witness_verified = true;

    PhysicalCameraWitness c0{}, c1{};
    V4L2Mira220Backend::AssignDualMira220Roles(low_w, high_w, false, c0, c1);
    CHECK(c0.role == CameraRole::kCam0 && c0.i2c_bus == 10 && c0.video_device == "/dev/video8",
          "Default (unswapped) must map lower I2C bus to CAM0");
    CHECK(c1.role == CameraRole::kCam1 && c1.i2c_bus == 11 && c1.video_device == "/dev/video0",
          "Default (unswapped) must map higher I2C bus to CAM1");

    V4L2Mira220Backend::AssignDualMira220Roles(low_w, high_w, true, c0, c1);
    CHECK(c0.role == CameraRole::kCam0 && c0.i2c_bus == 11 && c0.video_device == "/dev/video0",
          "Swapped must map higher I2C bus to CAM0 with CameraRole::kCam0");
    CHECK(c1.role == CameraRole::kCam1 && c1.i2c_bus == 10 && c1.video_device == "/dev/video8",
          "Swapped must map lower I2C bus to CAM1 with CameraRole::kCam1");

    BoardV4SessionConfig scfg{};
    CHECK(!scfg.swap_cameras, "swap_cameras must default false");
    const std::string cfg_json = R"({"gs_config":{"board_v4":{"session":{"mode":"dry","swap_cameras":true}}}})";
    CHECK(LoadBoardV4SessionConfigFromJson(cfg_json, scfg), "Session config JSON with swap_cameras must parse");
    CHECK(scfg.swap_cameras, "swap_cameras=true must be loaded from session config JSON");
}

// ---------------------------------------------------------------------------
// 21. Refiner Neighbor Exclusion, Foreground Turf Guard & Short-Arc Rejection
// ---------------------------------------------------------------------------
void TestBallRefinerNeighborExclusionAndTurfGuard() {
    RawFrame f{};
    f.valid = true;
    f.width = 1600;
    f.height = 1400;
    f.bytes_per_line = 1600;
    f.bytes_used = static_cast<size_t>(f.width) * static_cast<size_t>(f.height);
    f.format = CapturePixelFormat::kGrey8;
    f.data.assign(f.bytes_used, 16u);

    // Paint two overlapping golf balls (center distance 1.88 * r < 2 * r, reproducing
    // overlapping multi-flash strobes) PLUS a bright reflective turf shelf starting
    // 14 px below the balls (reproducing CAM0's +11..+18 px downward pull bug).
    const double r_true = 76.0;
    const double cx0 = 960.4, cy0 = 860.3;
    const double cx1 = 960.4 + 1.88 * r_true, cy1 = 852.8;

    auto paint_ball = [&](double bx, double by, double br) {
        const int y0 = std::max(0, static_cast<int>(std::floor(by - br - 6.0)));
        const int y1 = std::min(1399, static_cast<int>(std::ceil(by + br + 6.0)));
        const int x0 = std::max(0, static_cast<int>(std::floor(bx - br - 6.0)));
        const int x1 = std::min(1599, static_cast<int>(std::ceil(bx + br + 6.0)));
        for (int y = y0; y <= y1; ++y) {
            uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.bytes_per_line;
            for (int x = x0; x <= x1; ++x) {
                const double d = std::hypot(static_cast<double>(x) - bx, static_cast<double>(y) - by);
                const double alpha = std::clamp(0.5 + (br - d) / 1.8, 0.0, 1.0);
                if (alpha <= 0.0) continue;
                const double val = 16.0 + alpha * 175.0;
                row[x] = std::max(row[x], static_cast<uint8_t>(std::clamp(std::llround(val), 0LL, 255LL)));
            }
        }
    };
    paint_ball(cx0, cy0, r_true);
    paint_ball(cx1, cy1, r_true);

    // Bright reflective foreground turf band 10..26 px below the bottom of ball 0
    for (int y = static_cast<int>(cy0 + r_true + 6); y <= static_cast<int>(cy0 + r_true + 24); ++y) {
        uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.bytes_per_line;
        for (int x = static_cast<int>(cx0 - 95); x <= static_cast<int>(cx1 + 95); ++x) {
            row[x] = std::max<uint8_t>(row[x], 110u);
        }
    }

    const std::vector<BallDetection2D> raw_dets = {
        BallDetection2D{cx0 + 1.8, cy0 - 1.4, r_true + 2.2, 0.92f, false, false, 0.0, 0.0},
        BallDetection2D{cx1 - 1.5, cy1 + 1.6, r_true - 1.8, 0.91f, false, false, 0.0, 0.0},
    };

    const RefinedBallCircle r0 = RefineBallCircleSubpixel(f, raw_dets[0], {}, &raw_dets);
    const RefinedBallCircle r1 = RefineBallCircleSubpixel(f, raw_dets[1], {}, &raw_dets);
    CHECK(r0.refined && r1.refined, "Overlapping twin balls with neighbor exclusion + turf shelf must refine");
    CHECK_NEAR(r0.detection.cx_px, cx0, 0.60, "Ball 0 cx pulled by overlapping neighbor/turf");
    CHECK_NEAR(r0.detection.cy_px, cy0, 0.60, "Ball 0 cy pulled downward by foreground turf");
    CHECK_NEAR(r0.detection.radius_px, r_true, 0.80, "Ball 0 radius inflated by neighbor/turf");
    CHECK_NEAR(r1.detection.cx_px, cx1, 0.60, "Ball 1 cx pulled by overlapping neighbor/turf");
    CHECK_NEAR(r1.detection.cy_px, cy1, 0.60, "Ball 1 cy pulled downward by foreground turf");

    // Heavily occluded short-arc ball (> 195 deg missing due to bright background block)
    // MUST reject refinement and preserve the YOLO center rather than hallucinating an arc fit.
    RawFrame occ{};
    occ.valid = true;
    occ.width = 1600;
    occ.height = 1400;
    occ.bytes_per_line = 1600;
    occ.bytes_used = static_cast<size_t>(occ.width) * static_cast<size_t>(occ.height);
    occ.format = CapturePixelFormat::kGrey8;
    occ.data.assign(occ.bytes_used, 16u);
    const double ocx = 600.0, ocy = 600.0, orad = 60.0;
    for (int y = 500; y <= 700; ++y) {
        uint8_t* row = occ.data.data() + static_cast<size_t>(y) * occ.bytes_per_line;
        for (int x = 500; x <= 700; ++x) {
            const double dx = static_cast<double>(x) - ocx;
            const double dy = static_cast<double>(y) - ocy;
            const double d = std::hypot(dx, dy);
            const double alpha = std::clamp(0.5 + (orad - d) / 1.5, 0.0, 1.0);
            uint8_t px = static_cast<uint8_t>(std::clamp(std::llround(16.0 + alpha * 180.0), 0LL, 255LL));
            // Flood ~210 degrees of surrounding exterior (bottom + left, leaving ~150 deg
            // clean upper-right dark background so contrast stays high and >= 16 rays hit,
            // specifically exercising the max_angular_gap_deg short-arc rejection gate!).
            if (dy > 5.0 || dx < -15.0) {
                px = std::max<uint8_t>(px, 196u);
            }
            row[x] = px;
        }
    }
    BallDetection2D occ_init{ocx + 1.0, ocy - 1.0, orad + 1.0, 0.85f, false, false, 0.0, 0.0};
    const RefinedBallCircle occ_res = RefineBallCircleSubpixel(occ, occ_init);
    CHECK(!occ_res.refined, "Short-arc (< 180 deg) occluded ball must fail closed and preserve YOLO center");
    CHECK_NEAR(occ_res.detection.cx_px, occ_init.cx_px, 1e-9, "Rejected fit must preserve YOLO cx");
    CHECK_NEAR(occ_res.detection.cy_px, occ_init.cy_px, 1e-9, "Rejected fit must preserve YOLO cy");
    CHECK_NEAR(occ_res.detection.radius_px, occ_init.radius_px, 1e-9, "Rejected fit must preserve YOLO r");
    CHECK(std::isfinite(occ_res.detection.blur_px) && occ_res.detection.blur_px < 4.0,
          "Sharp short-arc ball preserving YOLO center must still report finite sharp blur_px (got " +
              std::to_string(occ_res.detection.blur_px) + ")");

    // Same ~150 deg short-arc geometry with heavy 13.5 px motion blur must STILL preserve
    // YOLO center (refined=false) AND measure blur_px > 10.0 so EstimateSameCameraSpin rejects it!
    RawFrame occ_blur{};
    occ_blur.valid = true;
    occ_blur.width = 1600;
    occ_blur.height = 1400;
    occ_blur.bytes_per_line = 1600;
    occ_blur.bytes_used = static_cast<size_t>(occ_blur.width) * static_cast<size_t>(occ_blur.height);
    occ_blur.format = CapturePixelFormat::kGrey8;
    occ_blur.data.assign(occ_blur.bytes_used, 16u);
    const double sigma_occ = 13.5 / 2.563103;
    for (int y = 480; y <= 720; ++y) {
        uint8_t* row = occ_blur.data.data() + static_cast<size_t>(y) * occ_blur.bytes_per_line;
        for (int x = 480; x <= 720; ++x) {
            const double dx = static_cast<double>(x) - ocx;
            const double dy = static_cast<double>(y) - ocy;
            const double d = std::hypot(dx, dy);
            const double alpha = 0.5 * std::erfc((d - orad) / (std::sqrt(2.0) * sigma_occ));
            uint8_t px = static_cast<uint8_t>(std::clamp(std::llround(16.0 + alpha * 180.0), 0LL, 255LL));
            if (dy > 5.0 || dx < -15.0) {
                px = std::max<uint8_t>(px, 196u);
            }
            row[x] = px;
        }
    }
    const RefinedBallCircle occ_blur_res = RefineBallCircleSubpixel(occ_blur, occ_init);
    CHECK(!occ_blur_res.refined, "Blurred short-arc ball must also preserve YOLO center");
    CHECK(std::isfinite(occ_blur_res.detection.blur_px) && occ_blur_res.detection.blur_px > 10.5,
          "Blurred short-arc ball preserving YOLO center must still report > 10.5 px blur (got " +
              std::to_string(occ_blur_res.detection.blur_px) + ")");
    SameCameraSpinInput occ_spin_in{};
    occ_spin_in.role_1 = CameraRole::kCam0;
    occ_spin_in.role_2 = CameraRole::kCam0;
    occ_spin_in.dt_sec = 0.002;
    occ_spin_in.quality = {0.95f, 0.85, 0.0, false, occ_blur_res.detection.blur_px};
    CHECK(!EstimateSameCameraSpin(occ_spin_in).valid,
          "Blurred short-arc ball must still fail spin motion-blur gate");
}

// ---------------------------------------------------------------------------
// 22. Firmware 1.69 Aperiodic Non-Uniform Schedule + Multi-Pair Spin + Log Throttle
// ---------------------------------------------------------------------------
void TestNonUniform169PulseScheduleAndMultiPairSpin() {
    // 22a. Verify 1.69 aperiodic non-overlapping 5-pulse schedule
    // [54, 60, 96, 58] mm (positions 0, 54, 114, 210, 268 mm) resolves STRICTLY
    // as kMatchedExact (absolute_slot_resolved=true) under default V2PulseMatcher
    // (max_interior_skips=2, tie=0.5 mm) across slow/mid/fast speeds AND both
    // mixed (10/10/35/35/35 us) and uniform-short (10 us) widths with 3D jitter,
    // while keeping gaps 0, 1, 3 tight (54-60 mm) for < 65 deg spin rotation steps.
    static constexpr double kGapsUm169[4] = {54000.0, 60000.0, 96000.0, 58000.0};
    auto build_169_pulses = [](double v_plan_mps, bool mixed_widths) {
        std::vector<ScheduledPulse> ps;
        ps.reserve(5);
        double pos_um = 0.0;
        for (size_t k = 0; k < 5; ++k) {
            if (k > 0) pos_um += kGapsUm169[k - 1];
            ps.push_back(ScheduledPulse{
                static_cast<uint8_t>(k),
                std::round(pos_um / v_plan_mps),
                (mixed_widths && k >= 2) ? 35.0 : 10.0,
                true});
        }
        return ps;
    };

    const std::vector<std::vector<size_t>> subsets = {
        {0, 1, 2}, {1, 2, 3}, {2, 3, 4},
        {0, 1, 3}, {0, 2, 3}, {1, 2, 4}, {1, 3, 4},
        {0, 1, 2, 3}, {1, 2, 3, 4}, {0, 1, 2, 4}, {0, 1, 3, 4}, {0, 2, 3, 4},
    };
    const double noise_pattern[4] = {0.00020, -0.00018, 0.00015, -0.00022};  // ~0.2 mm stereo jitter

    for (bool mixed_widths : {true, false}) {
        for (double v_true : {12.0, 25.0, 58.0}) {
            const double v_plan = v_true * 1.07;  // Realistic +7% v_beam overestimate
            const auto pulses = build_169_pulses(v_plan, mixed_widths);
            const double vla_rad = 13.5 * 3.14159265358979323846 / 180.0;
            const double hla_rad = 2.0 * 3.14159265358979323846 / 180.0;
            // Right of +X target is -Y (fwd x up).
            const Vec3d v_vec = {
                v_true * std::cos(vla_rad) * std::cos(hla_rad),
                -v_true * std::cos(vla_rad) * std::sin(hla_rad),
                v_true * std::sin(vla_rad),
            };

            for (const auto& sub : subsets) {
                std::vector<Vec3d> obs;
                obs.reserve(sub.size());
                for (size_t i = 0; i < sub.size(); ++i) {
                    const double t_s = pulses[sub[i]].NominalMidpointUs() * 1e-6;
                    obs.push_back({
                        0.08 + v_vec[0] * t_s + noise_pattern[i % 4],
                        0.02 + v_vec[1] * t_s - 0.5 * noise_pattern[i % 4],
                        0.05 + v_vec[2] * t_s - 0.5 * 9.80665 * t_s * t_s,
                    });
                }
                const PulseMatchResult pm = MatchPulsesPhysical3D(obs, pulses, PulseMatchConfig{}, v_plan);
                CHECK(pm.kinematics_valid && pm.status == PulseMatchStatus::kMatchedExact && pm.absolute_slot_resolved,
                      "1.69 aperiodic schedule (mixed=" + std::to_string(mixed_widths) + ", v=" +
                      std::to_string(static_cast<int>(v_true)) + ") must resolve kMatchedExact, got: " + pm.reason);
                CHECK(pm.matched_pulse_indices.has_value() && *pm.matched_pulse_indices == sub,
                      "1.69 aperiodic schedule must recover exact absolute pulse indices");
                const double t_first_s = pulses[sub[0]].NominalMidpointUs() * 1e-6;
                const double vz_at_first = v_vec[2] - 9.80665 * t_first_s;
                const double expected_vla_deg =
                    std::atan2(vz_at_first, std::hypot(v_vec[0], v_vec[1])) * (180.0 / 3.14159265358979323846);
                const double expected_spd = std::sqrt(v_vec[0] * v_vec[0] + v_vec[1] * v_vec[1] + vz_at_first * vz_at_first);
                CHECK_NEAR(pm.speed_mps, expected_spd, expected_spd * 0.015, "Recovered speed drift too large");
                CHECK_NEAR(pm.vla_deg, expected_vla_deg, 0.25, "Recovered VLA drift too large");
                CHECK_NEAR(pm.hla_deg, 2.0, 0.25, "Recovered HLA drift too large");
            }
        }
    }

    // 22b. Multi-pair same-camera spin fallback: when matched[0] is clipped on BOTH cameras
    //      but (matched[1], matched[2]) is clean, pipeline must recover valid spin from pair (1, 2)!
    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 2380.0;
    rig.cam0.cx = 800.0;
    rig.cam0.cy = 700.0;
    rig.cam0.dist = {-0.08, 0.02, 0.0, 0.0, 0.0};
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.50, 0.15};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {0.0, -0.23, 0.0};  // Vertical stereo baseline like Board 5
    rig.world_registered = true;
    const Mat3d R_cam0_from_world = MatTranspose(rig.R_world_from_cam0);

    const auto pulses6 = build_169_pulses(28.0, true);
    const Vec3d p_start = {0.0, 0.0, 0.06};
    const Vec3d v_shot = {27.5, 0.4, 6.2};
    std::vector<BallDetection2D> det0, det1;
    std::vector<Vec3d> cam0_pts;
    for (size_t k = 0; k < 3; ++k) {
        const double t_s = pulses6[k].NominalMidpointUs() * 1e-6;
        const Vec3d pw = {
            p_start[0] + v_shot[0] * t_s,
            p_start[1] + v_shot[1] * t_s,
            p_start[2] + v_shot[2] * t_s - 0.5 * 9.80665 * t_s * t_s,
        };
        const Vec3d pc0 = MatMulVec(R_cam0_from_world, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec3d pc1 = {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
        cam0_pts.push_back(pc0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        const bool is_clipped = (k == 0);  // Ball #0 is clipped on BOTH cameras!
        det0.push_back(BallDetection2D{uv0[0], uv0[1], 72.0, 0.95f, false, is_clipped, 0.55, 1.4});
        det1.push_back(BallDetection2D{uv1[0], uv1[1], 72.0, 0.95f, false, is_clipped, 0.55, 1.4});
    }

    JoinedShotBundle bundle{};
    bundle.outcome = JoinOutcome::kJoinedClean;
    bundle.generation = 7;
    bundle.event_key = "s999:q7:g7";
    bundle.trigger_kind = TriggerKind::kDetected;
    bundle.strobe_mode = StrobeMode::kLive;
    bundle.publish_eligible = true;
    BoardShotReport rep{};
    rep.mcu_session = 999;
    rep.shot_seq = 7;
    rep.trigger_kind = TriggerKind::kDetected;
    rep.strobe_mode = StrobeMode::kLive;
    rep.cam_outcome = CamHandshakeOutcome::kDone;
    rep.completion_state = BurstCompletionState::kComplete;
    rep.scheduled_pulses = pulses6;
    bundle.report = rep;

    // Synthesize exact 3600 RPM pure backspin around world -Y axis for pair (1, 2) on CAM0
    // (dt12 = 60 mm / 28 m/s = 2.14 ms -> 46.3 deg rotation, cleanly inside 65 deg wrap cap).
    const double dt12_s = (pulses6[2].NominalMidpointUs() - pulses6[1].NominalMidpointUs()) * 1e-6;
    const double omega_rad_s = 3600.0 * (2.0 * 3.14159265358979323846 / 60.0);
    const Vec3d theta_world = {0.0, -omega_rad_s * dt12_s, 0.0};
    const Mat3d R_world_true = RodriguesExp(theta_world);
    const Mat3d R_wm0 = MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(cam0_pts[1], cam0_pts[2]));
    const Mat3d R_mid0 = MatMul(MatMul(MatTranspose(R_wm0), R_world_true), R_wm0);
    const Mat3d R_wc1_22b = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    auto to_cam1_22b = [&](const Vec3d& pc0) -> Vec3d {
        return {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
    };
    const Mat3d R_wm1_22b = MatMul(R_wc1_22b, BuildCameraFromMidSpinBasis(to_cam1_22b(cam0_pts[1]), to_cam1_22b(cam0_pts[2])));
    const Mat3d R_mid1_22b = MatMul(MatMul(MatTranspose(R_wm1_22b), R_world_true), R_wm1_22b);

    int pair22_calls = 0;
    SameCameraSpinPredictFn spin_cb = [&](CameraRole role, const BallDetection2D& d1, const BallDetection2D&,
                                          const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
        ++pair22_calls;
        CHECK(!d1.clipped, "C1-pregate must never invoke SpinPredictor on clipped pair (0, 1)");
        SpinPredictionOutput sp{};
        sp.ok = true;
        sp.match_score = (role == CameraRole::kCam0 && !d1.clipped) ? 0.96f : 0.88f;
        sp.R_mid = (role == CameraRole::kCam0) ? R_mid0 : R_mid1_22b;
        return sp;
    };

    const V2ProcessedShot shot = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, spin_cb);
    CHECK(shot.admissible && shot.publish_eligible, "1.69 non-uniform stereo shot must be admissible & publishable");
    CHECK(pair22_calls == 2, "C1-pregate must skip clipped pair (0, 1) and evaluate only pair (1, 2) on CAM0/CAM1");
    CHECK(shot.validity.spin && shot.back_spin_rpm.has_value(), "Multi-pair fallback must recover spin from pair (1, 2)");
    CHECK(std::abs(*shot.back_spin_rpm - 3600) <= 15, "Expected ~3600 RPM backspin from pair (1, 2)");

    // 22c. Verify LIVE arm blocked warning throttling in BoardV4SessionController
    auto v4l2_t = std::make_unique<FakeV4L2Ops>();
    auto* v4l2_tr = v4l2_t.get();
    auto i2c_t = std::make_unique<FakeI2COps>();
    auto lock_t = std::make_unique<FakeLockOps>();
    V4L2Mira220Backend cam_be(std::move(v4l2_t), std::move(i2c_t), std::move(lock_t));
    PhysicalCameraWitness wc0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
    PhysicalCameraWitness wc1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
    std::string serr;
    CHECK(cam_be.OpenAndCommission(wc0, wc1, serr), "Throttle test commission failed: " + serr);
    v4l2_tr->queues["/dev/video8"].push_back(MakeValidMeta(1, 1000000000LL, CapturePixelFormat::kGrey8));
    v4l2_tr->queues["/dev/video0"].push_back(MakeValidMeta(1, 1000000000LL, CapturePixelFormat::kGrey8));

    FakeBoardClient board_cl;
    board_cl.live_strobe_attestation = true;
    board_cl.detected_dry_pass_arm = true;
    board_cl.live_attested = false;

    int64_t fake_now_ms = 1000;
    int blocked_logs = 0;
    BoardV4SessionConfig lcfg{};
    lcfg.mode = SessionMode::kLive;
    lcfg.ready_gate.require_ready_ball = false;
    BoardV4SessionHooks lhooks{};
    lhooks.log = [&](const std::string&, const std::string& msg) {
        if (msg.find("LIVE arm blocked") != std::string::npos) ++blocked_logs;
    };
    BoardV4SessionController ctrl(cam_be, board_cl, rig, lcfg, lhooks, [&]() { return fake_now_ms; });
    CHECK(ctrl.Start(serr), "Live session controller Start must succeed: " + serr);
    for (int i = 0; i < 5; ++i) {
        fake_now_ms += 250;
        (void)ctrl.StepOnce();
    }
    CHECK(blocked_logs == 1, "Repeated identical LIVE arm blocked logs within 10 s must throttle to 1");
    fake_now_ms += 10500;
    (void)ctrl.StepOnce();
    CHECK(blocked_logs == 2, "LIVE arm blocked warning must re-emit after 10 s throttle window");
    ctrl.Stop();

    // 22d. Verify post_live_shot_rearm_cooldown_ms delays re-arm after a LIVE burst
    {
        auto v4l2_cd = std::make_unique<FakeV4L2Ops>();
        auto* v4l2_cdr = v4l2_cd.get();
        V4L2Mira220Backend cd_be(std::move(v4l2_cd), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        CHECK(cd_be.OpenAndCommission(wc0, wc1, serr), "Cooldown test commission failed: " + serr);

        FakeBoardClient cd_board;
        cd_board.live_strobe_attestation = true;
        cd_board.detected_dry_pass_arm = true;
        cd_board.live_attested = true;
        int64_t cd_clock = 5000;
        uint32_t cd_seq = 50;
        cd_board.arm_ack_ns = cd_clock * 1000000LL;
        cd_board.on_arm = [&](bool, uint32_t gen) {
            const int64_t fts = cd_board.arm_ack_ns + 5000000LL;
            const uint32_t s = cd_seq++;
            v4l2_cdr->queues["/dev/video8"].push_back(MakeValidMeta(s, fts, CapturePixelFormat::kGrey8));
            v4l2_cdr->queues["/dev/video0"].push_back(MakeValidMeta(s, fts + 200000LL, CapturePixelFormat::kGrey8));
            BoardShotReport lr = MakeCleanReport(cd_board.ticket_session, gen, StrobeMode::kLive);
            lr.observed_monotonic_ns = fts + 500000LL;
            lr.scheduled_pulses = {{0, 0.0, 10.0, true}, {1, 2000.0, 10.0, true}};
            cd_board.reports.push_back(lr);
            cd_board.mcu_armed = false;
        };

        BoardV4SessionConfig cd_cfg{};
        cd_cfg.mode = SessionMode::kLive;
        cd_cfg.ready_gate.require_ready_ball = false;
        cd_cfg.post_live_shot_rearm_cooldown_ms = 2000;
        BoardV4SessionController cd_ctrl(cd_be, cd_board, rig, cd_cfg, {}, [&]() { return cd_clock; });
        CHECK(cd_ctrl.Start(serr), "Cooldown controller Start failed: " + serr);

        // First shot arms immediately and completes cleanly at t = 5000 ms.
        auto r1 = cd_ctrl.StepOnce();
        CHECK(r1.armed_this_step && r1.shot_processed && cd_board.arm_calls == 1,
              "First live shot must arm and process immediately: " + r1.detail);

        // At t + 500 ms and t + 1999 ms, re-arm MUST wait in cooldown (no ArmOneShot call!).
        cd_clock += 500;
        cd_board.arm_ack_ns = cd_clock * 1000000LL;
        auto r2 = cd_ctrl.StepOnce();
        CHECK(!r2.armed_this_step && cd_board.arm_calls == 1 &&
              r2.detail.find("post_live_shot_cooldown") != std::string::npos,
              "Re-arm at +500 ms must stay in post-live-shot cooldown");
        cd_clock += 1499;
        cd_board.arm_ack_ns = cd_clock * 1000000LL;
        auto r3 = cd_ctrl.StepOnce();
        CHECK(!r3.armed_this_step && cd_board.arm_calls == 1,
              "Re-arm at +1999 ms must still stay in post-live-shot cooldown");

        // At t + 2000 ms, cooldown expires and second live shot arms cleanly!
        cd_clock += 1;
        cd_board.arm_ack_ns = cd_clock * 1000000LL;
        auto r4 = cd_ctrl.StepOnce();
        CHECK(r4.armed_this_step && r4.shot_processed && cd_board.arm_calls == 2,
              "Re-arm at +2000 ms must proceed cleanly: " + r4.detail);
        cd_ctrl.Stop();
        cd_be.Close();
    }

    // 22e. Verify C4 Pass-2 stereo-corroborated wide fallback:
    //   - 0 calls when Pass 1 locks,
    //   - accepts when CAM0 & CAM1 independently corroborate 3D world spin with >= 0.08 margin,
    //   - rejects fail-closed when CAM0 & CAM1 disagree in 3D world frame or margin < 0.08.
    {
        const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
        auto cam1_pt = [&](const Vec3d& pc0) -> Vec3d {
            return {
                rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
                rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
                rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
            };
        };
        const Mat3d R_wm1 = MatMul(R_wc1, BuildCameraFromMidSpinBasis(cam1_pt(cam0_pts[1]), cam1_pt(cam0_pts[2])));
        const Mat3d R_mid1 = MatMul(MatMul(MatTranspose(R_wm1), R_world_true), R_wm1);

        // (1) Pass 1 locks -> Pass 2 MUST NOT be invoked (0 ms overhead).
        int wide_calls = 0;
        SameCameraSpinWidePredictFn wide_spy = [&](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                                   const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            ++wide_calls;
            return {};
        };
        const V2ProcessedShot s_pass1 = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, spin_cb, {}, wide_spy);
        CHECK(s_pass1.validity.spin && wide_calls == 0,
              "C4 Pass-2 fallback must NEVER be called when Stage-1 Pass-1 locks");

        // (2) Pass 1 misses -> stereo-corroborated CAM0 + CAM1 agreement unlocks exact 3600 RPM!
        SameCameraSpinPredictFn miss_cb = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            return {true, {{{1,0,0},{0,1,0},{0,0,1}}}, 0.30f, 0.0f};
        };
        int corrob_calls = 0;
        SameCameraSpinWidePredictFn agree_wide = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                                     const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            ++corrob_calls;
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = (role == CameraRole::kCam0) ? 0.51f : 0.39f;
            sp.peak_margin = 0.12f;
            sp.R_mid = (role == CameraRole::kCam0) ? R_mid0 : R_mid1;
            return sp;
        };
        const V2ProcessedShot s_corrob = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, miss_cb, {}, agree_wide);
        CHECK(corrob_calls == 2, "C4 Pass-2 must evaluate only the earliest pre-gate pair (CAM0 + CAM1 = 2 calls)");
        CHECK(s_corrob.validity.spin && s_corrob.back_spin_rpm.has_value() &&
              std::abs(*s_corrob.back_spin_rpm - 3600) <= 15,
              "C4 Pass-2 stereo-corroborated lock must recover ~3600 RPM");

        // (2b) Cross-camera 3D stereo seed transfer: CAM1 locks, CAM0 initially misses,
        //      then CAM0 receives CAM1's exact 3D-projected seed_R_mid and locks!
        bool saw_seeded_cam0 = false;
        SameCameraSpinWidePredictFn seeded_wide = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                                      const Vec3d&, const Vec3d&, const Mat3d* seed) -> SpinPredictionOutput {
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (role == CameraRole::kCam1) {
                sp.match_score = 0.39f;
                sp.peak_margin = 0.10f;
                sp.R_mid = R_mid1;
            } else if (seed == nullptr) {
                sp.match_score = 0.38f;
                sp.peak_margin = 0.03f;  // Unseeded coarse grid missed peak
                sp.R_mid = {{{1,0,0},{0,1,0},{0,0,1}}};
            } else {
                saw_seeded_cam0 = true;
                sp.match_score = 0.52f;
                sp.peak_margin = 0.13f;
                sp.R_mid = *seed;  // Verify projected seed itself yields ~3600 RPM!
            }
            return sp;
        };
        const V2ProcessedShot s_seed = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, miss_cb, {}, seeded_wide);
        CHECK(saw_seeded_cam0 && s_seed.validity.spin && s_seed.back_spin_rpm.has_value() &&
              std::abs(*s_seed.back_spin_rpm - 3600) <= 15,
              "C4 Pass-2 cross-camera 3D stereo seed transfer must project exact ~3600 RPM into CAM0");

        // (3) Pass 1 misses -> CAM0 & CAM1 DISAGREE (opposite sign) -> MUST fail closed!
        const Mat3d R_wrong_world = RodriguesExp({0.0, +omega_rad_s * dt12_s, 0.0});
        const Mat3d R_mid1_wrong = MatMul(MatMul(MatTranspose(R_wm1), R_wrong_world), R_wm1);
        SameCameraSpinWidePredictFn disagree_wide = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                                        const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = (role == CameraRole::kCam0) ? 0.54f : 0.49f;
            sp.peak_margin = 0.12f;
            sp.R_mid = (role == CameraRole::kCam0) ? R_mid0 : R_mid1_wrong;
            return sp;
        };
        const V2ProcessedShot s_dis = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, miss_cb, {}, disagree_wide);
        CHECK(!s_dis.validity.spin, "C4 Pass-2 must reject fail-closed when CAM0 and CAM1 disagree in 3D world frame");

        // (4) Pass 1 misses -> low peak margin (< 0.08) -> MUST fail closed!
        SameCameraSpinWidePredictFn flat_wide = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                                    const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = 0.56f;
            sp.peak_margin = 0.04f;
            sp.R_mid = (role == CameraRole::kCam0) ? R_mid0 : R_mid1;
            return sp;
        };
        const V2ProcessedShot s_flat = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, miss_cb, {}, flat_wide);
        CHECK(!s_flat.validity.spin, "C4 Pass-2 must reject fail-closed when distinct-peak margin < 0.08");
    }

    // 22f. Calibrated 4.2/3.2 stereo gate + multi-exposure neighbor-overlap guard +
    //      bounded stereo-priority C4 search (from 42-bundle dataset_yaw12_v1+v2 audit).
    {
        // (1) Stereo gate accepts a ~3.0-3.8 px Sampson / <= 3.0 px reproj quantized ball
        //     and still rejects a ~4.8-6.0 px Sampson distractor (matching 42-bundle audit).
        auto det0_q = det0;
        auto det1_q = det1;
        // Find exact horizontal pixel shift (perpendicular to vertical stereo baseline)
        // producing Sampson in (2.8, 3.8) px and in (4.6, 6.5) px
        double shift_ok = 0.0, shift_rej = 0.0;
        for (double dx = 0.5; dx <= 25.0; dx += 0.5) {
            const TriangulatedPoint tp = TriangulateStereoPoint(
                rig, {det0[2].cx_px, det0[2].cy_px}, {det1[2].cx_px + dx, det1[2].cy_px},
                TriangulationMode::kIdealPixel, 20.0, 20.0);
            if (shift_ok == 0.0 && tp.sampson_px > 2.8 && tp.sampson_px < 3.8 &&
                std::max(tp.reproj_cam0_px, tp.reproj_cam1_px) < 3.0) {
                shift_ok = dx;
            }
            if (shift_rej == 0.0 && tp.sampson_px > 4.6 && tp.sampson_px < 6.5) {
                shift_rej = dx;
                break;
            }
        }
        CHECK(shift_ok > 0.0 && shift_rej > shift_ok, "Test rig must yield distinct accepted and rejected Sampson shifts");
        det1_q[2].cx_px = det1[2].cx_px + shift_ok;
        const V2ProcessedShot s_quant = ProcessJoinedShotBundle(bundle, rig, det0_q, det1_q, {});
        CHECK(s_quant.admissible && s_quant.matched_stereo_points == det0.size(),
              "Default 4.2/3.2 stereo gate must retain a ~3.1 px Sampson quantized ball: " + s_quant.reason);

        det1_q[2].cx_px = det1[2].cx_px + shift_rej;
        const V2ProcessedShot s_drop = ProcessJoinedShotBundle(bundle, rig, det0_q, det1_q, {});
        CHECK(s_drop.matched_stereo_points == det0.size() - 1,
              "Default 4.2/3.2 stereo gate must still reject a > 4.6 px Sampson distractor");

        // Build a clean 4-ball stereo sequence (k=0..3) for multi-pair neighbor-overlap & C4 tests.
        std::vector<BallDetection2D> d0_4, d1_4;
        std::vector<Vec3d> c0_pts4;
        for (size_t k = 0; k < 4; ++k) {
            const double t_s = pulses6[k].NominalMidpointUs() * 1e-6;
            const Vec3d pw = {
                p_start[0] + v_shot[0] * t_s,
                p_start[1] + v_shot[1] * t_s,
                p_start[2] + v_shot[2] * t_s - 0.5 * 9.80665 * t_s * t_s,
            };
            const Vec3d pc0 = MatMulVec(R_cam0_from_world,
                {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
            const Vec3d pc1 = {
                rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
                rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
                rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
            };
            c0_pts4.push_back(pc0);
            const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
            const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
            d0_4.push_back(BallDetection2D{uv0[0], uv0[1], 52.0, 0.95f, false, (k == 0), 0.55, 1.4});
            d1_4.push_back(BallDetection2D{uv1[0], uv1[1], 52.0, 0.95f, false, (k == 0), 0.55, 1.4});
        }

        // (2) Multi-exposure neighbor-overlap contamination guard:
        //     Inject an unmatched neighbor flash overlapping d0_4[1] & d1_4[1] by ~45% (1D)
        //     while pair (1->2) itself has 0.0 pair overlap. Pair (1->2) MUST be skipped
        //     before calling SpinPredictor (0 calls on ball 1), advancing to clean pair (2->3)!
        auto det0_nb = d0_4;
        auto det1_nb = d1_4;
        BallDetection2D ghost0 = det0_nb[1];
        ghost0.cx_px -= 1.10 * ghost0.radius_px;  // d = 1.10*r, rsum = 2*r -> ov1d = 0.45 > 0.25
        BallDetection2D ghost1 = det1_nb[1];
        ghost1.cx_px += 1.10 * ghost1.radius_px;  // Opposite side in X (perpendicular to vertical baseline) -> never stereo-matches ghost0!
        det0_nb.push_back(ghost0);
        det1_nb.push_back(ghost1);

        int calls_on_contaminated_b1 = 0;
        int calls_on_clean_b23 = 0;
        SameCameraSpinPredictFn spy_nb = [&](CameraRole, const BallDetection2D& a, const BallDetection2D& b,
                                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            if (std::abs(a.cx_px - d0_4[1].cx_px) < 1.0 || std::abs(a.cx_px - d1_4[1].cx_px) < 1.0) {
                ++calls_on_contaminated_b1;
            }
            if (std::abs(a.cx_px - d0_4[2].cx_px) < 1.0 || std::abs(a.cx_px - d1_4[2].cx_px) < 1.0) {
                ++calls_on_clean_b23;
            }
            (void)b;
            return {false, {{{1,0,0},{0,1,0},{0,0,1}}}, 0.0f, 0.0f};
        };
        (void)ProcessJoinedShotBundle(bundle, rig, det0_nb, det1_nb, {}, spy_nb);
        CHECK(calls_on_contaminated_b1 == 0 && calls_on_clean_b23 == 2,
              "Neighbor-overlap guard must skip 45%-double-exposed ball 1 (0 calls) and advance to clean pair 2->3");

        // (3) Mild rim kiss (~17% 1D <= 0.25, like v1/q10_g2 CAM1) MUST still be allowed!
        auto det0_rim = d0_4;
        auto det1_rim = d1_4;
        BallDetection2D rim1 = det1_rim[1];
        rim1.cx_px -= 1.66 * rim1.radius_px;  // ov1d = (2.0 - 1.66) / 2.0 = 0.17 <= 0.25
        det1_rim.push_back(rim1);
        int rim_calls_c1 = 0;
        SameCameraSpinPredictFn spy_rim = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                              const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            if (role == CameraRole::kCam1 && std::abs(a.cx_px - d1_4[1].cx_px) < 1.0) ++rim_calls_c1;
            return {false, {{{1,0,0},{0,1,0},{0,0,1}}}, 0.0f, 0.0f};
        };
        (void)ProcessJoinedShotBundle(bundle, rig, det0_rim, det1_rim, {}, spy_rim);
        CHECK(rim_calls_c1 == 1, "Mild 17% 1D neighbor rim kiss (<= 0.25) must still be eligible for spin");

        // (4) Bounded stereo-priority C4 Pass-2: when pair 1->2 passes pre-gates on CAM1 ONLY
        //     and pair 2->3 passes on BOTH CAM0 and CAM1, C4 prioritizes stereo pair 2->3 first
        //     and corroborates cleanly without wasting a call on solo pair 1->2!
        auto det0_sp = d0_4;
        auto det1_sp = d1_4;
        det0_sp[1].blur_px = 11.5;  // CAM0 fails pair 1->2 (> 10.0) -> pair 1->2 is CAM1-solo; pair 2->3 is dual-camera!
        const Mat3d R_wc1_sp = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
        auto cam1_pt_sp = [&](const Vec3d& pc0) -> Vec3d {
            return {
                rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
                rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
                rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
            };
        };
        const double dt23_s = (bundle.report->scheduled_pulses[3].NominalMidpointUs() -
                               bundle.report->scheduled_pulses[2].NominalMidpointUs()) * 1e-6;
        // 2400 RPM pure backspin around world -Y keeps step angle inside max_step_angle_deg (65 deg)
        const Vec3d omega_2400 = {0.0, -2400.0 * (2.0 * 3.14159265358979323846 / 60.0), 0.0};
        const Mat3d R_world_23 = RodriguesExp({omega_2400[0] * dt23_s, omega_2400[1] * dt23_s, omega_2400[2] * dt23_s});
        const Mat3d R_wm0_23 = MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(c0_pts4[2], c0_pts4[3]));
        const Mat3d R_wm1_23 = MatMul(R_wc1_sp, BuildCameraFromMidSpinBasis(cam1_pt_sp(c0_pts4[2]), cam1_pt_sp(c0_pts4[3])));
        const Mat3d R_mid0_23 = MatMul(MatMul(MatTranspose(R_wm0_23), R_world_23), R_wm0_23);
        const Mat3d R_mid1_23 = MatMul(MatMul(MatTranspose(R_wm1_23), R_world_23), R_wm1_23);

        SameCameraSpinPredictFn miss_sp = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            return {true, {{{1,0,0},{0,1,0},{0,0,1}}}, 0.25f, 0.0f};
        };
        int c4_calls_sp = 0;
        SameCameraSpinWidePredictFn stereo_after_solo =
            [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            ++c4_calls_sp;
            // On pair 1->2 (CAM1 solo), return weak 0.48 (< 0.55 solo threshold)
            if (std::abs(a.cx_px - d1_4[1].cx_px) < 1.0) {
                return {true, {{{1,0,0},{0,1,0},{0,0,1}}}, 0.48f, 0.05f};
            }
            // On pair 2->3 (CAM0 + CAM1 stereo), both corroborate cleanly!
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = (role == CameraRole::kCam0) ? 0.52f : 0.42f;
            sp.peak_margin = 0.12f;
            sp.R_mid = (role == CameraRole::kCam0) ? R_mid0_23 : R_mid1_23;
            return sp;
        };
        const V2ProcessedShot s_sp = ProcessJoinedShotBundle(bundle, rig, det0_sp, det1_sp, {}, miss_sp, {}, stereo_after_solo);
        CHECK(c4_calls_sp == 2 && s_sp.validity.spin && s_sp.spin_source == "PASS2_C4_STEREO_AGREED" &&
              s_sp.back_spin_rpm.has_value() && std::abs(*s_sp.back_spin_rpm - 2400) <= 20,
              "Stereo-priority C4 must evaluate dual-camera pair 2->3 ahead of solo-only pair 1->2");
    }
}

// ---------------------------------------------------------------------------
// 23. Opt-in Lossless RAW12 + PGM + meta.json + rig.json Dataset Archiver
// ---------------------------------------------------------------------------
void TestDatasetArchiveRaw12AndMetaSidecar() {
    namespace fs = std::filesystem;

    // 23a. V4L2Mira220Backend::SetRetainRaw12(false vs true) with padded V4L2 Y12P stride
    auto v4l2_u = std::make_unique<FakeV4L2Ops>();
    auto* v4l2 = v4l2_u.get();
    V4L2Mira220Backend backend(std::move(v4l2_u), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
    PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "mira220 10-0054", "6mm", "360mm", true};
    PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "mira220 11-0054", "6mm", "360mm", true};
    std::string err;
    CHECK(backend.OpenAndCommission(c0, c1, err), "Commission failed: " + err);
    backend.SetShotAnalogueGain(4);
    CHECK(!backend.RetainRaw12(), "RetainRaw12 must default to false (zero overhead)");

    auto make_padded_y12 = [](uint32_t seq, uint16_t bg12, uint16_t ball12) {
        V4L2BufferMeta m{};
        m.width = kMira220Width;
        m.height = kMira220Height;
        m.format = CapturePixelFormat::kRaw12P;
        m.bytes_per_line = 2432u;  // 32 bytes of alignment padding past tight 2400 B/row
        m.bytes_used = m.bytes_per_line * m.height;
        m.sequence = seq;
        m.timestamp_monotonic_ns = 2000000000LL + static_cast<int64_t>(seq) * 1000000LL;
        m.has_monotonic_flag = true;
        m.has_error_flag = false;
        m.payload.assign(m.bytes_used, 0xAAu);
        for (uint32_t y = 0; y < m.height; ++y) {
            uint8_t* dst = m.payload.data() + static_cast<size_t>(y) * m.bytes_per_line;
            for (uint32_t x = 0; x < m.width; x += 2) {
                const bool in0 = (x >= 720 && x <= 800 && y >= 660 && y <= 740);
                const bool in1 = (x + 1 >= 720 && x + 1 <= 800 && y >= 660 && y <= 740);
                const uint16_t p0 = in0 ? ball12 : bg12;
                const uint16_t p1 = in1 ? ball12 : bg12;
                dst[0] = static_cast<uint8_t>((p0 >> 4) & 0xFFu);
                dst[1] = static_cast<uint8_t>((p1 >> 4) & 0xFFu);
                dst[2] = static_cast<uint8_t>((p0 & 0x0Fu) | ((p1 & 0x0Fu) << 4));
                dst += 3;
            }
        }
        return m;
    };

    CHECK(backend.EnterSlaveTriggeredMode(err), "EnterSlaveTriggeredMode failed: " + err);
    v4l2->queues["/dev/video8"].push_back(make_padded_y12(10, 232, 500));
    RawFrame f_no_retain{};
    CHECK(backend.PollAndDequeue(CameraRole::kCam0, 50, f_no_retain) && f_no_retain.valid, "Dequeue failed");
    CHECK(f_no_retain.raw12_tight.empty(), "raw12_tight must stay empty when RetainRaw12==false");
    CHECK(f_no_retain.pedestal12 == 232 && f_no_retain.digital_gain == 4u,
          "pedestal12 and digital_gain must be populated during Y12P unpack");

    backend.SetRetainRaw12(true);
    v4l2->queues["/dev/video8"].push_back(make_padded_y12(11, 232, 500));
    v4l2->queues["/dev/video0"].push_back(make_padded_y12(11, 236, 480));
    RawFrame f0{}, f1{};
    CHECK(backend.PollAndDequeue(CameraRole::kCam0, 50, f0) && f0.valid, "CAM0 retained Y12P dequeue failed");
    CHECK(backend.PollAndDequeue(CameraRole::kCam1, 50, f1) && f1.valid, "CAM1 retained Y12P dequeue failed");
    constexpr size_t kTightY12Bytes = static_cast<size_t>(kMira220Width * 3u / 2u) * kMira220Height;
    CHECK(f0.raw12_tight.size() == kTightY12Bytes && f1.raw12_tight.size() == kTightY12Bytes,
          "Retained Y12P buffer must be tightly repacked to 3,360,000 bytes");

    // Re-unpacking retained raw12_tight must reproduce f0.data bit-for-bit!
    std::vector<uint8_t> repacked_grey8;
    int ped_check = -1;
    CHECK(V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
              f0.raw12_tight.data(), f0.width, f0.height, (f0.width * 3u) / 2u, 4u, repacked_grey8, &ped_check),
          "Re-unpack of tight Y12P failed");
    CHECK(ped_check == f0.pedestal12 && repacked_grey8 == f0.data,
          "Retained tight Y12P must reproduce unpacked 8-bit frame bit-for-bit");

    // 23b. WriteRigSnapshotFile + ArchiveJoinedShotBundle (including NaN blur -> JSON null & duplicate-key collision safety)
    const fs::path tmp_root = fs::temp_directory_path() / "pitrac_v4_dataset_archive_test";
    std::error_code rm_ec;
    fs::remove_all(tmp_root, rm_ec);

    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 2382.5; rig.cam0.cx = 801.2; rig.cam0.cy = 698.4;
    rig.cam0.dist = {-0.075, 0.018, 0.0001, -0.0002, 0.0};
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_10 = {{{0.99, 0.0, 0.14106735979665885}, {0.0, 1.0, 0.0}, {-0.14106735979665885, 0.0, 0.99}}};
    rig.t_10 = {-0.2341, 0.0, 0.0};
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.68, 0.18};
    rig.world_registered = true;

    BoardV4CalibrationLoadStatus cal_st{};
    cal_st.cam0_loaded = cal_st.cam1_loaded = cal_st.stereo_world_loaded = true;
    cal_st.cam0_holdout_rms_px = 0.274;
    cal_st.cam1_holdout_rms_px = 0.298;
    cal_st.stereo_holdout_rms_px = 0.146;
    cal_st.stereo_world_3d_rms_mm = 0.120;
    cal_st.summary = "validated_test_rig";

    // FIPS 180-4 SHA-256 known-answer vector
    CHECK(ComputeSha256Hex("abc", 3) ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256 known-answer test vector mismatch");

    RigSnapshotRef rig_ref{};
    CHECK(WriteRigSnapshotFile(tmp_root.string(), rig, c0, c1, cal_st, rig_ref, err),
          "WriteRigSnapshotFile failed: " + err);
    CHECK(rig_ref.sha256.size() == 64u && fs::exists(rig_ref.abs_path),
          "Immutable content-addressed rig snapshot must exist");
    CHECK(rig_ref.rel_path == "../rigs/rig_" + rig_ref.sha256.substr(0, 16) + ".json",
          "rig_ref.rel_path must point to ../rigs/rig_<sha256_16>.json");

    // Recalibrating inside the same dataset_dir writes a DISTINCT immutable rig snapshot
    // and never mutates or overwrites the earlier rig snapshot!
    StereoRigCalibration rig_v2 = rig;
    rig_v2.t_10[0] = -0.2355;
    RigSnapshotRef rig_ref_v2{};
    CHECK(WriteRigSnapshotFile(tmp_root.string(), rig_v2, c0, c1, cal_st, rig_ref_v2, err),
          "WriteRigSnapshotFile v2 failed: " + err);
    CHECK(rig_ref_v2.sha256 != rig_ref.sha256 && rig_ref_v2.abs_path != rig_ref.abs_path &&
          fs::exists(rig_ref.abs_path) && fs::exists(rig_ref_v2.abs_path),
          "Recalibration must preserve prior immutable rig snapshot alongside new hash");

    // Corrupted/tampered existing rig snapshot at same filename MUST fail closed on re-verify!
    {
        std::ofstream corrupt(rig_ref_v2.abs_path, std::ios::binary | std::ios::trunc);
        corrupt << "{\"corrupted\":true}\n";
    }
    RigSnapshotRef rig_ref_corrupt{};
    std::string corrupt_err;
    CHECK(!WriteRigSnapshotFile(tmp_root.string(), rig_v2, c0, c1, cal_st, rig_ref_corrupt, corrupt_err),
          "Corrupted existing rig snapshot must fail SHA-256 verification fail-closed");
    CHECK(corrupt_err.find("SHA-256 mismatch") != std::string::npos,
          "Corrupted rig snapshot error must report SHA-256 mismatch");
    fs::remove(rig_ref_v2.abs_path, rm_ec);

    std::optional<BoardShotReport> wire_report;
    CHECK(ParseShotReportResponseJson(
              R"({"ok":true,"data":{"seq":7,"mcu_session":4660,"host_generation":2,"live":true,"test":false,)"
              R"("end_name":"FIRED","speed_valid":true,"speed_mps":48.25,"lut_bin":3,"adc_sat_samples":1119,)"
              R"("hand":"LH","pattern_mode":"custom","first_delay_us":70000,"pulses":[)"
              R"({"t_rise_us":0,"width_us":12,"peak_ma":9000},{"t_rise_us":1400,"width_us":12,"peak_ma":9000},)"
              R"({"t_rise_us":3100,"width_us":12,"peak_ma":9000}]}})", wire_report, err) && wire_report,
          "Archive fixture must parse from the actual board RPC: " + err);
    const auto& rep = *wire_report;
    JoinedShotBundle bundle{};
    bundle.outcome = JoinOutcome::kJoinedClean;
    bundle.generation = 2;
    bundle.event_key = rep.BuildEventKey();
    bundle.trigger_kind = TriggerKind::kDetected;
    bundle.strobe_mode = StrobeMode::kLive;
    bundle.publish_eligible = true;
    bundle.cam0_frame = f0;
    bundle.cam1_frame = f1;
    bundle.report = rep;
    bundle.live_applied_beam_duty_pct = 15;

    std::vector<BallDetection2D> det0 = {
        BallDetection2D{760.25, 700.5, 52.3, 0.94f, false, false, 0.42, 2.35},
        BallDetection2D{920.0, 640.0, 51.8, 0.91f, false, false, 0.38, std::numeric_limits<double>::quiet_NaN()},
    };
    std::vector<BallDetection2D> det1 = {
        BallDetection2D{680.1, 701.0, 52.0, 0.93f, false, false, 0.45, 2.10},
    };
    V2ProcessedShot shot{};
    shot.event_key = bundle.event_key;
    shot.admissible = true;
    shot.publish_eligible = true;
    shot.reconstruction_mode = ReconstructionMode::kStereo;
    shot.pulse_status = PulseMatchStatus::kMatchedExact;
    shot.absolute_slot_resolved = true;
    shot.matched_stereo_points = 3;
    shot.speed_mps = 47.8;
    shot.vla_deg = 16.4;
    shot.hla_deg = -1.2;
    shot.back_spin_rpm = 6200;
    shot.side_spin_rpm = -340;
    shot.total_spin_rpm = 6209.3;
    shot.validity = {true, true, true, true};
    shot.reason = "STEREO_SOLVED";

    DatasetArchiveMetadata ameta{};
    ameta.tag = "7i_prov1";
    ameta.captured_utc = "2026-12-10T15:00:00.000Z";
    ameta.shot_analogue_gain = 4;
    ameta.swap_cameras = false;
    ameta.flight_dir_horiz_world = Vec3d{-1.0, 0.0, 0.0};
    ameta.beam_duty_pct = 10;
    ameta.enable_c4 = false;
    ameta.ready_gate = "mat_mark_bypass";
    ameta.require_ready_ball = false;
    ameta.rig_file = rig_ref.rel_path;
    ameta.rig_sha256 = rig_ref.sha256;

    std::string shot_dir_1, shot_dir_2;
    CHECK(ArchiveJoinedShotBundle(tmp_root.string(), bundle, det0, det1, shot, ameta, shot_dir_1, err),
          "ArchiveJoinedShotBundle #1 failed: " + err);
    CHECK(ArchiveJoinedShotBundle(tmp_root.string(), bundle, det0, det1, shot, ameta, shot_dir_2, err),
          "ArchiveJoinedShotBundle #2 (collision test) failed: " + err);
    CHECK(shot_dir_1 != shot_dir_2, "Duplicate event_key archive must allocate distinct directory");

    const fs::path sd1(shot_dir_1);
    CHECK(fs::file_size(sd1 / "cam0.raw12") == kTightY12Bytes, "cam0.raw12 size must be 3,360,000 B");
    CHECK(fs::file_size(sd1 / "cam1.raw12") == kTightY12Bytes, "cam1.raw12 size must be 3,360,000 B");
    const std::string pgm_hdr = "P5\n1600 1400\n255\n";
    CHECK(fs::file_size(sd1 / "cam0_grey8.pgm") == pgm_hdr.size() + 1600u * 1400u,
          "cam0_grey8.pgm must be lossless P5 header + exact 1600x1400 bytes");
    CHECK(fs::file_size(sd1 / "cam1_grey8.pgm") == pgm_hdr.size() + 1600u * 1400u,
          "cam1_grey8.pgm must be lossless P5 header + exact 1600x1400 bytes");

    std::ifstream mfs(sd1 / "meta.json");
    std::string meta_text((std::istreambuf_iterator<char>(mfs)), std::istreambuf_iterator<char>());
    CHECK(meta_text.find("\"tag\":\"7i_prov1\"") != std::string::npos, "meta.json missing tag");
    CHECK(meta_text.find("\"rig_sha256\":\"" + rig_ref.sha256 + "\"") != std::string::npos,
          "meta.json must bind immutable rig_sha256");
    CHECK(meta_text.find("\"rig_file\":\"" + rig_ref.rel_path + "\"") != std::string::npos,
          "meta.json must point to immutable ../rigs/rig_<hash16>.json");
    CHECK(meta_text.find("\"blur_px\":null") != std::string::npos, "NaN blur_px must serialize as JSON null");
    CHECK(meta_text.find("\"scheduled_pulses\":[") != std::string::npos, "meta.json missing scheduled_pulses");
    for (const char* field : {"\"adc_sat_samples\":1119", "\"hand\":\"LH\"", "\"pattern_mode\":\"custom\"",
                              "\"first_delay_us\":70000", "\"flight_dir_horiz_world\":[-1,0,0]",
                              "\"beam_duty_pct\":10", "\"live_applied_beam_duty_pct\":15", "\"enable_c4\":false"}) {
        CHECK(meta_text.find(field) != std::string::npos, std::string("Missing archive provenance: ") + field);
    }
    CHECK(meta_text.find("\"raw12_file\":\"cam0.raw12\"") != std::string::npos, "meta.json missing cam0.raw12 ref");
    CHECK(meta_text.find("\"bit_depth\":12") != std::string::npos &&
          meta_text.find("\"is_linear\":true") != std::string::npos &&
          meta_text.find("\"raw_pixel_format\":\"Y12P\"") != std::string::npos,
          "meta.json missing sensor-agnostic radiometric descriptors");
    CHECK(meta_text.find("\"pedestal12\":232") != std::string::npos, "meta.json missing pedestal12");
    CHECK(meta_text.find("nan") == std::string::npos && meta_text.find("NaN") == std::string::npos,
          "meta.json must never contain unquoted NaN");

    // Verify AppendJoinAttemptLedger records both clean and non-clean outcomes
    CHECK(AppendJoinAttemptLedger(tmp_root.string(), bundle, &shot, sd1.filename().string(), ameta, err),
          "AppendJoinAttemptLedger clean failed: " + err);
    JoinedShotBundle missed_bundle{};
    missed_bundle.outcome = JoinOutcome::kCameraTimeoutReported;
    missed_bundle.generation = 3;
    missed_bundle.event_key = "s4660:q8:g3";
    missed_bundle.reason = "CAM1 hardware timeout";
    CHECK(AppendJoinAttemptLedger(tmp_root.string(), missed_bundle, nullptr, "", ameta, err),
          "AppendJoinAttemptLedger non-clean failed: " + err);
    {
        std::ifstream lfs(tmp_root / "attempts.jsonl");
        std::string line1, line2;
        CHECK(std::getline(lfs, line1) && std::getline(lfs, line2), "attempts.jsonl must have 2 lines");
        for (const auto* line : {&line1, &line2}) {
            CHECK(line->find("\"ready_gate\":\"mat_mark_bypass\"") != std::string::npos &&
                  line->find("\"require_ready_ball\":false") != std::string::npos,
                  "Both clean and failed attempts must record the effective ready policy");
        }
        CHECK(line1.find("\"outcome\":\"JOINED_CLEAN\"") != std::string::npos &&
              line1.find("\"live_applied_beam_duty_pct\":15") != std::string::npos &&
              line1.find("\"admissible\":true") != std::string::npos,
              "Line 1 must record JOINED_CLEAN");
        CHECK(line2.find("\"outcome\":\"CAMERA_TIMEOUT_REPORTED\"") != std::string::npos &&
              line2.find("\"beam_duty_pct\":10") != std::string::npos &&
              line2.find("\"live_applied_beam_duty_pct\":null") != std::string::npos &&
              line2.find("\"admissible\":null") != std::string::npos &&
              line2.find("\"shot_dir\":null") != std::string::npos,
              "Line 2 must record non-clean CAMERA_TIMEOUT_REPORTED in denominator");
    }

    // 23b-neg. Truncated kRaw12P RawFrame must fail cleanly without buffer over-read
    JoinedShotBundle trunc_bundle{};
    trunc_bundle.event_key = "s99:q1:g1";
    RawFrame trunc_raw{};
    trunc_raw.valid = true;
    trunc_raw.format = CapturePixelFormat::kRaw12P;
    trunc_raw.width = kMira220Width;
    trunc_raw.height = kMira220Height;
    trunc_raw.bytes_per_line = 2400u;
    trunc_raw.data.assign(1024u, 0u);  // Deliberately truncated (< 3,360,000 B)
    trunc_bundle.cam0_frame = trunc_raw;
    std::string trunc_dir, trunc_err;
    CHECK(!ArchiveJoinedShotBundle(tmp_root.string(), trunc_bundle, {}, {}, shot, ameta, trunc_dir, trunc_err),
          "Truncated kRaw12P frame must fail archival fail-closed");
    CHECK(trunc_err.find("Truncated") != std::string::npos,
          "Truncated kRaw12P failure must report clear truncation error");

    // 23c. BoardV4SessionController invokes archive_shot STRICTLY AFTER publish_result,
    //      including on non-admissible hard-negative shots (0 ball detections)!
    std::vector<std::string> call_order;
    bool archived_non_admissible = false;
    FakeBoardClient fboard;
    fboard.live_attested = false;
    BoardV4SessionConfig scfg{};
    scfg.mode = SessionMode::kDry;
    scfg.ready_gate.require_ready_ball = false;
    scfg.joiner_cfg.max_idle_wait_ms = 50;
    scfg.joiner_cfg.join_deadline_ms = 100;
    scfg.shot_analogue_gain = 4;

    BoardV4SessionHooks shooks{};
    shooks.detect_balls = [](CameraRole, const RawFrame&) {
        return std::vector<BallDetection2D>{};  // Hard-negative empty-mat practice swing (0 balls)
    };
    shooks.publish_result = [&](const V2ProcessedShot&, const std::string&) {
        call_order.push_back("publish");
        return true;
    };
    shooks.archive_shot = [&](const JoinedShotBundle& b,
                              const std::vector<BallDetection2D>& d0,
                              const std::vector<BallDetection2D>& d1,
                              const V2ProcessedShot& s,
                              const std::string&) {
        call_order.push_back("archive");
        archived_non_admissible = (!s.admissible && d0.empty() && d1.empty() &&
                                   b.cam0_frame.has_value() && b.cam0_frame->raw12_tight.size() == kTightY12Bytes);
    };

    int non_clean_logged = 0;
    shooks.archive_non_clean_join = [&](const JoinedShotBundle& b) {
        if (b.outcome == JoinOutcome::kCameraTimeoutReported) {
            ++non_clean_logged;
        }
    };

    int64_t aclock = 3000;
    fboard.arm_ack_ns = 2000000000LL;
    bool inject_cam_timeout_next = false;
    fboard.on_arm = [&](bool, uint32_t) {
        if (inject_cam_timeout_next) {
            auto r = MakeCleanReport(fboard.ticket_session, 31u, StrobeMode::kDry, TriggerKind::kDetected);
            r.cam_outcome = CamHandshakeOutcome::kTimeout;
            r.scheduled_pulses = {{0, 0.0, 10.0, false}, {1, 1500.0, 10.0, false}};
            fboard.reports.push_back(r);
            return;
        }
        v4l2->queues["/dev/video8"].push_back(make_padded_y12(30, 232, 232));
        v4l2->queues["/dev/video0"].push_back(make_padded_y12(30, 232, 232));
        auto r = MakeCleanReport(fboard.ticket_session, 30u, StrobeMode::kDry, TriggerKind::kDetected);
        r.scheduled_pulses = {{0, 0.0, 10.0, false}, {1, 1500.0, 10.0, false}};
        fboard.reports.push_back(r);
    };
    BoardV4SessionController actrl(backend, fboard, rig, scfg, shooks, [&]() { aclock += 5; return aclock; });
    CHECK(actrl.Start(err), "Archive controller Start failed: " + err);
    auto astep = actrl.StepOnce();
    CHECK(astep.shot_processed && call_order.size() == 2 &&
          call_order[0] == "publish" && call_order[1] == "archive",
          "archive_shot must run strictly AFTER publish_result");
    CHECK(archived_non_admissible,
          "Non-admissible hard-negative kJoinedClean shots must still be archived with retained RAW12");

    // Next attempt hits CAM_TIMEOUT after mandatory mat_mark_bypass DRY cooldown (>= 2000 ms) ->
    // archive_non_clean_join MUST be called so denominator stays exact!
    aclock += 2500;
    inject_cam_timeout_next = true;
    auto astep2 = actrl.StepOnce();
    CHECK(!astep2.shot_processed && non_clean_logged == 1,
          "Non-clean join outcome must invoke archive_non_clean_join for denominator ledger");
    actrl.Stop();
    backend.Close();
    fs::remove_all(tmp_root, rm_ec);
}

// ---------------------------------------------------------------------------
// 24. Phase B: Beam Duty (2..25%), Opt-In Idle Sleep (5% DRY) & Safe Wake
// ---------------------------------------------------------------------------
void TestPhaseBBeamDutyIdleSleepAndWake() {
    // 24a. Session config JSON parsing + CR-12 hard <= 25% clamp + P12 defaults + sup_status exit parsing.
    {
        BoardV4SessionConfig defaults{};
        CHECK(!defaults.wake_live_prompt_ui_only, "Default wake_live_prompt_ui_only must be false (P12 auto-rearm)");
        CHECK(std::abs(defaults.target_amps - 9.0) < 1e-9, "Default target_amps must be 9.0 A");

        BoardV4SessionConfig parsed{};
        const std::string cfg_json = R"({
            "gs_config": {
                "board_v4": {
                    "session": {
                        "mode": "dry",
                        "require_ready_ball": false,
                        "beam_duty_pct": 15,
                        "target_a": 8.5,
                        "idle_sleep_sec": 240,
                        "standby_beam_duty_pct": 5,
                        "wake_live_prompt_ui_only": true
                    }
                }
            }
        })";
        CHECK(LoadBoardV4SessionConfigFromJson(cfg_json, parsed), "Failed to parse Phase B session JSON");
        CHECK(parsed.beam_duty_pct == 15, "Expected beam_duty_pct=15");
        CHECK(std::abs(parsed.target_amps - 8.5) < 1e-9, "Expected target_amps=8.5");
        CHECK(parsed.idle_sleep_sec == 240, "Expected idle_sleep_sec=240");
        CHECK(parsed.standby_beam_duty_pct == 5, "Expected standby_beam_duty_pct=5");
        CHECK(parsed.wake_live_prompt_ui_only, "Expected explicit wake_live_prompt_ui_only=true");

        BoardV4SessionConfig clamped{};
        CHECK(LoadBoardV4SessionConfigFromJson(
            R"({"gs_config":{"board_v4":{"session":{"beam_duty_pct":45,"standby_beam_duty_pct":1}}}})",
            clamped), "Failed to parse out-of-range Phase B duty JSON");
        CHECK(clamped.beam_duty_pct == 25, "beam_duty_pct > 25 must clamp to CR-12 25% cap");
        CHECK(clamped.standby_beam_duty_pct == 2, "standby_beam_duty_pct < 2 must clamp to 2% floor");

        BoardStatusSnapshot st_idle{};
        const std::string st_json = R"({
            "ok": true,
            "data": {
                "reachable": true,
                "stale": false,
                "transport_epoch": 3,
                "fault_code": 0,
                "shot_armed": false,
                "sup_status": {"strobe_live_exit": 4, "shot_disarm_reason": 6}
            }
        })";
        CHECK(ParseBoardStatusResponseJson(st_json, st_idle), "ParseBoardStatusResponseJson failed for sup_status");
        CHECK(st_idle.strobe_live_exit == uint8_t{4}, "Expected strobe_live_exit=4 (STROBE_LIVE_EXIT_IDLE)");
        CHECK(st_idle.shot_disarm_reason == uint8_t{6}, "Expected shot_disarm_reason=6 (ARMED_HOLD_LOST)");
    }

    auto make_rig = []() {
        StereoRigCalibration rig{};
        rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0; rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {-0.18, 0.0, 0.0};
        rig.world_registered = true;
        return rig;
    };

    // 24b. DRY mode: 5-min idle -> 5% DRY sleep -> club-wave wake resumes DRY at 15% with 0 published shots.
    {
        auto v4l2 = std::make_unique<FakeV4L2Ops>();
        auto* v4l2_raw = v4l2.get();
        V4L2Mira220Backend backend(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "Phase B DRY commission failed: " + err);
        backend.SetShotAnalogueGain(1);

        FakeBoardClient board;
        board.fw_version_str = "1.73";
        StereoRigCalibration rig = make_rig();
        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kDry;
        cfg.ready_gate.require_ready_ball = false;
        cfg.beam_duty_pct = 15;
        cfg.idle_sleep_sec = 300;
        cfg.standby_beam_duty_pct = 5;
        cfg.joiner_cfg.max_idle_wait_ms = 20;
        cfg.joiner_cfg.heartbeat_interval_ms = 50;
        cfg.joiner_cfg.poll_step_ms = 5;

        int64_t now_ms = 1000;
        int published_count = 0;
        std::vector<std::string> power_events;
        BoardV4SessionHooks hooks{};
        hooks.publish_result = [&](const V2ProcessedShot&, const std::string&) {
            ++published_count;
            return true;
        };
        hooks.on_power_event = [&](const std::string& ev, const std::string&) {
            power_events.push_back(ev);
        };

        v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));

        bool inject_wake_on_sleep_arm = false;
        board.on_arm = [&](bool live, uint32_t gen) {
            if (inject_wake_on_sleep_arm && !live) {
                const int64_t ts = board.arm_ack_ns + 5000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(10u + gen, ts, CapturePixelFormat::kGrey8));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(10u + gen, ts + 100000LL, CapturePixelFormat::kGrey8));
                auto r = MakeCleanReport(board.ticket_session, 100u + gen, StrobeMode::kDry, TriggerKind::kDetected);
                r.scheduled_pulses = {{0, 0.0, 10.0, false}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            }
        };

        BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() {
            now_ms += 10;
            return now_ms;
        });
        CHECK(ctrl.Start(err), "Phase B DRY Start failed: " + err);
        CHECK(board.beam_duty_pct == 15, "DRY Start must apply configured 15% beam duty");

        // Step 1: Arm DRY at 15% and expire idle slice before 300 s -> stays kArmed.
        auto s1 = ctrl.StepOnce();
        CHECK(s1.armed_this_step && s1.state == SessionState::kArmed, "Step 1 must stay kArmed");
        CHECK(board.last_arm_beam_duty_pct == 15 && !board.last_arm_live, "Active DRY arm must use 15% duty");

        // Advance past 300 s idle -> Step 2 disarms and enters kSleepingWake.
        now_ms += 305000;
        auto s2 = ctrl.StepOnce();
        CHECK(s2.entered_sleep_this_step && s2.state == SessionState::kSleepingWake,
              "After 300 s idle, session must enter kSleepingWake");
        CHECK(!ctrl.IsJoinerArmed(), "Joiner must be disarmed cleanly upon entering kSleepingWake");
        CHECK(!power_events.empty() && power_events.back() == "enter_sleep", "enter_sleep event expected");

        // Step 3: Arms DRY at 5% standby duty and receives club-wave wake trigger -> 0 shots published, resumes kArmed!
        inject_wake_on_sleep_arm = true;
        auto s3 = ctrl.StepOnce();
        CHECK(s3.woke_from_sleep_this_step && !s3.wake_needs_live_rearm, "DRY wake must resume cleanly");
        CHECK(s3.state == SessionState::kArmed, "DRY wake must return to kArmed");
        CHECK(board.last_arm_beam_duty_pct == 5 && !board.last_arm_live, "Sleep arm must be 5% DRY");
        CHECK(board.beam_duty_pct == 15, "Active 15% beam duty must be restored after DRY wake");
        CHECK(ctrl.ShotsProcessed() == 0 && published_count == 0,
              "Optical wake gesture must NEVER process or publish a golf shot");
        CHECK(power_events.back() == "wake_dry_resumed", "wake_dry_resumed power event expected");
        ctrl.Stop();
        backend.Close();
    }

    // 24c. LIVE mode (prompt_ui_only=true): 5-min idle -> DisarmLiveForSleep -> 5% DRY sleep ->
    // club-wave wake enters kStandby + WakeNeedsLiveRearm=true with ZERO surprise live arms!
    {
        auto v4l2 = std::make_unique<FakeV4L2Ops>();
        auto* v4l2_raw = v4l2.get();
        V4L2Mira220Backend backend(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "Phase B LIVE commission failed: " + err);
        backend.SetShotAnalogueGain(1);

        FakeBoardClient board;
        board.fw_version_str = "1.73";
        StereoRigCalibration rig = make_rig();
        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kLive;
        cfg.ready_gate.require_ready_ball = false;
        cfg.beam_duty_pct = 20;
        cfg.idle_sleep_sec = 300;
        cfg.standby_beam_duty_pct = 5;
        cfg.wake_live_prompt_ui_only = true;
        cfg.joiner_cfg.max_idle_wait_ms = 20;
        cfg.joiner_cfg.heartbeat_interval_ms = 50;
        cfg.joiner_cfg.poll_step_ms = 5;

        int64_t now_ms = 1000;
        int published_count = 0;
        int live_arm_count = 0;
        std::vector<std::string> power_events;
        BoardV4SessionHooks hooks{};
        hooks.publish_result = [&](const V2ProcessedShot&, const std::string&) {
            ++published_count;
            return true;
        };
        hooks.on_power_event = [&](const std::string& ev, const std::string&) {
            power_events.push_back(ev);
        };

        v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));

        bool inject_wake_on_sleep_arm = false;
        board.on_arm = [&](bool live, uint32_t gen) {
            if (live) ++live_arm_count;
            if (inject_wake_on_sleep_arm && !live) {
                const int64_t ts = board.arm_ack_ns + 5000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(20u + gen, ts, CapturePixelFormat::kGrey8));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(20u + gen, ts + 100000LL, CapturePixelFormat::kGrey8));
                auto r = MakeCleanReport(board.ticket_session, 200u + gen, StrobeMode::kDry, TriggerKind::kDetected);
                r.scheduled_pulses = {{0, 0.0, 10.0, false}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            }
        };

        BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() {
            now_ms += 10;
            return now_ms;
        });
        CHECK(ctrl.Start(err), "Phase B LIVE Start failed: " + err);

        // Step 1: Arm LIVE cleanly.
        auto s1 = ctrl.StepOnce();
        CHECK(s1.armed_this_step && live_arm_count == 1, "Initial LIVE arm expected");

        // Advance past 300 s idle -> MUST invoke DisarmLiveForSleep (strobe live off!).
        now_ms += 305000;
        auto s2 = ctrl.StepOnce();
        CHECK(s2.entered_sleep_this_step && s2.state == SessionState::kSleepingWake,
              "LIVE session must enter kSleepingWake after 300 s idle");
        CHECK(board.disarm_live_for_sleep_calls == 1 && !board.live_attested,
              "Entering sleep from LIVE must call DisarmLiveForSleep (strobe live off)");

        // Step 3: Sleep arms DRY at 5%, receives wake trigger -> enters kStandby + WakeNeedsLiveRearm!
        inject_wake_on_sleep_arm = true;
        auto s3 = ctrl.StepOnce();
        CHECK(s3.woke_from_sleep_this_step && s3.wake_needs_live_rearm,
              "LIVE wake under prompt_ui_only must flag wake_needs_live_rearm");
        CHECK(s3.state == SessionState::kStandby && ctrl.WakeNeedsLiveRearm(),
              "LIVE wake under prompt_ui_only must park in kStandby");
        CHECK(live_arm_count == 1, "LIVE wake must NEVER auto-issue a surprise LIVE arm");
        CHECK(board.last_arm_beam_duty_pct == 5 && !board.last_arm_live, "Sleep arm must stay 5% DRY");
        CHECK(ctrl.ShotsProcessed() == 0 && published_count == 0,
              "LIVE wake gesture must NEVER publish a shot");
        CHECK(power_events.back() == "wake_live_needs_rearm", "wake_live_needs_rearm power event expected");
        ctrl.Stop();
        backend.Close();
    }

    // 24d. P12 Wave-to-Wake LIVE auto-rearm (default wake_live_prompt_ui_only=false):
    // idle -> DisarmLiveForSleep -> 5% DRY sleep -> club-wave wake -> wake_rearming ->
    // RearmLiveFromSleep(target_amps, active_duty) -> wake_live_resumed -> kArmed with 0 wake-shot publish!
    {
        auto v4l2 = std::make_unique<FakeV4L2Ops>();
        auto* v4l2_raw = v4l2.get();
        V4L2Mira220Backend backend(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "P12 auto-rearm commission failed: " + err);
        backend.SetShotAnalogueGain(1);

        FakeBoardClient board;
        board.fw_version_str = "1.85";
        StereoRigCalibration rig = make_rig();
        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kLive;
        cfg.ready_gate.require_ready_ball = false;
        cfg.beam_duty_pct = 20;
        cfg.target_amps = 8.5;
        cfg.idle_sleep_sec = 120;
        cfg.standby_beam_duty_pct = 5;
        cfg.wake_live_prompt_ui_only = false;
        cfg.joiner_cfg.max_idle_wait_ms = 20;
        cfg.joiner_cfg.heartbeat_interval_ms = 50;
        cfg.joiner_cfg.poll_step_ms = 5;

        int64_t now_ms = 1000;
        int published_count = 0;
        int live_arm_count = 0;
        std::vector<std::string> power_events;
        BoardV4SessionHooks hooks{};
        hooks.publish_result = [&](const V2ProcessedShot&, const std::string&) {
            ++published_count;
            return true;
        };
        hooks.on_power_event = [&](const std::string& ev, const std::string&) {
            power_events.push_back(ev);
        };

        v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));

        bool inject_wake_on_sleep_arm = false;
        board.on_arm = [&](bool live, uint32_t gen) {
            if (live) ++live_arm_count;
            if (inject_wake_on_sleep_arm && !live) {
                const int64_t ts = board.arm_ack_ns + 5000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(30u + gen, ts, CapturePixelFormat::kGrey8));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(30u + gen, ts + 100000LL, CapturePixelFormat::kGrey8));
                auto r = MakeCleanReport(board.ticket_session, 300u + gen, StrobeMode::kDry, TriggerKind::kDetected);
                r.scheduled_pulses = {{0, 0.0, 10.0, false}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            }
        };

        BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() {
            now_ms += 10;
            return now_ms;
        });
        CHECK(ctrl.Start(err), "P12 auto-rearm Start failed: " + err);
        CHECK(ctrl.StepOnce().armed_this_step && live_arm_count == 1, "Initial LIVE arm expected");

        now_ms += 125000;
        auto s_sleep = ctrl.StepOnce();
        CHECK(s_sleep.entered_sleep_this_step && s_sleep.state == SessionState::kSleepingWake,
              "LIVE session must enter kSleepingWake after 120 s idle");

        inject_wake_on_sleep_arm = true;
        auto s_wake = ctrl.StepOnce();
        CHECK(s_wake.woke_from_sleep_this_step && !s_wake.wake_needs_live_rearm,
              "Auto-rearm wake must succeed without wake_needs_live_rearm");
        CHECK(s_wake.state == SessionState::kArmed && !ctrl.WakeNeedsLiveRearm(),
              "Auto-rearm wake must return cleanly to kArmed");
        CHECK(board.rearm_live_from_sleep_calls == 1, "Expected exactly 1 RearmLiveFromSleep call");
        CHECK(std::abs(board.last_rearm_target_amps - 8.5) < 1e-9 && board.last_rearm_beam_duty_pct == 20,
              "RearmLiveFromSleep must receive configured target_amps=8.5 and beam_duty_pct=20");
        CHECK(live_arm_count == 1, "Wake wave itself must NOT fire or arm a LIVE flash");
        CHECK(ctrl.ShotsProcessed() == 0 && published_count == 0,
              "Wake gesture must NEVER process or publish a golf shot");
        CHECK(power_events.size() >= 3 &&
              power_events[power_events.size() - 2] == "wake_rearming" &&
              power_events.back() == "wake_live_resumed",
              "Expected wake_rearming followed by wake_live_resumed power events");

        // Next step arms LIVE automatically after warm re-arm!
        inject_wake_on_sleep_arm = false;
        auto s_rearmed = ctrl.StepOnce();
        CHECK(s_rearmed.armed_this_step && live_arm_count == 2 && board.last_arm_live,
              "Following step after wake_live_resumed must arm LIVE cleanly");
        ctrl.Stop();
        backend.Close();
    }

    // 24e. Check failures and Stop racing a clean DRY join or its blocking heartbeat.
    enum class WakeFailure { kCal, kDisarm, kStop, kTestTrigger };
    for (auto failure : {WakeFailure::kCal, WakeFailure::kDisarm, WakeFailure::kStop, WakeFailure::kTestTrigger}) {
        auto v4l2 = std::make_unique<FakeV4L2Ops>();
        auto* v4l2_raw = v4l2.get();
        V4L2Mira220Backend backend(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "P12 fallback commission failed: " + err);
        backend.SetShotAnalogueGain(1);

        FakeBoardClient board;
        board.fw_version_str = "1.85";
        board.rearm_live_succeeds = false;
        board.rearm_live_fail_err = "CAL_FAILED: open load";
        StereoRigCalibration rig = make_rig();
        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kLive;
        cfg.ready_gate.require_ready_ball = false;
        cfg.beam_duty_pct = 20;
        cfg.idle_sleep_sec = 60;
        cfg.standby_beam_duty_pct = 5;
        cfg.wake_live_prompt_ui_only = false;
        cfg.joiner_cfg.max_idle_wait_ms = 20;
        cfg.joiner_cfg.heartbeat_interval_ms = 50;
        cfg.joiner_cfg.poll_step_ms = 5;

        int64_t now_ms = 1000;
        int published_count = 0;
        std::vector<std::string> power_events;
        bool stopped = false;
        BoardV4SessionHooks hooks{};
        hooks.should_stop = [&]() { return stopped; };
        hooks.publish_result = [&](const V2ProcessedShot&, const std::string&) {
            ++published_count;
            return true;
        };
        hooks.on_power_event = [&](const std::string& ev, const std::string&) {
            power_events.push_back(ev);
            if (failure == WakeFailure::kStop && ev == "wake_rearming") stopped = true;
        };

        v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        bool inject_wake = false;
        board.on_arm = [&](bool live, uint32_t gen) {
            if (inject_wake && !live) {
                const int64_t ts = board.arm_ack_ns + 5000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(40u + gen, ts, CapturePixelFormat::kGrey8));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(40u + gen, ts + 100000LL, CapturePixelFormat::kGrey8));
                auto r = MakeCleanReport(board.ticket_session, 400u + gen, StrobeMode::kDry,
                                         failure == WakeFailure::kTestTrigger ? TriggerKind::kTest : TriggerKind::kDetected);
                r.scheduled_pulses = {{0, 0.0, 10.0, false}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            }
        };

        BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() {
            now_ms += 10;
            return now_ms;
        });
        CHECK(ctrl.Start(err), "P12 fallback Start failed: " + err);
        CHECK(ctrl.StepOnce().armed_this_step, "Initial LIVE arm expected");

        now_ms += 65000;
        CHECK(ctrl.StepOnce().entered_sleep_this_step, "Expected sleep entry");

        inject_wake = true;
        board.disarm_succeeds = failure != WakeFailure::kDisarm;
        auto s_fail = ctrl.StepOnce();
        CHECK(ctrl.ShotsProcessed() == 0 && published_count == 0, "Failed wake must never publish a shot");
        if (failure != WakeFailure::kCal) {
            CHECK(board.rearm_live_from_sleep_calls == 0, "No LIVE RPC on stop, test trigger or failed DRY teardown");
            if (failure == WakeFailure::kDisarm) {
                CHECK(s_fail.wake_needs_live_rearm && s_fail.state == SessionState::kStandby &&
                      power_events.back() == "wake_live_needs_rearm", "Unverified DRY teardown requires intervention");
            }
            board.disarm_succeeds = true;
            ctrl.Stop();
            backend.Close();
            continue;
        }
        CHECK(s_fail.woke_from_sleep_this_step && s_fail.wake_needs_live_rearm,
              "Failed auto-rearm must raise wake_needs_live_rearm");
        CHECK(s_fail.state == SessionState::kStandby && ctrl.WakeNeedsLiveRearm(),
              "Failed auto-rearm must park safely in kStandby");
        CHECK(board.rearm_live_from_sleep_calls == 1, "Expected 1 failed RearmLiveFromSleep attempt");
        CHECK(power_events.size() >= 3 &&
              power_events[power_events.size() - 2] == "wake_rearming" &&
              power_events.back() == "wake_live_needs_rearm",
              "Failed wake must emit wake_rearming then wake_live_needs_rearm");
        ctrl.Stop();
        backend.Close();
    }

    // 24f. Non-clean join kBoardDisarmedWithoutFrames (outcome=8) when FW drops LIVE on
    // STROBE_LIVE_EXIT_IDLE (4) or ARMED_HOLD_LOST (6) transitions cleanly into kSleepingWake!
    for (int variant = 0; variant < 2; ++variant) {
        auto v4l2 = std::make_unique<FakeV4L2Ops>();
        V4L2Mira220Backend backend(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "FW idle fallback commission failed: " + err);
        backend.SetShotAnalogueGain(1);

        FakeBoardClient board;
        board.fw_version_str = "1.84";
        StereoRigCalibration rig = make_rig();
        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kLive;
        cfg.ready_gate.require_ready_ball = false;
        cfg.beam_duty_pct = 25;
        cfg.idle_sleep_sec = 240;
        cfg.standby_beam_duty_pct = 5;
        cfg.joiner_cfg.max_idle_wait_ms = 200;
        cfg.joiner_cfg.join_deadline_ms = 30;
        cfg.joiner_cfg.heartbeat_interval_ms = 15;
        cfg.joiner_cfg.poll_step_ms = 5;

        int64_t now_ms = 1000;
        std::vector<std::string> power_events;
        BoardV4SessionHooks hooks{};
        hooks.on_power_event = [&](const std::string& ev, const std::string&) {
            power_events.push_back(ev);
        };

        // Simulate FW 300 s dead-man timer dropping LIVE silently after arm: mcu_armed -> false,
        // fault_code=0, strobe_live_exit=4 (or shot_disarm_reason=6), zero frames & zero report.
        int polls_after_arm = 0;
        board.on_arm = [&](bool, uint32_t) {
            polls_after_arm = 0;
        };
        board.on_status = [&]() {
            if (board.arm_calls > 0 && ++polls_after_arm >= 2) {
                board.mcu_armed = false;
                board.live_attested = false;
                if (variant == 0) {
                    board.strobe_live_exit = uint8_t{4};  // STROBE_LIVE_EXIT_IDLE
                } else {
                    board.shot_disarm_reason = uint8_t{6};  // SHOT_DISARM_ARMED_HOLD_LOST
                }
            }
        };

        BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() {
            now_ms += 10;
            return now_ms;
        });
        CHECK(ctrl.Start(err), "FW idle fallback Start failed: " + err);
        auto r_drop = ctrl.StepOnce();
        CHECK(r_drop.join_outcome == JoinOutcome::kBoardDisarmedWithoutFrames,
              "Expected kBoardDisarmedWithoutFrames (outcome=8) on silent FW idle drop");
        CHECK(r_drop.entered_sleep_this_step && r_drop.state == SessionState::kSleepingWake,
              "FW STROBE_LIVE_EXIT_IDLE / ARMED_HOLD_LOST drop must transition cleanly into kSleepingWake");
        CHECK(board.disarm_live_for_sleep_calls == 1,
              "FW idle fallback must call DisarmLiveForSleep before entering sleep");
        CHECK(!power_events.empty() && power_events.back() == "enter_sleep",
              "FW idle fallback must emit enter_sleep power event");
        ctrl.Stop();
        backend.Close();
    }
}

void TestPhase2ClusterAReplayAmbiguityBounceRollAndVelRef() {
    auto make_rig = []() {
        StereoRigCalibration rig{};
        rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.18, 0.0};  // Vertical Board v4 camera offset (orthogonal to horizontal ball travel)
        rig.world_registered = true;
        return rig;
    };
    const StereoRigCalibration rig = make_rig();

    // Helper: project world point into CAM0 & CAM1 native pixel coords with physical apparent radius
    auto project_stereo = [&](const Vec3d& pw, double radius_override_px = -1.0) {
        const Mat3d R_cam0_from_w = MatTranspose(rig.R_world_from_cam0);
        const Vec3d dw0 = {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]};
        const Vec3d pc0 = MatMulVec(R_cam0_from_w, dw0);
        const Vec3d pc1 = {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        constexpr double kBallRadiusM = 0.021335;
        const double r0 = (radius_override_px > 0.0) ? radius_override_px : (rig.cam0.fx * kBallRadiusM / pc0[2]);
        const double r1 = (radius_override_px > 0.0) ? radius_override_px : (rig.cam1.fx * kBallRadiusM / pc1[2]);
        BallDetection2D d0{}, d1{};
        d0.cx_px = uv0[0]; d0.cy_px = uv0[1]; d0.radius_px = r0; d0.confidence = 0.9f;
        d1.cx_px = uv1[0]; d1.cy_px = uv1[1]; d1.radius_px = r1; d1.confidence = 0.9f;
        return std::make_pair(d0, d1);
    };

    // --- 1. Finding 09: Strict RFC-8259 meta.json + rig.json + fail-closed ResolveReplayInputs ---
    {
        PhysicalCameraWitness w0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness w1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        BoardV4CalibrationLoadStatus cal_st{};
        cal_st.cam0_loaded = true;
        cal_st.cam1_loaded = true;
        cal_st.stereo_world_loaded = true;
        cal_st.cam0_holdout_rms_px = 0.25;
        cal_st.cam1_holdout_rms_px = 0.25;
        cal_st.stereo_holdout_rms_px = 0.25;
        cal_st.stereo_world_3d_rms_mm = 0.6;
        const std::string rig_json = SerializeRigCalibrationJson(rig, w0, w1, cal_st);
        const std::string rig_sha = ComputeSha256Hex(rig_json.data(), rig_json.size());

        StereoRigCalibration parsed_rig{};
        std::string actual_sha, err;
        CHECK(LoadRigCalibrationSnapshotJson(rig_json, rig_sha, parsed_rig, actual_sha, err),
              "LoadRigCalibrationSnapshotJson failed on valid payload: " + err);
        CHECK(actual_sha == rig_sha && parsed_rig.world_registered && parsed_rig.cam0.validated,
              "Parsed rig fields mismatch");
        CHECK(!LoadRigCalibrationSnapshotJson(rig_json, std::string(64, '0'), parsed_rig, actual_sha, err),
              "LoadRigCalibrationSnapshotJson MUST fail closed on SHA-256 mismatch");

        JoinedShotBundle b{};
        b.event_key = "s7:q3:g9";
        b.outcome = JoinOutcome::kJoinedClean;
        b.generation = 9;
        b.trigger_kind = TriggerKind::kDetected;
        b.strobe_mode = StrobeMode::kLive;
        b.publish_eligible = true;
        BoardShotReport rpt{};
        rpt.mcu_session = 7;
        rpt.shot_seq = 3;
        rpt.host_generation = 9;
        rpt.trigger_kind = TriggerKind::kDetected;
        rpt.strobe_mode = StrobeMode::kLive;
        rpt.cam_outcome = CamHandshakeOutcome::kDone;
        rpt.completion_state = BurstCompletionState::kComplete;
        rpt.adc_sat_samples = uint16_t{65535};
        rpt.scheduled_pulses = {{0, 0.0, 20.0, true}, {1, 1500.0, 20.0, true}, {2, 3700.0, 20.0, true}};
        b.report = rpt;

        V2ProcessedShot shot{};
        shot.event_key = b.event_key;
        shot.admissible = true;
        shot.publish_eligible = true;
        shot.reconstruction_mode = ReconstructionMode::kStereo;
        shot.trajectory_model = TrajectoryModel::kAirborneBallistic;
        shot.matched_stereo_points = 3;
        shot.validity = {true, true, true, true};
        shot.speed_mps = 48.0;
        shot.vla_deg = 12.5;
        shot.hla_deg = -1.2;
        shot.back_spin_rpm = 3100;
        shot.side_spin_rpm = -250;
        shot.rifle_spin_rpm = 420;
        shot.total_spin_rpm = 3138.3;
        shot.effective_2d_spin_rpm = 3110.1;
        shot.first_observed_pulse_slot = uint8_t{0};
        shot.first_observed_midpoint_us = 10.0;
        shot.observed_span_us = 3700.0;
        shot.p0_world_m = Vec3d{0.01, 0.02, 0.05};
        shot.reason = "STEREO_SOLVED";

        DatasetArchiveMetadata ameta{};
        ameta.tag = "phase2_test";
        ameta.captured_utc = "2026-12-12T00:00:00Z";
        ameta.shot_analogue_gain = 4;
        ameta.flight_dir_horiz_world = Vec3d{-1.0, 0.0, 0.0};
        ameta.enable_c4 = true;
        ameta.rig_file = "../rigs/rig_abc.json";
        ameta.rig_sha256 = rig_sha;
        ameta.input_source = "raw12";
        ameta.yolo_model_sha256 = std::string(64, 'a');
        ameta.spin_model_sha256 = std::string(64, 'b');
        ameta.session_id = "sess-09";

        DatasetArchiveFileRefs frefs{"cam0.raw12", "cam1.raw12", "cam0_grey8.pgm", "cam1_grey8.pgm", {}};
        const std::string meta_json = SerializeDatasetShotMetaJson(b, {}, {}, shot, frefs, ameta);
        ReplayShotMetadata parsed_meta{};
        CHECK(ParseDatasetShotMetaJson(meta_json, parsed_meta, err),
              "ParseDatasetShotMetaJson failed: " + err);
        CHECK(parsed_meta.bundle.report.has_value() && parsed_meta.bundle.report->adc_sat_samples == 65535u,
              "Full 16-bit adc_sat_samples=65535 must round-trip cleanly");
        CHECK(parsed_meta.flight_dir_horiz_world.has_value() && (*parsed_meta.flight_dir_horiz_world)[0] == -1.0,
              "Left-handed flight_dir_horiz_world must round-trip cleanly");
        CHECK(parsed_meta.enable_c4.has_value() && *parsed_meta.enable_c4,
              "enable_c4 must round-trip cleanly");
        CHECK(parsed_meta.input_source == "raw12" && parsed_meta.session_id == "sess-09",
              "input_source/session_id must round-trip cleanly");
        CHECK(parsed_meta.legacy_missing_fields.empty(), "Full modern meta.json must have 0 legacy_missing_fields");

        // Boundary 16-bit adc_sat_samples checks ({256, 1119} valid; 65536 rejected)
        std::string meta_256 = meta_json;
        const size_t sat_pos = meta_256.find("65535");
        CHECK(sat_pos != std::string::npos, "Expected 65535 token");
        meta_256.replace(sat_pos, 5, "1119");
        CHECK(ParseDatasetShotMetaJson(meta_256, parsed_meta, err) &&
              parsed_meta.bundle.report->adc_sat_samples == 1119u,
              "adc_sat_samples=1119 must parse cleanly");
        std::string meta_oob = meta_json;
        meta_oob.replace(meta_oob.find("65535"), 5, "65536");
        CHECK(!ParseDatasetShotMetaJson(meta_oob, parsed_meta, err),
              "adc_sat_samples=65536 MUST fail closed");

        // Legacy stripped JSON reports legacy_missing_fields explicitly
        ReplayShotMetadata legacy_meta{};
        CHECK(ParseDatasetShotMetaJson(R"({"event_key":"legacy_1","join":{"strobe_mode":"LIVE","trigger_kind":"DETECTED"}})",
                                       legacy_meta, err),
              "Minimal legacy meta.json should still parse with explicit missing list");
        CHECK(!legacy_meta.legacy_missing_fields.empty(), "Legacy JSON must report missing provenance fields");

        // Fail-closed ResolveReplayInputs when --use-raw12 requested but .raw12 files are absent
        const auto tmp_dir = std::filesystem::temp_directory_path() / "pitrac_cA_resolve_test";
        std::filesystem::remove_all(tmp_dir);
        std::filesystem::create_directories(tmp_dir);
        {
            std::ofstream ofs0(tmp_dir / "cam0_grey8.pgm", std::ios::binary);
            ofs0 << "P5\n2 2\n255\n\0\0\0\0";
        }
        ReplayShotMetadata dir_meta{};
        dir_meta.cam0_present = true;
        dir_meta.cam0_grey8_file = "cam0_grey8.pgm";
        dir_meta.cam0_raw12_file = "cam0.raw12";
        ReplayOverrideOptions raw_req{};
        raw_req.use_raw12 = true;
        ReplayResolvedInputs resolved{};
        CHECK(!ResolveReplayInputs(tmp_dir.string(), dir_meta, raw_req, resolved, err),
              "ResolveReplayInputs MUST fail closed when --use-raw12 is requested and .raw12 is missing");
        ReplayOverrideOptions grey_ok{};
        grey_ok.flight_dir_override = Vec3d{-1.0, 0.0, 0.0};
        grey_ok.enable_c4_override = true;
        CHECK(ResolveReplayInputs(tmp_dir.string(), dir_meta, grey_ok, resolved, err) &&
              resolved.input_source == "grey8" && resolved.enable_c4 && resolved.override_notes.size() >= 2,
              "ResolveReplayInputs must resolve grey8 and log explicit CLI overrides");
        std::filesystem::remove_all(tmp_dir);
    }

    // --- 2. Finding 17: Noise-aware pulse ambiguity & physical ball radius stereo gate ---
    {
        std::vector<ScheduledPulse> pulses = {
            {0, 0.0,    20.0, true},
            {1, 1500.0, 20.0, true},
            {2, 2400.0, 20.0, true},
            {3, 4800.0, 20.0, true},
        };
        const Vec3d p0 = {0.0, 0.0, 0.05};
        const Vec3d v0 = {42.0, 1.0, 9.0};
        auto pt_at = [&](double t_us) -> Vec3d {
            const double t = t_us * 1e-6;
            return {p0[0] + v0[0] * t, p0[1] + v0[1] * t, p0[2] + v0[2] * t - 0.5 * 9.80665 * t * t};
        };
        // Clean observation of slots (0, 2, 3) resolves uniquely
        const std::vector<Vec3d> clean_obs = {
            pt_at(pulses[0].NominalMidpointUs()),
            pt_at(pulses[2].NominalMidpointUs()),
            pt_at(pulses[3].NominalMidpointUs()),
        };
        auto res_clean = MatchPulsesPhysical3D(clean_obs, pulses);
        CHECK(res_clean.status == PulseMatchStatus::kMatchedExact && res_clean.kinematics_valid,
              "Clean (0,2,3) pulse match must pass");
        CHECK(res_clean.second_best_distinct_rms_mm.has_value() && !res_clean.competing_candidates.empty(),
              "Competing pulse candidate provenance expected");

        // Perturbed observation where both (0,1,3) and (0,2,3) land inside <= 1.5 mm noise floor
        // (e.g. ~0.48 mm vs ~1.12 mm), so MatchPulsesPhysical3D MUST fail closed as kAmbiguousTiming!
        std::vector<ScheduledPulse> close_pulses = {
            {0, 0.0,    20.0, true},
            {1, 1500.0, 20.0, true},
            {2, 1590.0, 20.0, true},
            {3, 4800.0, 20.0, true},
        };
        const std::vector<Vec3d> ambig_obs = {
            pt_at(close_pulses[0].NominalMidpointUs()),
            pt_at(1535.0),  // 25 us past slot 1 mid (1510), 65 us before slot 2 mid (1600)
            pt_at(close_pulses[3].NominalMidpointUs()),
        };
        auto res_amb = MatchPulsesPhysical3D(ambig_obs, close_pulses);
        CHECK(res_amb.status == PulseMatchStatus::kAmbiguousTiming && !res_amb.kinematics_valid,
              "Competing hypotheses inside noise floor/margin MUST fail closed as kAmbiguousTiming");

        // Physical ball radius gate in ProcessJoinedShotBundle rejects ghost/tiny static distractor
        JoinedShotBundle gb{};
        gb.event_key = "s1:q1:ghost";
        gb.outcome = JoinOutcome::kJoinedClean;
        gb.publish_eligible = true;
        gb.trigger_kind = TriggerKind::kDetected;
        gb.strobe_mode = StrobeMode::kLive;
        BoardShotReport gr{};
        gr.trigger_kind = TriggerKind::kDetected;
        gr.strobe_mode = StrobeMode::kLive;
        gr.cam_outcome = CamHandshakeOutcome::kDone;
        gr.completion_state = BurstCompletionState::kComplete;
        gr.scheduled_pulses = {{0, 0.0, 20.0, true}, {1, 1400.0, 20.0, true}, {2, 3500.0, 20.0, true}};
        gb.report = gr;

        std::vector<BallDetection2D> det0, det1;
        for (size_t k = 0; k < 3; ++k) {
            auto pr = project_stereo(pt_at(gr.scheduled_pulses[k].NominalMidpointUs()));
            det0.push_back(pr.first);
            det1.push_back(pr.second);
        }
        // Inject a tiny epipolar-coincident static ghost (radius=10 px vs physical ~72 px)
        auto ghost = project_stereo({0.35, 0.0, 0.05}, 10.0);
        det0.push_back(ghost.first);
        det1.push_back(ghost.second);
        V2ShotPipelineConfig gcfg{};
        const V2ProcessedShot gshot = ProcessJoinedShotBundle(gb, rig, det0, det1, gcfg);
        CHECK(gshot.admissible && gshot.matched_stereo_points == 3u,
              "Physical ball radius gate must drop tiny ghost without spoiling 3 true balls");
    }

    // --- 3. Finding 02: Mat rolling putt vs low airborne flight, F5 bounce vs -VLA airborne ---
    {
        // 3a. Mat rolling putt on [0, 5, 35, 65] ms (gravity drop ~ 20.7 mm): VLA withheld, speed+HLA kept
        std::vector<ScheduledPulse> putt_pulses = {
            {0, 0.0,     20.0, true},
            {1, 5000.0,  20.0, true},
            {2, 35000.0, 20.0, true},
            {3, 65000.0, 20.0, true},
        };
        std::vector<Vec3d> roll_obs;
        for (const auto& p : putt_pulses) {
            const double t = p.NominalMidpointUs() * 1e-6;
            roll_obs.push_back({0.0 + 2.0 * t, -0.05 * t, 0.021335});  // pure horizontal mat roll!
        }
        auto res_roll = MatchPulsesPhysical3D(roll_obs, putt_pulses);
        CHECK(res_roll.kinematics_valid && res_roll.trajectory_model == TrajectoryModel::kMatRolling,
              "Linear-Z mat roll over 65 ms MUST classify as TrajectoryModel::kMatRolling");
        CHECK(!res_roll.vla_supported, "Rolling putt MUST withhold VLA");
        CHECK_NEAR(res_roll.speed_mps, std::hypot(2.0, 0.05), 0.02, "Rolling putt horizontal speed expected");

        // Option 1A: 4-point live stereo MAT_ROLLING putt (n >= 4, gravity_drop >= 4 mm,
        // z_rms_linear <= 1.0 mm, speed in (0.2, 8.0] m/s) publishes with vla=0.0!
        JoinedShotBundle rb{};
        rb.event_key = "s1:q2:roll";
        rb.outcome = JoinOutcome::kJoinedClean;
        rb.publish_eligible = true;
        rb.trigger_kind = TriggerKind::kDetected;
        rb.strobe_mode = StrobeMode::kLive;
        BoardShotReport rr{};
        rr.trigger_kind = TriggerKind::kDetected;
        rr.strobe_mode = StrobeMode::kLive;
        rr.cam_outcome = CamHandshakeOutcome::kDone;
        rr.completion_state = BurstCompletionState::kComplete;
        rr.scheduled_pulses = putt_pulses;
        rb.report = rr;
        std::vector<BallDetection2D> rd0, rd1;
        for (const auto& pt : roll_obs) {
            auto pr = project_stereo(pt);
            rd0.push_back(pr.first);
            rd1.push_back(pr.second);
        }
        const V2ProcessedShot rshot = ProcessJoinedShotBundle(rb, rig, rd0, rd1);
        CHECK(rshot.admissible && rshot.publish_eligible &&
              rshot.trajectory_model == TrajectoryModel::kMatRolling &&
              rshot.validity.speed && rshot.validity.hla && rshot.validity.vla &&
              rshot.vla_deg.has_value() && *rshot.vla_deg == 0.0 &&
              rshot.reason == "MAT_ROLLING_PUTT_SOLVED",
              "Verified 4-pt live stereo rolling putt must publish with vla=0.0 under Option 1A");

        // 3b. Genuine +2.0 deg low airborne chip over [65, 95, 145] ms stays kAirborneBallistic!
        std::vector<ScheduledPulse> air_pulses = {
            {0, 65000.0,  20.0, true},
            {1, 95000.0,  20.0, true},
            {2, 145000.0, 20.0, true},
        };
        const double air_spd = 15.0;
        const double vla_2 = 2.0 * 3.14159265358979323846 / 180.0;
        const double vx_a = air_spd * std::cos(vla_2);
        const double vz_a = air_spd * std::sin(vla_2);
        std::vector<Vec3d> air_obs;
        for (const auto& p : air_pulses) {
            const double t = (p.NominalMidpointUs() - air_pulses[0].NominalMidpointUs()) * 1e-6;
            air_obs.push_back({vx_a * t, 0.0, 0.03 + vz_a * t - 0.5 * 9.80665 * t * t});
        }
        auto res_air = MatchPulsesPhysical3D(air_obs, air_pulses);
        CHECK(res_air.kinematics_valid && res_air.trajectory_model == TrajectoryModel::kAirborneBallistic &&
              res_air.vla_supported,
              "Low +2 deg airborne chip MUST remain kAirborneBallistic");

        // 3c. F5 interior upward bounce (vz: -3.0 -> +2.15 m/s) rejects fail-closed as kNonBallisticBounce!
        std::vector<ScheduledPulse> b_pulses = {
            {0, 0.0,    20.0, true},
            {1, 2000.0, 20.0, true},
            {2, 4000.0, 20.0, true},
            {3, 6000.0, 20.0, true},
        };
        auto z_bounce_at = [](double t_s) -> double {
            const double tb = 0.003;
            const double z0 = 0.030;
            const double vz0 = -3.0;
            const double dvz = 5.15;  // -3.0 -> +2.15 m/s upward impulse!
            return z0 + vz0 * t_s - 0.5 * 9.80665 * t_s * t_s + ((t_s > tb) ? dvz * (t_s - tb) : 0.0);
        };
        std::vector<Vec3d> bounce_obs;
        for (const auto& p : b_pulses) {
            const double t = p.NominalMidpointUs() * 1e-6;
            bounce_obs.push_back({30.0 * t, 0.0, z_bounce_at(t)});
        }
        auto res_bounce = MatchPulsesPhysical3D(bounce_obs, b_pulses);
        CHECK(!res_bounce.kinematics_valid &&
              res_bounce.status == PulseMatchStatus::kNonBallisticBounce &&
              res_bounce.trajectory_model == TrajectoryModel::kBounceOrImpulse,
              "Interior upward bounce MUST fail closed as kNonBallisticBounce");

        // Smooth downward -3 deg airborne ballistic arc stays valid
        std::vector<Vec3d> neg_vla_obs;
        const double vla_neg = -3.0 * 3.14159265358979323846 / 180.0;
        for (const auto& p : b_pulses) {
            const double t = p.NominalMidpointUs() * 1e-6;
            neg_vla_obs.push_back({30.0 * std::cos(vla_neg) * t, 0.0,
                                   0.05 + 30.0 * std::sin(vla_neg) * t - 0.5 * 9.80665 * t * t});
        }
        auto res_neg = MatchPulsesPhysical3D(neg_vla_obs, b_pulses);
        CHECK(res_neg.kinematics_valid && res_neg.trajectory_model == TrajectoryModel::kAirborneBallistic,
              "Smooth negative-VLA airborne trajectory must stay kAirborneBallistic");
    }

    // --- 4. Finding 21: FIRST_OBSERVED_PULSE_MIDPOINT velocity reference ---
    {
        std::vector<ScheduledPulse> pulses = {
            {0, 0.0,    20.0, true},
            {1, 1400.0, 20.0, true},
            {2, 3500.0, 20.0, true},
            {3, 6200.0, 20.0, true},
        };
        std::vector<Vec3d> obs;
        for (size_t idx : {1u, 2u, 3u}) {
            const double t = (pulses[idx].NominalMidpointUs() - pulses[1].NominalMidpointUs()) * 1e-6;
            obs.push_back({0.02 + 50.0 * t, 0.0, 0.05 + 10.0 * t - 0.5 * 9.80665 * t * t});
        }
        auto res = MatchPulsesPhysical3D(obs, pulses);
        CHECK(res.status == PulseMatchStatus::kMatchedExact, "Expected exact match starting at slot 1");
        CHECK(res.velocity_reference == "FIRST_OBSERVED_PULSE_MIDPOINT", "Unexpected velocity_reference string");
        CHECK(res.first_observed_pulse_slot.has_value() && *res.first_observed_pulse_slot == 1u,
              "first_observed_pulse_slot must equal 1");
        CHECK(res.first_observed_midpoint_us.has_value() &&
              std::abs(*res.first_observed_midpoint_us - 1410.0) < 1e-6,
              "first_observed_midpoint_us must equal 1410.0");
        CHECK_NEAR(res.observed_span_us, pulses[3].NominalMidpointUs() - pulses[1].NominalMidpointUs(), 1e-6,
                   "observed_span_us mismatch");

        // Uniform shift tie must omit first_observed_pulse_slot & first_observed_midpoint_us!
        std::vector<ScheduledPulse> unif = {
            {0, 0.0, 10.0, true}, {1, 1000.0, 10.0, true}, {2, 2000.0, 10.0, true}, {3, 3000.0, 10.0, true}
        };
        std::vector<Vec3d> uobs;
        for (int k = 0; k < 3; ++k) {
            const double t = k * 0.001;
            uobs.push_back({40.0 * t, 0.0, 0.05 + 8.0 * t - 0.5 * 9.80665 * t * t});
        }
        PulseMatchConfig ccfg{};
        ccfg.max_interior_skips = 0;
        auto res_u = MatchPulsesPhysical3D(uobs, unif, ccfg);
        CHECK(res_u.status == PulseMatchStatus::kMatchedRelativeOnly &&
              !res_u.first_observed_pulse_slot.has_value() &&
              !res_u.first_observed_midpoint_us.has_value(),
              "kMatchedRelativeOnly must leave first_observed_pulse_slot and midpoint nullopt");

        V2ProcessedShot ps{};
        ps.event_key = "s1:q1:velref";
        ps.velocity_reference = res_u.velocity_reference;
        ps.observed_span_us = res_u.observed_span_us;
        const std::string j = SerializeShotResultJson(ps);
        CHECK(j.find("\"velocity_reference\":\"FIRST_OBSERVED_PULSE_MIDPOINT\"") != std::string::npos &&
              j.find("\"first_observed_pulse_slot\":null") != std::string::npos &&
              j.find("\"first_observed_midpoint_us\":null") != std::string::npos,
              "Serialized JSON must expose null slot/midpoint for kMatchedRelativeOnly");
    }
}

void TestPhase2ClusterBSpinRefinerAndStalePublish() {
    auto make_rig = []() {
        StereoRigCalibration rig{};
        rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.18, 0.0};
        rig.world_registered = true;
        return rig;
    };
    const StereoRigCalibration rig = make_rig();
    const Mat3d R_cam0_from_w = MatTranspose(rig.R_world_from_cam0);
    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));

    auto to_cam0 = [&](const Vec3d& pw) -> Vec3d {
        return MatMulVec(R_cam0_from_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
    };
    auto to_cam1 = [&](const Vec3d& pc0) -> Vec3d {
        return {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
    };
    auto proj_pair = [&](const Vec3d& pw) {
        const Vec3d pc0 = to_cam0(pw);
        const Vec3d pc1 = to_cam1(pc0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        constexpr double kBallR = 0.021335;
        BallDetection2D d0{}, d1{};
        d0.cx_px = uv0[0]; d0.cy_px = uv0[1]; d0.radius_px = rig.cam0.fx * kBallR / pc0[2]; d0.confidence = 0.92f;
        d1.cx_px = uv1[0]; d1.cy_px = uv1[1]; d1.radius_px = rig.cam1.fx * kBallR / pc1[2]; d1.confidence = 0.92f;
        return std::make_pair(d0, d1);
    };

    // --- 1. Finding 11: SO(3) invariance & RPM finite/range bounds ---
    {
        const Mat3d I = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        CHECK(IsValidProperRotationMatrix(I), "Identity must pass SO(3) check");
        const Mat3d refl = {{{1, 0, 0}, {0, -1, 0}, {0, 0, 1}}};
        CHECK(!IsValidProperRotationMatrix(refl), "det=-1 reflection MUST be rejected");
        const Mat3d non_ortho = {{{2, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        CHECK(!IsValidProperRotationMatrix(non_ortho), "Scaled non-orthogonal matrix MUST be rejected");
        Mat3d nan_m = I;
        nan_m[1][2] = std::numeric_limits<double>::quiet_NaN();
        CHECK(!IsValidProperRotationMatrix(nan_m), "NaN matrix MUST be rejected");

        SameCameraSpinInput in{};
        in.role_1 = CameraRole::kCam0;
        in.role_2 = CameraRole::kCam0;
        in.R_world_from_camera = rig.R_world_from_cam0;
        in.ball_pos_cam_1_m = {0.0, 0.0, 0.70};
        in.ball_pos_cam_2_m = {0.05, 0.0, 0.70};
        in.dt_sec = 0.002;
        in.R_mid = refl;
        CHECK(!EstimateSameCameraSpin(in).valid, "EstimateSameCameraSpin MUST reject improper rotation R_mid");

        in.R_mid = RodriguesExp({0.0, 0.5, 0.0});
        in.dt_sec = 5e-5;  // 50 us + 0.5 rad -> ~95,493 RPM (> 50,000 RPM bound)
        CHECK(!EstimateSameCameraSpin(in).valid, "Extreme > 50,000 RPM output MUST be rejected");
    }

    // --- 2. Finding 03: Single-interval aliasing (>= 3.512 ms) & multi-interval unwrap ---
    {
        CHECK(!IsSingleIntervalSpinAliased(0.0020), "2.0 ms must NOT be marked aliased");
        CHECK(IsSingleIntervalSpinAliased(0.0040), "4.0 ms >= 3.512 ms MUST be marked aliased");

        // 2a. Only one usable interval at 4.0 ms -> withheld fail-closed as WITHHELD_SPIN_ALIASED
        std::vector<ScheduledPulse> p2 = {{0, 0.0, 20.0, true}, {1, 4000.0, 20.0, true}};
        JoinedShotBundle b2{};
        b2.event_key = "s1:q1:alias2";
        b2.outcome = JoinOutcome::kJoinedClean;
        b2.trigger_kind = TriggerKind::kDetected;
        b2.strobe_mode = StrobeMode::kLive;
        b2.publish_eligible = true;
        BoardShotReport r2{};
        r2.trigger_kind = TriggerKind::kDetected; r2.strobe_mode = StrobeMode::kLive;
        r2.cam_outcome = CamHandshakeOutcome::kDone; r2.completion_state = BurstCompletionState::kComplete;
        r2.scheduled_pulses = p2;
        b2.report = r2;
        std::vector<BallDetection2D> d0, d1;
        for (const auto& p : p2) {
            const double t = p.NominalMidpointUs() * 1e-6;
            auto pr = proj_pair({45.0 * t, 0.0, 0.05 + 9.0 * t - 0.5 * 9.80665 * t * t});
            d0.push_back(pr.first); d1.push_back(pr.second);
        }
        // 2000 RPM over 4.0 ms is 48 deg (<= 65 deg), yet collides with -13,000 RPM (-312 deg == +48 deg)!
        const Mat3d R_w = RodriguesExp({0.0, -(2000.0 * 2.0 * kPi / 60.0) * 0.004, 0.0});
        SameCameraSpinPredictFn spin_2 = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            SpinPredictionOutput sp{};
            sp.ok = true; sp.match_score = 0.90f;
            const Vec3d pA = to_cam0({0.0, 0.0, 0.05});
            const Vec3d pB = to_cam0({0.18, 0.0, 0.086});
            const Mat3d R_wm = (role == CameraRole::kCam0)
                ? MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(pA, pB))
                : MatMul(R_wc1, BuildCameraFromMidSpinBasis(to_cam1(pA), to_cam1(pB)));
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
            return sp;
        };
        const V2ProcessedShot sa = ProcessJoinedShotBundle(b2, rig, d0, d1, {}, spin_2);
        CHECK(sa.admissible && !sa.validity.spin && sa.spin_source == "WITHHELD_SPIN_ALIASED",
              "Single 4.0 ms aliased interval MUST withhold spin: " + sa.spin_source);
        CHECK(!sa.spin_rejection_reasons.empty() &&
              sa.spin_rejection_reasons.front() == "SINGLE_INTERVAL_SPIN_ALIASED",
              "Expected SINGLE_INTERVAL_SPIN_ALIASED rejection reason");

        // 2b. Two unequal aliased intervals (4.5 ms and 6.5 ms) at TRUE 12,000 RPM (wraps 324 -> -36 deg on 4.5 ms!)
        //     Pass-1 peaks alone do not prove a lock. Only Tier 2 may publish the unwrap.
        std::vector<ScheduledPulse> p3 = {{0, 0.0, 20.0, true}, {1, 4500.0, 20.0, true}, {2, 11000.0, 20.0, true}};
        JoinedShotBundle b3 = b2;
        b3.event_key = "s1:q2:unwrap3";
        b3.report->scheduled_pulses = p3;
        std::vector<Vec3d> wpts;
        std::vector<BallDetection2D> ud0, ud1;
        for (const auto& p : p3) {
            const double t = p.NominalMidpointUs() * 1e-6;
            Vec3d pw{40.0 * t, 0.0, 0.05 + 9.0 * t - 0.5 * 9.80665 * t * t};
            wpts.push_back(pw);
            auto pr = proj_pair(pw);
            ud0.push_back(pr.first); ud1.push_back(pr.second);
        }
        const double omega_12k = 12000.0 * (2.0 * kPi / 60.0);
        // Right-of-target is -Y -> +12,000 RPM pure backspin around -Y!
        auto unwrap_cb = [&](CameraRole role, const BallDetection2D& det1, const BallDetection2D&,
                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const bool is_first_pair = (std::abs(det1.cx_px - ud0[0].cx_px) < 5.0 ||
                                        std::abs(det1.cx_px - ud1[0].cx_px) < 5.0);
            const size_t idxA = is_first_pair ? 0u : 1u;
            const size_t idxB = idxA + 1u;
            const double dt = (p3[idxB].NominalMidpointUs() - p3[idxA].NominalMidpointUs()) * 1e-6;
            const Mat3d R_wt = RodriguesExp({0.0, -omega_12k * dt, 0.0});
            const Vec3d pA = to_cam0(wpts[idxA]);
            const Vec3d pB = to_cam0(wpts[idxB]);
            const Mat3d R_wm = (role == CameraRole::kCam0)
                ? MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(pA, pB))
                : MatMul(R_wc1, BuildCameraFromMidSpinBasis(to_cam1(pA), to_cam1(pB)));
            SpinPredictionOutput sp{};
            sp.ok = true; sp.match_score = 0.91f;
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_wt), R_wm);
            return sp;
        };
        const auto no_surface = ProcessJoinedShotBundle(b3, rig, ud0, ud1, {}, unwrap_cb);
        CHECK(!no_surface.validity.spin && no_surface.spin_source == "WITHHELD_SPIN_ALIASED",
              "Pass-1 unwrap must not bypass the Tier-2 surface score and margin gates");
        V2SpinExtraCallbacks measured{};
        measured.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                           const Vec3d& v1, const Vec3d& v2, const std::vector<Mat3d>& candidates) {
            const auto& dets = role == CameraRole::kCam0 ? ud0 : ud1;
            const Mat3d expected = unwrap_cb(role, a, b, v1, v2).R_mid;
            std::vector<float> scores(candidates.size(), 0.2f);
            if (a.cx_px == dets.front().cx_px && b.cx_px == dets.back().cx_px) return scores;
            for (size_t i = 0; i < candidates.size(); ++i) {
                if (So3GeodesicAngleDeg(candidates[i], expected) < 1.0) scores[i] = 0.91f;
            }
            return scores;
        };
        const auto su = ProcessJoinedShotBundle(b3, rig, ud0, ud1, {}, unwrap_cb, {}, nullptr, measured);
        CHECK(su.validity.spin && su.spin_source == "TIER2_JOINT_OMEGA_UNWRAPPED" &&
              su.back_spin_rpm.has_value() && std::abs(*su.back_spin_rpm - 12000) <= 50,
              "Unequal aliased intervals (4.5 & 6.5 ms) must unwrap 12,000 RPM cleanly");
    }

    // --- 3. Finding 04 + 10 + F8: 3D stereo agreement (incl. rifle) & measured velocity projection ---
    {
        std::vector<ScheduledPulse> pulses = {
            {0, 0.0, 20.0, true}, {1, 1500.0, 20.0, true}, {2, 3700.0, 20.0, true}
        };
        // Off-axis HLA = +15 deg shot!
        const double hla = 15.0 * kPi / 180.0;
        const double vla = 12.0 * kPi / 180.0;
        const double spd = 50.0;
        const Vec3d v0 = {spd * std::cos(vla) * std::cos(hla),
                          -spd * std::cos(vla) * std::sin(hla),
                          spd * std::sin(vla)};
        const Vec3d vh = VecNormalize({v0[0], v0[1], 0.0});
        const Vec3d vr = VecNormalize(VecCross(vh, Vec3d{0.0, 0.0, 1.0}));  // right of flight

        JoinedShotBundle sb{};
        sb.event_key = "s1:q3:f04f10";
        sb.outcome = JoinOutcome::kJoinedClean;
        sb.trigger_kind = TriggerKind::kDetected;
        sb.strobe_mode = StrobeMode::kLive;
        sb.publish_eligible = true;
        BoardShotReport sr{};
        sr.trigger_kind = TriggerKind::kDetected; sr.strobe_mode = StrobeMode::kLive;
        sr.cam_outcome = CamHandshakeOutcome::kDone; sr.completion_state = BurstCompletionState::kComplete;
        sr.scheduled_pulses = pulses;
        sb.report = sr;

        std::vector<Vec3d> wpts;
        std::vector<BallDetection2D> sd0, sd1;
        for (const auto& p : pulses) {
            const double t = p.NominalMidpointUs() * 1e-6;
            Vec3d pw{v0[0] * t, v0[1] * t, 0.05 + v0[2] * t - 0.5 * 9.80665 * t * t};
            wpts.push_back(pw);
            auto pr = proj_pair(pw);
            sd0.push_back(pr.first); sd1.push_back(pr.second);
        }

        // True spin along flight frame: 3000 RPM backspin + 1500 RPM rifle spin!
        const double w_back = 3000.0 * (2.0 * kPi / 60.0);
        const double w_rifle = 1500.0 * (2.0 * kPi / 60.0);
        const Vec3d omega_true = {w_back * vr[0] + w_rifle * vh[0], w_back * vr[1] + w_rifle * vh[1], 0.0};
        const Vec3d omega_wrong_rifle = {w_back * vr[0] - w_rifle * vh[0], w_back * vr[1] - w_rifle * vh[1], 0.0};

        // 3a. Finding 10+F8: both cameras agree on true off-axis spin -> zero rifle->backspin leak!
        auto agreed_cb = [&](CameraRole role, const BallDetection2D& dA, const BallDetection2D&,
                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t idxA = (std::abs(dA.cx_px - sd0[0].cx_px) < 5.0 ||
                                 std::abs(dA.cx_px - sd1[0].cx_px) < 5.0) ? 0u : 1u;
            const size_t idxB = idxA + 1u;
            const double dt = (pulses[idxB].NominalMidpointUs() - pulses[idxA].NominalMidpointUs()) * 1e-6;
            const Mat3d R_w = RodriguesExp({omega_true[0] * dt, omega_true[1] * dt, omega_true[2] * dt});
            const Vec3d pA = to_cam0(wpts[idxA]);
            const Vec3d pB = to_cam0(wpts[idxB]);
            const Mat3d R_wm = (role == CameraRole::kCam0)
                ? MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(pA, pB))
                : MatMul(R_wc1, BuildCameraFromMidSpinBasis(to_cam1(pA), to_cam1(pB)));
            SpinPredictionOutput sp{};
            sp.ok = true; sp.match_score = 0.90f;
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
            return sp;
        };
        const V2ProcessedShot sf10 = ProcessJoinedShotBundle(sb, rig, sd0, sd1, {}, agreed_cb);
        CHECK(sf10.validity.spin && sf10.spin_projection_basis == "MEASURED_HORIZONTAL_VELOCITY",
              "Expected MEASURED_HORIZONTAL_VELOCITY projection basis");
        CHECK(sf10.spin_source == "PASS1_STEREO_AGREED" &&
              sf10.back_spin_rpm.has_value() && std::abs(*sf10.back_spin_rpm - 3000) <= 15 &&
              sf10.rifle_spin_rpm.has_value() && std::abs(*sf10.rifle_spin_rpm - 1500) <= 15 &&
              sf10.total_spin_rpm.has_value() && sf10.effective_2d_spin_rpm.has_value() &&
              *sf10.total_spin_rpm > *sf10.effective_2d_spin_rpm + 200.0 &&
              sf10.omega_world_rad_s.has_value(),
              "Finding 10+F8: expected un-leaked back/rifle/3D-total spin and omega_world_rad_s");
        const std::string j10 = SerializeShotResultJson(sf10);
        CHECK(j10.find("\"rifle_spin\":1500") != std::string::npos &&
              j10.find("\"omega_world_rad_s\":[") != std::string::npos &&
              j10.find("\"spin_projection_basis\":\"MEASURED_HORIZONTAL_VELOCITY\"") != std::string::npos,
              "Serialized JSON missing Finding 10/F8 fields");

        // 3b. Finding 04: Pass-1 CAM0 vs CAM1 pure rifle-spin disagreement (3000 RPM diff!)
        //     where back/side match -> MUST fail closed as WITHHELD_STEREO_DISAGREEMENT!
        auto rifle_disagree_cb = [&](CameraRole role, const BallDetection2D& dA, const BallDetection2D&,
                                     const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t idxA = (std::abs(dA.cx_px - sd0[0].cx_px) < 5.0 ||
                                 std::abs(dA.cx_px - sd1[0].cx_px) < 5.0) ? 0u : 1u;
            const size_t idxB = idxA + 1u;
            const double dt = (pulses[idxB].NominalMidpointUs() - pulses[idxA].NominalMidpointUs()) * 1e-6;
            const Vec3d om = (role == CameraRole::kCam0) ? omega_true : omega_wrong_rifle;
            const Mat3d R_w = RodriguesExp({om[0] * dt, om[1] * dt, om[2] * dt});
            const Vec3d pA = to_cam0(wpts[idxA]);
            const Vec3d pB = to_cam0(wpts[idxB]);
            const Mat3d R_wm = (role == CameraRole::kCam0)
                ? MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(pA, pB))
                : MatMul(R_wc1, BuildCameraFromMidSpinBasis(to_cam1(pA), to_cam1(pB)));
            SpinPredictionOutput sp{};
            sp.ok = true; sp.match_score = (role == CameraRole::kCam0) ? 0.92f : 0.85f;
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
            return sp;
        };
        V2SpinExtraCallbacks trace{};
        bool saw_rifle_conflict = false;
        trace.trace_pair = [&](const char* stage, size_t pair, double dt, std::optional<double> diff, bool conflict) {
            if (std::string(stage) == "STAGE1" && pair == 0 && conflict && diff && *diff > 2800.0) {
                saw_rifle_conflict = std::abs(dt * 1e6 -
                    (pulses[1].NominalMidpointUs() - pulses[0].NominalMidpointUs())) < 0.01;
            }
        };
        const V2ProcessedShot sf04_bad = ProcessJoinedShotBundle(sb, rig, sd0, sd1, {}, rifle_disagree_cb, {}, {}, trace);
        CHECK(saw_rifle_conflict, "Replay must report the disagreeing matched pair, delta in seconds and 3D RPM");
        CHECK(!sf04_bad.validity.spin && sf04_bad.spin_source == "WITHHELD_STEREO_DISAGREEMENT" &&
              sf04_bad.spin_stereo_diff_3d_rpm.has_value() && *sf04_bad.spin_stereo_diff_3d_rpm > 2800.0,
              "Finding 04: Pass-1 pure rifle-spin disagreement MUST be withheld");

        // 3c. Finding 04: Pair 0 disagrees, but independent Pair 1 single-view CAM0 corroborates omega_true -> resolves!
        auto resolve_cb = [&](CameraRole role, const BallDetection2D& dA, const BallDetection2D&,
                              const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const bool is_pair0 = (std::abs(dA.cx_px - sd0[0].cx_px) < 5.0 ||
                                   std::abs(dA.cx_px - sd1[0].cx_px) < 5.0);
            SpinPredictionOutput sp{};
            if (!is_pair0 && role == CameraRole::kCam1) {
                sp.ok = false;
                return sp;
            }
            const size_t idxA = is_pair0 ? 0u : 1u;
            const size_t idxB = idxA + 1u;
            const double dt = (pulses[idxB].NominalMidpointUs() - pulses[idxA].NominalMidpointUs()) * 1e-6;
            const Vec3d om = (is_pair0 && role == CameraRole::kCam1) ? omega_wrong_rifle : omega_true;
            const Mat3d R_w = RodriguesExp({om[0] * dt, om[1] * dt, om[2] * dt});
            const Vec3d pA = to_cam0(wpts[idxA]);
            const Vec3d pB = to_cam0(wpts[idxB]);
            const Mat3d R_wm = (role == CameraRole::kCam0)
                ? MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(pA, pB))
                : MatMul(R_wc1, BuildCameraFromMidSpinBasis(to_cam1(pA), to_cam1(pB)));
            sp.ok = true; sp.match_score = 0.88f;
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
            return sp;
        };
        const V2ProcessedShot sf04_res = ProcessJoinedShotBundle(sb, rig, sd0, sd1, {}, resolve_cb);
        CHECK(sf04_res.validity.spin && sf04_res.spin_source == "PASS1_INTERVAL_RESOLVED",
              "Finding 04: independent second interval corroborating one hypothesis must resolve");
    }

    // --- 4. Finding 18: Close-peak uniqueness at 18 deg (< 22 deg) & zero-competitor fail-closed ---
    {
        const Mat3d R_win = RodriguesExp({0.0, 0.20, 0.0});
        // Competitor at 18 deg away with nearly equal score (0.61 vs 0.65 -> margin 0.04 < 0.08)
        const Mat3d R_comp18 = MatMul(R_win, RodriguesExp({0.0, 0.0, 18.0 * kPi / 180.0}));
        const auto u_zero = EvaluateWidePeakUniqueness({WidePeakCandidate{R_win, 0.85f, false}}, {}, 0.48f, 0.08f, 15.0);
        CHECK(!u_zero.unique_lock && u_zero.distinct_competitors_evaluated == 0,
              "Finding 18: 0 distinct competitors MUST fail closed");

        const auto u_ambig = EvaluateWidePeakUniqueness(
            {WidePeakCandidate{R_win, 0.65f, true}, WidePeakCandidate{R_comp18, 0.61f, false}},
            {}, 0.48f, 0.08f, 15.0);
        CHECK(!u_ambig.unique_lock && u_ambig.winner_from_extra_seed &&
              u_ambig.distinct_competitors_evaluated == 1 && u_ambig.peak_margin < 0.05f,
              "Finding 18: competitor 18 deg away with margin 0.04 MUST fail uniqueness");
    }

    // --- 5. Finding 20: Subpixel refiner provenance, border vs saturated split & translating zero-spin control ---
    {
        RawFrame bright_edge{};
        bright_edge.width = 200; bright_edge.height = 200; bright_edge.bytes_per_line = 200;
        bright_edge.format = CapturePixelFormat::kGrey8; bright_edge.valid = true;
        bright_edge.data.assign(200u * 200u, uint8_t{10});
        for (int y = 0; y < 200; ++y) {
            for (int x = 0; x < 200; ++x) {
                if (std::hypot(x - 100.4, y - 100.3) <= 30.0) {
                    bright_edge.data[static_cast<size_t>(y) * 200u + static_cast<size_t>(x)] = uint8_t{255};
                }
            }
        }
        BallDetection2D init_sat{100.4, 100.3, 30.0, 0.9f};
        const auto ref_sat = RefineBallCircleSubpixel(bright_edge, init_sat);
        CHECK(ref_sat.detection.saturated && !ref_sat.detection.border_clipped &&
              ref_sat.detection.clipped && ref_sat.detection.saturated_fraction > 0.90 &&
              ref_sat.detection.center_uncertainty_px > 0.0,
              "Finding 20: saturated interior ball must set saturated=true, border_clipped=false, clipped=true");

        // Right-edge 1600x1400 -> 736x544 quantization arithmetic check (~1.84 px under scalar vs 0.0 px under realized sx)
        const float scale_scalar = std::min(736.0f / 1600.0f, 544.0f / 1400.0f);  // 544/1400 = 0.38857143
        const int new_w = static_cast<int>(1600.0f * scale_scalar);  // 621 px
        const float sx_real = static_cast<float>(new_w) / 1600.0f;
        const float x_off = (736.0f - static_cast<float>(new_w)) * 0.5f;
        const float lb_x = 1599.0f * sx_real + x_off;
        const float drift_px = std::abs(((lb_x - x_off) / scale_scalar) - 1599.0f);
        CHECK(drift_px > 1.7f && drift_px < 2.0f, "Expected ~1.84 px scalar-scale drift at X=1599 on 1600x1400");
        CHECK(std::abs(((lb_x - x_off) / sx_real) - 1599.0f) < 1e-3f,
              "Realized sx eliminates 1600x1400 right-edge scale drift");
    }

    // --- 6. Finding 14 C++: Stale (> 15000 ms) retry re-serializes with stale_for_sim=true, publish_eligible=false ---
    {
        auto v4l2 = std::make_unique<FakeV4L2Ops>();
        auto* v4l2_raw = v4l2.get();
        V4L2Mira220Backend backend(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "Finding 14 backend commission failed: " + err);
        backend.SetShotAnalogueGain(1);

        FakeBoardClient board;
        board.fw_version_str = "1.73";
        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kLive;
        cfg.session_id = "sess-f14-test";
        cfg.max_sim_publish_age_ms = 15000;
        cfg.ready_gate.require_ready_ball = false;
        cfg.joiner_cfg.max_idle_wait_ms = 20;
        cfg.joiner_cfg.heartbeat_interval_ms = 50;
        cfg.joiner_cfg.poll_step_ms = 5;

        int64_t now_ms = 5000;
        bool fail_first_publish = true;
        std::vector<V2ProcessedShot> published_shots;
        std::vector<std::string> published_jsons;
        BoardV4SessionHooks hooks{};
        hooks.detect_balls = [&](CameraRole role, const RawFrame&) {
            std::vector<BallDetection2D> out;
            for (int k = 0; k < 3; ++k) {
                const double t = (k == 0 ? 0.0 : (k == 1 ? 0.0014 : 0.0036));
                auto pr = proj_pair({45.0 * t, 0.0, 0.05 + 9.0 * t - 0.5 * 9.80665 * t * t});
                out.push_back(role == CameraRole::kCam0 ? pr.first : pr.second);
            }
            return out;
        };
        hooks.publish_result = [&](const V2ProcessedShot& shot, const std::string& json) {
            if (fail_first_publish) {
                fail_first_publish = false;
                return false;
            }
            published_shots.push_back(shot);
            published_jsons.push_back(json);
            return true;
        };

        v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        bool sent_shot = false;
        board.on_arm = [&](bool live, uint32_t gen) {
            if (live && !sent_shot) {
                sent_shot = true;
                const int64_t ts = board.arm_ack_ns + 5000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(10u + gen, ts, CapturePixelFormat::kGrey8));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(10u + gen, ts + 50000LL, CapturePixelFormat::kGrey8));
                auto r = MakeCleanReport(board.ticket_session, 77u, StrobeMode::kLive, TriggerKind::kDetected);
                r.scheduled_pulses = {{0, 0.0, 20.0, true}, {1, 1400.0, 20.0, true}, {2, 3600.0, 20.0, true}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            }
        };

        BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() {
            now_ms += 10;
            return now_ms;
        });
        CHECK(ctrl.Start(err) && ctrl.SessionId() == "sess-f14-test", "Controller Start failed: " + err);
        auto st1 = ctrl.StepOnce();
        CHECK(st1.shot_processed && !st1.shot_published && ctrl.PendingPublishCount() == 1u,
              "Transient failed publish must stay queued in pending_publishes_");

        now_ms += 16000;  // Exceed 15,000 ms age ceiling!
        auto st2 = ctrl.StepOnce();
        (void)st2;
        CHECK(ctrl.PendingPublishCount() == 0u && published_shots.size() == 1u,
              "Retry after clock advance should flush queued shot");
        CHECK(published_shots[0].stale_for_sim && !published_shots[0].publish_eligible &&
              published_shots[0].session_id == "sess-f14-test" && published_shots[0].captured_unix_ms > 0 &&
              published_jsons[0].find("\"stale_for_sim\":true") != std::string::npos &&
              published_jsons[0].find("\"publish_eligible\":false") != std::string::npos,
              "Finding 14: stale queued retry MUST re-serialize with stale_for_sim=true, publish_eligible=false");
        ctrl.Stop();
        backend.Close();
    }
}

void TestPhase2R2BlockersRegression() {
    auto make_rig = []() {
        StereoRigCalibration rig{};
        rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.18, 0.0};
        rig.world_registered = true;
        return rig;
    };
    const StereoRigCalibration rig = make_rig();
    const Mat3d R_cam0_from_w = MatTranspose(rig.R_world_from_cam0);
    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    auto to_cam0 = [&](const Vec3d& pw) -> Vec3d {
        return MatMulVec(R_cam0_from_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
    };
    auto to_cam1 = [&](const Vec3d& pc0) -> Vec3d {
        return {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
    };
    auto proj_pair = [&](const Vec3d& pw) {
        const Vec3d pc0 = to_cam0(pw);
        const Vec3d pc1 = to_cam1(pc0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        constexpr double kBallR = 0.021335;
        BallDetection2D d0{}, d1{};
        d0.cx_px = uv0[0]; d0.cy_px = uv0[1]; d0.radius_px = rig.cam0.fx * kBallR / pc0[2]; d0.confidence = 0.92f;
        d1.cx_px = uv1[0]; d1.cy_px = uv1[1]; d1.radius_px = rig.cam1.fx * kBallR / pc1[2]; d1.confidence = 0.92f;
        return std::make_pair(d0, d1);
    };

    // --- 1. P2-F1: Flat short-span/2-point putts, 6 m/s shallow bounce, and monocular VLA preservation ---
    {
        // 1a. Flat 4 m/s putt at 0, 12, 24 ms, constant Z = 21.335 mm -> VLA MUST be withheld!
        std::vector<ScheduledPulse> p4 = {{0, 0.0, 20.0, true}, {1, 12000.0, 20.0, true}, {2, 24000.0, 20.0, true}};
        std::vector<Vec3d> o4 = {{0.0, 0.0, 0.021335}, {0.048, 0.0, 0.021335}, {0.096, 0.0, 0.021335}};
        auto r4 = MatchPulsesPhysical3D(o4, p4);
        CHECK(r4.kinematics_valid && !r4.vla_supported && r4.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight,
              "P2-F1: 4 m/s putt @ 0/12/24 ms MUST withhold VLA");

        // 1b. Flat 2 m/s putt, 2 observations 55 ms apart -> VLA MUST be withheld!
        std::vector<ScheduledPulse> p2 = {{0, 0.0, 20.0, true}, {1, 55000.0, 20.0, true}};
        std::vector<Vec3d> o2 = {{0.0, 0.0, 0.021335}, {0.110, 0.0, 0.021335}};
        auto r2 = MatchPulsesPhysical3D(o2, p2);
        CHECK(r2.kinematics_valid && !r2.vla_supported && r2.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight,
              "P2-F1: 2 m/s 2-point putt @ 55 ms MUST withhold VLA");

        // 1c. 6 m/s shallow bouncing ball Z = [28.345, 21.335, 26.345, 30.374] mm at 10 ms intervals -> reject bounce!
        std::vector<ScheduledPulse> pb = {
            {0, 0.0, 20.0, true}, {1, 10000.0, 20.0, true}, {2, 20000.0, 20.0, true}, {3, 30000.0, 20.0, true},
        };
        std::vector<Vec3d> ob = {
            {0.0, 0.0, 0.028345}, {0.06, 0.0, 0.021335}, {0.12, 0.0, 0.026345}, {0.18, 0.0, 0.030374},
        };
        auto rb = MatchPulsesPhysical3D(ob, pb);
        CHECK(!rb.kinematics_valid && rb.status == PulseMatchStatus::kNonBallisticBounce &&
              rb.trajectory_model == TrajectoryModel::kBounceOrImpulse,
              "P2-F1: 6 m/s shallow bounce MUST fail closed as kNonBallisticBounce");

        // 1d. Monocular fallback on a rolling putt MUST keep validity.vla == false!
        std::vector<ScheduledPulse> pm_roll = {
            {0, 0.0, 20.0, true}, {1, 5000.0, 20.0, true}, {2, 35000.0, 20.0, true}, {3, 65000.0, 20.0, true},
        };
        JoinedShotBundle jb{};
        jb.event_key = "p2f1:mono-roll";
        jb.outcome = JoinOutcome::kJoinedClean;
        jb.trigger_kind = TriggerKind::kDetected;
        jb.strobe_mode = StrobeMode::kLive;
        BoardShotReport rep{};
        rep.trigger_kind = TriggerKind::kDetected;
        rep.strobe_mode = StrobeMode::kLive;
        rep.cam_outcome = CamHandshakeOutcome::kDone;
        rep.completion_state = BurstCompletionState::kComplete;
        rep.scheduled_pulses = pm_roll;
        jb.report = rep;
        std::vector<BallDetection2D> md0, empty_det1;
        for (const auto& p : pm_roll) {
            const double t = p.NominalMidpointUs() * 1e-6;
            md0.push_back(proj_pair({3.0 * t, 0.0, 0.021335}).first);
        }
        const V2ProcessedShot ms = ProcessJoinedShotBundle(jb, rig, md0, empty_det1);
        CHECK(ms.admissible && ms.reconstruction_mode == ReconstructionMode::kMonoEstimate &&
              !ms.validity.vla && !ms.vla_deg.has_value() && ms.trajectory_model == TrajectoryModel::kMatRolling,
              "P2-F1: Monocular rolling putt MUST preserve withheld VLA");
    }

    // --- 2. P2-F2: Identity/full-turn ambiguity (5ms,10ms) & contradictory stereo unwrap (1k vs 13k RPM) ---
    {
        const Mat3d I = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        SameCameraSpinInput a1{}, a2{};
        a1.role_1 = CameraRole::kCam0; a1.role_2 = CameraRole::kCam0;
        a1.R_world_from_camera = rig.R_world_from_cam0;
        a1.ball_pos_cam_1_m = {0.0, 0.0, 0.70}; a1.ball_pos_cam_2_m = {0.10, 0.0, 0.70};
        a1.dt_sec = 0.005; a1.R_mid = I; a1.quality.match_score = 0.90f;
        a2 = a1;
        a2.dt_sec = 0.010;
        const SpinEstimateResult est_zero = EstimateSameCameraSpin(a1);
        const SpinEstimateResult unwrapped_id = ResolveMultiIntervalSpinWrap(a1, est_zero, a2, est_zero);
        CHECK(!unwrapped_id.valid,
              "P2-F2: Identity (5 ms, 10 ms) full-turn 0 vs 12,000 RPM ambiguity MUST be rejected");

        // Contradictory stereo unwrap: dt1=5.0 ms (both cams 30 deg -> 1,000 RPM),
        // dt2=5.6 ms (CAM0 33.6 deg -> 1,000 RPM, CAM1 76.8 deg -> 13,000 RPM).
        std::vector<ScheduledPulse> pc = {{0, 0.0, 20.0, true}, {1, 5000.0, 20.0, true}, {2, 10600.0, 20.0, true}};
        JoinedShotBundle bc{};
        bc.event_key = "p2f2:contradictory";
        bc.outcome = JoinOutcome::kJoinedClean;
        bc.trigger_kind = TriggerKind::kDetected;
        bc.strobe_mode = StrobeMode::kLive;
        bc.publish_eligible = true;
        BoardShotReport rc{};
        rc.trigger_kind = TriggerKind::kDetected; rc.strobe_mode = StrobeMode::kLive;
        rc.cam_outcome = CamHandshakeOutcome::kDone; rc.completion_state = BurstCompletionState::kComplete;
        rc.scheduled_pulses = pc;
        bc.report = rc;
        std::vector<BallDetection2D> cd0, cd1;
        for (const auto& p : pc) {
            const double t = p.NominalMidpointUs() * 1e-6;
            auto pr = proj_pair({40.0 * t, 0.0, 0.05 + 8.0 * t - 0.5 * 9.80665 * t * t});
            cd0.push_back(pr.first); cd1.push_back(pr.second);
        }
        auto contradict_cb = [&](CameraRole role, const BallDetection2D& det1, const BallDetection2D&,
                                 const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const bool is_first = (std::abs(det1.cx_px - cd0[0].cx_px) < 5.0 ||
                                   std::abs(det1.cx_px - cd1[0].cx_px) < 5.0);
            const size_t idxA = is_first ? 0u : 1u;
            const double dt = (pc[idxA + 1u].NominalMidpointUs() - pc[idxA].NominalMidpointUs()) * 1e-6;
            const double deg = is_first ? 30.0 : (role == CameraRole::kCam0 ? 33.6 : 76.8);
            const Mat3d R_wt = RodriguesExp({0.0, -deg * (kPi / 180.0), 0.0});
            const double t1 = pc[idxA].NominalMidpointUs() * 1e-6;
            const double t2 = t1 + dt;
            const Vec3d p1w{40.0 * t1, 0.0, 0.05 + 8.0 * t1 - 0.5 * 9.80665 * t1 * t1};
            const Vec3d p2w{40.0 * t2, 0.0, 0.05 + 8.0 * t2 - 0.5 * 9.80665 * t2 * t2};
            const Vec3d p1c = (role == CameraRole::kCam0) ? to_cam0(p1w) : to_cam1(to_cam0(p1w));
            const Vec3d p2c = (role == CameraRole::kCam0) ? to_cam0(p2w) : to_cam1(to_cam0(p2w));
            const Mat3d R_wm = (role == CameraRole::kCam0)
                ? MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(p1c, p2c))
                : MatMul(R_wc1, BuildCameraFromMidSpinBasis(p1c, p2c));
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = (role == CameraRole::kCam1 && !is_first) ? 0.98f : 0.90f;
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_wt), R_wm);
            return sp;
        };
        const V2ProcessedShot sc = ProcessJoinedShotBundle(bc, rig, cd0, cd1, {}, contradict_cb);
        CHECK(sc.admissible && sc.publish_eligible && !sc.validity.spin &&
              !sc.back_spin_rpm.has_value() && sc.spin_source == "WITHHELD_STEREO_DISAGREEMENT",
              "P2-F2: Contradictory multi-interval stereo unwrap (1,000 vs 13,000 RPM) MUST withhold spin");
    }

    // --- 3. P2-F3: Standalone raw12 arg check, UNAVAILABLE print, and extended parity comparison ---
    {
        std::string src_out, err_out;
        CHECK(!ValidateStandaloneReplayImageArgs("a.pgm", "b.pgm", true, src_out, err_out),
              "P2-F3: --use-raw12 on .pgm inputs MUST fail closed");
        CHECK(ValidateStandaloneReplayImageArgs("a.raw12", "b.raw12", true, src_out, err_out) && src_out == "raw12",
              "P2-F3: --use-raw12 on .raw12 inputs must resolve raw12");

        V2ProcessedShot rolling{};
        rolling.validity.speed = true;
        rolling.speed_mps = 3.0;
        rolling.validity.vla = false;
        rolling.validity.hla = false;
        const std::string line = FormatReplayKinematicsLine(rolling);
        CHECK(line.find("VLA=UNAVAILABLE") != std::string::npos &&
              line.find("HLA=UNAVAILABLE") != std::string::npos,
              "P2-F3: FormatReplayKinematicsLine MUST print UNAVAILABLE instead of 0.000 deg: " + line);

        V2ProcessedShot a{}, b{};
        a.admissible = true; a.publish_eligible = true;
        a.validity = {true, true, true, true};
        a.velocity_reference = "FIRST_OBSERVED_PULSE_MIDPOINT";
        a.first_observed_pulse_slot = uint8_t{0};
        a.first_observed_midpoint_us = 100.0;
        a.observed_span_us = 2500.0;
        a.speed_mps = 45.0; a.vla_deg = 12.0; a.hla_deg = 1.0;
        a.back_spin_rpm = 2500; a.side_spin_rpm = -100;
        b = a;
        CHECK(CompareReplayParity(a, b), "Identical V2ProcessedShot must pass CompareReplayParity");
        b.first_observed_midpoint_us = 250.0;
        CHECK(!CompareReplayParity(a, b), "Changed first_observed_midpoint_us MUST fail CompareReplayParity");
        b = a; b.observed_span_us = 3100.0;
        CHECK(!CompareReplayParity(a, b), "Changed observed_span_us MUST fail CompareReplayParity");
        b = a; b.validity.vla = false;
        CHECK(!CompareReplayParity(a, b), "Changed metric_validity MUST fail CompareReplayParity");
    }

    // --- 4. P2-F4 C++: Capture age starts BEFORE slow processing & session_start heartbeat emitted ---
    {
        auto v4l2 = std::make_unique<FakeV4L2Ops>();
        auto* v4l2_raw = v4l2.get();
        V4L2Mira220Backend backend(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "P2-F4 backend commission failed: " + err);
        backend.SetShotAnalogueGain(1);

        FakeBoardClient board;
        board.fw_version_str = "1.73";
        BoardV4SessionConfig cfg{};
        cfg.mode = SessionMode::kLive;
        cfg.session_id = "sess-p2f4-age";
        cfg.max_sim_publish_age_ms = 15000;
        cfg.ready_gate.require_ready_ball = false;
        cfg.joiner_cfg.max_idle_wait_ms = 20;
        cfg.joiner_cfg.heartbeat_interval_ms = 50;
        cfg.joiner_cfg.poll_step_ms = 5;

        int64_t now_ms = 5000;
        std::vector<V2ProcessedShot> published_shots;
        std::vector<std::pair<std::string, std::string>> power_events;
        BoardV4SessionHooks hooks{};
        hooks.detect_balls = [&](CameraRole role, const RawFrame&) {
            // Simulate slow ML processing (16 s on cam0) between join and publish!
            if (role == CameraRole::kCam0) now_ms += 16000;
            std::vector<BallDetection2D> out;
            for (int k = 0; k < 3; ++k) {
                const double t = (k == 0 ? 0.0 : (k == 1 ? 0.0014 : 0.0036));
                auto pr = proj_pair({45.0 * t, 0.0, 0.05 + 9.0 * t - 0.5 * 9.80665 * t * t});
                out.push_back(role == CameraRole::kCam0 ? pr.first : pr.second);
            }
            return out;
        };
        hooks.publish_result = [&](const V2ProcessedShot& shot, const std::string&) {
            published_shots.push_back(shot);
            return true;
        };
        hooks.on_power_event = [&](const std::string& ev, const std::string& detail) {
            power_events.emplace_back(ev, detail);
        };

        v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL, CapturePixelFormat::kGrey8));
        bool sent = false;
        board.on_arm = [&](bool live, uint32_t gen) {
            if (live && !sent) {
                sent = true;
                const int64_t ts = board.arm_ack_ns + 5000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(10u + gen, ts, CapturePixelFormat::kGrey8));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(10u + gen, ts + 50000LL, CapturePixelFormat::kGrey8));
                auto r = MakeCleanReport(board.ticket_session, 88u, StrobeMode::kLive, TriggerKind::kDetected);
                r.scheduled_pulses = {{0, 0.0, 20.0, true}, {1, 1400.0, 20.0, true}, {2, 3600.0, 20.0, true}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            }
        };

        BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() {
            now_ms += 10;
            return now_ms;
        });
        CHECK(ctrl.Start(err), "P2-F4 Start failed: " + err);
        CHECK(!power_events.empty() && power_events[0].first == "session_start" &&
              power_events[0].second == "sess-p2f4-age",
              "P2-F4: Start() MUST emit session_start heartbeat with session_id");
        auto st = ctrl.StepOnce();
        CHECK(st.shot_processed && st.shot_published && published_shots.size() == 1u &&
              published_shots[0].stale_for_sim && !published_shots[0].publish_eligible,
              "P2-F4: Capture age > 15 s due to processing latency MUST mark stale_for_sim=true on FIRST publish");
        ctrl.Stop();
        backend.Close();
    }
}

void TestPhase2R3BlockersRegression() {
    auto make_rig = []() {
        StereoRigCalibration rig{};
        rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.18, 0.0};
        rig.world_registered = true;
        return rig;
    };
    const StereoRigCalibration rig = make_rig();
    const Mat3d R_cam0_from_w = MatTranspose(rig.R_world_from_cam0);
    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    auto to_cam0 = [&](const Vec3d& pw) -> Vec3d {
        return MatMulVec(R_cam0_from_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
    };
    auto to_cam1 = [&](const Vec3d& pc0) -> Vec3d {
        return {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
    };
    auto proj_pair = [&](const Vec3d& pw) {
        const Vec3d pc0 = to_cam0(pw);
        const Vec3d pc1 = to_cam1(pc0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        constexpr double kBallR = 0.021335;
        BallDetection2D d0{}, d1{};
        d0.cx_px = uv0[0]; d0.cy_px = uv0[1]; d0.radius_px = rig.cam0.fx * kBallR / pc0[2]; d0.confidence = 0.92f;
        d1.cx_px = uv1[0]; d1.cy_px = uv1[1]; d1.radius_px = rig.cam1.fx * kBallR / pc1[2]; d1.confidence = 0.92f;
        return std::make_pair(d0, d1);
    };

    // --- 1. R2-F1: Sparse 3-observation bounce (obs 0, 2, 4 & 0, 3, 4) MUST fail closed ---
    {
        // Nominal midpoints from the 1.69 5-pulse pattern [0, 54, 114, 210, 268] mm @ 6.0 m/s:
        // [0, 9.0, 19.0, 35.0, 44.667] ms (start = midpoint - 10 us, width = 20 us).
        std::vector<ScheduledPulse> pulses_full = {
            {0, -10.0, 20.0, true},
            {1, 8990.0, 20.0, true},
            {2, 18990.0, 20.0, true},
            {3, 34990.0, 20.0, true},
            {4, 44657.0, 20.0, true},
        };
        std::vector<Vec3d> obs_024 = {
            {0.0, 0.0, 0.0283447},
            {0.114, 0.0, 0.0258878},
            {0.268002, 0.0, 0.0345090},
        };
        auto res_024 = MatchPulsesPhysical3D(obs_024, pulses_full);
        CHECK(!res_024.kinematics_valid && !res_024.vla_supported &&
              res_024.status == PulseMatchStatus::kNonBallisticBounce &&
              res_024.trajectory_model == TrajectoryModel::kBounceOrImpulse,
              "R2-F1: Sparse (0,2,4) shallow bounce MUST be rejected as kNonBallisticBounce");

        // Also test direct sparse 3-pulse schedule [0, 19, 44.667 ms] without skipped slots.
        std::vector<ScheduledPulse> pulses_024 = {pulses_full[0], pulses_full[2], pulses_full[4]};
        auto res_direct = MatchPulsesPhysical3D(obs_024, pulses_024);
        CHECK(!res_direct.kinematics_valid && !res_direct.vla_supported &&
              res_direct.status == PulseMatchStatus::kNonBallisticBounce,
              "R2-F1: Direct 3-obs bounce [0, 19, 44.667 ms] MUST be rejected as kNonBallisticBounce");

        // Ensure a genuine flat 3-obs rolling putt still classifies as kMatRolling (NOT bounce).
        std::vector<ScheduledPulse> pulses_roll = {
            {0, -10.0, 20.0, true}, {1, 29990.0, 20.0, true}, {2, 59990.0, 20.0, true},
        };
        std::vector<Vec3d> obs_roll = {
            {0.0, 0.0, 0.021335}, {0.090, 0.0, 0.021335}, {0.180, 0.0, 0.021335},
        };
        auto res_roll = MatchPulsesPhysical3D(obs_roll, pulses_roll);
        CHECK(res_roll.kinematics_valid && !res_roll.vla_supported &&
              res_roll.trajectory_model == TrajectoryModel::kMatRolling,
              "R2-F1: Flat 3-obs rolling putt must remain kMatRolling");
    }

    // --- 2. R2-F2: Dynamic branch search (k > 3) & symmetric direction verification ---
    {
        const Mat3d I = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        SameCameraSpinInput i5{}, i20{};
        i5.role_1 = CameraRole::kCam0; i5.role_2 = CameraRole::kCam0;
        i5.R_world_from_camera = rig.R_world_from_cam0;
        i5.ball_pos_cam_1_m = {0.0, 0.0, 0.70}; i5.ball_pos_cam_2_m = {0.05, 0.0, 0.70};
        i5.dt_sec = 0.005; i5.R_mid = I; i5.quality.match_score = 0.92f;
        i20 = i5;
        i20.dt_sec = 0.020;
        const SpinEstimateResult est_i5 = EstimateSameCameraSpin(i5);
        const SpinEstimateResult est_i20 = EstimateSameCameraSpin(i20);
        CHECK(!ResolveMultiIntervalSpinWrap(i5, est_i5, i20, est_i20).valid,
              "R2-F2: Identity (5 ms -> 20 ms) must reject 0 vs 12,000 RPM (4 turns)");
        CHECK(!ResolveMultiIntervalSpinWrap(i20, est_i20, i5, est_i5).valid,
              "R2-F2: Identity (20 ms -> 5 ms) MUST also reject 0 vs 12,000 RPM (4 turns)");

        // Reviewer counterexample: 5-pulse pattern at 10.8 m/s retaining slots 0, 1, 4
        // (intervals 5.000 ms and 19.815 ms) at +12,000 RPM -> observed 0 deg and -13.32 deg.
        const double omega_12k = 12000.0 * (2.0 * kPi / 60.0);
        SameCameraSpinInput s5 = i5;
        s5.dt_sec = 0.005000;
        s5.R_mid = I;
        SameCameraSpinInput s19 = i5;
        s19.dt_sec = 0.019815;
        const Mat3d R_wm_s19 = MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(s19.ball_pos_cam_1_m, s19.ball_pos_cam_2_m));
        const Mat3d R_w_s19 = RodriguesExp({0.0, -omega_12k * s19.dt_sec, 0.0});
        s19.R_mid = MatMul(MatMul(MatTranspose(R_wm_s19), R_w_s19), R_wm_s19);
        const SpinEstimateResult est_s5 = EstimateSameCameraSpin(s5);
        const SpinEstimateResult est_s19 = EstimateSameCameraSpin(s19);
        CHECK(!ResolveMultiIntervalSpinWrap(s19, est_s19, s5, est_s5).valid,
              "R2-F2: Reverse order (19.815 ms, -13.32 deg -> 5.000 ms, 0 deg) MUST withhold spin, never accept -112 RPM");

        // Full end-to-end pipeline reproduction with 1.69 pattern @ 10.8 m/s retaining slots 0, 1, 4 (5.000 / 19.815 ms).
        std::vector<ScheduledPulse> p5 = {
            {0, -10.0, 20.0, true},
            {1, 4990.0, 20.0, true},
            {2, 10546.0, 20.0, true},
            {3, 19434.0, 20.0, true},
            {4, 24805.0, 20.0, true},
        };
        JoinedShotBundle bp{};
        bp.event_key = "r2f2:wrap4";
        bp.outcome = JoinOutcome::kJoinedClean;
        bp.trigger_kind = TriggerKind::kDetected;
        bp.strobe_mode = StrobeMode::kLive;
        bp.publish_eligible = true;
        BoardShotReport rp{};
        rp.trigger_kind = TriggerKind::kDetected;
        rp.strobe_mode = StrobeMode::kLive;
        rp.cam_outcome = CamHandshakeOutcome::kDone;
        rp.completion_state = BurstCompletionState::kComplete;
        rp.scheduled_pulses = p5;
        bp.report = rp;

        const std::vector<size_t> kept_slots = {0u, 1u, 4u};
        const double spd = 10.8;
        const double vla = 14.0 * kPi / 180.0;
        const Vec3d v0 = {spd * std::cos(vla), 0.0, spd * std::sin(vla)};
        std::vector<Vec3d> kept_world;
        std::vector<BallDetection2D> kd0, kd1;
        for (size_t idx : kept_slots) {
            const double t = p5[idx].NominalMidpointUs() * 1e-6;
            Vec3d pw{v0[0] * t, 0.0, 0.05 + v0[2] * t - 0.5 * 9.80665 * t * t};
            kept_world.push_back(pw);
            auto pr = proj_pair(pw);
            kd0.push_back(pr.first);
            kd1.push_back(pr.second);
        }
        auto wrap4_cb = [&](CameraRole role, const BallDetection2D& det1, const BallDetection2D&,
                            const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const bool is_first_pair = (std::abs(det1.cx_px - kd0[0].cx_px) < 5.0 ||
                                        std::abs(det1.cx_px - kd1[0].cx_px) < 5.0);
            const size_t iA = is_first_pair ? 0u : 1u;
            const size_t iB = iA + 1u;
            const size_t slotA = kept_slots[iA];
            const size_t slotB = kept_slots[iB];
            const double dt = (p5[slotB].NominalMidpointUs() - p5[slotA].NominalMidpointUs()) * 1e-6;
            const Mat3d R_wt = RodriguesExp({0.0, -omega_12k * dt, 0.0});
            const Vec3d pA = (role == CameraRole::kCam0) ? to_cam0(kept_world[iA]) : to_cam1(to_cam0(kept_world[iA]));
            const Vec3d pB = (role == CameraRole::kCam0) ? to_cam0(kept_world[iB]) : to_cam1(to_cam0(kept_world[iB]));
            const Mat3d R_wm = (role == CameraRole::kCam0)
                ? MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(pA, pB))
                : MatMul(R_wc1, BuildCameraFromMidSpinBasis(pA, pB));
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = 0.93f;
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_wt), R_wm);
            return sp;
        };
        const V2ProcessedShot res_wrap = ProcessJoinedShotBundle(bp, rig, kd0, kd1, {}, wrap4_cb);
        CHECK(res_wrap.admissible && !res_wrap.validity.spin && !res_wrap.back_spin_rpm.has_value() &&
              res_wrap.spin_source == "WITHHELD_SPIN_ALIASED",
              "R2-F2: Full pipeline (5.000 / 19.815 ms, 12,000 RPM -> 0/-13.32 deg) MUST withhold spin");
    }
}

void TestFirmwareV174BoardClientAndArchiveRoundTrip() {
    // 1) Parse 1.73 status vs 1.74 capability-discovered status
    const std::string st_173_json = R"({
        "ok": true,
        "data": {
            "reachable": true, "stale": false, "observed_monotonic_ms": 1200, "age_ms": 2,
            "transport_epoch": 1, "ticket_session": 77, "fault_code": 0, "shot_armed": false,
            "capabilities": {
                "fw_version_str": "1.73",
                "detected_dry_pass_arm": true, "live_strobe_attestation": true,
                "binary_shot_report": true, "shot_mic_telemetry": true
            },
            "gates": {"can_arm_dry": true, "can_arm_live": false, "reconcile_required": false}
        }
    })";
    BoardStatusSnapshot st173{};
    CHECK(ParseBoardStatusResponseJson(st_173_json, st173) && !st173.caps_discovered &&
          !st173.supervised_oneshot_v174 && !st173.mic_only_beam_off && !st173.boot_session_id.has_value(),
          "1.73 status must leave 1.74 capability flags false");

    const std::string st_174_json = R"({
        "ok": true,
        "data": {
            "reachable": true, "stale": false, "observed_monotonic_ms": 1300, "age_ms": 1,
            "transport_epoch": 2, "ticket_session": 88, "fault_code": 0, "shot_armed": false,
            "capabilities": {
                "fw_version_str": "1.74",
                "detected_dry_pass_arm": true, "live_strobe_attestation": true,
                "binary_shot_report": true, "shot_mic_telemetry": true,
                "caps_discovered": true, "ext_contract_version": 1, "cap_flags": 63,
                "boot_session_id": 1511505921, "sat_history_truthful": true,
                "custom_profile_strict": true, "supervised_oneshot_v174": true,
                "mic_only_beam_off": true, "shot_ext_evidence": true, "applied_beam_duty": true
            },
            "gates": {"can_arm_dry": true, "can_arm_live": true, "reconcile_required": false}
        }
    })";
    BoardStatusSnapshot st174{};
    CHECK(ParseBoardStatusResponseJson(st_174_json, st174) && st174.caps_discovered &&
          st174.ext_contract_version == 1 && st174.cap_flags == 63u &&
          st174.boot_session_id == 1511505921u && st174.supervised_oneshot_v174 &&
          st174.mic_only_beam_off && st174.shot_ext_evidence && st174.applied_beam_duty,
          "1.74 status must decode all LINK_CAPS fields");

    // 2) Parse 1.74 get_shot_report with mic_only + custom + T1-A pulses + shot_ext null & sentinel handling
    const std::string rep_174_json = R"({
        "ok": true,
        "data": {
            "seq": 3, "t_ms": 145200, "mcu_session": 1511505921, "host_generation": 4,
            "live": true, "test": false, "end_name": "FIRED",
            "t_cam_ns": 233000, "speed_valid": false, "speed_mps": 0.0,
            "mic_backup": false, "probe": false,
            "mic": {
                "seq": 3, "valid": true, "onset_valid": true, "conv_err": false,
                "mic_backup": false, "mic_only": true, "backup_pat": "custom",
                "baseline": 2049, "peak_dev": 1480, "rms": 2.375, "onset_thresh": 120,
                "mic_onset_lead_us": 210
            },
            "pulses": [
                {"t_rise_us": 0, "width_us": 10, "peak_ma": 9012},
                {"t_rise_us": 820, "width_us": 10, "peak_ma": 9012},
                {"t_rise_us": 1630, "width_us": 10, "peak_ma": 9012}
            ],
            "shot_ext": {
                "ext_version": 1, "boot_session_id": 1511505921, "sup_session_id": 103,
                "attempt_gen": 3, "shot_seq": 3, "t_ms": 145200,
                "trigger_mode_requested": 3, "trigger_source_actual": 3, "trigger_source_name": "mic_only",
                "mic_decision_reason": 6, "sat_history": 255, "sat_history_name": "not_applicable",
                "sat_samples_truthful": null, "profile_requested": 12, "profile_executed": 6,
                "fallback_reason": 0, "first_delay_time_ref": 2, "evidence_flags": 2536,
                "arm_beam_cfg_duty_pm": 250, "arm_beam_applied_duty_pm": 0, "trig_beam_applied_duty_pm": 0,
                "mic_rise_us": 140, "mic_onset_t_ms": 145164, "warmup_ms": 18,
                "trigger_latency_us": 210, "analysis_us": 205, "recovery_ms": 4294967295,
                "watched_pulse_mask": 7, "unwatched_pulse_mask": 0,
                "n_pulses_programmed": 3, "n_pulses_watched": 3, "n_pulses_unwatched": 0,
                "hand": "RH", "speed_quality_code": 4
            }
        }
    })";
    std::optional<BoardShotReport> rep174;
    std::string parse_err;
    CHECK(ParseShotReportResponseJson(rep_174_json, rep174, parse_err) && rep174.has_value(),
          "1.74 get_shot_report JSON must parse cleanly: " + parse_err);
    CHECK(rep174->mic.has_value() && rep174->mic->mic_only && rep174->mic->backup_pat == "custom",
          "1.74 LINK_SHOT_MIC mic_only + custom pattern must parse");
    CHECK(rep174->shot_ext.has_value() && !rep174->shot_ext->sat_samples_truthful.has_value() &&
          !rep174->shot_ext->recovery_ms.has_value() && rep174->shot_ext->profile_executed == 6 &&
          rep174->shot_ext->arm_beam_applied_duty_pm == 0 && rep174->IsLiveEligibleByReport(),
          "1.74 shot_ext sentinels must stay nullopt (never 0) and executed profile=6 stays eligible");

    // 3) Correlation mismatch and profile_executed=0 guards fail closed
    const std::string bad_seq_json = [&]() {
        std::string s = rep_174_json;
        const size_t pos = s.find("\"shot_seq\": 3");
        if (pos != std::string::npos) s.replace(pos, 13, "\"shot_seq\": 9");
        return s;
    }();
    std::optional<BoardShotReport> bad_rep;
    CHECK(!ParseShotReportResponseJson(bad_seq_json, bad_rep, parse_err) && !bad_rep.has_value(),
          "shot_ext shot_seq mismatch must fail closed");

    BoardShotReport unfired = *rep174;
    unfired.shot_ext->profile_executed = 0;
    CHECK(!unfired.IsLiveEligibleByReport(), "profile_executed == 0 must not be live eligible");

    // 4) Archive meta.json serialize/load round-trip with shot_ext + legacy meta.json compat
    JoinedShotBundle b{};
    b.generation = 4;
    b.outcome = JoinOutcome::kJoinedClean;
    b.trigger_kind = TriggerKind::kDetected;
    b.strobe_mode = StrobeMode::kLive;
    b.report = *rep174;
    b.event_key = rep174->BuildEventKey();
    V2ProcessedShot ps{};
    DatasetArchiveMetadata dm{};
    DatasetArchiveFileRefs refs{};
    const std::string meta_str = SerializeDatasetShotMetaJson(b, {}, {}, ps, refs, dm);
    ReplayShotMetadata loaded{};
    std::string load_err;
    CHECK(ParseDatasetShotMetaJson(meta_str, loaded, load_err) && loaded.bundle.report.has_value() &&
          loaded.bundle.report->shot_ext.has_value() &&
          loaded.bundle.report->mic.has_value() && loaded.bundle.report->mic->mic_only &&
          !loaded.bundle.report->shot_ext->sat_samples_truthful.has_value() &&
          !loaded.bundle.report->shot_ext->recovery_ms.has_value() &&
          loaded.bundle.report->shot_ext->profile_executed == 6,
          "meta.json round-trip must preserve shot_ext and nullopt sentinels: " + load_err);

    // Legacy 1.73 archive with neither shot_ext nor mic.mic_only must still load cleanly
    JoinedShotBundle b_legacy = b;
    b_legacy.report->shot_ext.reset();
    b_legacy.report->mic->mic_only = false;
    std::string meta_legacy = SerializeDatasetShotMetaJson(b_legacy, {}, {}, ps, refs, dm);
    const size_t ext_pos = meta_legacy.find(",\"shot_ext\":null");
    if (ext_pos != std::string::npos) meta_legacy.erase(ext_pos, 16);
    const size_t mo_pos = meta_legacy.find(",\"mic_only\":false");
    if (mo_pos != std::string::npos) meta_legacy.erase(mo_pos, 17);
    ReplayShotMetadata loaded_leg{};
    CHECK(ParseDatasetShotMetaJson(meta_legacy, loaded_leg, load_err) && loaded_leg.bundle.report.has_value() &&
          !loaded_leg.bundle.report->shot_ext.has_value() &&
          loaded_leg.bundle.report->mic.has_value() && !loaded_leg.bundle.report->mic->mic_only,
          "Legacy 1.73 meta.json without shot_ext/mic_only must load cleanly: " + load_err);
}

void TestBlurGateC4ShortestDtOrderAndTwoBallAngles() {
    auto make_rig = []() {
        StereoRigCalibration rig{};
        rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.18, 0.0};
        rig.world_registered = true;
        return rig;
    };
    const StereoRigCalibration rig = make_rig();
    const Mat3d R_cam0_from_w = MatTranspose(rig.R_world_from_cam0);
    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    auto to_cam0 = [&](const Vec3d& pw) -> Vec3d {
        return MatMulVec(R_cam0_from_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
    };
    auto to_cam1 = [&](const Vec3d& pc0) -> Vec3d {
        return {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
    };
    auto proj_pair = [&](const Vec3d& pw, double blur0 = 1.5, double blur1 = 1.5) {
        const Vec3d pc0 = to_cam0(pw);
        const Vec3d pc1 = to_cam1(pc0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        constexpr double kBallR = 0.021335;
        BallDetection2D d0{}, d1{};
        d0.cx_px = uv0[0]; d0.cy_px = uv0[1]; d0.radius_px = rig.cam0.fx * kBallR / pc0[2];
        d0.confidence = 0.94f; d0.texture_score = 0.65; d0.blur_px = blur0;
        d1.cx_px = uv1[0]; d1.cy_px = uv1[1]; d1.radius_px = rig.cam1.fx * kBallR / pc1[2];
        d1.confidence = 0.94f; d1.texture_score = 0.65; d1.blur_px = blur1;
        return std::make_pair(d0, d1);
    };

    // Build 5-pulse wide_halfball [64, 72, 108, 68] mm schedule @ 40.0 m/s:
    // Positions: 0, 64, 136, 244, 312 mm -> midpoints: 0, 1600, 3400, 6100, 7800 us
    // Intervals (dt): pair 0 = 1600 us (64 mm), pair 1 = 1800 us (72 mm),
    //                 pair 2 = 2700 us (108 mm), pair 3 = 1700 us (68 mm).
    // Shortest-dt order MUST be: pair 0 (1600 us), pair 3 (1700 us), pair 1 (1800 us), pair 2 (2700 us).
    const std::vector<ScheduledPulse> wide_pulses = {
        {0,    0.0, 20.0, true},
        {1, 1600.0, 20.0, true},
        {2, 3400.0, 20.0, true},
        {3, 6100.0, 20.0, true},
        {4, 7800.0, 20.0, true},
    };
    auto make_bundle = [&](const std::string& key, const std::vector<ScheduledPulse>& ps) {
        JoinedShotBundle b{};
        b.event_key = key;
        b.outcome = JoinOutcome::kJoinedClean;
        b.trigger_kind = TriggerKind::kDetected;
        b.strobe_mode = StrobeMode::kLive;
        b.publish_eligible = true;
        BoardShotReport r{};
        r.trigger_kind = TriggerKind::kDetected;
        r.strobe_mode = StrobeMode::kLive;
        r.cam_outcome = CamHandshakeOutcome::kDone;
        r.completion_state = BurstCompletionState::kComplete;
        r.scheduled_pulses = ps;
        b.report = r;
        return b;
    };

    // --- 1. Feature 3: Pass-2 C4 shortest-dt order, 2nd stereo pair recovery, 2-stereo cap & 1-solo cap ---
    {
        const Vec3d p_start = {-0.14, 0.0, 0.04};
        const Vec3d v_shot = {39.0, 0.0, 8.8};
        std::vector<Vec3d> wpts(5);
        std::vector<BallDetection2D> d0(5), d1(5);
        for (size_t k = 0; k < 5u; ++k) {
            const double t = (wide_pulses[k].NominalMidpointUs() - wide_pulses[0].NominalMidpointUs()) * 1e-6;
            wpts[k] = {
                p_start[0] + v_shot[0] * t,
                p_start[1] + v_shot[1] * t,
                p_start[2] + v_shot[2] * t - 0.5 * 9.80665 * t * t,
            };
            auto pr = proj_pair(wpts[k]);
            d0[k] = pr.first;
            d1[k] = pr.second;
        }
        auto pair_idx_of = [&](CameraRole role, const BallDetection2D& det1) -> size_t {
            const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
            for (size_t k = 0; k < arr.size(); ++k) {
                if (std::abs(det1.cx_px - arr[k].cx_px) < 1.5 && std::abs(det1.cy_px - arr[k].cy_px) < 1.5) {
                    return k;
                }
            }
            return 99u;
        };
        SameCameraSpinPredictFn pass1_miss = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                                const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.20f, 0.0f};
        };

        // 1a. All 4 stereo pairs fail -> default max_c4_stereo_pairs=4 tries all 4 in shortest-dt order {0, 3, 1, 2}!
        std::vector<size_t> tried_order;
        SameCameraSpinWidePredictFn all_fail = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                   const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            const size_t pidx = pair_idx_of(role, a);
            if (tried_order.empty() || tried_order.back() != pidx) {
                tried_order.push_back(pidx);
            }
            return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.30f, 0.02f};
        };
        const V2ProcessedShot s_cap4 = ProcessJoinedShotBundle(
            make_bundle("f3:cap4", wide_pulses), rig, d0, d1, {}, pass1_miss, {}, all_fail);
        CHECK(s_cap4.admissible && !s_cap4.validity.spin &&
              tried_order.size() == 4u &&
              tried_order[0] == 0u && tried_order[1] == 3u &&
              tried_order[2] == 1u && tried_order[3] == 2u,
              "Default max_c4_stereo_pairs=4 must try all 4 stereo pairs in shortest-dt order {0, 3, 1, 2}");

        // Explicit max_c4_stereo_pairs=2 cap still stops after {0, 3}.
        tried_order.clear();
        V2ShotPipelineConfig cap2_cfg{};
        cap2_cfg.max_c4_stereo_pairs = 2u;
        const V2ProcessedShot s_cap2 = ProcessJoinedShotBundle(
            make_bundle("f3:cap2", wide_pulses), rig, d0, d1, cap2_cfg, pass1_miss, {}, all_fail);
        CHECK(s_cap2.admissible && !s_cap2.validity.spin &&
              tried_order.size() == 2u && tried_order[0] == 0u && tried_order[1] == 3u,
              "Explicit max_c4_stereo_pairs=2 must try shortest-dt stereo pairs (0,1) then (3,4) and stop after 2");

        // Pair #3 (index 1, 72 mm) recovers PASS2_C4_STEREO_AGREED when pairs #1 (0) and #2 (3) fail,
        // and early-exits before trying pair #4 (2, 108 mm).
        const double dt12 = (wide_pulses[2].NominalMidpointUs() - wide_pulses[1].NominalMidpointUs()) * 1e-6;
        const double omega_2900 = 2900.0 * (2.0 * kPi / 60.0);
        const Mat3d R_w12 = RodriguesExp({0.0, -omega_2900 * dt12, 0.0});
        const Mat3d R_wm0_12 = MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(to_cam0(wpts[1]), to_cam0(wpts[2])));
        const Mat3d R_wm1_12 = MatMul(R_wc1, BuildCameraFromMidSpinBasis(to_cam1(to_cam0(wpts[1])), to_cam1(to_cam0(wpts[2]))));
        const Mat3d R_mid0_12 = MatMul(MatMul(MatTranspose(R_wm0_12), R_w12), R_wm0_12);
        const Mat3d R_mid1_12 = MatMul(MatMul(MatTranspose(R_wm1_12), R_w12), R_wm1_12);

        tried_order.clear();
        SameCameraSpinWidePredictFn pair1_agrees = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                       const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            const size_t pidx = pair_idx_of(role, a);
            if (tried_order.empty() || tried_order.back() != pidx) tried_order.push_back(pidx);
            if (pidx == 0u || pidx == 3u) {
                return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.30f, 0.02f};
            }
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = (role == CameraRole::kCam0) ? 0.58f : 0.46f;
            sp.peak_margin = 0.14f;
            sp.R_mid = (role == CameraRole::kCam0) ? R_mid0_12 : R_mid1_12;
            return sp;
        };
        V2SpinExtraCallbacks trace_c4{};
        bool saw_c4_agree = false;
        trace_c4.trace_pair = [&](const char* stage, size_t pair, double dt, std::optional<double> diff, bool conflict) {
            if (std::string(stage) == "PASS2_C4" && pair == 1 && dt > 0.0 && diff && !conflict) {
                saw_c4_agree = true;
            }
        };
        const V2ProcessedShot s_p1 = ProcessJoinedShotBundle(
            make_bundle("f3:p1agree", wide_pulses), rig, d0, d1, {}, pass1_miss, {}, pair1_agrees, trace_c4);
        CHECK(saw_c4_agree, "Replay must label Pass-2 agreement with its matched pair index");
        CHECK(s_p1.validity.spin && s_p1.spin_source == "PASS2_C4_STEREO_AGREED" &&
              s_p1.back_spin_rpm.has_value() && std::abs(*s_p1.back_spin_rpm - 2900) <= 20 &&
              tried_order.size() == 3u &&
              tried_order[0] == 0u && tried_order[1] == 3u && tried_order[2] == 1u,
              "Pass-2 C4 must recover PASS2_C4_STEREO_AGREED on 3rd shortest pair (1,2) and early-exit before pair 2");

        // 1b. Pair 0 (64mm) fails to lock, Pair 3 (68mm) agrees -> succeeds as PASS2_C4_STEREO_AGREED!
        const double dt34 = (wide_pulses[4].NominalMidpointUs() - wide_pulses[3].NominalMidpointUs()) * 1e-6;
        const double omega_3100 = 3100.0 * (2.0 * kPi / 60.0);
        const Mat3d R_w34 = RodriguesExp({0.0, -omega_3100 * dt34, 0.0});
        const Mat3d R_wm0_34 = MatMul(rig.R_world_from_cam0, BuildCameraFromMidSpinBasis(to_cam0(wpts[3]), to_cam0(wpts[4])));
        const Mat3d R_wm1_34 = MatMul(R_wc1, BuildCameraFromMidSpinBasis(to_cam1(to_cam0(wpts[3])), to_cam1(to_cam0(wpts[4]))));
        const Mat3d R_mid0_34 = MatMul(MatMul(MatTranspose(R_wm0_34), R_w34), R_wm0_34);
        const Mat3d R_mid1_34 = MatMul(MatMul(MatTranspose(R_wm1_34), R_w34), R_wm1_34);

        tried_order.clear();
        SameCameraSpinWidePredictFn pair3_agrees = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                       const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            const size_t pidx = pair_idx_of(role, a);
            if (tried_order.empty() || tried_order.back() != pidx) tried_order.push_back(pidx);
            if (pidx == 0u) return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.30f, 0.02f};
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = (role == CameraRole::kCam0) ? 0.56f : 0.44f;
            sp.peak_margin = 0.12f;
            sp.R_mid = (role == CameraRole::kCam0) ? R_mid0_34 : R_mid1_34;
            return sp;
        };
        const V2ProcessedShot s_p3 = ProcessJoinedShotBundle(
            make_bundle("f3:p3agree", wide_pulses), rig, d0, d1, {}, pass1_miss, {}, pair3_agrees);
        CHECK(s_p3.validity.spin && s_p3.spin_source == "PASS2_C4_STEREO_AGREED" &&
              s_p3.back_spin_rpm.has_value() && std::abs(*s_p3.back_spin_rpm - 3100) <= 20 &&
              tried_order.size() == 2u && tried_order[0] == 0u && tried_order[1] == 3u,
              "Pass-2 C4 must recover PASS2_C4_STEREO_AGREED on 2nd shortest pair (3,4) after (0,1) fails");

        // 1c. Pair 0 (64mm) fails, Pair 3 (68mm) succeeds via 3D peer seed transfer -> PASS2_C4_STEREO_SEEDED!
        SameCameraSpinWidePredictFn pair3_seeded = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                       const Vec3d&, const Vec3d&, const Mat3d* seed) -> SpinPredictionOutput {
            const size_t pidx = pair_idx_of(role, a);
            if (pidx == 0u) return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.29f, 0.02f};
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (role == CameraRole::kCam1) {
                sp.match_score = 0.55f;
                sp.peak_margin = 0.13f;
                sp.R_mid = R_mid1_34;
            } else if (seed == nullptr) {
                sp.match_score = 0.36f;
                sp.peak_margin = 0.03f;
                sp.R_mid = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
            } else {
                sp.match_score = 0.51f;
                sp.peak_margin = 0.12f;
                sp.R_mid = *seed;
            }
            return sp;
        };
        const V2ProcessedShot s_seed3 = ProcessJoinedShotBundle(
            make_bundle("f3:p3seed", wide_pulses), rig, d0, d1, {}, pass1_miss, {}, pair3_seeded);
        CHECK(s_seed3.validity.spin && s_seed3.spin_used_peer_seed &&
              s_seed3.spin_source == "PASS2_C4_STEREO_SEEDED" &&
              s_seed3.back_spin_rpm.has_value() && std::abs(*s_seed3.back_spin_rpm - 3100) <= 20,
              "Pass-2 C4 must recover PASS2_C4_STEREO_SEEDED on 2nd shortest pair (3,4)");

        // 1d. Solo C4 stays strictly capped at 1 (even with 2 eligible solo pairs when stereo fails).
        auto d0_solo = d0;
        d0_solo[1].blur_px = 12.0;  // Invalidates CAM0 on pairs (0,1) and (1,2) -> both are CAM1-solo; (2,3) & (3,4) are stereo!
        std::vector<std::pair<size_t, CameraRole>> solo_seq;
        SameCameraSpinWidePredictFn fail_all_for_solo_cap =
            [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            solo_seq.emplace_back(pair_idx_of(role, a), role);
            return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.30f, 0.02f};
        };
        const V2ProcessedShot s_sc = ProcessJoinedShotBundle(
            make_bundle("f3:solocap", wide_pulses), rig, d0_solo, d1, {}, pass1_miss, {}, fail_all_for_solo_cap);
        CHECK(!s_sc.validity.spin && solo_seq.size() == 5u &&
              solo_seq[0].first == 3u && solo_seq[1].first == 3u &&
              solo_seq[2].first == 2u && solo_seq[3].first == 2u &&
              solo_seq[4].first == 0u && solo_seq[4].second == CameraRole::kCam1,
              "Pass-2 C4 must try stereo pairs (3,4) & (2,3) first, then at most ONE shortest solo pair (0,1)");
    }

    // --- 2. Feature 4: 2-ball stereo launch-angle recovery (HLA + bounded airborne VLA, publish_eligible=false) ---
    {
        // 2a. Airborne inward shank (q14-like: VLA ~ +7.9 deg, HLA ~ +29.3 deg, 5-pulse burst, 2 balls seen)
        const double v_true = 28.0;
        const double vla_true_deg = 7.9;
        const double hla_true_deg = 29.3;
        const double vla_rad = vla_true_deg * kPi / 180.0;
        const double hla_rad = hla_true_deg * kPi / 180.0;
        const double vh = v_true * std::cos(vla_rad);
        // RH world frame: +X target, +Y away from LM (left), -Y toward LM (right -> positive HLA)
        const Vec3d v_shank = {vh * std::cos(hla_rad), -vh * std::sin(hla_rad), v_true * std::sin(vla_rad)};
        const Vec3d p0_s = {-0.05, 0.0, 0.03};
        const std::vector<ScheduledPulse> shank_pulses = {
            {0,     0.0, 20.0, true},
            {1,  2286.0, 20.0, true},  // 64 mm @ 28 m/s
            {2,  4857.0, 20.0, true},  // +72 mm
            {3,  8714.0, 20.0, true},  // +108 mm
            {4, 11143.0, 20.0, true},  // +68 mm
        };
        const double dt_s = (shank_pulses[1].NominalMidpointUs() - shank_pulses[0].NominalMidpointUs()) * 1e-6;
        const Vec3d p1_s = {
            p0_s[0] + v_shank[0] * dt_s,
            p0_s[1] + v_shank[1] * dt_s,
            p0_s[2] + v_shank[2] * dt_s - 0.5 * 9.80665 * dt_s * dt_s,
        };
        auto pr0 = proj_pair(p0_s);
        auto pr1 = proj_pair(p1_s);
        int spin_calls_2b = 0;
        SameCameraSpinPredictFn spy_2b = [&](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            ++spin_calls_2b;
            return {};
        };
        const V2ProcessedShot s_shank = ProcessJoinedShotBundle(
            make_bundle("f4:shank", shank_pulses), rig, {pr0.first, pr1.first}, {pr0.second, pr1.second}, {}, spy_2b);
        CHECK(s_shank.admissible && !s_shank.publish_eligible &&
              s_shank.reconstruction_mode == ReconstructionMode::kStereo &&
              s_shank.pulse_status == PulseMatchStatus::kAmbiguousTiming &&
              s_shank.trajectory_model == TrajectoryModel::kAirborneBallistic &&
              !s_shank.validity.speed && !s_shank.speed_mps.has_value() &&
              s_shank.validity.hla && s_shank.hla_deg.has_value() &&
              std::abs(*s_shank.hla_deg - hla_true_deg) < 0.20 &&
              s_shank.validity.vla && s_shank.vla_deg.has_value() &&
              std::abs(*s_shank.vla_deg - vla_true_deg) < 0.30 &&
              !s_shank.validity.spin && s_shank.spin_source.empty() && spin_calls_2b == 0 &&
              s_shank.observed_span_us == 0.0 && !s_shank.first_observed_pulse_slot.has_value() &&
              s_shank.reason.find("STEREO_2BALL_ANGLES_ONLY") == 0u,
              "2-ball airborne stereo shank must recover HLA & bounded VLA with speed/spin withheld and publish_eligible=false: " +
                  s_shank.reason);
        const std::string j_shank = SerializeShotResultJson(s_shank);
        CHECK(j_shank.find("\"publish_eligible\":false") != std::string::npos &&
              j_shank.find("\"speed_mps\":null") != std::string::npos &&
              j_shank.find("\"speed\":false,\"vla\":true,\"hla\":true,\"spin\":false") != std::string::npos,
              "2-ball stereo JSON must emit null speed, valid VLA/HLA, and publish_eligible=false");

        // 2b. Left-handed 2-ball airborne push (+HLA = rightward = +Y for LH -X target)
        V2ShotPipelineConfig lh_cfg{};
        lh_cfg.flight_dir_horiz_world = {-1.0, 0.0, 0.0};
        const Vec3d v_lh = {-vh * std::cos(15.0 * kPi / 180.0), +vh * std::sin(15.0 * kPi / 180.0), v_true * std::sin(vla_rad)};
        const Vec3d p0_lh = {0.05, 0.0, 0.03};
        const Vec3d p1_lh = {
            p0_lh[0] + v_lh[0] * dt_s,
            p0_lh[1] + v_lh[1] * dt_s,
            p0_lh[2] + v_lh[2] * dt_s - 0.5 * 9.80665 * dt_s * dt_s,
        };
        auto lpr0 = proj_pair(p0_lh);
        auto lpr1 = proj_pair(p1_lh);
        const V2ProcessedShot s_lh = ProcessJoinedShotBundle(
            make_bundle("f4:lh", shank_pulses), rig, {lpr0.first, lpr1.first}, {lpr0.second, lpr1.second}, lh_cfg);
        CHECK(s_lh.admissible && !s_lh.publish_eligible && s_lh.validity.hla && s_lh.hla_deg.has_value() &&
              std::abs(*s_lh.hla_deg - 15.0) < 0.20 && s_lh.validity.vla && !s_lh.validity.speed,
              "LH 2-ball stereo push must report positive +15 deg HLA with publish_eligible=false");

        // 2c. 2-ball flat/rolling putt (P2-F1 preserved: VLA MUST be withheld, HLA retained!)
        const Vec3d p0_putt = {-0.04, 0.0, 0.021};
        const Vec3d p1_putt = {+0.04, -0.005, 0.0215};  // dz = 0.5 mm <= max(5 mm, 0.06 * 80 mm)
        auto ppr0 = proj_pair(p0_putt);
        auto ppr1 = proj_pair(p1_putt);
        const V2ProcessedShot s_putt = ProcessJoinedShotBundle(
            make_bundle("f4:putt", shank_pulses), rig, {ppr0.first, ppr1.first}, {ppr0.second, ppr1.second}, {});
        CHECK(s_putt.admissible && !s_putt.publish_eligible &&
              s_putt.pulse_status == PulseMatchStatus::kAmbiguousTiming &&
              s_putt.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight &&
              !s_putt.validity.speed && !s_putt.validity.vla && !s_putt.vla_deg.has_value() &&
              s_putt.validity.hla && s_putt.hla_deg.has_value() &&
              s_putt.reason.find("STEREO_2BALL_HLA_ONLY") == 0u,
              "2-ball flat/rolling putt MUST withhold VLA (P2-F1) while retaining exact HLA and publish_eligible=false");

        // 2d. 2-ball slow/wide-spread burst where gravity spread > 0.5 deg -> VLA MUST be withheld, HLA retained!
        const std::vector<ScheduledPulse> wide_spread_pulses = {
            {0,      0.0, 20.0, true},
            {1,   5000.0, 20.0, true},
            {2,  45000.0, 20.0, true},
            {3, 120000.0, 20.0, true},
        };
        const Vec3d p0_ws = {-0.04, 0.0, 0.03};
        const Vec3d p1_ws = {+0.04, -0.01, 0.045};  // dh ~ 80.6 mm, dz = 15 mm (airborne, but dt ranges 5..120 ms -> > 5 deg spread!)
        auto wpr0 = proj_pair(p0_ws);
        auto wpr1 = proj_pair(p1_ws);
        const V2ProcessedShot s_ws = ProcessJoinedShotBundle(
            make_bundle("f4:spread", wide_spread_pulses), rig, {wpr0.first, wpr1.first}, {wpr0.second, wpr1.second}, {});
        CHECK(s_ws.admissible && !s_ws.publish_eligible &&
              !s_ws.validity.speed && !s_ws.validity.vla && !s_ws.vla_deg.has_value() &&
              s_ws.validity.hla && s_ws.hla_deg.has_value() &&
              s_ws.reason.find("STEREO_2BALL_HLA_ONLY") == 0u,
              "2-ball slow/wide-spread burst (vla_max - vla_min > 0.5 deg) MUST withhold VLA and keep publish_eligible=false");

        // 2e. 2-ball tiny horizontal travel (< 15 mm) MUST still reject (!admissible)
        const Vec3d p0_tiny = {0.0, 0.0, 0.03};
        const Vec3d p1_tiny = {0.010, 0.0, 0.035};  // dh = 10 mm < 15 mm
        auto tpr0 = proj_pair(p0_tiny);
        auto tpr1 = proj_pair(p1_tiny);
        const V2ProcessedShot s_tiny = ProcessJoinedShotBundle(
            make_bundle("f4:tiny", shank_pulses), rig, {tpr0.first, tpr1.first}, {tpr0.second, tpr1.second}, {});
        CHECK(!s_tiny.admissible && !s_tiny.publish_eligible,
              "2-ball stereo with horizontal travel < 15 mm must stay rejected");

        // A replay can supply a finite but degenerate target vector. There is no forward
        // projection in this case; silently inventing +X reports a spurious valid HLA.
        V2ShotPipelineConfig no_target{};
        no_target.flight_dir_horiz_world = {0.0, 0.0, 0.0};
        const auto s_no_target = ProcessJoinedShotBundle(
            make_bundle("f4:no_target", shank_pulses), rig, {pr0.first, pr1.first}, {pr0.second, pr1.second}, no_target);
        CHECK(s_no_target.pulse_status == PulseMatchStatus::kAmbiguousTiming &&
              !s_no_target.admissible && !s_no_target.publish_eligible &&
              !s_no_target.validity.hla && !s_no_target.validity.vla,
              "2-ball recovery requires a nonzero horizontal flight direction");
    }
}

// ---------------------------------------------------------------------------
// 31. SW-1 / SW-2 / SW-3: MCU REFUSED/ABORTED separation, non-clean report
//     diagnostics (logs + attempts.jsonl + meta.json), and FW 1.75 28 ms
//     ADC0 watch window / shot_ext mask verification + v1.74 archive parity
// ---------------------------------------------------------------------------
void TestFirmwareV175RefusedJoinDiagnosticsAndWatchWindow() {
    namespace fs = std::filesystem;

    // 1) ParseShotReportResponseJson preserves mcu_end_name across all end outcomes.
    {
        struct EndCase {
            const char* name;
            CamHandshakeOutcome cam_out;
            bool need_pulse;
        };
        const EndCase cases[] = {
            {"REFUSED",     CamHandshakeOutcome::kAborted,     false},
            {"ABORTED",     CamHandshakeOutcome::kAborted,     false},
            {"CAM_TIMEOUT", CamHandshakeOutcome::kTimeout,     false},
            {"FIRED",       CamHandshakeOutcome::kDone,        true},
            {"HANDSHAKE",   CamHandshakeOutcome::kDone,        false},
            {"ENGINE",      CamHandshakeOutcome::kEngineError, false},
        };
        for (const auto& c : cases) {
            const std::string pulses = c.need_pulse
                ? R"([{"t_rise_us":0,"width_us":10,"peak_ma":9000}])"
                : R"([])";
            const std::string json =
                std::string(R"({"ok":true,"data":{"seq":12,"mcu_session":4242,"host_generation":7,)") +
                R"("live":true,"test":false,"end_name":")" + c.name + R"(","pulses":)" + pulses + R"(}})";
            std::optional<BoardShotReport> parsed;
            std::string perr;
            CHECK(ParseShotReportResponseJson(json, parsed, perr) && parsed.has_value(),
                  std::string("ParseShotReportResponseJson failed for end_name=") + c.name + ": " + perr);
            CHECK(parsed->mcu_end_name == c.name && parsed->cam_outcome == c.cam_out,
                  std::string("mcu_end_name / cam_outcome mismatch for ") + c.name);
        }
    }

    // 2) ShotJoiner separation: REFUSED+0 frames vs CAM_TIMEOUT+0 frames vs REFUSED+1 partial vs REFUSED+2 frames vs ENGINE+0 frames.
    {
        auto v4l2_u = std::make_unique<FakeV4L2Ops>();
        auto* v4l2 = v4l2_u.get();
        auto i2c_u = std::make_unique<FakeI2COps>();
        V4L2Mira220Backend backend(std::move(v4l2_u), std::move(i2c_u), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "f0", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "f1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), err);
        CHECK(backend.EnterSlaveTriggeredMode(err), err);

        FakeBoardClient board;
        board.ticket_session = 777001u;
        int64_t fake_ms = 0;
        auto clock_fn = [&]() { fake_ms += 20; return fake_ms; };
        ShotJoinerConfig jcfg{};
        jcfg.join_deadline_ms = 60;
        jcfg.heartbeat_interval_ms = 200;
        jcfg.max_idle_wait_ms = 500;
        ShotJoiner joiner(backend, board, jcfg, clock_fn);

        auto make_non_done_report = [&](uint32_t seq, const char* end_name, CamHandshakeOutcome co) {
            BoardShotReport r{};
            r.mcu_session = board.ticket_session;
            r.shot_seq = seq;
            r.trigger_kind = TriggerKind::kDetected;
            r.strobe_mode = StrobeMode::kLive;
            r.cam_outcome = co;
            r.completion_state = BurstCompletionState::kAborted;
            r.mcu_end_name = end_name;
            r.cmp_transit_us = 1850u;
            r.v_beam_mps = 21.4;
            r.detect_quality = static_cast<uint16_t>(0x0004u);
            r.used_fallback = true;
            ShotExtTelemetry ext{};
            ext.boot_session_id = board.ticket_session;
            ext.shot_seq = seq;
            ext.profile_executed = 0;
            ext.fallback_reason = 5;
            r.shot_ext = ext;
            return r;
        };

        // 2a. REFUSED + 0 camera frames -> kShotRefusedOrAborted, requires_full_stream_reset == false,
        //     publish_eligible == false, non-empty event_key, latches recovery_required until RecoverAfterAmbiguity(false).
        uint32_t gen1 = 0;
        board.arm_ack_ns = 1000000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen1, err), err);
        board.reports.push_back(make_non_done_report(10u, "REFUSED", CamHandshakeOutcome::kAborted));
        board.mcu_armed = false;
        const JoinedShotBundle b_ref0 = joiner.WaitAndJoinGeneration();
        CHECK(b_ref0.outcome == JoinOutcome::kShotRefusedOrAborted &&
              !b_ref0.requires_full_stream_reset &&
              !b_ref0.publish_eligible &&
              b_ref0.event_key == ("s777001:q10:g" + std::to_string(gen1)) &&
              b_ref0.trigger_kind == TriggerKind::kDetected &&
              b_ref0.report.has_value() && b_ref0.report->mcu_end_name == "REFUSED" &&
              b_ref0.reason == "MCU reported REFUSED without camera frames" &&
              joiner.IsRecoveryRequired() && !joiner.IsFullStreamResetRequired(),
              "REFUSED + 0 frames must yield kShotRefusedOrAborted without full CSI reset and latch recovery");

        // Rearm without recovery MUST stay blocked!
        uint32_t gen_blocked = 0;
        CHECK(!joiner.ArmNextGeneration(true, gen_blocked, err),
              "Rearm after REFUSED must remain blocked until RecoverAfterAmbiguity(false)");

        const int off_before = v4l2->stream_off_count;
        const int on_before = v4l2->stream_on_count;
        const int disarms_before = board.disarm_calls;
        CHECK(joiner.RecoverAfterAmbiguity(false, err), "RecoverAfterAmbiguity(false) failed: " + err);
        CHECK(!joiner.IsRecoveryRequired() && board.disarm_calls == disarms_before + 1 &&
              v4l2->stream_off_count == off_before && v4l2->stream_on_count == on_before,
              "RecoverAfterAmbiguity(false) after REFUSED + 0 frames must verify MCU disarm without bouncing CSI streams");

        // 2b. CAM_TIMEOUT + 0 camera frames -> kCameraTimeoutReported + requires_full_stream_reset == true!
        uint32_t gen2 = 0;
        board.arm_ack_ns = 2000000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen2, err), err);
        board.reports.push_back(make_non_done_report(11u, "CAM_TIMEOUT", CamHandshakeOutcome::kTimeout));
        board.mcu_armed = false;
        const JoinedShotBundle b_to0 = joiner.WaitAndJoinGeneration();
        CHECK(b_to0.outcome == JoinOutcome::kCameraTimeoutReported &&
              b_to0.requires_full_stream_reset &&
              !b_to0.publish_eligible &&
              b_to0.event_key == ("s777001:q11:g" + std::to_string(gen2)) &&
              b_to0.reason == "MCU reported CAM_TIMEOUT with missing camera frame(s)" &&
              joiner.IsRecoveryRequired() && joiner.IsFullStreamResetRequired(),
              "CAM_TIMEOUT + 0 frames must stay kCameraTimeoutReported with requires_full_stream_reset=true");
        const int off_before_to = v4l2->stream_off_count;
        CHECK(joiner.RecoverAfterAmbiguity(b_to0.requires_full_stream_reset, err), err);
        CHECK(v4l2->stream_off_count > off_before_to,
              "CAM_TIMEOUT recovery must bounce CSI streams");

        // 2c. REFUSED + 1 partial frame -> kShotRefusedOrAborted + requires_full_stream_reset == true (fail-safe!).
        uint32_t gen3 = 0;
        board.arm_ack_ns = 3000000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen3, err), err);
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(200, 3010000000LL));  // CAM0 only!
        board.reports.push_back(make_non_done_report(12u, "REFUSED", CamHandshakeOutcome::kAborted));
        board.mcu_armed = false;
        const JoinedShotBundle b_ref1 = joiner.WaitAndJoinGeneration();
        CHECK(b_ref1.outcome == JoinOutcome::kShotRefusedOrAborted &&
              b_ref1.requires_full_stream_reset &&
              !b_ref1.publish_eligible &&
              !b_ref1.cam0_frame.has_value() && !b_ref1.cam1_frame.has_value() &&
              b_ref1.event_key == ("s777001:q12:g" + std::to_string(gen3)) &&
              b_ref1.reason == "MCU reported REFUSED with partial camera frame(s)" &&
              joiner.IsRecoveryRequired() && joiner.IsFullStreamResetRequired(),
              "REFUSED + 1 partial frame must escalate fail-safe to requires_full_stream_reset=true");
        CHECK(joiner.RecoverAfterAmbiguity(b_ref1.requires_full_stream_reset, err), err);

        // 2d. REFUSED + BOTH frames (step 4b) -> kShotRefusedOrAborted + requires_full_stream_reset == true!
        uint32_t gen4 = 0;
        board.arm_ack_ns = 4000000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen4, err), err);
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(210, 4010000000LL));
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(210, 4010050000LL));
        board.reports.push_back(make_non_done_report(13u, "REFUSED", CamHandshakeOutcome::kAborted));
        board.mcu_armed = false;
        const JoinedShotBundle b_ref2 = joiner.WaitAndJoinGeneration();
        CHECK(b_ref2.outcome == JoinOutcome::kShotRefusedOrAborted &&
              b_ref2.requires_full_stream_reset &&
              !b_ref2.publish_eligible &&
              !b_ref2.cam0_frame.has_value() && !b_ref2.cam1_frame.has_value() &&
              b_ref2.event_key == ("s777001:q13:g" + std::to_string(gen4)) &&
              joiner.IsRecoveryRequired() && joiner.IsFullStreamResetRequired(),
              "REFUSED + both frames must yield kShotRefusedOrAborted with full stream reset and never publish");
        CHECK(joiner.RecoverAfterAmbiguity(b_ref2.requires_full_stream_reset, err), err);

        // 2e. ENGINE (kEngineError) + 0 frames -> kShotRefusedOrAborted + requires_full_stream_reset == true!
        uint32_t gen5 = 0;
        board.arm_ack_ns = 5000000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen5, err), err);
        board.reports.push_back(make_non_done_report(14u, "ENGINE", CamHandshakeOutcome::kEngineError));
        board.mcu_armed = false;
        const JoinedShotBundle b_eng0 = joiner.WaitAndJoinGeneration();
        CHECK(b_eng0.outcome == JoinOutcome::kShotRefusedOrAborted &&
              b_eng0.requires_full_stream_reset &&
              !b_eng0.publish_eligible &&
              b_eng0.event_key == ("s777001:q14:g" + std::to_string(gen5)) &&
              joiner.IsRecoveryRequired() && joiner.IsFullStreamResetRequired(),
              "ENGINE + 0 frames must keep requires_full_stream_reset=true fail-safe");
        CHECK(joiner.RecoverAfterAmbiguity(b_eng0.requires_full_stream_reset, err), err);

        // A slow poll can complete the tuple exactly at the deadline. A non-DONE
        // report still requires a hard reset, even if the caller requests a drain.
        ShotJoinerConfig edge_cfg = jcfg;
        edge_cfg.join_deadline_ms = 20;  // one clock tick between first frame and commit
        ShotJoiner edge(backend, board, edge_cfg, clock_fn);
        uint32_t gen = 0;
        CHECK(edge.ArmNextGeneration(true, gen, err), err);
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(220, 5010000000LL));
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(220, 5010050000LL));
        board.reports.push_back(make_non_done_report(15u, "ABORTED", CamHandshakeOutcome::kAborted));
        const auto late = edge.WaitAndJoinGeneration();
        CHECK(late.outcome == JoinOutcome::kShotRefusedOrAborted && !late.publish_eligible &&
              late.requires_full_stream_reset && edge.IsFullStreamResetRequired(),
              "Both frames + non-DONE exactly at deadline must not downgrade to drain-only");
        const int before_late = v4l2->stream_off_count;
        CHECK(edge.RecoverAfterAmbiguity(false, err) && v4l2->stream_off_count > before_late,
              "Hard-reset latch must override a caller requesting only a drain");

        auto baseline = MakeCleanReport(board.ticket_session, 16u);
        baseline.board_uid = "A";
        board.reports.push_back(baseline);
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        auto wrong_board = make_non_done_report(17u, "REFUSED", CamHandshakeOutcome::kAborted);
        wrong_board.board_uid = "B";
        board.reports.push_back(wrong_board);
        const auto mismatch = joiner.WaitAndJoinGeneration();
        CHECK(mismatch.requires_full_stream_reset && joiner.IsFullStreamResetRequired() &&
              mismatch.outcome == JoinOutcome::kShotRefusedOrAborted && !mismatch.publish_eligible,
              "A different board's refusal is not evidence for a drain-only recovery");
        CHECK(joiner.RecoverAfterAmbiguity(false, err), err);

        // LINK_SHOT_F_LIVE means emission, not arming. A real unfired LIVE
        // refusal has live=false. Recheck the epoch and both queues at expiry.
        auto unfired = make_non_done_report(18u, "REFUSED", CamHandshakeOutcome::kAborted);
        unfired.strobe_mode = StrobeMode::kDry;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        board.reports.push_back(unfired);
        board.mcu_armed = false;
        const auto refused = joiner.WaitAndJoinGeneration();
        CHECK(refused.report && refused.outcome == JoinOutcome::kShotRefusedOrAborted && !refused.requires_full_stream_reset &&
              refused.strobe_mode == StrobeMode::kDry && refused.event_key == refused.report->BuildEventKey(),
              "Unfired report from a LIVE arm must still allow verified drain recovery");
        CHECK(joiner.RecoverAfterAmbiguity(false, err), err);

        board.reports.push_back(unfired);
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        unfired.mcu_end_name = "ABORTED";
        board.reports.push_back(unfired);
        const auto changed = joiner.WaitAndJoinGeneration();
        CHECK(changed.outcome == JoinOutcome::kDuplicateReport && changed.requires_full_stream_reset &&
              !changed.publish_eligible, "Changed end_name at the baseline identity is not an unchanged register");
        CHECK(joiner.RecoverAfterAmbiguity(false, err), err);

        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        board.reports.push_back(make_non_done_report(19u, "ABORTED", CamHandshakeOutcome::kAborted));
        board.on_status = [&]() {
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(230, 5020000000LL));
        };
        const auto stray = joiner.WaitAndJoinGeneration();
        board.on_status = nullptr;
        CHECK(stray.requires_full_stream_reset && joiner.IsFullStreamResetRequired() &&
              stray.reason == "MCU reported ABORTED with partial camera frame(s)" && !stray.publish_eligible,
              "A CAM1 frame queued during the final status RPC must force a full reset");
        CHECK(joiner.RecoverAfterAmbiguity(false, err), err);

        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        board.reports.push_back(make_non_done_report(20u, "REFUSED", CamHandshakeOutcome::kAborted));
        ++board.transport_epoch;
        const auto reset = joiner.WaitAndJoinGeneration();
        CHECK(reset.outcome == JoinOutcome::kBoardFaultOrSessionReset && reset.requires_full_stream_reset &&
              joiner.IsFullStreamResetRequired() && reset.report && reset.event_key == reset.report->BuildEventKey(),
              "Epoch change before the next periodic heartbeat must preclude drain-only recovery");
        CHECK(joiner.RecoverAfterAmbiguity(false, err), err);

        // Real CAM_TIMEOUT raises fault 9 before the default 250 ms heartbeat,
        // well before the 500 ms deadline. The log and recovery latch must agree.
        ShotJoiner normal(backend, board, {}, clock_fn);
        CHECK(normal.ArmNextGeneration(true, gen, err), err);
        board.reports.push_back(make_non_done_report(21u, "CAM_TIMEOUT", CamHandshakeOutcome::kTimeout));
        board.fault_code = 9;
        const auto fault = normal.WaitAndJoinGeneration();
        CHECK(fault.outcome == JoinOutcome::kCameraTimeoutReported && fault.requires_full_stream_reset &&
              normal.IsFullStreamResetRequired() && !fault.publish_eligible &&
              fault.reason == "MCU reported CAM_TIMEOUT with missing camera frame(s)",
              "A matching MCU camera fault must not hide the timeout or log full_reset=0");
    }

    // 3) SW-2: Session warning log appends FormatReportTelemetry (with end=REFUSED) and
    //    AppendJoinAttemptLedger writes SHOT_REFUSED_OR_ABORTED + additive diagnostics.
    {
        auto v4l2_u = std::make_unique<FakeV4L2Ops>();
        V4L2Mira220Backend backend(std::move(v4l2_u), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "f0", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "f1", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), err);

        FakeBoardClient fboard;
        fboard.fw_version_str = "1.75";
        fboard.ticket_session = 888001u;
        fboard.arm_ack_ns = 1000000000LL;
        int64_t sclock = 1000;
        BoardV4SessionConfig scfg{};
        scfg.mode = SessionMode::kLive;
        scfg.ready_gate.require_ready_ball = false;
        scfg.joiner_cfg.join_deadline_ms = 60;
        scfg.joiner_cfg.heartbeat_interval_ms = 200;
        scfg.joiner_cfg.max_idle_wait_ms = 500;

        const fs::path tmp_root = fs::temp_directory_path() / "pitrac_v4_sw123_ledger_test";
        std::error_code rm_ec;
        fs::remove_all(tmp_root, rm_ec);

        DatasetArchiveMetadata ameta{};
        ameta.tag = "sw123_test";
        ameta.captured_utc = "2026-12-14T18:00:00.000Z";
        ameta.beam_duty_pct = 15;

        std::vector<std::string> warnings;
        bool ledger_written = false;
        BoardV4SessionHooks shooks{};
        shooks.log = [&](const std::string& lvl, const std::string& msg) {
            if (lvl == "warning") warnings.push_back(msg);
        };
        shooks.archive_non_clean_join = [&](const JoinedShotBundle& b) {
            std::string lerr;
            ledger_written = AppendJoinAttemptLedger(tmp_root.string(), b, nullptr, "", ameta, lerr);
            CHECK(ledger_written, "AppendJoinAttemptLedger failed: " + lerr);
        };

        StereoRigCalibration rig{};
        rig.cam0.fx = rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0; rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.world_registered = true;
        BoardV4SessionController ctrl(backend, fboard, rig, scfg, shooks,
                                      [&]() { sclock += 20; return sclock; });
        CHECK(ctrl.Start(err), err);

        // Inject REFUSED report on first arm.
        fboard.on_arm = [&](bool, uint32_t) {
            if (!fboard.reports.empty()) return;
            BoardShotReport r{};
            r.mcu_session = fboard.ticket_session;
            r.shot_seq = 55u;
            r.trigger_kind = TriggerKind::kDetected;
            r.strobe_mode = StrobeMode::kLive;
            r.cam_outcome = CamHandshakeOutcome::kAborted;
            r.completion_state = BurstCompletionState::kAborted;
            r.mcu_end_name = "REFUSED";
            r.cmp_transit_us = 9123u;
            r.v_beam_mps = 4.321;
            r.detect_quality = static_cast<uint16_t>(0x0021u);
            r.used_fallback = true;
            ShotExtTelemetry ext{};
            ext.boot_session_id = fboard.ticket_session;
            ext.shot_seq = 55u;
            ext.trigger_source_name = "optical";
            ext.sat_history_name = "none";
            ext.profile_executed = 0;
            ext.fallback_reason = 7;
            r.shot_ext = ext;
            fboard.reports.push_back(r);
            fboard.mcu_armed = false;
        };

        const SessionStepReport sr = ctrl.StepOnce();
        CHECK(sr.join_outcome == JoinOutcome::kShotRefusedOrAborted && sr.recovered_this_step && ledger_written,
              "Session controller must classify REFUSED non-clean join, archive attempt, and recover");

        bool found_diag_warning = false;
        for (const auto& w : warnings) {
            if (w.find("Board v4 non-clean join") != std::string::npos &&
                w.find("full_reset=0") != std::string::npos &&
                w.find("end=REFUSED") != std::string::npos &&
                w.find("cmp_us=9123") != std::string::npos &&
                w.find("v_beam=4.32m/s") != std::string::npos &&
                w.find("q=0x0021") != std::string::npos &&
                w.find("fb=1") != std::string::npos &&
                w.find("ext(") != std::string::npos) {
                found_diag_warning = true;
            }
        }
        CHECK(found_diag_warning, "Non-clean join warning log must include FormatReportTelemetry with end=REFUSED");

        std::ifstream lfs(tmp_root / "attempts.jsonl");
        std::string line;
        CHECK(std::getline(lfs, line), "attempts.jsonl must contain the refused attempt");
        for (const char* tok : {
                 "\"outcome\":\"SHOT_REFUSED_OR_ABORTED\"",
                 "\"event_key\":\"s888001:q55:g1\"",
                 "\"has_cam0\":false",
                 "\"has_cam1\":false",
                 "\"has_report\":true",
                 "\"mcu_end_name\":\"REFUSED\"",
                 "\"shot_seq\":55",
                 "\"cmp_transit_us\":9123",
                 "\"v_beam_mps\":4.3210",
                 "\"detect_quality\":33",
                 "\"used_fallback\":true",
                 "\"profile_executed\":0",
                 "\"fallback_reason\":7"}) {
            CHECK(line.find(tok) != std::string::npos,
                  std::string("attempts.jsonl missing additive diagnostic token: ") + tok + " in " + line);
        }
        lfs.close();
        JoinedShotBundle escaped{};
        escaped.outcome = JoinOutcome::kShotRefusedOrAborted;
        escaped.report.emplace();
        escaped.report->mcu_end_name = "UNKNOWN\"\\\n";
        escaped.report->v_beam_mps = std::numeric_limits<double>::quiet_NaN();
        CHECK(AppendJoinAttemptLedger(tmp_root.string(), escaped, nullptr, "", ameta, err), err);
        std::ifstream ledger(tmp_root / "attempts.jsonl");
        CHECK(std::getline(ledger, line) && std::getline(ledger, line) &&
              line.find(R"("mcu_end_name":"UNKNOWN\"\\\n")") != std::string::npos &&
              line.find("\"v_beam_mps\":null") != std::string::npos &&
              line.find("\"profile_executed\"") == std::string::npos && !std::getline(ledger, line),
              "Unknown end names must be escaped, nonfinite speeds null and absent extensions omitted");
        ledger.close();
        ctrl.Stop();
        fs::remove_all(tmp_root, rm_ec);
    }

    // 4) SW-3: current_verified respects shot_ext watched/unwatched masks and peak_ma == 0xFFFF
    //    (including pulses between 28 ms and 30 ms on FW 1.75), plus fw_version inference.
    {
        const std::string rep_175_json = R"({
            "ok": true,
            "data": {
                "seq": 21, "t_ms": 220000, "mcu_session": 555123, "host_generation": 2,
                "fw_version_str": "1.75",
                "live": true, "test": false, "end_name": "FIRED",
                "t_cam_ns": 250000, "speed_valid": true, "speed_mps": 3.2,
                "pulses": [
                    {"t_rise_us": 0,     "width_us": 20, "peak_ma": 9000},
                    {"t_rise_us": 5000,  "width_us": 20, "peak_ma": 9000},
                    {"t_rise_us": 10000, "width_us": 20, "peak_ma": 65535},
                    {"t_rise_us": 27980, "width_us": 20, "peak_ma": 9000},
                    {"t_rise_us": 28500, "width_us": 20, "peak_ma": 65535},
                    {"t_rise_us": 29500, "width_us": 20, "peak_ma": 9000}
                ],
                "shot_ext": {
                    "ext_version": 1, "boot_session_id": 555123, "sup_session_id": 1,
                    "attempt_gen": 2, "shot_seq": 21, "t_ms": 220000,
                    "trigger_mode_requested": 1, "trigger_source_actual": 1, "trigger_source_name": "optical",
                    "mic_decision_reason": 0, "sat_history": 0, "sat_history_name": "none",
                    "sat_samples_truthful": 0, "profile_requested": 1, "profile_executed": 1,
                    "fallback_reason": 0, "first_delay_time_ref": 1, "evidence_flags": 1,
                    "arm_beam_cfg_duty_pm": 250, "arm_beam_applied_duty_pm": 250, "trig_beam_applied_duty_pm": 250,
                    "mic_rise_us": null, "mic_onset_t_ms": null, "warmup_ms": 10,
                    "trigger_latency_us": 100, "analysis_us": 100, "recovery_ms": null,
                    "watched_pulse_mask": 13, "unwatched_pulse_mask": 50,
                    "n_pulses_programmed": 6, "n_pulses_watched": 3, "n_pulses_unwatched": 3,
                    "hand": "RH", "speed_quality_code": 1
                }
            }
        })";
        // watched_pulse_mask = 13 (0b001101 -> bits 0,2,3 set); unwatched_pulse_mask = 50 (0b110010 -> bits 1,4,5 set)
        // p[0]: 0..20, peak=9000, watched=1, unwatched=0 -> true
        // p[1]: 5000..5020, peak=9000, unwatched=1 -> false (shot_ext unwatched_pulse_mask overrides peak_ma!)
        // p[2]: 10000..10020, peak=65535, watched=1 -> false (peak_ma==0xFFFF overrides watched_pulse_mask!)
        // p[3]: 27980..28000, peak=9000, watched=1, unwatched=0 -> true (exact FW 1.75 28 ms boundary)
        // p[4]: 28500..28520, peak=65535, unwatched=1 -> false (28..30 ms unwatched on FW 1.75)
        // p[5]: 29500..29520, peak=9000, unwatched=1 -> false (28..30 ms unwatched + > 28 ms window on FW 1.75)
        std::optional<BoardShotReport> rep175;
        std::string perr;
        CHECK(ParseShotReportResponseJson(rep_175_json, rep175, perr) && rep175.has_value(),
              "FW 1.75 report with shot_ext failed to parse: " + perr);
        CHECK(rep175->adc_watch_window_us == 28000.0 && rep175->mcu_end_name == "FIRED",
              "FW 1.75 report must record adc_watch_window_us == 28000.0 and mcu_end_name == FIRED");
        const auto& p = rep175->scheduled_pulses;
        CHECK(p.size() == 6u &&
              p[0].current_verified &&
              !p[1].current_verified &&
              !p[2].current_verified &&
              p[3].current_verified &&
              !p[4].current_verified &&
              !p[5].current_verified,
              "current_verified must enforce shot_ext masks, 0xFFFF sentinel, and FW 1.75 28 ms window");

        // FW 1.74 report with pulse at 28500..28520 marked watched by shot_ext:
        // - without fw_version -> shot_ext infers 30000.0 and verifies pulse 1
        // - with fallback fw_version_str="1.75" -> enforces 28000.0 and rejects pulse 1 fail-closed!
        const std::string rep_174_29ms_json = R"({
            "ok": true,
            "data": {
                "seq": 22, "t_ms": 225000, "mcu_session": 555123, "host_generation": 3,
                "live": true, "test": false, "end_name": "FIRED",
                "pulses": [
                    {"t_rise_us": 0,     "width_us": 20, "peak_ma": 9000},
                    {"t_rise_us": 28500, "width_us": 20, "peak_ma": 9000}
                ],
                "shot_ext": {
                    "ext_version": 1, "boot_session_id": 555123, "sup_session_id": 1,
                    "attempt_gen": 3, "shot_seq": 22, "t_ms": 225000,
                    "trigger_mode_requested": 1, "trigger_source_actual": 1, "trigger_source_name": "optical",
                    "mic_decision_reason": 0, "sat_history": 0, "sat_history_name": "none",
                    "sat_samples_truthful": 0, "profile_requested": 1, "profile_executed": 1,
                    "fallback_reason": 0, "first_delay_time_ref": 1, "evidence_flags": 1,
                    "arm_beam_cfg_duty_pm": 250, "arm_beam_applied_duty_pm": 250, "trig_beam_applied_duty_pm": 250,
                    "mic_rise_us": null, "mic_onset_t_ms": null, "warmup_ms": 10,
                    "trigger_latency_us": 100, "analysis_us": 100, "recovery_ms": null,
                    "watched_pulse_mask": 3, "unwatched_pulse_mask": 0,
                    "n_pulses_programmed": 2, "n_pulses_watched": 2, "n_pulses_unwatched": 0,
                    "hand": "RH", "speed_quality_code": 1
                }
            }
        })";
        std::optional<BoardShotReport> r174_inf, r175_ov;
        CHECK(ParseShotReportResponseJson(rep_174_29ms_json, r174_inf, perr) && r174_inf &&
              r174_inf->adc_watch_window_us == 30000.0 &&
              r174_inf->scheduled_pulses[0].current_verified &&
              r174_inf->scheduled_pulses[1].current_verified,
              "Authentic FW 1.74 shot_ext watching a 28.5 ms pulse must infer 30000.0 us window");
        CHECK(ParseShotReportResponseJson(rep_174_29ms_json, r175_ov, perr, "1.75") && r175_ov &&
              r175_ov->adc_watch_window_us == 28000.0 &&
              r175_ov->scheduled_pulses[0].current_verified &&
              !r175_ov->scheduled_pulses[1].current_verified,
              "Explicit FW 1.75 status fallback must enforce 28000.0 us watch window fail-closed");
        // FW watches by rising edge; a straddling pulse can have a valid mask
        // and peak on either image. It does not prove the legacy 30 ms limit.
        std::string straddle = rep_174_29ms_json;
        straddle.replace(straddle.find("28500"), 5, "27981");
        CHECK(ParseShotReportResponseJson(straddle, r175_ov, perr) && r175_ov &&
              r175_ov->adc_watch_window_us == 28000.0 && !r175_ov->scheduled_pulses[1].current_verified,
              "A watched 27981..28001 us pulse must not widen the default window");

        // Packed integer fw_version ((1 << 16) | 74 = 65610 vs (1 << 16) | 75 = 65611)
        const std::string int_ver_74 =
            R"({"ok":true,"data":{"seq":23,"mcu_session":555123,"live":true,"test":false,"end_name":"FIRED","fw_version":65610,"pulses":[{"t_rise_us":29980,"width_us":20,"peak_ma":9000}]}})";
        const std::string int_ver_75 =
            R"({"ok":true,"data":{"seq":24,"mcu_session":555123,"live":true,"test":false,"end_name":"FIRED","fw_version":65611,"pulses":[{"t_rise_us":29980,"width_us":20,"peak_ma":9000}]}})";
        std::optional<BoardShotReport> rv74, rv75;
        CHECK(ParseShotReportResponseJson(int_ver_74, rv74, perr) && rv74 &&
              rv74->adc_watch_window_us == 30000.0 && rv74->scheduled_pulses[0].current_verified,
              "Packed fw_version 1.74 must resolve 30000.0 us watch window");
        CHECK(ParseShotReportResponseJson(int_ver_75, rv75, perr) && rv75 &&
              rv75->adc_watch_window_us == 28000.0 && !rv75->scheduled_pulses[0].current_verified,
              "Packed fw_version 1.75 must resolve 28000.0 us watch window");

        BoardStatusSnapshot status{};
        CHECK(ParseBoardStatusResponseJson(
                  R"({"ok":true,"data":{"reachable":true,"stale":false,"transport_epoch":2,"capabilities":{"fw_version":65610}}})",
                  status) && status.fw_version_str == "1.74",
              "Status-only packed version must supply the correct legacy fallback");
        const std::string prefix =
            R"({"ok":true,"data":{"seq":25,"mcu_session":555123,"live":true,"test":false,"end_name":"FIRED",)";
        const std::string tail = R"("pulses":[{"t_rise_us":28500,"width_us":20,"peak_ma":9000}]}})";
        for (const char* evidence : {R"("fw_version_str":"0.0",)",
                                     R"("fw_version_str":"1.75","adc_watch_window_us":30000,)",
                                     R"("adc_watch_window_us":300000,)"}) {
            CHECK(ParseShotReportResponseJson(prefix + evidence + tail, rv75, perr) && rv75 &&
                  rv75->adc_watch_window_us == 28000.0 && !rv75->scheduled_pulses[0].current_verified,
                  std::string("Untrusted evidence must not widen the 28 ms window: ") + evidence);
        }
        // Isolate each mask: neither a missing watched bit nor a conflicting
        // unwatched bit is proof, even with an in-window, positive peak.
        const std::pair<const char*, size_t> cases[] = {{"12", 0}, {"15", 1}};
        for (const auto& [mask, index] : cases) {
            std::string masks = rep_175_json;
            masks.replace(masks.find("13, \"unwatched_pulse_mask\""), 2, mask);
            CHECK(ParseShotReportResponseJson(masks, rv75, perr) && rv75 &&
                  !rv75->scheduled_pulses[index].current_verified,
                  "Both watched and not-unwatched must independently hold");
        }
    }

    // 5) Backwards compatibility: existing v1.74 meta.json with 30000.0 adc_watch_window_us
    //    and without mcu_end_name round-trips cleanly, AND new SHOT_REFUSED_OR_ABORTED +
    //    mcu_end_name round-trips cleanly through SerializeDatasetShotMetaJson / ParseDatasetShotMetaJson.
    {
        JoinedShotBundle legacy_b{};
        legacy_b.generation = 9;
        legacy_b.outcome = JoinOutcome::kJoinedClean;
        legacy_b.trigger_kind = TriggerKind::kDetected;
        legacy_b.strobe_mode = StrobeMode::kLive;
        legacy_b.publish_eligible = true;
        BoardShotReport legacy_r{};
        legacy_r.mcu_session = 9009u;
        legacy_r.shot_seq = 4u;
        legacy_r.host_generation = 9u;
        legacy_r.trigger_kind = TriggerKind::kDetected;
        legacy_r.strobe_mode = StrobeMode::kLive;
        legacy_r.cam_outcome = CamHandshakeOutcome::kDone;
        legacy_r.completion_state = BurstCompletionState::kComplete;
        legacy_r.adc_watch_window_us = 30000.0;
        legacy_r.scheduled_pulses = {
            {0, 0.0, 20.0, true},
            {1, 29980.0, 20.0, true},
            {2, 35000.0, 20.0, false},
        };
        legacy_b.report = legacy_r;
        legacy_b.event_key = legacy_r.BuildEventKey();

        V2ProcessedShot ps{};
        DatasetArchiveMetadata dm{};
        DatasetArchiveFileRefs refs{};
        std::string meta_v174 = SerializeDatasetShotMetaJson(legacy_b, {}, {}, ps, refs, dm);
        // Simulate pre-SW-2 v1.74 archive that had no "mcu_end_name" field at all.
        const std::string empty_end = ",\"mcu_end_name\":null";
        const size_t en_pos = meta_v174.find(empty_end);
        CHECK(en_pos != std::string::npos, "Empty mcu_end_name must serialize cleanly");
        meta_v174.erase(en_pos, empty_end.size());
        CHECK(meta_v174.find("\"adc_watch_window_us\":30000.000") != std::string::npos,
              "v1.74 archive fixture must contain 30000.000 adc_watch_window_us");

        ReplayShotMetadata loaded_174{};
        std::string load_err;
        CHECK(ParseDatasetShotMetaJson(meta_v174, loaded_174, load_err) &&
              loaded_174.bundle.report.has_value() &&
              loaded_174.bundle.report->adc_watch_window_us == 30000.0 &&
              loaded_174.bundle.report->mcu_end_name.empty() &&
              loaded_174.bundle.report->scheduled_pulses.size() == 3u &&
              loaded_174.bundle.report->scheduled_pulses[1].current_verified &&
              !loaded_174.bundle.report->scheduled_pulses[2].current_verified,
              "Archived v1.74 30000.0 meta.json without mcu_end_name must round-trip with exact parity: " + load_err);

        // Round-trip new JoinOutcome::kShotRefusedOrAborted + mcu_end_name="REFUSED"
        JoinedShotBundle ref_b = legacy_b;
        ref_b.outcome = JoinOutcome::kShotRefusedOrAborted;
        ref_b.publish_eligible = false;
        ref_b.report->cam_outcome = CamHandshakeOutcome::kAborted;
        ref_b.report->completion_state = BurstCompletionState::kAborted;
        ref_b.report->mcu_end_name = "REFUSED";
        ref_b.report->adc_watch_window_us = 28000.0;
        ref_b.report->scheduled_pulses.clear();
        const std::string meta_ref = SerializeDatasetShotMetaJson(ref_b, {}, {}, ps, refs, dm);
        CHECK(meta_ref.find("\"outcome\":\"SHOT_REFUSED_OR_ABORTED\"") != std::string::npos &&
              meta_ref.find("\"mcu_end_name\":\"REFUSED\"") != std::string::npos &&
              meta_ref.find("\"adc_watch_window_us\":28000.000") != std::string::npos,
              "Serialized refused meta.json missing SHOT_REFUSED_OR_ABORTED / mcu_end_name / 28000.000");
        ReplayShotMetadata loaded_ref{};
        CHECK(ParseDatasetShotMetaJson(meta_ref, loaded_ref, load_err) &&
              loaded_ref.bundle.outcome == JoinOutcome::kShotRefusedOrAborted &&
              loaded_ref.bundle.report.has_value() &&
              loaded_ref.bundle.report->mcu_end_name == "REFUSED" &&
              loaded_ref.bundle.report->adc_watch_window_us == 28000.0,
              "SHOT_REFUSED_OR_ABORTED + mcu_end_name meta.json must round-trip cleanly: " + load_err);
    }
}

// ---------------------------------------------------------------------------
// 32. SW-1 / SW-2 / SW-3: Asymmetric Z [-24, +108], Pass-1 Non-Early-Break,
//     Guard C Solo Gates, and Tier-2 Multi-Interval + Stereo Joint Omega Solver
// ---------------------------------------------------------------------------
void TestSpinSolverSw1Sw2Sw3() {
    auto make_rig = []() {
        StereoRigCalibration rig{};
        rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        // Pitched CAM1 (~21 deg) matching Board 5 dual-Mira220 pod
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 0.9335804265, -0.3583679495}, {0.0, 0.3583679495, 0.9335804265}}};
        rig.t_10 = {0.0, 0.218, 0.086};
        rig.world_registered = true;
        return rig;
    };
    const StereoRigCalibration rig = make_rig();
    const Mat3d R_cam0_from_w = MatTranspose(rig.R_world_from_cam0);
    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    auto to_cam0 = [&](const Vec3d& pw) -> Vec3d {
        return MatMulVec(R_cam0_from_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
    };
    auto to_cam1 = [&](const Vec3d& pc0) -> Vec3d {
        return {
            rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
            rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
            rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
        };
    };
    auto proj_pair = [&](const Vec3d& pw) {
        const Vec3d pc0 = to_cam0(pw);
        const Vec3d pc1 = to_cam1(pc0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
        constexpr double kBallR = 0.021335;
        BallDetection2D d0{}, d1{};
        d0.cx_px = uv0[0]; d0.cy_px = uv0[1]; d0.radius_px = rig.cam0.fx * kBallR / pc0[2];
        d0.confidence = 0.95f; d0.texture_score = 0.65; d0.blur_px = 1.5;
        d1.cx_px = uv1[0]; d1.cy_px = uv1[1]; d1.radius_px = rig.cam1.fx * kBallR / pc1[2];
        d1.confidence = 0.95f; d1.texture_score = 0.65; d1.blur_px = 1.5;
        return std::make_pair(d0, d1);
    };
    auto make_bundle = [&](const std::string& key, const std::vector<ScheduledPulse>& ps) {
        JoinedShotBundle b{};
        b.event_key = key;
        b.outcome = JoinOutcome::kJoinedClean;
        b.trigger_kind = TriggerKind::kDetected;
        b.strobe_mode = StrobeMode::kLive;
        b.publish_eligible = true;
        BoardShotReport r{};
        r.trigger_kind = TriggerKind::kDetected;
        r.strobe_mode = StrobeMode::kLive;
        r.cam_outcome = CamHandshakeOutcome::kDone;
        r.completion_state = BurstCompletionState::kComplete;
        r.scheduled_pulses = ps;
        b.report = r;
        return b;
    };
    auto r_mid_for = [&](CameraRole role, const Vec3d& pwA, const Vec3d& pwB,
                         const Vec3d& omega_w, double dt_s) -> Mat3d {
        const Vec3d pA = (role == CameraRole::kCam0) ? to_cam0(pwA) : to_cam1(to_cam0(pwA));
        const Vec3d pB = (role == CameraRole::kCam0) ? to_cam0(pwB) : to_cam1(to_cam0(pwB));
        const Mat3d R_wm = MatMul(
            (role == CameraRole::kCam0) ? rig.R_world_from_cam0 : R_wc1,
            BuildCameraFromMidSpinBasis(pA, pB));
        const Mat3d R_w = RodriguesExp({omega_w[0] * dt_s, omega_w[1] * dt_s, omega_w[2] * dt_s});
        return MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
    };

    // --- 1. SW-2: Asymmetric Z in [-24, +108] deg grid, Z=+78 deg lock, out-of-range reject, RH/LH sign & 3.512 ms alias ---
    {
        const auto grid = BuildWideSearchCoarseEulerGridDeg(-24.0, 108.0, 24.0, 6.0, 8.0);
        CHECK(grid.size() == 1127u, "Asymmetric [-24, +108] x [-24, +24] coarse grid must have 23*7*7 = 1,127 poses, got " +
              std::to_string(grid.size()));

        const SpinZRangeDeg rh_range{-24.0, 108.0};
        bool found_z78 = false;
        for (const auto& e : grid) {
            CHECK(IsSpinZAngleInRange(e[2], rh_range), "Coarse grid pose Z outside [-24, +108] deg");
            CHECK(std::abs(e[0]) <= 24.0 + 1e-9 && std::abs(e[1]) <= 24.0 + 1e-9, "Coarse grid XY outside [-24, +24] deg");
            if (std::abs(e[0]) < 1e-9 && std::abs(e[1]) < 1e-9 && std::abs(e[2] - 78.0) < 1e-9) {
                found_z78 = true;
            }
        }
        CHECK(found_z78, "Asymmetric coarse grid MUST include exact Z=+78 deg pose");

        // Evaluate synthetic surface peak at Z=+78 deg on the 1,127-pose grid via EvaluateWidePeakUniqueness
        const Mat3d R_true_78 = SpinEulerDegToMatrix({0.0, 0.0, 78.0});
        std::vector<WidePeakCandidate> cands;
        cands.reserve(grid.size());
        size_t best_i = 0;
        float best_sc = -2.0f;
        for (size_t i = 0; i < grid.size(); ++i) {
            const Mat3d R_i = SpinEulerDegToMatrix(grid[i]);
            const double ang = So3GeodesicAngleDeg(R_i, R_true_78);
            const float sc = static_cast<float>(0.15 + 0.72 * std::exp(-(ang * ang) / (2.0 * 7.0 * 7.0)));
            cands.push_back(WidePeakCandidate{R_i, sc, false});
            if (sc > best_sc) {
                best_sc = sc;
                best_i = i;
            }
        }
        const auto uniq78 = EvaluateWidePeakUniqueness({cands[best_i]}, cands, 0.48f, 0.08f, 15.0);
        const Vec3d locked_euler = SpinMatrixToEulerDeg(uniq78.best_R);
        CHECK(uniq78.unique_lock && std::abs(locked_euler[2] - 78.0) < 1e-6 && uniq78.peak_margin > 0.50f,
              "Asymmetric wide grid MUST uniquely lock Z=+78 deg");

        // Reject outside [-24, +108] deg
        CHECK(IsSpinZAngleInRange(-24.0, rh_range) && IsSpinZAngleInRange(78.0, rh_range) &&
              IsSpinZAngleInRange(108.0, rh_range), "Boundary angles -24, +78, +108 must be in range");
        CHECK(!IsSpinZAngleInRange(-24.5, rh_range) && !IsSpinZAngleInRange(-30.0, rh_range) &&
              !IsSpinZAngleInRange(108.5, rh_range) && !IsSpinZAngleInRange(114.0, rh_range) &&
              !IsSpinZAngleInRange(std::numeric_limits<double>::quiet_NaN(), rh_range),
              "Angles outside [-24, +108] deg and NaN MUST be rejected");

        // Handedness-aware Z range on both CAM0 and pitched CAM1
        const Mat3d R_wm0 = MatMul(rig.R_world_from_cam0, SpinSurfaceToOpticalBasis());
        const Mat3d R_wm1 = MatMul(R_wc1, SpinSurfaceToOpticalBasis());
        const auto r0_rh = ComputeCameraSpinZRangeDeg(R_wm0, {1.0, 0.0, 0.0});
        const auto r1_rh = ComputeCameraSpinZRangeDeg(R_wm1, {1.0, 0.0, 0.0});
        const auto r0_lh = ComputeCameraSpinZRangeDeg(R_wm0, {-1.0, 0.0, 0.0});
        const auto r1_lh = ComputeCameraSpinZRangeDeg(R_wm1, {-1.0, 0.0, 0.0});
        CHECK(r0_rh.z_min_deg == -24.0 && r0_rh.z_max_deg == 108.0 &&
              r1_rh.z_min_deg == -24.0 && r1_rh.z_max_deg == 108.0,
              "RH Board v4 CAM0 & CAM1 must both map backspin to Z in [-24, +108] deg");
        CHECK(r0_lh.z_min_deg == -108.0 && r0_lh.z_max_deg == 24.0 &&
              r1_lh.z_min_deg == -108.0 && r1_lh.z_max_deg == 24.0,
              "LH Board v4 CAM0 & CAM1 must both mirror backspin to Z in [-108, +24] deg");
        // Camera looking along flight line (orthogonal to backspin axis) -> symmetric [-108, +108]
        const auto r_perp = ComputeCameraSpinZRangeDeg(R_wm0, {0.0, 1.0, 0.0});
        CHECK(r_perp.z_min_deg == -108.0 && r_perp.z_max_deg == 108.0,
              "Orthogonal camera orientation must fall back to symmetric [-108, +108] deg");
        const auto unknown = ComputeCameraSpinZRangeDeg(Mat3d{}, {1.0, 0.0, 0.0});
        CHECK(unknown.z_min_deg == -108.0 && unknown.z_max_deg == 108.0,
              "Unknown camera orientation must not assume right-handed backspin");

        // SpinGateConfig::max_step_angle_deg == 115.0 while IsSingleIntervalSpinAliased stays at 3.512 ms
        const SpinGateConfig def_cfg{};
        CHECK(def_cfg.max_step_angle_deg == 115.0 &&
              def_cfg.min_solo_match_score == 0.52f &&
              def_cfg.min_solo_peak_margin == 0.10f,
              "SW-1/SW-2 SpinGateConfig defaults mismatch");
        CHECK(!IsSingleIntervalSpinAliased(3511.5e-6, def_cfg), "3511.5 us must NOT be aliased");
        CHECK(!IsSingleIntervalSpinAliased(std::nextafter(0.003512, 0.0), def_cfg),
              "The inclusive threshold must be exactly 3.512 ms");
        CHECK(IsSingleIntervalSpinAliased(3512e-6, def_cfg), "3512 us MUST remain aliased");
    }

    // Build a 5-ball alt_56 [56, 98, 65, 79] mm @ 30 m/s forward airborne shot
    // Midpoints: 0, 1867, 5133, 7300, 9933 us -> dts: 1.867, 3.266, 2.167, 2.633 ms (all < 3.512 ms!)
    const std::vector<ScheduledPulse> alt56_pulses = {
        {0,    0.0, 20.0, true},
        {1, 1867.0, 20.0, true},
        {2, 5133.0, 20.0, true},
        {3, 7300.0, 20.0, true},
        {4, 9933.0, 20.0, true},
    };
    const Vec3d p0_a = {-0.14, 0.0, 0.04};
    const double vla_12 = 12.0 * kPi / 180.0;
    const Vec3d v_a = {30.0 * std::cos(vla_12), 0.0, 30.0 * std::sin(vla_12)};
    std::vector<Vec3d> wpts_a(5);
    std::vector<BallDetection2D> d0_a(5), d1_a(5);
    for (size_t k = 0; k < 5u; ++k) {
        const double t = (alt56_pulses[k].NominalMidpointUs() - alt56_pulses[0].NominalMidpointUs()) * 1e-6;
        wpts_a[k] = {p0_a[0] + v_a[0] * t, p0_a[1] + v_a[1] * t, p0_a[2] + v_a[2] * t - 0.5 * 9.80665 * t * t};
        auto pr = proj_pair(wpts_a[k]);
        d0_a[k] = pr.first;
        d1_a[k] = pr.second;
    }
    auto idx_of_a = [&](CameraRole role, const BallDetection2D& det) -> size_t {
        const auto& arr = (role == CameraRole::kCam0) ? d0_a : d1_a;
        for (size_t k = 0; k < arr.size(); ++k) {
            if (std::abs(det.cx_px - arr[k].cx_px) < 1.5 && std::abs(det.cy_px - arr[k].cy_px) < 1.5) return k;
        }
        return 99u;
    };
    const double rpm_to_rad = (2.0 * kPi) / 60.0;

    // --- 2. SW-1: Pass-1 MUST NOT break early on PASS1_SINGLE_VIEW when a later pair is PASS1_STEREO_AGREED (B5 q7) ---
    {
        const Vec3d om_biased = {0.0, -2345.0 * rpm_to_rad, 0.0};
        const Vec3d om_true0 = {0.0, -2007.0 * rpm_to_rad, 0.0};
        const Vec3d om_true1 = {0.0, -2172.0 * rpm_to_rad, 0.0};  // 165 RPM stereo diff <= tol
        int wide_calls = 0;
        SameCameraSpinPredictFn b5q7_cb = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                              const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            const double dt = (alt56_pulses[p + 1].NominalMidpointUs() - alt56_pulses[p].NominalMidpointUs()) * 1e-6;
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (p == 1u) {
                if (role == CameraRole::kCam0) {
                    sp.match_score = 0.504f;
                    sp.R_mid = r_mid_for(role, wpts_a[1], wpts_a[2], om_biased, dt);
                } else {
                    sp.match_score = 0.029f;
                }
            } else if (p == 3u) {
                sp.match_score = (role == CameraRole::kCam0) ? 0.757f : 0.526f;
                sp.R_mid = r_mid_for(role, wpts_a[3], wpts_a[4],
                                     (role == CameraRole::kCam0) ? om_true0 : om_true1, dt);
            } else {
                sp.match_score = 0.20f;
            }
            return sp;
        };
        SameCameraSpinWidePredictFn spy_wide = [&](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                                   const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
            ++wide_calls;
            return {};
        };
        const auto s_q7 = ProcessJoinedShotBundle(
            make_bundle("sw1:b5q7", alt56_pulses), rig, d0_a, d1_a, {}, b5q7_cb, {}, spy_wide);
        CHECK(s_q7.validity.spin && s_q7.spin_source == "PASS1_STEREO_AGREED" &&
              s_q7.back_spin_rpm.has_value() && std::abs(*s_q7.back_spin_rpm - 2007) <= 15 &&
              wide_calls == 0,
              "SW-1 (B5 q7): Pass-1 must NOT break early on 1->2 single-view; must lock 3->4 PASS1_STEREO_AGREED ~2007 RPM");
    }

    // --- 3. SW-1 Guard C: reject weak margin (<0.10) & negative forward solo, rescue B4 q4, preserve stereo negative ---
    {
        // 3a. B4 q4: Pair 1 false 474 RPM (m=0.001) + Pair 0 true 2798 RPM (sc=0.569, m=0.18) via lazy uniqueness_fn
        const Vec3d om_474 = {0.0, -474.0 * rpm_to_rad, 0.0};
        const Vec3d om_2798 = {0.0, -2798.0 * rpm_to_rad, 0.0};
        SameCameraSpinPredictFn b4q4_cb = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                              const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            const double dt = (alt56_pulses[p + 1].NominalMidpointUs() - alt56_pulses[p].NominalMidpointUs()) * 1e-6;
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (p == 0u && role == CameraRole::kCam0) {
                sp.match_score = 0.569f;
                sp.R_mid = r_mid_for(role, wpts_a[0], wpts_a[1], om_2798, dt);
            } else if (p == 1u && role == CameraRole::kCam0) {
                sp.match_score = 0.620f;  // Higher raw score than 0->1, but margin = 0.001!
                sp.R_mid = r_mid_for(role, wpts_a[1], wpts_a[2], om_474, dt);
            } else {
                sp.match_score = 0.18f;
            }
            return sp;
        };
        V2SpinExtraCallbacks u_cbs{};
        u_cbs.spin_uniqueness_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                       const Vec3d&, const Vec3d&, const Mat3d&, float) -> SpinUniquenessOutput {
            const size_t p = idx_of_a(role, a);
            if (p == 1u) return {true, 0.001f, 8};
            if (p == 0u) return {true, 0.180f, 8};
            return {true, 0.01f, 8};
        };
        const auto s_q4 = ProcessJoinedShotBundle(
            make_bundle("sw1:b4q4", alt56_pulses), rig, d0_a, d1_a, {}, b4q4_cb, {}, nullptr, u_cbs);
        CHECK(s_q4.validity.spin && s_q4.spin_source == "PASS1_SINGLE_VIEW" &&
              s_q4.back_spin_rpm.has_value() && std::abs(*s_q4.back_spin_rpm - 2798) <= 15,
              "SW-1 Guard C (B4 q4): must reject 474 RPM (m=0.001) and accept 0->1 2798 RPM (sc=0.569, m=0.18)");

        // 3b. B3 q29: only low-margin solo (1241 RPM, sc=0.60, m=0.011 < 0.10) -> WITHHELD_GUARD_C
        SameCameraSpinPredictFn b3q29_cb = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                               const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (p == 0u && role == CameraRole::kCam0) {
                const double dt = (alt56_pulses[1].NominalMidpointUs() - alt56_pulses[0].NominalMidpointUs()) * 1e-6;
                sp.match_score = 0.60f;
                sp.peak_margin = 0.011f;
                sp.R_mid = r_mid_for(role, wpts_a[0], wpts_a[1], {0.0, -1241.0 * rpm_to_rad, 0.0}, dt);
            } else {
                sp.match_score = 0.20f;
            }
            return sp;
        };
        const auto s_q29 = ProcessJoinedShotBundle(
            make_bundle("sw1:b3q29", alt56_pulses), rig, d0_a, d1_a, {}, b3q29_cb);
        CHECK(!s_q29.validity.spin && s_q29.spin_source == "WITHHELD_GUARD_C" &&
              std::find(s_q29.spin_rejection_reasons.begin(), s_q29.spin_rejection_reasons.end(),
                        "SOLO_WEAK_PEAK_MARGIN") != s_q29.spin_rejection_reasons.end(),
              "SW-1 Guard C (B3 q29): low margin 0.011 < 0.10 MUST be rejected fail-closed");

        // 3c. B5 q8: forward airborne solo with negative backspin (-661 RPM, sc=0.70, m=0.20) -> rejected!
        int neg_u_calls = 0;
        V2SpinExtraCallbacks spy_u{};
        spy_u.spin_uniqueness_fn = [&](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                       const Vec3d&, const Vec3d&, const Mat3d&, float) -> SpinUniquenessOutput {
            ++neg_u_calls;
            return {true, 0.20f, 8};
        };
        SameCameraSpinPredictFn b5q8_cb = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                              const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (p == 0u && role == CameraRole::kCam0) {
                const double dt = (alt56_pulses[1].NominalMidpointUs() - alt56_pulses[0].NominalMidpointUs()) * 1e-6;
                sp.match_score = 0.70f;
                sp.R_mid = r_mid_for(role, wpts_a[0], wpts_a[1], {0.0, +661.0 * rpm_to_rad, 0.0}, dt);
            } else {
                sp.match_score = 0.20f;
            }
            return sp;
        };
        const auto s_q8 = ProcessJoinedShotBundle(
            make_bundle("sw1:b5q8", alt56_pulses), rig, d0_a, d1_a, {}, b5q8_cb, {}, nullptr, spy_u);
        CHECK(!s_q8.validity.spin && s_q8.spin_source == "WITHHELD_GUARD_C" && neg_u_calls == 0 &&
              std::find(s_q8.spin_rejection_reasons.begin(), s_q8.spin_rejection_reasons.end(),
                        "SOLO_NEGATIVE_BACKSPIN") != s_q8.spin_rejection_reasons.end(),
              "SW-1 Guard C (B5 q8): negative backspin on forward airborne solo MUST be rejected");

        // 3d. Stereo-agreed negative backspin (topped forward ball) stays untouched!
        SameCameraSpinPredictFn stereo_neg_cb = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                    const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (p == 0u) {
                const double dt = (alt56_pulses[1].NominalMidpointUs() - alt56_pulses[0].NominalMidpointUs()) * 1e-6;
                sp.match_score = 0.78f;
                sp.R_mid = r_mid_for(role, wpts_a[0], wpts_a[1], {0.0, +900.0 * rpm_to_rad, 0.0}, dt);
            } else {
                sp.match_score = 0.20f;
            }
            return sp;
        };
        const auto s_sneg = ProcessJoinedShotBundle(
            make_bundle("sw1:stereo_neg", alt56_pulses), rig, d0_a, d1_a, {}, stereo_neg_cb);
        CHECK(s_sneg.validity.spin && s_sneg.spin_source == "PASS1_STEREO_AGREED" &&
              s_sneg.back_spin_rpm.has_value() && std::abs(*s_sneg.back_spin_rpm - (-900)) <= 15,
              "SW-1 Guard C: stereo-agreed negative backspin must remain untouched");

        // 3e. Solo with score 0.505 (< 0.52 Guard C floor) rejected; solo with missing NaN margin rejected!
        SameCameraSpinPredictFn low_solo_cb = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                  const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (p == 0u && role == CameraRole::kCam0) {
                const double dt = (alt56_pulses[1].NominalMidpointUs() - alt56_pulses[0].NominalMidpointUs()) * 1e-6;
                sp.match_score = 0.505f;
                sp.peak_margin = 0.20f;
                sp.R_mid = r_mid_for(role, wpts_a[0], wpts_a[1], om_2798, dt);
            } else {
                sp.match_score = 0.20f;
            }
            return sp;
        };
        const auto s_low = ProcessJoinedShotBundle(
            make_bundle("sw1:lowsolo", alt56_pulses), rig, d0_a, d1_a, {}, low_solo_cb);
        CHECK(!s_low.validity.spin && s_low.spin_source == "WITHHELD_GUARD_C",
              "SW-1 Guard C: solo match_score < 0.52 MUST be rejected");

        // A nearby C4 winner cannot donate its margin to a different Pass-1 rotation.
        auto solo_peak = [&](CameraRole role, const BallDetection2D& a, double rpm, float score) {
            SpinPredictionOutput sp{};
            if (role != CameraRole::kCam0 || idx_of_a(role, a) != 0u) return sp;
            sp.ok = true;
            sp.match_score = score;
            sp.R_mid = r_mid_for(role, wpts_a[0], wpts_a[1], {0.0, -rpm * rpm_to_rad, 0.0}, 0.001867);
            return sp;
        };
        auto nearby_p1 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                             const Vec3d&, const Vec3d&) { return solo_peak(role, a, 300.0, 0.60f); };
        auto nearby_c4 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                             const Vec3d&, const Vec3d&, const Mat3d*) {
            auto sp = solo_peak(role, a, -300.0, 0.75f);
            sp.peak_margin = 0.17f;
            return sp;
        };
        V2SpinExtraCallbacks margin_check{};
        margin_check.spin_uniqueness_fn = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                              const Vec3d&, const Vec3d&, const Mat3d&, float) {
            return SpinUniquenessOutput{true, 0.02f, 8};
        };
        const auto nearby = ProcessJoinedShotBundle(
            make_bundle("sw1:nearby", alt56_pulses), rig, d0_a, d1_a, {}, nearby_p1, {}, nearby_c4, margin_check);
        CHECK(!nearby.validity.spin, "C4 margin 0.17 must not rescue a different solo peak with margin 0.02");
    }

    // --- 4. SW-3: Tier-2 Multi-Interval & Stereo Joint Omega Unwrapper + Strict 3-Tier Hierarchy ---
    {
        // Build a slow wedge shot with ALL intervals aliased (>= 3.512 ms):
        // Midpoints: 0, 4500, 11000 us -> dt01 = 4.5 ms, dt12 = 6.5 ms (ratio 1.44 >= 1.12), dt02 = 11.0 ms (<= 15 ms!)
        const std::vector<ScheduledPulse> slow_pulses = {
            {0,     0.0, 20.0, true},
            {1,  4500.0, 20.0, true},
            {2, 11000.0, 20.0, true},
        };
        const Vec3d p0_s = {-0.08, 0.0, 0.04};
        const double vla_22 = 22.0 * kPi / 180.0;
        const Vec3d v_s = {18.0 * std::cos(vla_22), 0.0, 18.0 * std::sin(vla_22)};
        std::vector<Vec3d> wpts_s(3);
        std::vector<BallDetection2D> d0_s(3), d1_s(3);
        for (size_t k = 0; k < 3u; ++k) {
            const double t = slow_pulses[k].NominalMidpointUs() * 1e-6;
            wpts_s[k] = {p0_s[0] + v_s[0] * t, p0_s[1] + v_s[1] * t, p0_s[2] + v_s[2] * t - 0.5 * 9.80665 * t * t};
            auto pr = proj_pair(wpts_s[k]);
            d0_s[k] = pr.first;
            d1_s[k] = pr.second;
        }
        auto idx_of_s = [&](CameraRole role, const BallDetection2D& det) -> size_t {
            const auto& arr = (role == CameraRole::kCam0) ? d0_s : d1_s;
            for (size_t k = 0; k < arr.size(); ++k) {
                if (std::abs(det.cx_px - arr[k].cx_px) < 1.5 && std::abs(det.cy_px - arr[k].cy_px) < 1.5) return k;
            }
            return 99u;
        };

        const Vec3d om_8500 = {0.0, -8500.0 * rpm_to_rad, 0.0};
        SameCameraSpinPredictFn slow_p1_seed_only_p0 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                           const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t i = idx_of_s(role, a);
            SpinPredictionOutput sp{};
            sp.ok = true;
            // Only CAM1 pair (0,1) locks wrapped angle in Pass-1; CAM0 is anti-correlated
            if (role == CameraRole::kCam1 && i == 0u) {
                const double dt = (slow_pulses[1].NominalMidpointUs() - slow_pulses[0].NominalMidpointUs()) * 1e-6;
                sp.match_score = 0.72f;
                sp.R_mid = r_mid_for(role, wpts_s[0], wpts_s[1], om_8500, dt);
            } else {
                sp.match_score = -0.15f;
            }
            return sp;
        };

        // 4a. B5 q10: CAM0 anti-correlated, ONLY 1 CAM1 interval (0,1) correlates -> Tier 2 & Tier 3 MUST REFUSE!
        V2SpinExtraCallbacks b5q10_cbs{};
        b5q10_cbs.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                            const Vec3d&, const Vec3d&,
                                            const std::vector<Mat3d>& R_cands) -> std::vector<float> {
            const size_t i = idx_of_s(role, a);
            const size_t j = idx_of_s(role, b);
            std::vector<float> out(R_cands.size(), -0.25f);  // CAM0 & other pairs anti-correlated
            if (role == CameraRole::kCam1 && i == 0u && j == 1u) {
                const double dt = (slow_pulses[1].NominalMidpointUs() - slow_pulses[0].NominalMidpointUs()) * 1e-6;
                const Mat3d R_true = r_mid_for(role, wpts_s[0], wpts_s[1], om_8500, dt);
                for (size_t m = 0; m < R_cands.size(); ++m) {
                    const double ang = So3GeodesicAngleDeg(R_cands[m], R_true);
                    out[m] = static_cast<float>(0.10 + 0.65 * std::exp(-(ang * ang) / (2.0 * 6.0 * 6.0)));
                }
            }
            return out;
        };
        const auto s_q10 = ProcessJoinedShotBundle(
            make_bundle("sw3:b5q10", slow_pulses), rig, d0_s, d1_s, {}, slow_p1_seed_only_p0, {}, nullptr, b5q10_cbs);
        CHECK(!s_q10.validity.spin && !s_q10.back_spin_rpm.has_value(),
              "SW-3 (B5 q10): Tier-2 MUST refuse dt >= 3.512 ms when CAM0 is anti-correlated and only 1 interval correlates");

        // 4b. Multi-interval aliased unwrap: CAM0 anti-correlated, CAM1 correlates across BOTH 4.5 ms and 6.5 ms (ratio 1.44)!
        V2SpinExtraCallbacks unwrap_cbs{};
        unwrap_cbs.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                             const Vec3d&, const Vec3d&,
                                             const std::vector<Mat3d>& R_cands) -> std::vector<float> {
            const size_t i = idx_of_s(role, a);
            const size_t j = idx_of_s(role, b);
            std::vector<float> out(R_cands.size(), -0.20f);
            if (role == CameraRole::kCam1 && ((i == 0u && j == 1u) || (i == 1u && j == 2u))) {
                const double dt = (slow_pulses[j].NominalMidpointUs() - slow_pulses[i].NominalMidpointUs()) * 1e-6;
                const Mat3d R_true = r_mid_for(role, wpts_s[i], wpts_s[j], om_8500, dt);
                const float peak = (i == 0u) ? 0.74f : 0.66f;
                for (size_t m = 0; m < R_cands.size(); ++m) {
                    const double ang = So3GeodesicAngleDeg(R_cands[m], R_true);
                    out[m] = static_cast<float>(0.10 + (peak - 0.10f) * std::exp(-(ang * ang) / (2.0 * 6.0 * 6.0)));
                }
            }
            return out;
        };
        const auto s_t2_unwrap = ProcessJoinedShotBundle(
            make_bundle("sw3:t2_unwrap", slow_pulses), rig, d0_s, d1_s, {}, slow_p1_seed_only_p0, {}, nullptr, unwrap_cbs);
        CHECK(s_t2_unwrap.validity.spin && s_t2_unwrap.spin_source == "TIER2_JOINT_OMEGA_UNWRAPPED" &&
              s_t2_unwrap.back_spin_rpm.has_value() && std::abs(*s_t2_unwrap.back_spin_rpm - 8500) <= 60,
              "SW-3: Tier-2 MUST unwrap 8,500 RPM across distinct aliased intervals (4.5 & 6.5 ms), got source=" +
                  s_t2_unwrap.spin_source);

        // Unlike 8500 or 12000 pure backspin, this tilted axis is not in the baseline grid.
        // Its only seed is the Z-rejected, wrapped principal angle of CAM1's first pair.
        const Vec3d tilted = {900.0 * rpm_to_rad, -8300.0 * rpm_to_rad, -500.0 * rpm_to_rad};
        auto wrapped_seed = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                const Vec3d&, const Vec3d&) {
            SpinPredictionOutput sp{};
            if (role == CameraRole::kCam1 && idx_of_s(role, a) == 0u) {
                const auto R = r_mid_for(role, wpts_s[0], wpts_s[1], tilted, 0.0045);
                CHECK(!IsSpinZAngleInRange(SpinMatrixToEulerDeg(R)[2], {}),
                      "Wrapped seed must exercise the Z fallback");
                sp.extra_peaks.push_back({R, 0.72f, false});
            }
            return sp;
        };
        V2SpinExtraCallbacks tilted_cbs{};
        tilted_cbs.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                             const Vec3d&, const Vec3d&, const std::vector<Mat3d>& candidates) {
            const size_t i = idx_of_s(role, a), j = idx_of_s(role, b);
            const double dt = (slow_pulses[j].NominalMidpointUs() - slow_pulses[i].NominalMidpointUs()) * 1e-6;
            const auto expected = r_mid_for(role, wpts_s[i], wpts_s[j], tilted, dt);
            std::vector<float> scores(candidates.size(), 0.10f);
            for (size_t m = 0; m < candidates.size(); ++m) {
                if (So3GeodesicAngleDeg(candidates[m], expected) < 0.5) scores[m] = 0.72f;
            }
            return scores;
        };
        const auto tilted_lock = ProcessJoinedShotBundle(
            make_bundle("sw3:tilted", slow_pulses), rig, d0_s, d1_s, {}, wrapped_seed, {}, nullptr, tilted_cbs);
        CHECK(tilted_lock.validity.spin && tilted_lock.spin_source == "TIER2_JOINT_OMEGA_UNWRAPPED" &&
              tilted_lock.back_spin_rpm == 8300 && tilted_lock.rifle_spin_rpm == 900 && tilted_lock.side_spin_rpm == 500,
              "Tier 2 must recover the off-grid world vector via a nonzero 2*pi*k branch");

        // 4c. Single aliased interval (dt = 4.0 ms only) MUST fail closed even when BOTH CAM0 and CAM1 correlate!
        const std::vector<ScheduledPulse> one_alias_pulses = {{0, 0.0, 20.0, true}, {1, 4000.0, 20.0, true}};
        std::vector<Vec3d> wpts_1a(2);
        std::vector<BallDetection2D> d0_1a(2), d1_1a(2);
        for (size_t k = 0; k < 2u; ++k) {
            const double t = one_alias_pulses[k].NominalMidpointUs() * 1e-6;
            wpts_1a[k] = {p0_s[0] + v_s[0] * t, p0_s[1] + v_s[1] * t, p0_s[2] + v_s[2] * t - 0.5 * 9.80665 * t * t};
            auto pr = proj_pair(wpts_1a[k]);
            d0_1a[k] = pr.first;
            d1_1a[k] = pr.second;
        }
        const Vec3d om_2000 = {0.0, -2000.0 * rpm_to_rad, 0.0};
        V2SpinExtraCallbacks single_alias_cbs{};
        single_alias_cbs.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                                   const Vec3d&, const Vec3d&,
                                                   const std::vector<Mat3d>& R_cands) -> std::vector<float> {
            const Mat3d R_true = r_mid_for(role, wpts_1a[0], wpts_1a[1], om_2000, 0.004);
            std::vector<float> out(R_cands.size(), 0.0f);
            for (size_t m = 0; m < R_cands.size(); ++m) {
                const double ang = So3GeodesicAngleDeg(R_cands[m], R_true);
                out[m] = static_cast<float>(0.10 + 0.72 * std::exp(-(ang * ang) / (2.0 * 6.0 * 6.0)));
            }
            return out;
        };
        const auto s_1a = ProcessJoinedShotBundle(
            make_bundle("sw3:single_alias", one_alias_pulses), rig, d0_1a, d1_1a, {}, nullptr, {}, nullptr, single_alias_cbs);
        CHECK(!s_1a.validity.spin, "SW-3: Single aliased dt (4.0 ms) MUST refuse even if both cameras correlate");

        // 4d. Tier-2 stereo corroboration on non-aliased alt_56 shot (when Pass-1 missed single-pair gate)
        const Vec3d om_3200 = {0.0, -3200.0 * rpm_to_rad, 0.0};
        SameCameraSpinPredictFn weak_p1 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                              const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            const double dt = (alt56_pulses[p + 1].NominalMidpointUs() - alt56_pulses[p].NominalMidpointUs()) * 1e-6;
            SpinPredictionOutput sp{};
            sp.ok = true;
            sp.match_score = 0.44f;  // Below Pass-1 0.50 gate, seeds Tier 2!
            sp.R_mid = r_mid_for(role, wpts_a[p], wpts_a[p + 1], om_3200, dt);
            return sp;
        };
        V2SpinExtraCallbacks stereo_t2_cbs{};
        stereo_t2_cbs.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                                const Vec3d&, const Vec3d&,
                                                const std::vector<Mat3d>& R_cands) -> std::vector<float> {
            const size_t i = idx_of_a(role, a);
            const size_t j = idx_of_a(role, b);
            const double dt = (alt56_pulses[j].NominalMidpointUs() - alt56_pulses[i].NominalMidpointUs()) * 1e-6;
            const Mat3d R_true = r_mid_for(role, wpts_a[i], wpts_a[j], om_3200, dt);
            std::vector<float> out(R_cands.size(), 0.15f);
            if ((i == 0u && j == 1u) || (i == 0u && j == 2u)) {
                const float pk = (role == CameraRole::kCam0) ? 0.62f : 0.57f;
                for (size_t m = 0; m < R_cands.size(); ++m) {
                    const double ang = So3GeodesicAngleDeg(R_cands[m], R_true);
                    out[m] = static_cast<float>(0.15 + (pk - 0.15f) * std::exp(-(ang * ang) / (2.0 * 6.0 * 6.0)));
                }
            }
            return out;
        };
        const auto s_t2_st = ProcessJoinedShotBundle(
            make_bundle("sw3:t2_stereo", alt56_pulses), rig, d0_a, d1_a, {}, weak_p1, {}, nullptr, stereo_t2_cbs);
        CHECK(s_t2_st.validity.spin && s_t2_st.spin_source == "TIER2_JOINT_OMEGA_STEREO" &&
              s_t2_st.back_spin_rpm.has_value() && std::abs(*s_t2_st.back_spin_rpm - 3200) <= 40,
              "SW-3: Tier-2 must corroborate stereo views across pairs to ~3200 RPM, got source=" + s_t2_st.spin_source);

        // 4e. 0.45 floor protection (B3 q32 / B4 q4): noisy blank-ball pairs scoring 0.42 (< 0.45) at 500 RPM
        //     must contribute 0.0 to E2 and NEVER outvote a clean Tier-3 logo solo lock at 2798 RPM!
        const Vec3d om_500 = {0.0, -500.0 * rpm_to_rad, 0.0};
        const Vec3d om_2798 = {0.0, -2798.0 * rpm_to_rad, 0.0};
        SameCameraSpinPredictFn logo_solo_p1 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                   const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            const size_t p = idx_of_a(role, a);
            SpinPredictionOutput sp{};
            sp.ok = true;
            if (p == 0u && role == CameraRole::kCam0) {
                const double dt = (alt56_pulses[1].NominalMidpointUs() - alt56_pulses[0].NominalMidpointUs()) * 1e-6;
                sp.match_score = 0.58f;
                sp.peak_margin = 0.16f;
                sp.R_mid = r_mid_for(role, wpts_a[0], wpts_a[1], om_2798, dt);
            } else {
                sp.match_score = 0.42f;
                const double dt = (alt56_pulses[p + 1].NominalMidpointUs() - alt56_pulses[p].NominalMidpointUs()) * 1e-6;
                sp.R_mid = r_mid_for(role, wpts_a[p], wpts_a[p + 1], om_500, dt);
            }
            return sp;
        };
        V2SpinExtraCallbacks floor45_cbs{};
        floor45_cbs.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                              const Vec3d&, const Vec3d&,
                                              const std::vector<Mat3d>& R_cands) -> std::vector<float> {
            const size_t i = idx_of_a(role, a);
            const size_t j = idx_of_a(role, b);
            const double dt = (alt56_pulses[j].NominalMidpointUs() - alt56_pulses[i].NominalMidpointUs()) * 1e-6;
            std::vector<float> out(R_cands.size(), 0.20f);
            if (role == CameraRole::kCam0 && i == 0u && j == 1u) {
                const Mat3d R_logo = r_mid_for(role, wpts_a[0], wpts_a[1], om_2798, dt);
                for (size_t m = 0; m < R_cands.size(); ++m) {
                    const double ang = So3GeodesicAngleDeg(R_cands[m], R_logo);
                    out[m] = static_cast<float>(0.20 + 0.38 * std::exp(-(ang * ang) / (2.0 * 6.0 * 6.0)));
                }
            } else {
                // Blank-ball pairs all peak at 0.42 (< 0.45 floor!) around false 500 RPM
                const Mat3d R_blank = r_mid_for(role, wpts_a[i], wpts_a[j], om_500, dt);
                for (size_t m = 0; m < R_cands.size(); ++m) {
                    const double ang = So3GeodesicAngleDeg(R_cands[m], R_blank);
                    out[m] = static_cast<float>(0.20 + 0.22 * std::exp(-(ang * ang) / (2.0 * 8.0 * 8.0)));
                }
            }
            return out;
        };
        const auto s_floor = ProcessJoinedShotBundle(
            make_bundle("sw3:floor45", alt56_pulses), rig, d0_a, d1_a, {}, logo_solo_p1, {}, nullptr, floor45_cbs);
        CHECK(s_floor.validity.spin && s_floor.spin_source == "PASS1_SINGLE_VIEW" &&
              s_floor.back_spin_rpm.has_value() && std::abs(*s_floor.back_spin_rpm - 2798) <= 15,
              "SW-3 (B3 q32/B4 q4): 0.42 blank-ball pairs (<0.45 floor) must NEVER outvote a clean 2798 RPM logo solo lock");
    }

    // Sample known, narrow peaks in the identity midpoint frame, independently of seed order.
    {
        JointOmegaConfig cfg{};
        cfg.forward_airborne_shot = true;
        std::vector<JointOmegaObservation> obs(2);
        obs[1].role = CameraRole::kCam1;
        obs[0].dt_sec = obs[1].dt_sec = 0.002;
        auto solve = [&](double first_rpm, double other_rpm, float cam1_first, float cam1_other) {
            return SolveJointWorldOmegaSpin(obs, {}, {1.0, 0.0, 0.0}, {}, cfg,
                [&](size_t p, const std::vector<Mat3d>& rotations) {
                    std::vector<float> scores;
                    for (const auto& R : rotations) {
                        const double rpm = -RodriguesLog(R)[1] / (rpm_to_rad * obs[p].dt_sec);
                        if (std::abs(rpm - first_rpm) < 0.01) scores.push_back(p ? cam1_first : 0.80f);
                        else if (std::abs(rpm - other_rpm) < 0.01) scores.push_back(p ? cam1_other : 0.01f);
                        else scores.push_back(0.01f);
                    }
                    return scores;
                });
        };
        const auto disputed = solve(-2000.0, 3000.0, 0.49f, 0.55f);
        CHECK(!disputed.valid && !disputed.stereo_corroborated,
              "CAM1 peaking 5000 RPM away must not authorize negative backspin via a 0.49 shoulder");
        const auto agreed = solve(-2000.0, 3000.0, 0.70f, 0.55f);
        CHECK(agreed.valid && agreed.stereo_corroborated && agreed.estimate.back_spin_rpm < 0.0,
              "Genuinely stereo-agreed negative backspin must remain valid");
        const auto close = solve(3000.0, 3500.0, 0.46f, 0.78f);
        CHECK(!close.valid && close.rejection_reason == "TIER2_WEAK_PEAK_MARGIN",
              "A competitor exactly 500 RPM away must count against the E2 margin");
        CHECK_NEAR(close.best_e2, 0.35 * 0.35 + 0.01 * 0.01, 1e-6, "Incorrect squared excess at 0.45");
        CHECK_NEAR(close.second_best_e2, 0.33 * 0.33, 1e-6, "Incorrect 500-RPM competitor score");
        obs[1].role = CameraRole::kCam0;
        obs[0].dt_sec = 5000.0 * 1e-6;
        obs[1].dt_sec = 5600.0 * 1e-6;
        const auto exact_ratio = solve(3000.0, 1000.0, 0.75f, 0.01f);
        CHECK(exact_ratio.valid && exact_ratio.multi_interval_corroborated,
              "Exactly 5600 / 5000 us must satisfy the inclusive 1.12 ratio");
        obs[1].dt_sec = 5599.5e-6;
        CHECK(!solve(3000.0, 1000.0, 0.75f, 0.01f).valid, "Below 1.12 must not unwrap");
    }
}

// ---------------------------------------------------------------------------
// 33. Linear RAW12 Ball Refiner & Crop Extraction + Opt-In ready_gate=mat_mark_bypass
// ---------------------------------------------------------------------------
void TestRaw12LinearRefinerCropAndReadyGateMatMarkBypass() {
    auto pack_y12p = [](const std::vector<uint16_t>& img, uint32_t w, uint32_t h) {
        const size_t row_bytes = (static_cast<size_t>(w) * 3u) / 2u;
        std::vector<uint8_t> out(row_bytes * static_cast<size_t>(h), 0u);
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* dst = out.data() + static_cast<size_t>(y) * row_bytes;
            const uint16_t* src = img.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; x += 2u) {
                const uint16_t r0 = std::min<uint16_t>(src[x], 4095u);
                const uint16_t r1 = std::min<uint16_t>(src[x + 1u], 4095u);
                dst[0] = static_cast<uint8_t>(r0 >> 4);
                dst[1] = static_cast<uint8_t>(r1 >> 4);
                dst[2] = static_cast<uint8_t>((r0 & 0x0Fu) | ((r1 & 0x0Fu) << 4));
                dst += 3;
            }
        }
        return out;
    };

    // --- Part 1: Bright ball at lin12 = 1200 DN clips grey8 @ gain=8 (255 DN) yet is UNCLIPPED in RAW12 ---
    {
        constexpr uint32_t kW = 320u;
        constexpr uint32_t kH = 280u;
        constexpr uint16_t kPed = 230u;
        constexpr uint32_t kGain = 8u;
        const double true_cx = 160.35;
        const double true_cy = 140.65;
        const double true_r = 42.40;

        std::vector<uint16_t> img12(static_cast<size_t>(kW) * static_cast<size_t>(kH), kPed);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                const double d = std::hypot(static_cast<double>(x) - true_cx, static_cast<double>(y) - true_cy);
                const double alpha = std::clamp(0.5 + (true_r - d) / 1.2, 0.0, 1.0);
                // 1200 DN linear interior with +/-90 DN dimple modulation -> grey8 clips solid 255 at gain=8!
                const double dimple = 90.0 * std::sin(0.50 * static_cast<double>(x)) * std::cos(0.50 * static_cast<double>(y));
                const double lin = alpha * (1200.0 + dimple);
                const int raw = static_cast<int>(std::llround(static_cast<double>(kPed) + lin));
                img12[static_cast<size_t>(y) * kW + x] = static_cast<uint16_t>(std::clamp(raw, 0, 4095));
            }
        }

        RawFrame f_raw{};
        f_raw.valid = true;
        f_raw.width = kW;
        f_raw.height = kH;
        f_raw.bytes_per_line = kW;
        f_raw.format = CapturePixelFormat::kGrey8;
        f_raw.bit_depth = 12;
        f_raw.is_linear = true;
        f_raw.digital_gain = kGain;
        f_raw.raw12_tight = pack_y12p(img12, kW, kH);
        int unpacked_ped = -1;
        CHECK(V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                  f_raw.raw12_tight.data(), kW, kH, (kW * 3u) / 2u, kGain, f_raw.data, &unpacked_ped),
              "UnpackRaw12PToScaledGrey8 must succeed");
        f_raw.pedestal12 = unpacked_ped;
        f_raw.bytes_used = static_cast<uint32_t>(f_raw.data.size());
        CHECK(unpacked_ped == static_cast<int>(kPed), "Unpacked pedestal12 must match kPed=230");
        CHECK(HasValidRaw12(f_raw), "HasValidRaw12 must accept valid tight Y12P RawFrame");
        // Verify exact even & odd Y12P pixel decode
        CHECK(SampleRaw12Pixel(f_raw, 160, 140) == img12[140u * kW + 160u] &&
              SampleRaw12Pixel(f_raw, 161, 140) == img12[140u * kW + 161u],
              "SampleRaw12Pixel must decode exact 12-bit even & odd pixels");
        // Confirm grey8 interior truly clipped to 255
        CHECK(f_raw.data[140u * kW + 160u] == 255u, "Synthetic bright ball must clip in grey8 at gain=8");

        const BallDetection2D coarse{true_cx + 2.1, true_cy - 1.7, true_r + 2.4, 0.96f, false, false, 0.0, 0.0};
        const RefinedBallCircle res_raw = RefineBallCircleSubpixel(f_raw, coarse);
        CHECK(res_raw.refined, "RAW12 refiner must refine bright ball cleanly");
        CHECK(!res_raw.detection.clipped && !res_raw.detection.saturated && res_raw.saturated_fraction == 0.0,
              "Bright lin12=1200 DN (<4080) ball MUST report clipped=false & saturated=false with raw12_tight");
        CHECK_NEAR(res_raw.detection.cx_px, true_cx, 0.25, "RAW12 refiner cx accuracy");
        CHECK_NEAR(res_raw.detection.cy_px, true_cy, 0.25, "RAW12 refiner cy accuracy");
        CHECK_NEAR(res_raw.detection.radius_px, true_r, 0.30, "RAW12 refiner radius accuracy");
        CHECK(res_raw.detection.texture_score > 0.10,
              "RAW12 refiner must preserve interior dimple texture_score despite grey8 clipping");

        // Same frame without raw12_tight (grey8 fallback) MUST report clipped=true & saturated=true!
        RawFrame f_grey = f_raw;
        f_grey.raw12_tight.clear();
        CHECK(!HasValidRaw12(f_grey), "Empty raw12_tight must report HasValidRaw12=false");
        CHECK(ReplayRaw12MatchesGrey8(f_raw, f_grey, unpacked_ped) &&
              !ReplayRaw12MatchesGrey8(f_raw, f_grey, unpacked_ped + 1),
              "RAW12 replay must enforce archived pedestal parity");
        std::swap(f_grey.width, f_grey.height);
        CHECK(!ReplayRaw12MatchesGrey8(f_raw, f_grey, std::nullopt),
              "Equal byte streams with different row geometry must not pass parity");
        std::swap(f_grey.width, f_grey.height);
        f_grey.data.back() ^= 1u;
        CHECK(!ReplayRaw12MatchesGrey8(f_raw, f_grey, std::nullopt),
              "A one-bit GREY8 difference must not pass parity");
        f_grey.data.back() ^= 1u;
        const RefinedBallCircle res_grey = RefineBallCircleSubpixel(f_grey, coarse);
        CHECK(res_grey.detection.clipped && res_grey.detection.saturated && res_grey.saturated_fraction > 0.15,
              "grey8-only fallback MUST still flag 255-clipped ball as clipped=true");

        // ExtractSquareBallCropLinear: unclipped gain-matched linear DN:
        //   max(0, (raw12 - ped12) * (digital_gain / 16.0)) + 12.0
        // Compare against grey8 where all taps are above black and unclipped.
        int side_lin = 0;
        float rad_lin = 0.0f;
        std::vector<float> crop_lin;
        CHECK(ExtractSquareBallCropLinear(f_raw, res_raw.detection.cx_px, res_raw.detection.cy_px,
                                          res_raw.detection.radius_px, side_lin, rad_lin, crop_lin),
              "ExtractSquareBallCropLinear must succeed on RAW12 frame");
        CHECK(side_lin >= 80 && (side_lin % 2) == 0 &&
              crop_lin.size() == static_cast<size_t>(side_lin) * static_cast<size_t>(side_lin),
              "Linear crop must be even square");
        const float ctr_lin = crop_lin[static_cast<size_t>(side_lin / 2) * static_cast<size_t>(side_lin) +
                                       static_cast<size_t>(side_lin / 2)];
        const float corner_lin = crop_lin[0];
        // At kGain=8 (scale=0.5), lin12=1200 +/- 90 -> 612 +/- 45 DN; dark floor is 12.0 DN.
        CHECK(ctr_lin > 540.0f && ctr_lin < 690.0f,
              "Gain-matched linear crop center must preserve unclipped ~612 DN (got " + std::to_string(ctr_lin) + ")");
        CHECK_NEAR(corner_lin, 12.0, 0.25,
                   "Gain-matched linear crop background must preserve +12 DN dark floor");

        // Exact above-255 linearity check: raw12=1200, ped12=256, digital_gain=8 -> 484.0f (grey8 clips to 255)
        {
            constexpr uint32_t kSW = 64u;
            constexpr uint32_t kSH = 64u;
            constexpr uint16_t kSPed = 256u;
            constexpr uint32_t kSGain = 8u;
            std::vector<uint16_t> flat12(static_cast<size_t>(kSW) * static_cast<size_t>(kSH), kSPed);
            for (uint32_t y = 16; y < 48; ++y) {
                for (uint32_t x = 16; x < 48; ++x) {
                    flat12[static_cast<size_t>(y) * kSW + x] = 1200u;
                }
            }
            // Off the pedestal estimator's grid: below black, black, 1200, sensor rail.
            flat12[31u * kSW + 24u] = 252u;
            flat12[31u * kSW + 25u] = kSPed;
            flat12[31u * kSW + 27u] = 4095u;
            RawFrame f_exact{};
            f_exact.valid = true;
            f_exact.width = kSW;
            f_exact.height = kSH;
            f_exact.bytes_per_line = kSW;
            f_exact.format = CapturePixelFormat::kGrey8;
            f_exact.bit_depth = 12;
            f_exact.is_linear = true;
            f_exact.digital_gain = kSGain;
            f_exact.raw12_tight = pack_y12p(flat12, kSW, kSH);
            int exact_ped = -1;
            CHECK(V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                      f_exact.raw12_tight.data(), kSW, kSH, (kSW * 3u) / 2u, kSGain, f_exact.data, &exact_ped) &&
                  exact_ped == static_cast<int>(kSPed),
                  "Exact gain-matched fixture unpack must match ped12=256");
            f_exact.pedestal12 = exact_ped;
            f_exact.bytes_used = static_cast<uint32_t>(f_exact.data.size());
            CHECK(f_exact.data[32u * kSW + 32u] == 255u, "raw12=1200 @ ped=256, gain=8 must clip grey8 to 255");

            int side_ex = 0;
            float rad_ex = 0.0f;
            std::vector<float> crop_ex;
            CHECK(ExtractSquareBallCropLinear(f_exact, 32.0, 32.0, 10.0, side_ex, rad_ex, crop_ex),
                  "ExtractSquareBallCropLinear exact fixture must succeed");
            const float ctr_ex = crop_ex[static_cast<size_t>(side_ex / 2) * static_cast<size_t>(side_ex) +
                                         static_cast<size_t>(side_ex / 2)];
            CHECK_NEAR(ctr_ex, 484.0, 1e-4,
                       "raw12=1200, ped12=256, gain=8 MUST yield exact 484.0f (got " + std::to_string(ctr_ex) + ")");

            // At integer taps the RAW floor and upper range differ from GREY8.
            CHECK(ExtractSquareBallCropLinear(f_exact, 23.5, 30.5, 10.0, side_ex, rad_ex, crop_ex),
                  "Boundary crop must succeed");
            const size_t mid = static_cast<size_t>(side_ex / 2) * (static_cast<size_t>(side_ex) + 1u);
            CHECK(crop_ex.at(mid) == 12.0f && f_exact.data[31u * kSW + 24u] == 10u,
                  "A sub-pedestal RAW tap floors at 12 even when grey8 is below 12");
            CHECK(crop_ex.at(mid + 3u) == 1931.5f, "RAW12 must remain linear through raw=4095");

            // Mixing 12 and 484 yields 248, not the 133.5 from already clipped 12 and 255.
            CHECK(ExtractSquareBallCropLinear(f_exact, 25.0, 30.5, 10.0, side_ex, rad_ex, crop_ex) &&
                  crop_ex.at(mid) == 248.0f, "Interpolation must retain an above-255 tap");
            f_exact.raw12_tight.clear();
            CHECK(ExtractSquareBallCropLinear(f_exact, 25.0, 30.5, 10.0, side_ex, rad_ex, crop_ex) &&
                  crop_ex.at(mid) == 133.5f, "GREY8 fallback must interpolate the actual clipped bytes");
        }

        // Below-255 parity check: every pixel of an unclipped ball crop matches ExtractSquareBallCrop within <= 0.55 DN
        {
            std::vector<uint16_t> mid12(static_cast<size_t>(kW) * static_cast<size_t>(kH), kPed);
            for (uint32_t y = 0; y < kH; ++y) {
                for (uint32_t x = 0; x < kW; ++x) {
                    const double d = std::hypot(static_cast<double>(x) - true_cx, static_cast<double>(y) - true_cy);
                    const double alpha = std::clamp(0.5 + (true_r - d) / 1.2, 0.0, 1.0);
                    const double dimple = 40.0 * std::sin(0.50 * static_cast<double>(x)) * std::cos(0.50 * static_cast<double>(y));
                    // max gain-matched DN = (320 + 40) * 0.5 + 12 = 192 < 255 (strictly unclipped everywhere)
                    const int raw = static_cast<int>(std::llround(static_cast<double>(kPed) + alpha * (320.0 + dimple)));
                    mid12[static_cast<size_t>(y) * kW + x] = static_cast<uint16_t>(std::clamp(raw, 0, 4095));
                }
            }
            RawFrame f_mid{};
            f_mid.valid = true;
            f_mid.width = kW;
            f_mid.height = kH;
            f_mid.bytes_per_line = kW;
            f_mid.format = CapturePixelFormat::kGrey8;
            f_mid.bit_depth = 12;
            f_mid.is_linear = true;
            f_mid.digital_gain = kGain;
            f_mid.raw12_tight = pack_y12p(mid12, kW, kH);
            int mid_ped = -1;
            CHECK(V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                      f_mid.raw12_tight.data(), kW, kH, (kW * 3u) / 2u, kGain, f_mid.data, &mid_ped),
                  "Unclipped ball unpack must succeed");
            f_mid.pedestal12 = mid_ped;
            f_mid.bytes_used = static_cast<uint32_t>(f_mid.data.size());

            // 1) Integer-aligned centers (sx, sy exact integers): zero second rounding -> matches ExtractSquareBallCrop <= 0.55 DN
            int side_u8 = 0, side_f = 0;
            float rad_u8 = 0.0f, rad_f = 0.0f;
            std::vector<uint8_t> crop_u8;
            std::vector<float> crop_f;
            CHECK(ExtractSquareBallCrop(f_mid, 160.5, 140.5, true_r, side_u8, rad_u8, crop_u8) &&
                  ExtractSquareBallCropLinear(f_mid, 160.5, 140.5, true_r, side_f, rad_f, crop_f) &&
                  side_u8 == side_f && crop_u8.size() == crop_f.size(),
                  "Below-255 integer-aligned parity crops must succeed with equal dimensions");
            float max_int_diff = 0.0f;
            for (size_t i = 0; i < crop_u8.size(); ++i) {
                CHECK(std::isfinite(crop_f[i]), "Integer-aligned RAW12 crop must be finite");
                max_int_diff = std::max(max_int_diff, std::abs(crop_f[i] - static_cast<float>(crop_u8[i])));
            }
            CHECK(max_int_diff <= 0.55f,
                  "Unclipped RAW12 gain-matched crop must match grey8 ExtractSquareBallCrop within <= 0.55 DN at integer samples (got " +
                  std::to_string(max_int_diff) + ")");

            // 2) Sub-pixel centers: bilinear RAW12 matches bilinear grey8 within <= 0.55 DN
            //    (and double-rounded uint8_t ExtractSquareBallCrop within <= 1.05 DN).
            RawFrame f_mid_grey = f_mid;
            f_mid_grey.raw12_tight.clear();
            int side_sp_u8 = 0, side_sp_f = 0, side_sp_gf = 0;
            float rad_sp_u8 = 0.0f, rad_sp_f = 0.0f, rad_sp_gf = 0.0f;
            std::vector<uint8_t> crop_sp_u8;
            std::vector<float> crop_sp_f, crop_sp_gf;
            CHECK(ExtractSquareBallCrop(f_mid, true_cx, true_cy, true_r, side_sp_u8, rad_sp_u8, crop_sp_u8) &&
                  ExtractSquareBallCropLinear(f_mid, true_cx, true_cy, true_r, side_sp_f, rad_sp_f, crop_sp_f) &&
                  ExtractSquareBallCropLinear(f_mid_grey, true_cx, true_cy, true_r, side_sp_gf, rad_sp_gf, crop_sp_gf) &&
                  side_sp_u8 == side_sp_f && side_sp_f == side_sp_gf &&
                  crop_sp_u8.size() == crop_sp_f.size() && crop_sp_f.size() == crop_sp_gf.size(),
                  "Below-255 sub-pixel parity crops must succeed with equal dimensions");
            float max_bilin_diff = 0.0f;
            float max_u8_diff = 0.0f;
            for (size_t i = 0; i < crop_sp_f.size(); ++i) {
                CHECK(std::isfinite(crop_sp_f[i]) && std::isfinite(crop_sp_gf[i]),
                      "Sub-pixel RAW12 and GREY8 crops must be finite");
                max_bilin_diff = std::max(max_bilin_diff, std::abs(crop_sp_f[i] - crop_sp_gf[i]));
                max_u8_diff = std::max(max_u8_diff, std::abs(crop_sp_f[i] - static_cast<float>(crop_sp_u8[i])));
            }
            CHECK(max_bilin_diff <= 0.55f && max_u8_diff <= 1.05f,
                  "Unclipped sub-pixel RAW12 crop parity failed (bilin_diff=" + std::to_string(max_bilin_diff) +
                  ", u8_diff=" + std::to_string(max_u8_diff) + ")");
        }

        int side_g = 0;
        float rad_g = 0.0f;
        std::vector<float> crop_g;
        CHECK(ExtractSquareBallCropLinear(f_grey, true_cx, true_cy, true_r, side_g, rad_g, crop_g),
              "ExtractSquareBallCropLinear must fall back cleanly to grey8 float when raw12_tight is empty");
        const float ctr_g = crop_g[static_cast<size_t>(side_g / 2) * static_cast<size_t>(side_g) +
                                   static_cast<size_t>(side_g / 2)];
        const float corner_g = crop_g[0];
        CHECK_NEAR(ctr_g, 255.0, 1.0, "grey8 linear fallback center should match 255 DN");
        CHECK_NEAR(corner_g, 12.0, 1.0, "grey8 linear fallback dark background should match 12 DN");

        // Genuinely sensor-saturated RAW12 ball (raw12 = 4095 >= 4080) MUST STILL flag clipped=true!
        std::vector<uint16_t> sat12 = img12;
        for (uint32_t y = 115; y <= 165; ++y) {
            for (uint32_t x = 135; x <= 185; ++x) {
                if (std::hypot(static_cast<double>(x) - true_cx, static_cast<double>(y) - true_cy) <= 0.65 * true_r) {
                    sat12[static_cast<size_t>(y) * kW + x] = 4095u;
                }
            }
        }
        RawFrame f_sat = f_raw;
        f_sat.raw12_tight = pack_y12p(sat12, kW, kH);
        const RefinedBallCircle res_sat = RefineBallCircleSubpixel(f_sat, coarse);
        CHECK(res_sat.detection.clipped && res_sat.detection.saturated && res_sat.saturated_fraction > 0.15,
              "Genuinely saturated RAW12 (4095 DN >= 4080) MUST still report clipped=true & saturated=true");
    }

    // --- Part 2: ready_gate defaults, fail-closed JSON parsing, min_behind_sheet_m clamping ---
    {
        BoardV4SessionConfig def{};
        CHECK(def.ready_gate.mode == ReadyGateMode::kP6Required &&
              def.ready_gate.require_ready_ball &&
              def.ready_gate.IsP6Required() &&
              std::abs(def.ready_gate.min_behind_sheet_m - 0.042) < 1e-9,
              "Default ready_gate MUST be fail-closed kP6Required with min_behind_sheet_m=0.042");

        BoardV4SessionConfig bypass_cfg{};
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"mode":"dry","ready_gate":"mat_mark_bypass","min_behind_sheet_m":0.025}}}})",
                  bypass_cfg),
              "Valid mat_mark_bypass session JSON must parse");
        CHECK(bypass_cfg.ready_gate.mode == ReadyGateMode::kMatMarkBypass &&
              !bypass_cfg.ready_gate.require_ready_ball &&
              !bypass_cfg.ready_gate.IsP6Required() &&
              std::abs(bypass_cfg.ready_gate.min_behind_sheet_m - 0.025) < 1e-9,
              "mat_mark_bypass and min_behind_sheet_m must parse & sync");

        // min_behind_sheet_m clamping to [0.015, 0.12]
        BoardV4SessionConfig clamp_lo{}, clamp_hi{};
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"min_behind_sheet_m":0.002}}}})", clamp_lo) &&
              std::abs(clamp_lo.ready_gate.min_behind_sheet_m - 0.015) < 1e-9,
              "min_behind_sheet_m must clamp low to 0.015 m");
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"min_behind_sheet_m":0.50}}}})", clamp_hi) &&
              std::abs(clamp_hi.ready_gate.min_behind_sheet_m - 0.12) < 1e-9,
              "min_behind_sheet_m must clamp high to 0.12 m");

        // Legacy require_ready_ball only -> maps cleanly to ReadyGateMode
        BoardV4SessionConfig leg_off{}, leg_on{};
        leg_on.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"require_ready_ball":false}}}})", leg_off) &&
              leg_off.ready_gate.mode == ReadyGateMode::kMatMarkBypass && !leg_off.ready_gate.require_ready_ball,
              "Legacy require_ready_ball=false must map to kMatMarkBypass");
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"require_ready_ball":true}}}})", leg_on) &&
              leg_on.ready_gate.mode == ReadyGateMode::kP6Required && leg_on.ready_gate.require_ready_ball,
              "Legacy require_ready_ball=true must map to kP6Required");

        // Invalid ready_gate string or non-string MUST be rejected fail-closed to kP6Required!
        BoardV4SessionConfig bad_rg{};
        bad_rg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
        CHECK(!LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"mode":"live","require_ready_ball":false,"ready_gate":"always_arm"}}}})",
                  bad_rg),
              "Unknown ready_gate string must return false");
        CHECK(bad_rg.ready_gate.mode == ReadyGateMode::kP6Required &&
              bad_rg.ready_gate.require_ready_ball &&
              bad_rg.ready_gate.IsP6Required(),
              "Rejected ready_gate MUST fail closed to kP6Required");
        BoardV4SessionConfig bad_type{};
        bad_type.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
        CHECK(!LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"ready_gate":false}}}})", bad_type) &&
              bad_type.ready_gate.IsP6Required(),
              "Non-string ready_gate MUST fail closed to kP6Required");
        CHECK(!LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"ready_gate":"mat_mark_bypass","require_ready_ball":true}}}})",
                  bypass_cfg) && bypass_cfg.ready_gate.IsP6Required(),
              "An inconsistent stored pair must not override the requirement for a ball");

        ReadyBallGateConfig gate{};
        CHECK(gate.ApplyEnvironment(nullptr, "False") && !gate.IsP6Required(),
              "Legacy false token must still select bypass");
        CHECK(gate.ApplyEnvironment("p6_required", "0") && gate.IsP6Required(),
              "An explicit gate must take precedence over the legacy flag");
        for (const char* bad : {"", "MAT_MARK_BYPASS", " mat_mark_bypass", "mat_mark_bypass "}) {
            ReadyGateMode parsed_gate = ReadyGateMode::kMatMarkBypass;
            CHECK(!TryParseReadyGateMode(bad, parsed_gate) && parsed_gate == ReadyGateMode::kP6Required,
                  "Only the exact allowlist may opt out of P6");
            CHECK(gate.ApplyEnvironment("mat_mark_bypass", "1") && !gate.IsP6Required() &&
                  !gate.ApplyEnvironment(bad, "0") && gate.IsP6Required(),
                  "Invalid explicit gate must override both a saved bypass and legacy false");
        }
        CHECK(!gate.ApplyEnvironment(nullptr, "foo") && gate.IsP6Required() &&
              !gate.ApplyEnvironment(nullptr, "01") && gate.IsP6Required(),
              "Legacy prefixes alone must not disable P6");
    }

    // --- Part 3: kMatMarkBypass skips P6, enforces >= 2000 ms cooldown in BOTH DRY & LIVE, preserves LIVE_ONCE ---
    {
        auto make_rig = []() {
            StereoRigCalibration rig{};
            rig.cam0.fx = rig.cam0.fy = 2380.0;
            rig.cam0.cx = 800.0;
            rig.cam0.cy = 700.0;
            rig.cam0.width = 1600;
            rig.cam0.height = 1400;
            rig.cam0.validated = true;
            rig.cam1 = rig.cam0;
            rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
            rig.t_world_cam0 = {0.0, -0.70, 0.20};
            rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
            rig.t_10 = {-0.23, 0.0, 0.0};
            rig.world_registered = true;
            return rig;
        };
        const StereoRigCalibration rig = make_rig();
        const PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
        const PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};

        // 3a. DRY mode with ONLY mode=kMatMarkBypass and post_live_shot_rearm_cooldown_ms=0:
        //     skips kWaitingForReadyBall AND enforces mandatory >= 2000 ms post-shot cooldown!
        {
            auto v4l2 = std::make_unique<FakeV4L2Ops>();
            auto* v4l2_raw = v4l2.get();
            V4L2Mira220Backend be(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
            std::string err;
            CHECK(be.OpenAndCommission(c0, c1, err), err);
            be.SetShotAnalogueGain(1);

            FakeBoardClient board;
            board.fw_version_str = "1.75";
            int64_t clk = 5000;
            uint32_t seq = 10;
            v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL));
            v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL));
            board.arm_ack_ns = clk * 1000000LL;
            board.on_arm = [&](bool, uint32_t gen) {
                const uint32_t s = seq++;
                const int64_t ts = board.arm_ack_ns + 4000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(s, ts));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(s, ts + 50000LL));
                auto r = MakeCleanReport(board.ticket_session, gen, StrobeMode::kDry, TriggerKind::kDetected);
                r.observed_monotonic_ns = ts + 200000LL;
                r.scheduled_pulses = {{0, 0.0, 20.0, false}, {1, 2000.0, 20.0, false}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            };

            BoardV4SessionConfig cfg{};
            cfg.mode = SessionMode::kDry;
            cfg.ready_gate.mode = ReadyGateMode::kMatMarkBypass;  // Deliberately leave require_ready_ball untouched!
            cfg.post_live_shot_rearm_cooldown_ms = 0;             // Must still default to >= 2000 ms in bypass!
            BoardV4SessionController ctrl(be, board, rig, cfg, {}, [&]() { return clk; });
            CHECK(ctrl.Start(err), err);
            CHECK(ctrl.State() == SessionState::kArmed,
                  "kMatMarkBypass must skip kWaitingForReadyBall and enter kArmed directly");

            auto s1 = ctrl.StepOnce();
            CHECK(s1.armed_this_step && s1.shot_processed && board.arm_calls == 1,
                  "First DRY mat_mark_bypass shot must arm & process immediately");

            clk += 500;
            board.arm_ack_ns = clk * 1000000LL;
            auto s2 = ctrl.StepOnce();
            CHECK(!s2.armed_this_step && board.arm_calls == 1 &&
                  s2.detail.find("post_shot_cooldown") != std::string::npos,
                  "DRY mat_mark_bypass MUST block re-arm at +500 ms (no busy-loop): " + s2.detail);

            clk += 1499;
            board.arm_ack_ns = clk * 1000000LL;
            auto s3 = ctrl.StepOnce();
            CHECK(!s3.armed_this_step && board.arm_calls == 1,
                  "DRY mat_mark_bypass MUST still block re-arm at +1999 ms");

            clk += 1;
            board.arm_ack_ns = clk * 1000000LL;
            auto s4 = ctrl.StepOnce();
            CHECK(s4.armed_this_step && s4.shot_processed && board.arm_calls == 2,
                  "DRY mat_mark_bypass MUST re-arm cleanly at +2000 ms: " + s4.detail);
            ctrl.Stop();
            be.Close();
        }

        // 3b. LIVE mode with kMatMarkBypass & cooldown=0: still enforces >= 2000 ms cooldown AND VerifyLiveReadiness!
        {
            auto v4l2 = std::make_unique<FakeV4L2Ops>();
            auto* v4l2_raw = v4l2.get();
            V4L2Mira220Backend be(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
            std::string err;
            CHECK(be.OpenAndCommission(c0, c1, err), err);
            be.SetShotAnalogueGain(1);

            FakeBoardClient board;
            board.fw_version_str = "1.75";
            board.live_attested = false;
            int64_t clk = 8000;
            uint32_t seq = 20;
            v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL));
            v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL));
            board.arm_ack_ns = clk * 1000000LL;
            board.on_arm = [&](bool, uint32_t gen) {
                const uint32_t s = seq++;
                const int64_t ts = board.arm_ack_ns + 4000000LL;
                v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(s, ts));
                v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(s, ts + 50000LL));
                auto r = MakeCleanReport(board.ticket_session, gen, StrobeMode::kLive, TriggerKind::kDetected);
                r.observed_monotonic_ns = ts + 200000LL;
                r.scheduled_pulses = {{0, 0.0, 20.0, true}, {1, 2000.0, 20.0, true}};
                board.reports.push_back(r);
                board.mcu_armed = false;
            };

            BoardV4SessionConfig cfg{};
            cfg.mode = SessionMode::kLive;
            cfg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
            cfg.post_live_shot_rearm_cooldown_ms = 0;
            BoardV4SessionController ctrl(be, board, rig, cfg, {}, [&]() { return clk; });
            CHECK(ctrl.Start(err), err);

            // Unattested LIVE MUST still block!
            auto blocked = ctrl.StepOnce();
            CHECK(!blocked.armed_this_step && board.arm_calls == 0 &&
                  blocked.detail.find("live_not_attested") != std::string::npos,
                  "kMatMarkBypass MUST NOT bypass VerifyLiveReadiness gate");

            board.live_attested = true;
            auto l1 = ctrl.StepOnce();
            CHECK(l1.armed_this_step && l1.shot_processed && board.arm_calls == 1,
                  "Attested LIVE mat_mark_bypass shot 1 must arm");
            clk += 1500;
            board.arm_ack_ns = clk * 1000000LL;
            auto l2 = ctrl.StepOnce();
            CHECK(!l2.armed_this_step && board.arm_calls == 1 &&
                  l2.detail.find("post_live_shot_cooldown") != std::string::npos,
                  "LIVE mat_mark_bypass with cooldown=0 MUST enforce >= 2000 ms floor");
            clk += 500;
            board.arm_ack_ns = clk * 1000000LL;
            auto l3 = ctrl.StepOnce();
            CHECK(l3.armed_this_step && l3.shot_processed && board.arm_calls == 2,
                  "LIVE mat_mark_bypass must re-arm at +2000 ms");

            // A shot can complete before the post-arm status check fails. Recovery
            // consumes that report without a terminal join, but cannot waive cooldown.
            clk += 2000;
            board.arm_ack_ns = clk * 1000000LL;
            const auto fire = board.on_arm;
            board.on_arm = [&](bool live, uint32_t gen) {
                fire(live, gen);
                ++board.transport_epoch;
            };
            const auto ambiguous = ctrl.StepOnce();
            CHECK(ambiguous.recovered_this_step && !ambiguous.shot_processed &&
                  board.arm_calls == 3 && board.reports.empty(),
                  "Post-arm epoch change must disarm and retire the fired report: " + ambiguous.detail);
            board.on_arm = fire;
            clk += 1999;
            board.arm_ack_ns = clk * 1000000LL;
            CHECK(!ctrl.StepOnce().armed_this_step && board.arm_calls == 3,
                  "Bypass must not rearm within 2000 ms after ambiguous arm recovery");
            ++clk;
            board.arm_ack_ns = clk * 1000000LL;
            CHECK(ctrl.StepOnce().armed_this_step && board.arm_calls == 4,
                  "Verified recovery must allow a fresh arm after cooldown");
            ctrl.Stop();
            be.Close();
        }

        // 3c. LIVE_ONCE with kMatMarkBypass passes require_ready_ball=false and preserves single-shot handover & disarm
        {
            auto v4l2 = std::make_unique<FakeV4L2Ops>();
            auto* v4l2_raw = v4l2.get();
            V4L2Mira220Backend be(std::move(v4l2), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
            std::string err;
            CHECK(be.OpenAndCommission(c0, c1, err), err);
            be.SetShotAnalogueGain(1);

            FakeBoardClient board;
            board.fw_version_str = "1.75";
            board.live_attested = true;
            v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(1, 500000000LL));
            v4l2_raw->queues["/dev/video0"].push_back(MakeValidMeta(1, 500000000LL));
            BoardV4SessionConfig cfg{};
            cfg.mode = SessionMode::kLiveOnce;
            cfg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
            BoardV4SessionController ctrl(be, board, rig, cfg);
            CHECK(ctrl.Start(err), err);
            CHECK(!board.last_once_require_ready_ball && ctrl.State() == SessionState::kWaitingForHandover,
                  "LIVE_ONCE with kMatMarkBypass must register require_ready_ball=false and wait for handover");
            ctrl.Stop();
            be.Close();
        }
    }

    // --- Part 4: meta.json & attempts.jsonl archival of ready_gate + require_ready_ball ---
    {
        JoinedShotBundle bundle{};
        bundle.event_key = "rg:q1:g1";
        bundle.generation = 1;
        bundle.outcome = JoinOutcome::kJoinedClean;
        bundle.trigger_kind = TriggerKind::kDetected;
        bundle.strobe_mode = StrobeMode::kLive;
        bundle.publish_eligible = true;
        bundle.report = MakeCleanReport(0x1234u, 1u, StrobeMode::kLive, TriggerKind::kDetected);
        bundle.report->scheduled_pulses = {{0, 0.0, 20.0, true}, {1, 2000.0, 20.0, true}};

        V2ProcessedShot shot{};
        shot.event_key = bundle.event_key;
        shot.admissible = true;
        shot.publish_eligible = true;

        DatasetArchiveMetadata meta{};
        meta.tag = "rg_test";
        meta.captured_utc = "2026-12-15T20:00:00Z";
        meta.flight_dir_horiz_world = Vec3d{1.0, 0.0, 0.0};
        meta.beam_duty_pct = 25;
        meta.enable_c4 = true;
        meta.input_source = "raw12";
        meta.ready_gate = ReadyGateModeName(ReadyGateMode::kMatMarkBypass);
        meta.require_ready_ball = false;

        const std::string meta_json = SerializeDatasetShotMetaJson(bundle, {}, {}, shot, {}, meta);
        CHECK(meta_json.find("\"ready_gate\":\"mat_mark_bypass\"") != std::string::npos &&
              meta_json.find("\"require_ready_ball\":false") != std::string::npos,
              "meta.json MUST explicitly record ready_gate and require_ready_ball");

        ReplayShotMetadata parsed{};
        std::string perr;
        CHECK(ParseDatasetShotMetaJson(meta_json, parsed, perr), "ParseDatasetShotMetaJson failed: " + perr);
        CHECK(parsed.ready_gate == "mat_mark_bypass" &&
              parsed.require_ready_ball.has_value() && !(*parsed.require_ready_ball) &&
              parsed.legacy_missing_fields.empty(),
              "ParseDatasetShotMetaJson must round-trip ready_gate and require_ready_ball cleanly");

        // Fail-closed on unknown ready_gate inside meta.json
        const std::string bad_meta = R"({"event_key":"bad_rg","ready_gate":"bogus_bypass","join":{"strobe_mode":"LIVE","trigger_kind":"DETECTED"}})";
        ReplayShotMetadata bad_parsed{};
        CHECK(!ParseDatasetShotMetaJson(bad_meta, bad_parsed, perr),
              "ParseDatasetShotMetaJson must reject unknown ready_gate values fail-closed");
        std::string conflict = meta_json;
        const auto flag = conflict.find("false", conflict.find("\"require_ready_ball\":"));
        conflict.replace(flag, 5, "true");
        CHECK(!ParseDatasetShotMetaJson(conflict, bad_parsed, perr) &&
              perr.find("ready_gate") != std::string::npos,
              "Replay must reject contradictory P6 evidence on an otherwise valid shot");
    }
}

// ---------------------------------------------------------------------------
// 34. Normalized DoG Surface Input, Wide XY 36 deg, Stage-C G1/G2 & Total Skip Cap
// ---------------------------------------------------------------------------
void TestNormalizedSurfaceWideXYStageCGuardsAndTotalSkipCap() {
    // --- Part 1: MakeSurfaceInputNormalized vs MakeSurfaceInput (when OpenCV linked) ---
#ifdef PITRAC_HAVE_OPENCV
    {
        constexpr int kSize = 128;
        constexpr float kRadius = 56.0f;
        const float cx = kSize / 2.0f;
        const float cy = kSize / 2.0f;

        // 1a. Uniform-albedo ball + 3 sharp strobe LED glare dots + smooth 1.24x diffuse highlight:
        //     Verify kGlareLevel=1.35 keeps higher valid fraction AND normalized DoG eliminates
        //     the stationary outer-limb (0.76r..0.86r) & glare-edge halo while MakeSurfaceInput stays unchanged.
        cv::Mat uniform_crop(kSize, kSize, CV_32FC1, cv::Scalar(0.0f));
        cv::Mat highlight_crop(kSize, kSize, CV_32FC1, cv::Scalar(0.0f));
        const float dots[3][2] = {{cx - 12.0f, cy - 8.0f}, {cx + 10.0f, cy - 6.0f}, {cx, cy + 11.0f}};
        for (int r = 0; r < kSize; ++r) {
            float* u_row = uniform_crop.ptr<float>(r);
            float* h_row = highlight_crop.ptr<float>(r);
            const float dy = static_cast<float>(r) - cy;
            for (int c = 0; c < kSize; ++c) {
                const float dx = static_cast<float>(c) - cx;
                const float d = std::hypot(dx, dy);
                if (d <= kRadius) {
                    float u_val = 400.0f;
                    // Diffuse center highlight (fr in ~1.18..1.30 -> masked by legacy 1.15, kept by normalized 1.35)
                    const float bump = 1.0f + 0.35f * std::exp(-(dx * dx + dy * dy) / (2.0f * 5.0f * 5.0f));
                    float h_val = 400.0f * bump;
                    for (int k = 0; k < 3; ++k) {
                        if (std::hypot(static_cast<float>(c) - dots[k][0],
                                       static_cast<float>(r) - dots[k][1]) <= 2.5f) {
                            u_val = 2400.0f;
                            h_val = 2400.0f;
                        }
                    }
                    u_row[c] = u_val;
                    h_row[c] = h_val;
                }
            }
        }

        const auto leg_h = golf_sim::spin_surface::MakeSurfaceInput(highlight_crop, kRadius, kSize);
        const auto norm_h = golf_sim::spin_surface::MakeSurfaceInputNormalized(highlight_crop, kRadius, kSize);
        int leg_valid = 0;
        int norm_valid = 0;
        for (int r = 0; r < kSize; ++r) {
            for (int c = 0; c < kSize; ++c) {
                if (leg_h.valid.at<float>(r, c) > 0.5f) ++leg_valid;
                if (norm_h.valid.at<float>(r, c) > 0.5f) ++norm_valid;
            }
        }
        CHECK(norm_valid > leg_valid,
              "MakeSurfaceInputNormalized (kGlareLevel=1.35) must preserve more valid pixels than MakeSurfaceInput (1.15)");

        const auto leg_u = golf_sim::spin_surface::MakeSurfaceInput(uniform_crop, kRadius, kSize);
        const auto norm_u = golf_sim::spin_surface::MakeSurfaceInputNormalized(uniform_crop, kRadius, kSize);
        float leg_limb_max = 0.0f;
        float norm_limb_max = 0.0f;
        float leg_glare_edge_max = 0.0f;
        float norm_glare_edge_max = 0.0f;
        for (int r = 0; r < kSize; ++r) {
            for (int c = 0; c < kSize; ++c) {
                const float d = std::hypot(static_cast<float>(c) - cx, static_cast<float>(r) - cy);
                if (d >= 0.76f * kRadius && d <= 0.86f * kRadius) {
                    if (leg_u.valid.at<float>(r, c) > 0.5f) {
                        leg_limb_max = std::max(leg_limb_max, std::abs(leg_u.value.at<float>(r, c)));
                    }
                    if (norm_u.valid.at<float>(r, c) > 0.5f) {
                        norm_limb_max = std::max(norm_limb_max, std::abs(norm_u.value.at<float>(r, c)));
                    }
                }
                float min_dot_d = 1e9f;
                for (int k = 0; k < 3; ++k) {
                    min_dot_d = std::min(min_dot_d,
                        std::hypot(static_cast<float>(c) - dots[k][0], static_cast<float>(r) - dots[k][1]));
                }
                if (min_dot_d >= 4.0f && min_dot_d <= 12.0f) {
                    if (leg_u.valid.at<float>(r, c) > 0.5f) {
                        leg_glare_edge_max = std::max(leg_glare_edge_max, std::abs(leg_u.value.at<float>(r, c)));
                    }
                    if (norm_u.valid.at<float>(r, c) > 0.5f) {
                        norm_glare_edge_max = std::max(norm_glare_edge_max, std::abs(norm_u.value.at<float>(r, c)));
                    }
                }
            }
        }
        CHECK(leg_limb_max >= 0.20f && norm_limb_max <= 0.05f,
              "MakeSurfaceInputNormalized must eliminate outer-limb DoG halo while MakeSurfaceInput keeps legacy behavior (leg=" +
              std::to_string(leg_limb_max) + ", norm=" + std::to_string(norm_limb_max) + ")");
        CHECK(leg_glare_edge_max >= 0.12f && norm_glare_edge_max <= 0.05f,
              "MakeSurfaceInputNormalized must eliminate glare-edge DoG moat while MakeSurfaceInput keeps legacy behavior (leg=" +
              std::to_string(leg_glare_edge_max) + ", norm=" + std::to_string(norm_glare_edge_max) + ")");

        // 1b. All-invalid (NaN), all-zero, and resized edge crops stay finite and zeroed on invalid pixels.
        cv::Mat nan_crop(64, 64, CV_32FC1, cv::Scalar(std::numeric_limits<float>::quiet_NaN()));
        const auto norm_nan = golf_sim::spin_surface::MakeSurfaceInputNormalized(nan_crop, 28.0f, 64);
        for (int r = 0; r < 64; ++r) {
            for (int c = 0; c < 64; ++c) {
                CHECK(norm_nan.valid.at<float>(r, c) == 0.0f && norm_nan.value.at<float>(r, c) == 0.0f,
                      "All-NaN crop must produce zeroed invalid normalized output");
            }
        }
        cv::Mat zero_u8(64, 64, CV_8UC1, cv::Scalar(0));
        const auto norm_zero = golf_sim::spin_surface::MakeSurfaceInputNormalized(zero_u8, 28.0f, 64);
        for (int r = 0; r < 64; ++r) {
            for (int c = 0; c < 64; ++c) {
                const float v = norm_zero.value.at<float>(r, c);
                const float m = norm_zero.valid.at<float>(r, c);
                CHECK(std::isfinite(v) && v == 0.0f && (m == 0.0f || m == 1.0f),
                      "All-zero crop must produce finite zero value");
            }
        }
        const auto norm_tiny = golf_sim::spin_surface::MakeSurfaceInputNormalized(uniform_crop, 1.0f, 32);
        for (int r = 0; r < 32; ++r) {
            for (int c = 0; c < 32; ++c) {
                const float v = norm_tiny.value.at<float>(r, c);
                const float m = norm_tiny.valid.at<float>(r, c);
                CHECK(std::isfinite(v) && std::abs(v) <= 1.0f && (m > 0.5f || v == 0.0f),
                      "Tiny-radius resized crop must stay finite, bounded in [-1,1], and zeroed where invalid");
            }
        }
    }
#else
    std::cout << "[INFO] Skipping OpenCV MakeSurfaceInputNormalized checks (host CMake built without OpenCV)\n";
#endif

    // --- Part 2: Widened XY coarse grid (24 deg default -> 36 deg wide search) ---
    {
        const auto g24 = BuildWideSearchCoarseEulerGridDeg(-24.0, 108.0, 24.0, 6.0, 8.0);
        const auto g36 = BuildWideSearchCoarseEulerGridDeg(-24.0, 108.0, 36.0, 6.0, 8.0);
        CHECK(g24.size() == 1127u, "Default xy_max_deg=24 must remain 23*7*7=1127 poses");
        CHECK(g36.size() == 1863u, "Widened xy_max_deg=36 must produce 23*9*9=1863 poses");
        double min_x = 1e9, max_x = -1e9, min_y = 1e9, max_y = -1e9;
        for (const auto& e : g36) {
            min_x = std::min(min_x, e[0]); max_x = std::max(max_x, e[0]);
            min_y = std::min(min_y, e[1]); max_y = std::max(max_y, e[1]);
        }
        CHECK_NEAR(min_x, -32.0, 1e-9, "Widened XY grid min X must be -32 deg");
        CHECK_NEAR(max_x, 32.0, 1e-9, "Widened XY grid max X must be +32 deg");
        CHECK_NEAR(min_y, -32.0, 1e-9, "Widened XY grid min Y must be -32 deg");
        CHECK_NEAR(max_y, 32.0, 1e-9, "Widened XY grid max Y must be +32 deg");
    }

    // --- Part 3: Stage-C anti-false-lock guards (G1 negative backspin & G2 near-identity alias) ---
    {
        StereoRigCalibration rig{};
        rig.cam0.fx = rig.cam0.fy = 2400.0;
        rig.cam0.cx = 800.0;
        rig.cam0.cy = 700.0;
        rig.cam0.width = 1600;
        rig.cam0.height = 1400;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.18, 0.0};
        rig.world_registered = true;

        const Mat3d R_cam0_from_w = MatTranspose(rig.R_world_from_cam0);
        const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
        auto to_cam0 = [&](const Vec3d& pw) -> Vec3d {
            return MatMulVec(R_cam0_from_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        };
        auto to_cam1 = [&](const Vec3d& pc0) -> Vec3d {
            return {
                rig.R_10[0][0] * pc0[0] + rig.R_10[0][1] * pc0[1] + rig.R_10[0][2] * pc0[2] + rig.t_10[0],
                rig.R_10[1][0] * pc0[0] + rig.R_10[1][1] * pc0[1] + rig.R_10[1][2] * pc0[2] + rig.t_10[1],
                rig.R_10[2][0] * pc0[0] + rig.R_10[2][1] * pc0[1] + rig.R_10[2][2] * pc0[2] + rig.t_10[2],
            };
        };
        auto build_shot = [&](const std::string& key, const Vec3d& p_start, const Vec3d& v_shot,
                              const std::vector<ScheduledPulse>& pulses,
                              std::vector<Vec3d>& wpts_out,
                              std::vector<BallDetection2D>& d0_out,
                              std::vector<BallDetection2D>& d1_out) -> JoinedShotBundle {
            wpts_out.resize(pulses.size());
            d0_out.resize(pulses.size());
            d1_out.resize(pulses.size());
            constexpr double kBallR = 0.021335;
            for (size_t k = 0; k < pulses.size(); ++k) {
                const double t = (pulses[k].NominalMidpointUs() - pulses[0].NominalMidpointUs()) * 1e-6;
                wpts_out[k] = {
                    p_start[0] + v_shot[0] * t,
                    p_start[1] + v_shot[1] * t,
                    p_start[2] + v_shot[2] * t - 0.5 * 9.80665 * t * t,
                };
                const Vec3d pc0 = to_cam0(wpts_out[k]);
                const Vec3d pc1 = to_cam1(pc0);
                const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                d0_out[k] = BallDetection2D{uv0[0], uv0[1], rig.cam0.fx * kBallR / pc0[2], 0.94f, false, false, 0.70, 1.5};
                d1_out[k] = BallDetection2D{uv1[0], uv1[1], rig.cam1.fx * kBallR / pc1[2], 0.94f, false, false, 0.70, 1.5};
            }
            JoinedShotBundle b{};
            b.event_key = key;
            b.outcome = JoinOutcome::kJoinedClean;
            b.trigger_kind = TriggerKind::kDetected;
            b.strobe_mode = StrobeMode::kLive;
            b.publish_eligible = true;
            BoardShotReport r{};
            r.trigger_kind = TriggerKind::kDetected;
            r.strobe_mode = StrobeMode::kLive;
            r.cam_outcome = CamHandshakeOutcome::kDone;
            r.completion_state = BurstCompletionState::kComplete;
            r.scheduled_pulses = pulses;
            b.report = r;
            return b;
        };
        auto world_omega_to_R_mid = [&](CameraRole role, const Vec3d& pA, const Vec3d& pB,
                                        const Vec3d& omega_world_rad_s, double dt_sec) -> Mat3d {
            const Vec3d pcA = (role == CameraRole::kCam0) ? to_cam0(pA) : to_cam1(to_cam0(pA));
            const Vec3d pcB = (role == CameraRole::kCam0) ? to_cam0(pB) : to_cam1(to_cam0(pB));
            const Mat3d R_wc = (role == CameraRole::kCam0) ? rig.R_world_from_cam0 : R_wc1;
            const Mat3d R_wm = MatMul(R_wc, BuildCameraFromMidSpinBasis(pcA, pcB));
            const Mat3d R_w = RodriguesExp({omega_world_rad_s[0] * dt_sec,
                                            omega_world_rad_s[1] * dt_sec,
                                            omega_world_rad_s[2] * dt_sec});
            return MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
        };
        auto has_reason = [](const V2ProcessedShot& s, const std::string& reason) {
            return std::find(s.spin_rejection_reasons.begin(),
                             s.spin_rejection_reasons.end(), reason) != s.spin_rejection_reasons.end();
        };
        SameCameraSpinPredictFn pass1_miss = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                                const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.20f, 0.0f};
        };
        const double rpm_to_rad = 2.0 * kPi / 60.0;
        const std::vector<ScheduledPulse> p5 = {
            {0,    0.0, 20.0, true},
            {1, 1500.0, 20.0, true},
            {2, 3300.0, 20.0, true},
            {3, 5600.0, 20.0, true},
            {4, 7300.0, 20.0, true},
        };

        // 3a. G1: Forward airborne negative backspin stereo-agreed pair in Stage C is rejected
        //     with PASS2_C4_NEGATIVE_BACKSPIN and does not fall back to Tier-3 solo.
        {
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> d0, d1;
            const auto bundle = build_shot("g1:neg", {-0.12, 0.0, 0.04}, {35.0, 0.0, 8.0}, p5, wpts, d0, d1);
            auto pair_of = [&](CameraRole role, const BallDetection2D& det1) -> size_t {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                for (size_t k = 0; k < arr.size(); ++k) {
                    if (std::abs(det1.cx_px - arr[k].cx_px) < 1.5 && std::abs(det1.cy_px - arr[k].cy_px) < 1.5) return k;
                }
                return 99u;
            };
            // Backspin = -1200 rpm => omega_world_y = +1200 rpm (since backspin = dot(omega, (0,-1,0))).
            const Vec3d neg_omega = {0.0, +1200.0 * rpm_to_rad, 0.0};
            SameCameraSpinWidePredictFn all_neg = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                      const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const size_t k = pair_of(role, a);
                const double dt = (p5[k + 1].NominalMidpointUs() - p5[k].NominalMidpointUs()) * 1e-6;
                return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], neg_omega, dt), 0.62f, 0.18f};
            };
            const V2ProcessedShot s_neg = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, pass1_miss, {}, all_neg);
            CHECK(s_neg.admissible && !s_neg.validity.spin &&
                  has_reason(s_neg, "PASS2_C4_NEGATIVE_BACKSPIN"),
                  "Stage-C G1 must reject forward airborne negative backspin stereo pair with PASS2_C4_NEGATIVE_BACKSPIN");

            // G1 continues to next C4 pair when pair #1 is rejected and pair #2 has clean positive backspin.
            const Vec3d pos_omega = {0.0, -3000.0 * rpm_to_rad, 0.0};
            SameCameraSpinWidePredictFn p1_neg_p2_pos = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                            const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const size_t k = pair_of(role, a);
                const double dt = (p5[k + 1].NominalMidpointUs() - p5[k].NominalMidpointUs()) * 1e-6;
                const Vec3d w = (k == 0u) ? neg_omega : pos_omega;
                return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], w, dt), 0.62f, 0.18f};
            };
            const V2ProcessedShot s_rec = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, pass1_miss, {}, p1_neg_p2_pos);
            CHECK(s_rec.validity.spin && s_rec.spin_source == "PASS2_C4_STEREO_AGREED" &&
                  s_rec.back_spin_rpm.has_value() && std::abs(*s_rec.back_spin_rpm - 3000) <= 25 &&
                  has_reason(s_rec, "PASS2_C4_NEGATIVE_BACKSPIN"),
                  "After Stage-C G1 rejects pair #1, Stage C must continue and lock clean positive pair #2");

            // G1 single-camera rejection prevents peer seeding AND Tier-3 solo queueing.
            int seed_calls = 0;
            SameCameraSpinWidePredictFn single_neg = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                         const Vec3d&, const Vec3d&, const Mat3d* seed) -> SpinPredictionOutput {
                if (seed != nullptr) ++seed_calls;
                const size_t k = pair_of(role, a);
                const double dt = (p5[k + 1].NominalMidpointUs() - p5[k].NominalMidpointUs()) * 1e-6;
                if (role == CameraRole::kCam0) {
                    return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], neg_omega, dt), 0.65f, 0.22f};
                }
                return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.25f, 0.02f};
            };
            const V2ProcessedShot s_sneg = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, pass1_miss, {}, single_neg);
            CHECK(!s_sneg.validity.spin && seed_calls == 0 &&
                  std::count(s_sneg.spin_rejection_reasons.begin(), s_sneg.spin_rejection_reasons.end(),
                             "PASS2_C4_NEGATIVE_BACKSPIN") == 1 &&
                  !has_reason(s_sneg, "SOLO_NEGATIVE_BACKSPIN"),
                  "Stage-C G1 must record the single-camera veto once and block peer-seeding and Tier-3 solo");

            // Fast airborne (35.9 m/s, VLA 12.9 deg): Stage-C G1 vetoes AND Stage-D Tier-2 G1
            // ALSO vetoes negative backspin with TIER2_NEGATIVE_BACKSPIN (preventing q29 fallthrough).
            V2SpinExtraCallbacks extra{};
            extra.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                            const Vec3d&, const Vec3d&, const std::vector<Mat3d>& cands) {
                const size_t ka = pair_of(role, a);
                const size_t kb = pair_of(role, b);
                const double dt = (p5[kb].NominalMidpointUs() - p5[ka].NominalMidpointUs()) * 1e-6;
                const Mat3d R_target = world_omega_to_R_mid(role, wpts[ka], wpts[kb], neg_omega, dt);
                std::vector<float> sc;
                sc.reserve(cands.size());
                for (const auto& R : cands) {
                    sc.push_back(So3GeodesicAngleDeg(R, R_target) < 0.5 ? 0.78f : 0.05f);
                }
                return sc;
            };
            const V2ProcessedShot s_t2_fast = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, pass1_miss, {}, all_neg, extra);
            CHECK(!s_t2_fast.validity.spin &&
                  has_reason(s_t2_fast, "PASS2_C4_NEGATIVE_BACKSPIN") &&
                  has_reason(s_t2_fast, "TIER2_NEGATIVE_BACKSPIN"),
                  "Fast airborne Stage-C G1 fallthrough to Stage-D Tier-2 must also veto negative backspin with TIER2_NEGATIVE_BACKSPIN");

            // Non-fast-airborne (35.0 m/s, VLA 1.96 deg < 3.0 deg): Stage-C G1 still rejects forward
            // airborne negative backspin (vla >= 0, speed >= 5), while Stage-D Tier-2 remains allowed.
            std::vector<Vec3d> wpts_low_vla;
            std::vector<BallDetection2D> d0_lv, d1_lv;
            const auto bundle_lv = build_shot("g1:neg_lowvla", {-0.12, 0.0, 0.04}, {35.0, 0.0, 1.20}, p5, wpts_low_vla, d0_lv, d1_lv);
            auto pair_of_lv = [&](CameraRole role, const BallDetection2D& det1) -> size_t {
                const auto& arr = (role == CameraRole::kCam0) ? d0_lv : d1_lv;
                for (size_t k = 0; k < arr.size(); ++k) {
                    if (std::abs(det1.cx_px - arr[k].cx_px) < 1.5 && std::abs(det1.cy_px - arr[k].cy_px) < 1.5) return k;
                }
                return 99u;
            };
            SameCameraSpinWidePredictFn all_neg_lv = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                         const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const size_t k = pair_of_lv(role, a);
                const double dt = (p5[k + 1].NominalMidpointUs() - p5[k].NominalMidpointUs()) * 1e-6;
                return {true, world_omega_to_R_mid(role, wpts_low_vla[k], wpts_low_vla[k + 1], neg_omega, dt), 0.62f, 0.18f};
            };
            V2SpinExtraCallbacks extra_lv{};
            extra_lv.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b,
                                               const Vec3d&, const Vec3d&, const std::vector<Mat3d>& cands) {
                const size_t ka = pair_of_lv(role, a);
                const size_t kb = pair_of_lv(role, b);
                const double dt = (p5[kb].NominalMidpointUs() - p5[ka].NominalMidpointUs()) * 1e-6;
                const Mat3d R_target = world_omega_to_R_mid(role, wpts_low_vla[ka], wpts_low_vla[kb], neg_omega, dt);
                std::vector<float> sc;
                sc.reserve(cands.size());
                for (const auto& R : cands) {
                    sc.push_back(So3GeodesicAngleDeg(R, R_target) < 0.5 ? 0.78f : 0.05f);
                }
                return sc;
            };
            const V2ProcessedShot s_t2_lv = ProcessJoinedShotBundle(bundle_lv, rig, d0_lv, d1_lv, {}, pass1_miss, {}, all_neg_lv, extra_lv);
            CHECK(s_t2_lv.validity.spin && s_t2_lv.spin_source == "TIER2_JOINT_OMEGA_STEREO" &&
                  s_t2_lv.back_spin_rpm.has_value() && *s_t2_lv.back_spin_rpm < -1000 &&
                  has_reason(s_t2_lv, "PASS2_C4_NEGATIVE_BACKSPIN"),
                  "Low-VLA (<3 deg) Stage-C G1 rejection must still fall through cleanly to Stage-D Tier-2");
        }

        // 3b. G2: q2-like fast airborne shot (51.5 mph, VLA 14.5 deg) with R_local == I
        //     produces identical view-shift fake ~340-450 rpm on both cameras -> rejected by G2!
        {
            const std::vector<ScheduledPulse> p5_q2 = {
                {0,    0.0, 20.0, true},
                {1, 2000.0, 20.0, true},
                {2, 4300.0, 20.0, true},
                {3, 7100.0, 20.0, true},
                {4, 9200.0, 20.0, true},
            };
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> d0, d1;
            const auto bundle = build_shot("g2:q2alias", {-0.10, 0.0, 0.04}, {22.3, 0.0, 5.77}, p5_q2, wpts, d0, d1);
            const Mat3d I3 = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
            SameCameraSpinWidePredictFn local_id = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                                       const Vec3d& v1, const Vec3d& v2, const Mat3d*) -> SpinPredictionOutput {
                const Mat3d R_mid_id = ComposeSpinAtMidpoint(I3, v1, v2);
                return {true, R_mid_id, (role == CameraRole::kCam0) ? 0.54f : 0.43f, 0.22f};
            };
            const V2ProcessedShot s_q2 = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, pass1_miss, {}, local_id);
            CHECK(s_q2.admissible && !s_q2.validity.spin &&
                  has_reason(s_q2, "PASS2_C4_NEAR_IDENTITY_ALIAS"),
                  "Stage-C G2 must reject q2-like fast airborne R_local=I view-shift alias with PASS2_C4_NEAR_IDENTITY_ALIAS");

            // Single-camera G2 blocks peer-seeding AND Tier-3 solo queueing.
            int seed_calls = 0;
            SameCameraSpinWidePredictFn solo_id = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                                      const Vec3d& v1, const Vec3d& v2, const Mat3d* seed) -> SpinPredictionOutput {
                if (seed != nullptr) ++seed_calls;
                if (role == CameraRole::kCam0) {
                    return {true, ComposeSpinAtMidpoint(I3, v1, v2), 0.62f, 0.25f};
                }
                return {true, I3, 0.25f, 0.02f};
            };
            const V2ProcessedShot s_sid = ProcessJoinedShotBundle(bundle, rig, d0, d1, {}, pass1_miss, {}, solo_id);
            CHECK(!s_sid.validity.spin && seed_calls == 0 &&
                  std::count(s_sid.spin_rejection_reasons.begin(), s_sid.spin_rejection_reasons.end(),
                             "PASS2_C4_NEAR_IDENTITY_ALIAS") == 1,
                  "Stage-C G2 must record the single-camera veto once and block peer-seeding and Tier-3 solo");

            // Positive-backspin G2 trigger (600 <= total_spin < 1000 AND loc < 6 deg -> G2 ONLY, not G1).
            const std::vector<ScheduledPulse> p5_short = {
                {0,    0.0, 20.0, true},
                {1,  640.0, 20.0, true},
                {2, 1340.0, 20.0, true},
                {3, 2160.0, 20.0, true},
                {4, 2830.0, 20.0, true},
            };
            std::vector<Vec3d> wpts_s;
            std::vector<BallDetection2D> d0_s, d1_s;
            const auto b_s = build_shot("g2:sub1k", {-0.10, 0.0, 0.04}, {68.0, 0.0, 17.5}, p5_short, wpts_s, d0_s, d1_s);
            auto pair_of_s = [&](CameraRole role, const BallDetection2D& det1) -> size_t {
                const auto& arr = (role == CameraRole::kCam0) ? d0_s : d1_s;
                for (size_t k = 0; k < arr.size(); ++k) {
                    if (std::abs(det1.cx_px - arr[k].cx_px) < 1.5 && std::abs(det1.cy_px - arr[k].cy_px) < 1.5) return k;
                }
                return 99u;
            };
            // At 70.2 m/s & dt=0.64..0.82 ms (44.9..57.6 mm, 0% overlap), 650 rpm keeps loc < 5.7 deg on all 4 pairs & 600 <= tot < 1000.
            const Vec3d omega_650 = {0.0, -650.0 * rpm_to_rad, 0.0};
            SameCameraSpinWidePredictFn low650 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                     const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const size_t k = pair_of_s(role, a);
                const double dt = (p5_short[k + 1].NominalMidpointUs() - p5_short[k].NominalMidpointUs()) * 1e-6;
                return {true, world_omega_to_R_mid(role, wpts_s[k], wpts_s[k + 1], omega_650, dt), 0.60f, 0.16f};
            };
            const V2ProcessedShot s_650 = ProcessJoinedShotBundle(b_s, rig, d0_s, d1_s, {}, pass1_miss, {}, low650);
            CHECK(!s_650.validity.spin &&
                  has_reason(s_650, "PASS2_C4_NEAR_IDENTITY_ALIAS") &&
                  !has_reason(s_650, "PASS2_C4_NEGATIVE_BACKSPIN"),
                  "Stage-C G2 must reject fast airborne loc<6 deg & total<1000 rpm even when backspin > 0");

            // A clipped peer still triangulates, but only CAM0 passes spin pre-gates.
            auto clipped_peer = d1_s;
            for (auto& det : clipped_peer) det.clipped = true;
            const auto s_650_solo = ProcessJoinedShotBundle(b_s, rig, d0_s, clipped_peer, {}, pass1_miss, {}, low650);
            CHECK(s_650_solo.admissible && !s_650_solo.validity.spin &&
                  has_reason(s_650_solo, "PASS2_C4_NEAR_IDENTITY_ALIAS") &&
                  !has_reason(s_650_solo, "PASS2_C4_NEGATIVE_BACKSPIN"),
                  "Stage-C G2 must also report the veto when only one camera passes spin pre-gates");

            // Sub-600 rpm floor rejects fast airborne shot even when loc >= 6 deg (dt=2.6 ms, 500 rpm => loc ~ 9 deg).
            const std::vector<ScheduledPulse> p5_sub600 = {
                {0,     0.0, 20.0, true},
                {1,  2600.0, 20.0, true},
                {2,  5500.0, 20.0, true},
                {3,  8700.0, 20.0, true},
                {4, 11450.0, 20.0, true},
            };
            std::vector<Vec3d> wpts_6;
            std::vector<BallDetection2D> d0_6, d1_6;
            const auto b_6 = build_shot("g2:sub600", {-0.12, 0.0, 0.04}, {22.3, 0.0, 5.77}, p5_sub600, wpts_6, d0_6, d1_6);
            const Vec3d omega_500 = {0.0, -500.0 * rpm_to_rad, 0.0};
            SameCameraSpinWidePredictFn low500 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                     const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const auto& arr = (role == CameraRole::kCam0) ? d0_6 : d1_6;
                size_t k = 0;
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (std::abs(a.cx_px - arr[i].cx_px) < 1.5 && std::abs(a.cy_px - arr[i].cy_px) < 1.5) { k = i; break; }
                }
                const double dt = (p5_sub600[k + 1].NominalMidpointUs() - p5_sub600[k].NominalMidpointUs()) * 1e-6;
                return {true, world_omega_to_R_mid(role, wpts_6[k], wpts_6[k + 1], omega_500, dt), 0.60f, 0.16f};
            };
            const V2ProcessedShot s_500 = ProcessJoinedShotBundle(b_6, rig, d0_6, d1_6, {}, pass1_miss, {}, low500);
            CHECK(!s_500.validity.spin &&
                  has_reason(s_500, "PASS2_C4_NEAR_IDENTITY_ALIAS") &&
                  !has_reason(s_500, "PASS2_C4_NEGATIVE_BACKSPIN"),
                  "Stage-C G2 must reject fast airborne total_spin < 600 rpm even when loc >= 6 deg");
        }

        // 3c. G2 exemptions: slow chip (< 10 m/s), low-VLA (< 3 deg), AND 160 mph / 1200 rpm knuckleball driver STILL pass!
        {
            // Slow chip: speed = 9.34 m/s (< 10 m/s), VLA = 15.5 deg, +300 rpm (< 600 rpm & loc < 6 deg) -> ALLOWED!
            const std::vector<ScheduledPulse> p5_chip = {
                {0,     0.0, 20.0, true},
                {1,  3400.0, 20.0, true},
                {2,  7500.0, 20.0, true},
                {3, 12800.0, 20.0, true},
                {4, 17100.0, 20.0, true},
            };
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> d0, d1;
            const auto b_chip = build_shot("g2:chip", {-0.08, 0.0, 0.04}, {9.0, 0.0, 2.5}, p5_chip, wpts, d0, d1);
            const Vec3d omega_300 = {0.0, -300.0 * rpm_to_rad, 0.0};
            SameCameraSpinWidePredictFn chip_300 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                       const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                size_t k = 0;
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (std::abs(a.cx_px - arr[i].cx_px) < 1.5 && std::abs(a.cy_px - arr[i].cy_px) < 1.5) { k = i; break; }
                }
                const double dt = (p5_chip[k + 1].NominalMidpointUs() - p5_chip[k].NominalMidpointUs()) * 1e-6;
                return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], omega_300, dt), 0.58f, 0.16f};
            };
            V2ShotPipelineConfig chip_cfg{};
            chip_cfg.spin_cfg.max_overlap_fraction = 0.35;
            chip_cfg.spin_cfg.max_neighbor_overlap_fraction = 0.35;
            const V2ProcessedShot s_chip = ProcessJoinedShotBundle(b_chip, rig, d0, d1, chip_cfg, pass1_miss, {}, chip_300);
            CHECK(s_chip.speed_mps.has_value() && *s_chip.speed_mps < 10.0 &&
                  s_chip.validity.spin && s_chip.spin_source == "PASS2_C4_STEREO_AGREED" &&
                  s_chip.back_spin_rpm.has_value() && std::abs(*s_chip.back_spin_rpm - 300) <= 20,
                  "Slow chip (< 10 m/s) with ~300 rpm low spin must STILL be accepted by Stage C");

            // Low-VLA shot: speed = 15.0 m/s (>= 10), VLA = 1.9 deg (< 3 deg), dt=2.8 ms (42 mm, 1.5% overlap), +300 rpm -> ALLOWED!
            const std::vector<ScheduledPulse> p5_lowvla = {
                {0,     0.0, 20.0, true},
                {1,  2800.0, 20.0, true},
                {2,  5800.0, 20.0, true},
                {3,  9200.0, 20.0, true},
                {4, 12100.0, 20.0, true},
            };
            const auto b_lv = build_shot("g2:lowvla", {-0.08, 0.0, 0.06}, {15.0, 0.0, 0.50}, p5_lowvla, wpts, d0, d1);
            SameCameraSpinWidePredictFn lv_300 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                     const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                size_t k = 0;
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (std::abs(a.cx_px - arr[i].cx_px) < 1.5 && std::abs(a.cy_px - arr[i].cy_px) < 1.5) { k = i; break; }
                }
                const double dt = (p5_lowvla[k + 1].NominalMidpointUs() - p5_lowvla[k].NominalMidpointUs()) * 1e-6;
                return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], omega_300, dt), 0.58f, 0.16f};
            };
            const V2ProcessedShot s_lv = ProcessJoinedShotBundle(b_lv, rig, d0, d1, {}, pass1_miss, {}, lv_300);
            CHECK(s_lv.trajectory_model == TrajectoryModel::kAirborneBallistic &&
                  s_lv.validity.vla && s_lv.vla_deg.has_value() && *s_lv.vla_deg < 3.0 &&
                  s_lv.validity.spin && s_lv.spin_source == "PASS2_C4_STEREO_AGREED",
                  "Low-VLA (< 3 deg) shot with ~300 rpm low spin must STILL be accepted by Stage C");

            // High-speed 160 mph (71.5 m/s) knuckleball driver: VLA = 11 deg, dt = 0.56 ms, 1200 rpm (loc ~ 4.0 deg < 6 deg, tot >= 1000) -> ALLOWED!
            const std::vector<ScheduledPulse> p5_drv = {
                {0,    0.0, 20.0, true},
                {1,  560.0, 20.0, true},
                {2, 1340.0, 20.0, true},
                {3, 2400.0, 20.0, true},
                {4, 3100.0, 20.0, true},
            };
            const auto b_drv = build_shot("g2:drv1200", {-0.12, 0.0, 0.05}, {70.2, 0.0, 13.6}, p5_drv, wpts, d0, d1);
            const Vec3d omega_1200 = {0.0, -1200.0 * rpm_to_rad, 0.0};
            SameCameraSpinWidePredictFn drv_1200 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                       const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                size_t k = 0;
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (std::abs(a.cx_px - arr[i].cx_px) < 1.5 && std::abs(a.cy_px - arr[i].cy_px) < 1.5) { k = i; break; }
                }
                const double dt = (p5_drv[k + 1].NominalMidpointUs() - p5_drv[k].NominalMidpointUs()) * 1e-6;
                return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], omega_1200, dt), 0.60f, 0.16f};
            };
            const V2ProcessedShot s_drv = ProcessJoinedShotBundle(b_drv, rig, d0, d1, {}, pass1_miss, {}, drv_1200);
            CHECK(s_drv.validity.spin && s_drv.spin_source == "PASS2_C4_STEREO_AGREED" &&
                  s_drv.back_spin_rpm.has_value() && std::abs(*s_drv.back_spin_rpm - 1200) <= 25,
                  "High-speed 160 mph / 1200 rpm driver with short dt (loc ~ 4 deg, total >= 1000) must NOT be rejected by G2");
        }
    }

    // --- Part 4: V2PulseMatcher max_total_interior_skips = 2 (q21 6-ball / 13-pulse ghost rescue) ---
    {
        // 13-pulse aperiodic slow schedule (~1.7-3.15 ms spacing, spanning 26.25 ms). True 6 observations
        // lie on pulses [0, 1, 2, 3, 4, 5] at 33.9 mph (15.15 m/s). Because the 7-skip ghost
        // [0, 2, 5, 7, 10, 12] (per-gap skips 1,2,1,2,1 <= max_interior_skips=2) scales [0..5] by 2.5x,
        // disabling the cumulative skip cap reproduces the AMBIGUOUS_TIMING tie while default cap=2 rescues it!
        const std::vector<ScheduledPulse> slow13 = {
            {0,      0.0, 20.0, true},
            {1,   1680.0, 20.0, true},
            {2,   4200.0, 20.0, true},
            {3,   5880.0, 20.0, true},
            {4,   7980.0, 20.0, true},
            {5,  10500.0, 20.0, true},
            {6,  12600.0, 20.0, true},
            {7,  14700.0, 20.0, true},
            {8,  16450.0, 20.0, true},
            {9,  18200.0, 20.0, true},
            {10, 19950.0, 20.0, true},
            {11, 23100.0, 20.0, true},
            {12, 26250.0, 20.0, true},
        };
        const Vec3d p0 = {-0.05, 0.0, 0.03};
        const Vec3d v_q21 = {14.6, 0.0, 4.0};  // 15.14 m/s ~ 33.9 mph
        const double jitter_m[6][3] = {
            { 0.0003, -0.0002,  0.0002},
            {-0.0003,  0.0002, -0.0002},
            { 0.0002,  0.0003,  0.0001},
            {-0.0002, -0.0003, -0.0001},
            { 0.0003,  0.0001,  0.0002},
            {-0.0003, -0.0001, -0.0002},
        };
        std::vector<Vec3d> obs_q21(6);
        for (size_t k = 0; k < 6u; ++k) {
            const double t = (slow13[k].NominalMidpointUs() - slow13[0].NominalMidpointUs()) * 1e-6;
            obs_q21[k] = {
                p0[0] + v_q21[0] * t + jitter_m[k][0],
                p0[1] + v_q21[1] * t + jitter_m[k][1],
                p0[2] + v_q21[2] * t - 0.5 * 9.80665 * t * t + jitter_m[k][2],
            };
        }

        // Disabling total skip cap (-1) reproduces the multi-skip ghost AMBIGUOUS_TIMING tie.
        PulseMatchConfig uncapped{};
        uncapped.max_total_interior_skips = -1;
        const PulseMatchResult r_tie = MatchPulsesPhysical3D(obs_q21, slow13, uncapped);
        CHECK(r_tie.status == PulseMatchStatus::kAmbiguousTiming,
              "Disabling max_total_interior_skips (-1) must reproduce the multi-skip ghost tie on q21-like 6/13 schedule");

        // Default max_total_interior_skips = 2 prunes the multi-skip ghost and recovers exact [0..5].
        PulseMatchConfig def_cfg{};
        CHECK(def_cfg.max_total_interior_skips == 2, "Default max_total_interior_skips must be 2");
        const PulseMatchResult r_ok = MatchPulsesPhysical3D(obs_q21, slow13, def_cfg);
        const std::vector<size_t> want_05 = {0, 1, 2, 3, 4, 5};
        CHECK(r_ok.status == PulseMatchStatus::kMatchedExact &&
              r_ok.matched_pulse_indices.has_value() && *r_ok.matched_pulse_indices == want_05 &&
              std::abs(r_ok.speed_mps - 15.14) < 0.25,
              "Default max_total_interior_skips=2 must recover kMatchedExact [0..5] on q21-like 6/13 schedule");

        // Genuine 1-total-skip and 2-total-skip observations STILL match cleanly on an aperiodic schedule!
        const std::vector<ScheduledPulse> aperiodic8 = {
            {0,     0.0, 20.0, true},
            {1,  1400.0, 20.0, true},
            {2,  3900.0, 20.0, true},
            {3,  5500.0, 20.0, true},
            {4,  8800.0, 20.0, true},
            {5, 10800.0, 20.0, true},
            {6, 15100.0, 20.0, true},
            {7, 17900.0, 20.0, true},
        };
        auto synth_obs = [&](const std::vector<size_t>& idxs) {
            std::vector<Vec3d> pts;
            pts.reserve(idxs.size());
            const double t0 = aperiodic8[idxs[0]].NominalMidpointUs();
            const Vec3d v_fast = {35.0, 0.5, 9.0};
            for (size_t idx : idxs) {
                const double t = (aperiodic8[idx].NominalMidpointUs() - t0) * 1e-6;
                pts.push_back({
                    -0.10 + v_fast[0] * t,
                    0.0 + v_fast[1] * t,
                    0.05 + v_fast[2] * t - 0.5 * 9.80665 * t * t,
                });
            }
            return pts;
        };
        const std::vector<size_t> skip1 = {0, 1, 3, 4, 5, 6};        // 1 total interior skip
        const std::vector<size_t> skip2_split = {0, 2, 3, 5, 6, 7};  // 1 + 1 = 2 total interior skips
        const std::vector<size_t> skip2_one = {0, 3, 4, 5, 6, 7};    // 2 in one gap = 2 total interior skips
        const auto r_s1 = MatchPulsesPhysical3D(synth_obs(skip1), aperiodic8, def_cfg);
        const auto r_s2a = MatchPulsesPhysical3D(synth_obs(skip2_split), aperiodic8, def_cfg);
        const auto r_s2b = MatchPulsesPhysical3D(synth_obs(skip2_one), aperiodic8, def_cfg);
        CHECK(r_s1.status == PulseMatchStatus::kMatchedExact &&
              r_s1.matched_pulse_indices.has_value() && *r_s1.matched_pulse_indices == skip1,
              "Genuine 1-total-skip sequence must still match exact under max_total_interior_skips=2");
        CHECK(r_s2a.status == PulseMatchStatus::kMatchedExact &&
              r_s2a.matched_pulse_indices.has_value() && *r_s2a.matched_pulse_indices == skip2_split,
              "Genuine 1+1=2 total-skip sequence must still match exact under max_total_interior_skips=2");
        CHECK(r_s2b.status == PulseMatchStatus::kMatchedExact &&
              r_s2b.matched_pulse_indices.has_value() && *r_s2b.matched_pulse_indices == skip2_one,
              "Genuine single-gap 2-skip sequence must still match exact under max_total_interior_skips=2");

        // Zero total skips rejects a 1-skip sequence.
        PulseMatchConfig no_skips{};
        no_skips.max_total_interior_skips = 0;
        const auto r_no = MatchPulsesPhysical3D(synth_obs(skip1), aperiodic8, no_skips);
        CHECK(r_no.status != PulseMatchStatus::kMatchedExact,
              "max_total_interior_skips=0 must not allow a 1-skip assignment");
    }
}

// ---------------------------------------------------------------------------
// 35. Multi-Frame v1.80 Board Client JSON & ShotJoiner Burst / Skew / Guard Tests
// ---------------------------------------------------------------------------
void TestMultiFrameBoardClientAndShotJoiner() {
    // --- Part 1: v4_board_client ParseBoardStatusResponseJson & ParseShotReportResponseJson ---
    {
        const std::string status_180 = R"({
            "ok": true,
            "data": {
                "reachable": true, "stale": false, "observed_monotonic_ms": 1000, "age_ms": 5,
                "transport_epoch": 2, "ticket_session": 12345, "fault_code": 0, "shot_armed": false,
                "gates": {"can_arm_dry": true, "can_arm_live": true, "reconcile_required": false},
                "capabilities": {
                    "fw_version_str": "1.80", "detected_dry_pass_arm": true, "live_strobe_attestation": true,
                    "binary_shot_report": true, "shot_mic_telemetry": true, "caps_discovered": true,
                    "ext_contract_version": 1, "cap_flags": 127, "boot_session_id": 1511506048,
                    "sat_history_truthful": true, "custom_profile_strict": true,
                    "supervised_oneshot_v174": true, "mic_only_beam_off": true,
                    "shot_ext_evidence": true, "applied_beam_duty": true, "multi_frame_shots": true
                }
            }
        })";
        BoardStatusSnapshot st180{};
        CHECK(ParseBoardStatusResponseJson(status_180, st180) && st180.multi_frame_shots && st180.cap_flags == 0x7Fu,
              "ParseBoardStatusResponseJson must decode multi_frame_shots=true on FW 1.80");

        // 3-frame PIV+BG shot report with shot_frames & per-pulse frame_index
        const std::string rep_piv = R"({
            "ok": true,
            "data": {
                "seq": 21, "mcu_session": 1511506048, "host_generation": 3, "t_ms": 42000,
                "live": true, "test": false, "end_name": "FIRED", "t_cam_ns": 150000,
                "fw_version_str": "1.80",
                "pulses": [
                    {"t_rise_us": 0, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 0},
                    {"t_rise_us": 1800, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 0},
                    {"t_rise_us": 2050, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 1},
                    {"t_rise_us": 3850, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 1},
                    {"t_rise_us": 5650, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 1}
                ],
                "shot_frames": {
                    "frames_version": 1, "boot_session_id": 1511506048, "seq": 21,
                    "frame_count": 3, "strobe_frames": 2, "flags": 3, "n_pulses": 5,
                    "frame_gap_us": 230, "frame_period_us": 11494,
                    "hold0_us": 2500, "hold_rest_us": 10000, "bg_frame_index": 2,
                    "pulse_frame_idx": [0, 0, 1, 1, 1]
                }
            }
        })";
        std::optional<BoardShotReport> parsed_piv;
        std::string perr;
        CHECK(ParseShotReportResponseJson(rep_piv, parsed_piv, perr) && parsed_piv.has_value(),
              "ParseShotReportResponseJson must parse 3-frame PIV+BG shot_frames cleanly: " + perr);
        CHECK(parsed_piv->frame_count == 3u && parsed_piv->strobe_frames == 2u &&
              parsed_piv->frame_flags == 3u && parsed_piv->frame_gap_us == 230u &&
              parsed_piv->frame_period_us == 11494u && parsed_piv->hold0_us == 2500u &&
              parsed_piv->hold_rest_us == 10000u &&
              parsed_piv->bg_frame_index.has_value() && *parsed_piv->bg_frame_index == 2u &&
              parsed_piv->scheduled_pulses.size() == 5u &&
              parsed_piv->scheduled_pulses[1].frame_index == 0u &&
              parsed_piv->scheduled_pulses[2].frame_index == 1u,
              "Parsed 3-frame PIV+BG metadata fields must match wire contract");

        // Legacy 1-frame report without shot_frames or pulse frame_index defaults cleanly
        const std::string rep_legacy = R"({
            "ok": true,
            "data": {
                "seq": 22, "mcu_session": 1511506048, "host_generation": 4, "t_ms": 43000,
                "live": true, "test": false, "end_name": "FIRED", "t_cam_ns": 150000,
                "pulses": [
                    {"t_rise_us": 0, "width_us": 20, "peak_ma": 9000, "unwatched": false},
                    {"t_rise_us": 2000, "width_us": 20, "peak_ma": 9000, "unwatched": false}
                ]
            }
        })";
        std::optional<BoardShotReport> parsed_leg;
        CHECK(ParseShotReportResponseJson(rep_legacy, parsed_leg, perr, "1.79") && parsed_leg.has_value(),
              "Legacy 1.79 report must parse cleanly: " + perr);
        CHECK(parsed_leg->frame_count == 1u && parsed_leg->strobe_frames == 1u &&
              !parsed_leg->bg_frame_index.has_value() &&
              parsed_leg->scheduled_pulses[0].frame_index == 0u &&
              parsed_leg->scheduled_pulses[1].frame_index == 0u,
              "Legacy report must default cleanly to 1-frame with frame_index=0");

        // Fail-closed: shot_frames_join_error present -> rejected!
        const std::string rep_jerr = R"({
            "ok": true,
            "data": {
                "seq": 23, "mcu_session": 1511506048, "host_generation": 5, "t_ms": 44000,
                "live": true, "test": false, "end_name": "FIRED", "t_cam_ns": 150000,
                "pulses": [{"t_rise_us": 0, "width_us": 20, "peak_ma": 9000}],
                "shot_frames_join_error": "LINK_SHOT_FRAMES correlation mismatch"
            }
        })";
        std::optional<BoardShotReport> parsed_bad;
        CHECK(!ParseShotReportResponseJson(rep_jerr, parsed_bad, perr) && !parsed_bad.has_value(),
              "shot_frames_join_error MUST fail closed in ParseShotReportResponseJson");

        // Fail-closed: pulse_frame_indices disagrees with pulses[].frame_index
        const std::string rep_pfi_mm = R"({
            "ok": true,
            "data": {
                "seq": 24, "mcu_session": 1511506048, "host_generation": 6, "t_ms": 45000,
                "live": true, "test": false, "end_name": "FIRED", "t_cam_ns": 150000,
                "pulses": [
                    {"t_rise_us": 0, "width_us": 20, "peak_ma": 9000, "frame_index": 0},
                    {"t_rise_us": 2000, "width_us": 20, "peak_ma": 9000, "frame_index": 0}
                ],
                "shot_frames": {
                    "frames_version": 1, "boot_session_id": 1511506048, "seq": 24,
                    "frame_count": 2, "strobe_frames": 2, "flags": 0, "n_pulses": 2,
                    "frame_gap_us": 200, "frame_period_us": 11500,
                    "hold0_us": 2000, "hold_rest_us": 10000, "bg_frame_index": null,
                    "pulse_frame_indices": [0, 1]
                }
            }
        })";
        CHECK(!ParseShotReportResponseJson(rep_pfi_mm, parsed_bad, perr),
              "Mismatched pulse_frame_indices vs pulses[].frame_index MUST fail closed");

        auto change_field = [](std::string text, const std::string& field, const std::string& value) {
            text.replace(text.find(field), field.size(), value);
            return text;
        };
        CHECK(!ParseShotReportResponseJson(
                  change_field(rep_piv, "\"boot_session_id\": 1511506048", "\"boot_session_id\": 42"),
                  parsed_bad, perr), "Wrong shot_frames boot must fail even with shot_ext absent");
        CHECK(!ParseShotReportResponseJson(
                  change_field(rep_piv, "\"bg_frame_index\": 2", "\"bg_frame_index\": 1"),
                  parsed_bad, perr), "A strobe pulse cannot be assigned to the background frame");
        const auto no_map = change_field(rep_piv, "pulse_frame_idx", "omitted");
        CHECK(!ParseShotReportResponseJson(
                  change_field(no_map, "\"frame_index\": 1", "\"omitted\": 1"), parsed_bad, perr),
              "Missing multi-frame pulse assignment must not silently become Frame 0");
        CHECK(!ParseShotReportResponseJson(
                  change_field(rep_legacy, "\"seq\": 22", "\"seq\": 22, \"frame_count\": 2"),
                  parsed_bad, perr), "Top-level fields cannot replace correlated multi-frame metadata");
    }

    // --- Part 2: ShotJoiner multi-frame tests ---
    {
        auto v4l2_ptr = std::make_unique<FakeV4L2Ops>();
        auto* v4l2 = v4l2_ptr.get();
        V4L2Mira220Backend be(std::move(v4l2_ptr), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "f0", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "f1", true};
        std::string err;
        CHECK(be.OpenAndCommission(c0, c1, err), err);
        CHECK(be.EnterSlaveTriggeredMode(err), err);

        // Forwarding board client allowing delayed report arrival (frames arrive BEFORE report!)
        struct DelayedReportBoard final : public IBoardControlClient {
            FakeBoardClient inner;
            std::optional<BoardShotReport> retained;
            int polls_before_report = 0;
            int poll_count = 0;
            bool AcquireShotSessionLease(std::string& l, std::string& e) override { return inner.AcquireShotSessionLease(l, e); }
            bool ReleaseShotSessionLease(const std::string& l, std::string& e) override { return inner.ReleaseShotSessionLease(l, e); }
            bool SetCamerasReady(bool r, std::string& e) override { return inner.SetCamerasReady(r, e); }
            bool VerifyLiveReadiness(bool& a, std::string& d) override { return inner.VerifyLiveReadiness(a, d); }
            bool SetBeamDutyPct(int d, std::string& e) override { return inner.SetBeamDutyPct(d, e); }
            bool DisarmLiveForSleep(std::string& e) override { return inner.DisarmLiveForSleep(e); }
            bool ArmOneShot(bool l, uint32_t& g, int64_t& a, std::string& e) override { return inner.ArmOneShot(l, g, a, e); }
            bool ArmOneShotWithBeamDuty(bool l, int d, uint32_t& g, int64_t& a, std::string& e) override { return inner.ArmOneShotWithBeamDuty(l, d, g, a, e); }
            bool DisarmAndVerifyIdle(std::string& e) override { return inner.DisarmAndVerifyIdle(e); }
            bool PollFreshStatus(BoardStatusSnapshot& s) override { return inner.PollFreshStatus(s); }
            bool IsLeaseLost() const override { return inner.IsLeaseLost(); }
            bool FetchRetainedReport(std::optional<BoardShotReport>& out, std::string& e) override {
                e.clear();
                ++poll_count;
                if (poll_count <= polls_before_report) {
                    out.reset();
                    return true;
                }
                out = retained;
                return true;
            }
        };

        DelayedReportBoard board;
        board.inner.fw_version_str = "1.80";
        board.inner.ticket_session = 0x5EEDu;
        int64_t clk_ms = 1000;
        ShotJoinerConfig jcfg{};
        jcfg.join_deadline_ms = 120;        // Tight 120 ms base deadline so 12-frame scaling is truly proven!
        jcfg.heartbeat_interval_ms = 500;
        jcfg.poll_step_ms = 10;
        jcfg.max_pair_skew_ns = 5000000LL;  // 5 ms
        jcfg.extra_frame_check_ms = 10;

        ShotJoiner joiner(be, board, jcfg, [&]() {
            clk_ms += 10;
            return clk_ms;
        });

        // 2a. 3-frame PIV+BG clean join WITH frames arriving BEFORE report!
        uint32_t gen = 0;
        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        board.polls_before_report = 0;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        const int64_t t0_ns = board.inner.arm_ack_ns + 5000000LL;
        for (uint32_t k = 0; k < 3u; ++k) {
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(10u + k, t0_ns + static_cast<int64_t>(k) * 11500000LL));
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(20u + k, t0_ns + static_cast<int64_t>(k) * 11500000LL + 100000LL));
        }
        auto rep3 = MakeCleanReport(0x5EEDu, 101u, StrobeMode::kLive, TriggerKind::kDetected);
        rep3.frame_count = 3;
        rep3.strobe_frames = 2;
        rep3.frame_flags = kShotFrameFlagHasBg | kShotFrameFlagPivStraddle;
        rep3.bg_frame_index = static_cast<uint8_t>(2u);
        rep3.hold0_us = 2500;
        rep3.hold_rest_us = 10000;
        board.retained = rep3;
        board.poll_count = 0;
        board.polls_before_report = 3;  // All 3 frames dequeue BEFORE report arrives!

        auto j3 = joiner.WaitAndJoinGeneration();
        CHECK(j3.outcome == JoinOutcome::kJoinedClean && j3.publish_eligible &&
              j3.FrameCount() == 3u && j3.HasBgFrame() && j3.BgFrameIndex() == 2u &&
              j3.cam0_frames.size() == 3u && j3.cam1_frames.size() == 3u &&
              j3.cam0_frame.has_value() && j3.cam0_frame->sequence == 10u &&
              j3.cam1_frame.has_value() && j3.cam1_frame->sequence == 20u &&
              j3.cam0_frames[2].sequence == 12u && j3.cam1_frames[2].sequence == 22u,
              "3-frame PIV+BG with frames arriving before report must join cleanly and sync Frame 0");

        // 2b. 12-frame 87 fps movie join: with 10 ms per clock tick, 12 polls > 120 ms base deadline,
        //     proving smooth deadline scaling (+ 11 * 25 = 395 ms) prevents false timeout!
        board.polls_before_report = 0;
        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        const int64_t t12_ns = board.inner.arm_ack_ns + 5000000LL;
        for (uint32_t k = 0; k < 12u; ++k) {
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(30u + k, t12_ns + static_cast<int64_t>(k) * 11494000LL));
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(40u + k, t12_ns + static_cast<int64_t>(k) * 11494000LL + 50000LL));
        }
        auto rep12 = MakeCleanReport(0x5EEDu, 102u, StrobeMode::kLive, TriggerKind::kDetected);
        rep12.frame_count = 12;
        rep12.strobe_frames = 11;
        rep12.frame_flags = kShotFrameFlagHasBg | kShotFrameFlagMovieMode;
        rep12.bg_frame_index = static_cast<uint8_t>(11u);
        board.retained = rep12;
        auto j12 = joiner.WaitAndJoinGeneration();
        CHECK(j12.outcome == JoinOutcome::kJoinedClean && j12.FrameCount() == 12u &&
              j12.cam0_frames.size() == 12u && j12.cam1_frames.size() == 12u &&
              j12.BgFrameIndex() == 11u && j12.cam0_frames[11].sequence == 41u,
              "12-frame 87 fps movie burst must join cleanly with scaled deadline: " + j12.reason);

        // 2c. Per-frame stereo skew rejection (Frame 0 & 1 good, Frame 2 skew = 12 ms > 5 ms)
        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        const int64_t tskew_ns = board.inner.arm_ack_ns + 5000000LL;
        for (uint32_t k = 0; k < 3u; ++k) {
            const int64_t extra_skew = (k == 2u) ? 12000000LL : 50000LL;
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(60u + k, tskew_ns + static_cast<int64_t>(k) * 11500000LL));
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(70u + k, tskew_ns + static_cast<int64_t>(k) * 11500000LL + extra_skew));
        }
        auto rep_sk = rep3;
        rep_sk.shot_seq = 103u;
        board.retained = rep_sk;
        auto j_sk = joiner.WaitAndJoinGeneration();
        CHECK(j_sk.outcome == JoinOutcome::kStaleOrOutOfEpochFrame && !j_sk.publish_eligible &&
              j_sk.cam0_frames.empty() && j_sk.cam1_frames.empty() && joiner.IsRecoveryRequired(),
              "Per-frame stereo skew on Frame 2 must reject fail-closed and latch ambiguity");
        CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

        // 2d. Non-monotonic sequence rejection (skipped sequence number 81 -> 83)
        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        const int64_t tseq_ns = board.inner.arm_ack_ns + 5000000LL;
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(81u, tseq_ns));
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(83u, tseq_ns + 11500000LL));  // gap!
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(91u, tseq_ns));
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(92u, tseq_ns + 11500000LL));
        auto rep_seq = rep3;
        rep_seq.shot_seq = 104u;
        board.retained = rep_seq;
        auto j_seq = joiner.WaitAndJoinGeneration();
        CHECK(j_seq.outcome == JoinOutcome::kStaleOrOutOfEpochFrame && joiner.IsRecoveryRequired(),
              "Non-monotonic/skipped frame sequence in multi-frame burst must reject fail-closed");
        CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

        // 2e. Missing Frame 2 timeout (only 2 of 3 frames arrive)
        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        const int64_t tmiss_ns = board.inner.arm_ack_ns + 5000000LL;
        for (uint32_t k = 0; k < 2u; ++k) {
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(100u + k, tmiss_ns + static_cast<int64_t>(k) * 11500000LL));
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(110u + k, tmiss_ns + static_cast<int64_t>(k) * 11500000LL));
        }
        auto rep_miss = rep3;
        rep_miss.shot_seq = 105u;
        board.retained = rep_miss;
        auto j_miss = joiner.WaitAndJoinGeneration();
        CHECK(j_miss.outcome == JoinOutcome::kTimeoutMissingInputs && j_miss.cam0_frames.empty() &&
              joiner.IsRecoveryRequired(),
              "Missing frame in 3-frame burst must fail closed as kTimeoutMissingInputs");
        CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

        // 2f. Extra (expected_frames + 1)-th frame queued -> kExtraFrameAnomaly fail-closed!
        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        const int64_t textra_ns = board.inner.arm_ack_ns + 5000000LL;
        for (uint32_t k = 0; k < 4u; ++k) {  // 4 frames queued on CAM0 for a 3-frame shot!
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(120u + k, textra_ns + static_cast<int64_t>(k) * 11500000LL));
        }
        for (uint32_t k = 0; k < 3u; ++k) {
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(130u + k, textra_ns + static_cast<int64_t>(k) * 11500000LL));
        }
        auto rep_ext = rep3;
        rep_ext.shot_seq = 106u;
        board.retained = rep_ext;
        auto j_ext = joiner.WaitAndJoinGeneration();
        CHECK(j_ext.outcome == JoinOutcome::kExtraFrameAnomaly && !j_ext.publish_eligible &&
              j_ext.cam0_frames.empty() && joiner.IsRecoveryRequired(),
              "(expected_frames + 1)-th frame must reject as kExtraFrameAnomaly and latch ambiguity");
        CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

        // 2g. Report with frame_count = 17 (> 16) fails closed as kBoardFaultOrSessionReset
        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        auto rep_badfc = rep3;
        rep_badfc.shot_seq = 107u;
        rep_badfc.frame_count = 17u;
        board.retained = rep_badfc;
        auto j_badfc = joiner.WaitAndJoinGeneration();
        CHECK(j_badfc.outcome == JoinOutcome::kBoardFaultOrSessionReset && joiner.IsRecoveryRequired(),
              "Report frame_count > 16 must reject as kBoardFaultOrSessionReset");
        CHECK(joiner.RecoverAfterAmbiguity(true, err), err);

        // A valid movie can outlast the base window before its retained
        // report is posted. The 17th input must still abort without a report.
        for (const uint32_t count : {16u, 17u}) {
            board.polls_before_report = 0;
            board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
            CHECK(joiner.ArmNextGeneration(true, gen, err), err);
            for (uint32_t k = 0; k < count; ++k) {
                const int64_t ts = board.inner.arm_ack_ns + 5000000LL + k * 11500000LL;
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(count * 20u + k, ts));
                v4l2->queues["/dev/video0"].push_back(MakeValidMeta(count * 20u + k, ts + 50000LL));
            }
            auto movie = rep12;
            movie.shot_seq = 108u + count;
            movie.frame_count = 16;
            movie.strobe_frames = 15;
            movie.bg_frame_index = static_cast<uint8_t>(15u);
            board.retained = movie;
            board.poll_count = 0;
            board.polls_before_report = static_cast<int>(count);
            const auto joined = joiner.WaitAndJoinGeneration();
            if (count == 16u) {
                CHECK(joined.outcome == JoinOutcome::kJoinedClean && joined.FrameCount() == 16u,
                      "Full movie with report after last frame timed out: " + joined.reason);
            } else {
                CHECK(joined.outcome == JoinOutcome::kExtraFrameAnomaly && board.poll_count == 16 &&
                      joined.FrameCount() == 0u && joiner.IsRecoveryRequired(),
                      "Frame 17 must abort immediately, even before the report");
                board.polls_before_report = 0;
                CHECK(joiner.RecoverAfterAmbiguity(true, err), err);
            }
        }

        board.inner.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        CHECK(joiner.ArmNextGeneration(true, gen, err), err);
        auto late = rep3;
        late.shot_seq = 126u;
        board.retained = late;
        const auto tlate = board.inner.arm_ack_ns + 5000000LL;
        for (uint32_t k = 0; k < 3u; ++k) {
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(400u + k, tlate + k * 11500000LL));
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(400u + k, tlate + k * 11500000LL));
        }
        bool injected = false;
        v4l2->on_empty_poll = [&](const std::string& dev, int timeout_ms) {
            if (dev == "/dev/video0" && timeout_ms > 0 && !injected) {
                injected = true;
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(403u, tlate + 34500000LL));
            }
        };
        const auto late_join = joiner.WaitAndJoinGeneration();
        v4l2->on_empty_poll = {};
        CHECK(injected && late_join.outcome == JoinOutcome::kExtraFrameAnomaly &&
              late_join.FrameCount() == 0u && joiner.IsRecoveryRequired(),
              "CAM0 queued during the CAM1 quiescence wait must prevent commit");
        be.Close();
    }
}

// ---------------------------------------------------------------------------
// 36. Multi-Frame PIV+BG Pipeline, 87 fps Putt Movie, Compat Archive & Tier-2 G1
// ---------------------------------------------------------------------------
void TestMultiFramePipelineBgSubSpinArchiveAndTier2G1() {
    auto pack_y12p = [](const std::vector<uint16_t>& img, uint32_t w, uint32_t h) {
        const size_t row_bytes = (static_cast<size_t>(w) * 3u) / 2u;
        std::vector<uint8_t> out(row_bytes * static_cast<size_t>(h), 0u);
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* dst = out.data() + static_cast<size_t>(y) * row_bytes;
            const uint16_t* src = img.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; x += 2u) {
                const uint16_t r0 = std::min<uint16_t>(src[x], 4095u);
                const uint16_t r1 = std::min<uint16_t>(src[x + 1u], 4095u);
                dst[0] = static_cast<uint8_t>(r0 >> 4);
                dst[1] = static_cast<uint8_t>(r1 >> 4);
                dst[2] = static_cast<uint8_t>((r0 & 0x0Fu) | ((r1 & 0x0Fu) << 4));
                dst += 3;
            }
        }
        return out;
    };

    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 2400.0;
    rig.cam0.cx = 800.0;
    rig.cam0.cy = 700.0;
    rig.cam0.width = 1600;
    rig.cam0.height = 1400;
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.70, 0.20};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {0.0, 0.18, 0.0};
    rig.world_registered = true;
    const Mat3d R_w1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    const Mat3d R_c0_w = MatTranspose(rig.R_world_from_cam0);
    const Mat3d R_c1_w = MatTranspose(R_w1);
    const Vec3d shift1 = MatMulVec(R_w1, rig.t_10);
    const Vec3d t_w_cam1 = {
        rig.t_world_cam0[0] - shift1[0],
        rig.t_world_cam0[1] - shift1[1],
        rig.t_world_cam0[2] - shift1[2],
    };

    auto project_det = [&](const CameraIntrinsics& cam, const Mat3d& R_cw, const Vec3d& t_wc,
                           const Vec3d& pw, uint8_t fi) -> BallDetection2D {
        const Vec3d pc = MatMulVec(R_cw, {pw[0] - t_wc[0], pw[1] - t_wc[1], pw[2] - t_wc[2]});
        const Vec2d uv = ProjectDistortedPixel(cam, pc);
        BallDetection2D d{};
        d.cx_px = uv[0];
        d.cy_px = uv[1];
        d.radius_px = cam.fx * 0.021335 / pc[2];
        d.confidence = 0.95f;
        d.texture_score = 1.0;
        d.blur_px = 1.8;
        d.refined = true;
        d.frame_index = fi;
        return d;
    };

    auto world_omega_to_R_mid = [&](CameraRole role, const Vec3d& pw1, const Vec3d& pw2,
                                    const Vec3d& omega_w, double dt) -> Mat3d {
        const Mat3d& R_wc = (role == CameraRole::kCam0) ? rig.R_world_from_cam0 : R_w1;
        const Mat3d& R_cw = (role == CameraRole::kCam0) ? R_c0_w : R_c1_w;
        const Vec3d& t_wc = (role == CameraRole::kCam0) ? rig.t_world_cam0 : t_w_cam1;
        const Vec3d pc1 = MatMulVec(R_cw, {pw1[0] - t_wc[0], pw1[1] - t_wc[1], pw1[2] - t_wc[2]});
        const Vec3d pc2 = MatMulVec(R_cw, {pw2[0] - t_wc[0], pw2[1] - t_wc[1], pw2[2] - t_wc[2]});
        const Mat3d R_wm = MatMul(R_wc, BuildCameraFromMidSpinBasis(pc1, pc2));
        const Mat3d R_w = RodriguesExp({omega_w[0] * dt, omega_w[1] * dt, omega_w[2] * dt});
        return MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
    };

    const double rpm_to_rad = 2.0 * kPi / 60.0;

    // --- Part 1: 3-frame PIV+BG shot with P1 (F0) & P2 (F1) ONLY 8 mm (0.19 D) apart! ---
    {
        // v = 32 m/s, VLA = 14 deg -> dt(P1->P2) = 250 us => 8.0 mm = 0.187 D separation!
        const Vec3d p0_w = {-0.14, 0.0, 0.04};
        const Vec3d v_w = {31.05, 0.40, 7.74};  // ~32.0 m/s, VLA ~14.0 deg
        const std::vector<ScheduledPulse> piv_pulses = {
            {0,    0.0, 20.0, true, 0},  // F0: P0
            {1, 1800.0, 20.0, true, 0},  // F0: P1
            {2, 2050.0, 20.0, true, 1},  // F1: P2 (only 250 us = 8.0 mm from P1!)
            {3, 3850.0, 20.0, true, 1},  // F1: P3
            {4, 5650.0, 20.0, true, 1},  // F1: P4
        };

        std::vector<Vec3d> wpts;
        std::vector<BallDetection2D> det0, det1;
        for (const auto& p : piv_pulses) {
            const double t = (p.NominalMidpointUs() - piv_pulses[0].NominalMidpointUs()) * 1e-6;
            const Vec3d pw = {
                p0_w[0] + v_w[0] * t,
                p0_w[1] + v_w[1] * t,
                p0_w[2] + v_w[2] * t - 0.5 * 9.80665 * t * t,
            };
            wpts.push_back(pw);
            det0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, p.frame_index));
            det1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, p.frame_index));
        }

        // Verify P1 and P2 really ARE ~8 mm (0.19 D) apart and spatially overlap > 75% in 2D!
        const double dist_p1_p2_mm = VecNorm({wpts[2][0] - wpts[1][0], wpts[2][1] - wpts[1][1], wpts[2][2] - wpts[1][2]}) * 1000.0;
        CHECK(dist_p1_p2_mm >= 7.5 && dist_p1_p2_mm <= 8.5,
              "PIV P1->P2 physical separation must be ~8.0 mm (got " + std::to_string(dist_p1_p2_mm) + ")");
        const double px_dist_0 = std::hypot(det0[2].cx_px - det0[1].cx_px, det0[2].cy_px - det0[1].cy_px);
        CHECK(px_dist_0 < 0.35 * (det0[1].radius_px + det0[2].radius_px),
              "P1 (F0) and P2 (F1) must strongly overlap in 2D pixel space (~0.19 D)");

        // Add a stray detection on BG frame F2 and verify ProcessJoinedShotBundle ignores it,
        // AND add a cross-frame distractor (F0 in cam0, F1 in cam1 at same 3D point) to prove zero cross-frame stereo ghosts!
        const Vec3d ghost_w = {0.20, 0.05, 0.18};
        det0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, ghost_w, 0));  // only in F0 cam0
        det1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, ghost_w, 1));        // only in F1 cam1
        det0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, {0.10, 0.0, 0.10}, 2));  // stray BG F2
        det1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, {0.10, 0.0, 0.10}, 2));          // stray BG F2

        // Build synthetic 3-frame RawFrames with bright static ambient (0.25x on F0, 1.0x on F1 and BG F2)
        constexpr uint32_t kW = 64u, kH = 48u;
        constexpr uint16_t kPed = 200u;
        constexpr uint32_t kGain = 4u;
        auto make_synth_frame = [&](CameraRole role, uint32_t seq, int64_t ts_ns,
                                    uint16_t ambient_adu, uint16_t ball_adu) -> RawFrame {
            std::vector<uint16_t> img12(static_cast<size_t>(kW) * kH, static_cast<uint16_t>(kPed + ambient_adu));
            // Give the production p25 estimator a dark reference, rather than
            // overwriting its result with a pedestal the CLI cannot reproduce.
            std::fill(img12.begin() + 32u * kW, img12.end(), kPed);
            if (ball_adu > 0u) {
                for (uint32_t y = 16; y < 32; ++y) {
                    for (uint32_t x = 24; x < 40; ++x) {
                        img12[static_cast<size_t>(y) * kW + x] =
                            static_cast<uint16_t>(std::min<uint32_t>(4095u, kPed + ambient_adu + ball_adu));
                    }
                }
            }
            const auto tight = pack_y12p(img12, kW, kH);
            std::vector<uint8_t> grey8;
            int ped_out = -1;
            CHECK(V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                      tight.data(), kW, kH, (kW * 3u) / 2u, kGain, grey8, &ped_out) && ped_out == kPed,
                  "Synthetic RAW12 must unpack with the same pedestal as live capture");
            RawFrame f{};
            f.role = role;
            f.width = kW;
            f.height = kH;
            f.bytes_per_line = kW;
            f.bytes_used = static_cast<uint32_t>(grey8.size());
            f.format = CapturePixelFormat::kGrey8;
            f.bit_depth = 12;
            f.is_linear = true;
            f.pedestal12 = ped_out;
            f.digital_gain = kGain;
            f.sequence = seq;
            f.timestamp_monotonic_ns = ts_ns;
            f.valid = true;
            f.data = std::move(grey8);
            f.raw12_tight = tight;
            return f;
        };

        JoinedShotBundle piv_bundle{};
        piv_bundle.outcome = JoinOutcome::kJoinedClean;
        piv_bundle.generation = 7;
        piv_bundle.event_key = "s180:q1:g7";
        piv_bundle.trigger_kind = TriggerKind::kDetected;
        piv_bundle.strobe_mode = StrobeMode::kLive;
        piv_bundle.publish_eligible = true;
        piv_bundle.report = MakeCleanReport(0x180u, 1u, StrobeMode::kLive, TriggerKind::kDetected);
        piv_bundle.report->frame_count = 3;
        piv_bundle.report->strobe_frames = 2;
        piv_bundle.report->frame_flags = kShotFrameFlagHasBg | kShotFrameFlagPivStraddle;
        piv_bundle.report->frame_gap_us = 230;
        piv_bundle.report->frame_period_us = 11494;
        piv_bundle.report->hold0_us = 2500;
        piv_bundle.report->hold_rest_us = 10000;  // scale_0 = 0.25, scale_1 = 1.0
        piv_bundle.report->bg_frame_index = static_cast<uint8_t>(2u);
        piv_bundle.report->scheduled_pulses = piv_pulses;

        // Ambient: 200 ADU on F0 (0.25x), 800 ADU on F1 (1.0x), 800 ADU on BG F2 (1.0x); strobe ball = 600 ADU
        piv_bundle.cam0_frames = {
            make_synth_frame(CameraRole::kCam0, 10, 1000000000LL, 200, 600),
            make_synth_frame(CameraRole::kCam0, 11, 1011500000LL, 800, 600),
            make_synth_frame(CameraRole::kCam0, 12, 1023000000LL, 800,   0),
        };
        piv_bundle.cam1_frames = {
            make_synth_frame(CameraRole::kCam1, 20, 1000000000LL, 200, 600),
            make_synth_frame(CameraRole::kCam1, 21, 1011500000LL, 800, 600),
            make_synth_frame(CameraRole::kCam1, 22, 1023000000LL, 800,   0),
        };
        piv_bundle.cam0_frame = piv_bundle.cam0_frames[0];
        piv_bundle.cam1_frame = piv_bundle.cam1_frames[0];

        // Verify strobe frame selection NEVER includes BG frame F2!
        const auto sframes = GetStrobeFrameIndices(piv_bundle);
        CHECK((sframes == std::vector<uint8_t>{0u, 1u}),
              "GetStrobeFrameIndices must return {0, 1} and NEVER include BG frame 2");

        // Verify exposure-scaled BG subtraction cancels ambient on F0 (0.25x) and F1 (1.0x),
        // preserves raw bundle bit-identically, and hold0==0 -> scale_0==0.0!
        CHECK_NEAR(ComputeBgSubtractionScale(0, 2500, 10000), 0.25, 1e-9, "F0 scale must be 0.25");
        CHECK_NEAR(ComputeBgSubtractionScale(1, 2500, 10000), 1.0, 1e-9, "F1 scale must be 1.0");
        CHECK_NEAR(ComputeBgSubtractionScale(0, 0, 10000), 0.0, 1e-9, "hold0=0 must default F0 scale to 0.0");
        CHECK_NEAR(ComputeBgSubtractionScale(1, 0, 10000), 1.0, 1e-9, "hold0=0 must keep F1 scale at 1.0");

        // SW v1.87.1: ComputeBgSubtractionScaleRaw supports outdoor hold0_us > hold_rest_us (capped at 25.0)
        // while preserving ComputeBgSubtractionScale [0, 1] clamp for v4_ball_refiner callers.
        CHECK_NEAR(ComputeBgSubtractionScaleRaw(0, 1500, 120), 12.5, 1e-9, "F0 raw scale must be 12.5");
        CHECK_NEAR(ComputeBgSubtractionScaleRaw(0, 5000, 100), 25.0, 1e-9, "F0 raw scale must cap at 25.0");
        CHECK_NEAR(ComputeBgSubtractionScaleRaw(1, 1500, 120), 1.0, 1e-9, "F1 raw scale must stay 1.0");
        CHECK_NEAR(ComputeBgSubtractionScaleRaw(2, 5000, 100), 1.0, 1e-9, "F2 raw scale must stay 1.0");
        CHECK_NEAR(ComputeBgSubtractionScaleRaw(0, 0, 120), 0.0, 1e-9, "hold0=0 raw scale must be 0.0");
        CHECK_NEAR(ComputeBgSubtractionScaleRaw(0, 1500, 0), 0.0, 1e-9, "hold_rest=0 raw scale must be 0.0");
        CHECK_NEAR(ComputeBgSubtractionScale(0, 1500, 120), 1.0, 1e-9, "ComputeBgSubtractionScale must stay clamped at 1.0");
        CHECK_NEAR(ComputeBgSubtractionScale(0, 5000, 100), 1.0, 1e-9, "ComputeBgSubtractionScale must stay clamped at 1.0");

        // SW v1.87.1: BuildBgSubtractedBundle & SubtractBackgroundFrame with sk = 12.5 (hold0=1500, hold_rest=120)
        // cancel uniform outdoor ambient (bg=200 over ped=64 -> f0_bg=1764) while preserving 2000 ADU strobe ball.
        {
            constexpr uint16_t kOutPed = 64u;
            auto make_outdoor_frame = [&](CameraRole role, uint32_t seq, int64_t ts_ns,
                                          uint16_t ambient_adu, uint16_t ball_adu) -> RawFrame {
                std::vector<uint16_t> img12(static_cast<size_t>(kW) * kH, static_cast<uint16_t>(kOutPed + ambient_adu));
                std::fill(img12.begin() + 32u * kW, img12.end(), kOutPed);
                if (ball_adu > 0u) {
                    for (uint32_t y = 16; y < 32; ++y) {
                        for (uint32_t x = 24; x < 40; ++x) {
                            img12[static_cast<size_t>(y) * kW + x] =
                                static_cast<uint16_t>(std::min<uint32_t>(4095u, kOutPed + ambient_adu + ball_adu));
                        }
                    }
                }
                const auto tight = pack_y12p(img12, kW, kH);
                std::vector<uint8_t> grey8;
                int ped_out = -1;
                CHECK(V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                          tight.data(), kW, kH, (kW * 3u) / 2u, kGain, grey8, &ped_out) && ped_out == kOutPed,
                      "Outdoor synthetic RAW12 must unpack with ped=64");
                RawFrame f{};
                f.role = role;
                f.width = kW;
                f.height = kH;
                f.bytes_per_line = kW;
                f.bytes_used = static_cast<uint32_t>(grey8.size());
                f.format = CapturePixelFormat::kGrey8;
                f.bit_depth = 12;
                f.is_linear = true;
                f.pedestal12 = ped_out;
                f.digital_gain = kGain;
                f.sequence = seq;
                f.timestamp_monotonic_ns = ts_ns;
                f.valid = true;
                f.data = std::move(grey8);
                f.raw12_tight = tight;
                return f;
            };

            JoinedShotBundle out_b = piv_bundle;
            out_b.report->hold0_us = 1500u;
            out_b.report->hold_rest_us = 120u;  // sk = 12.5 on f0, 1.0 on f1
            // bg = 200 (136 above ped=64), f0_bg = 64 + 12.5*136 = 1764, f0_ball = 1764 + 2000 = 3764
            out_b.cam0_frames = {
                make_outdoor_frame(CameraRole::kCam0, 30, 2000000000LL, 1700u, 2000u),
                make_outdoor_frame(CameraRole::kCam0, 31, 2011500000LL,  136u, 2000u),
                make_outdoor_frame(CameraRole::kCam0, 32, 2023000000LL,  136u,    0u),
            };
            out_b.cam1_frames = {
                make_outdoor_frame(CameraRole::kCam1, 40, 2000000000LL, 1700u, 2000u),
                make_outdoor_frame(CameraRole::kCam1, 41, 2011500000LL,  136u, 2000u),
                make_outdoor_frame(CameraRole::kCam1, 42, 2023000000LL,  136u,    0u),
            };
            out_b.cam0_frame = out_b.cam0_frames[0];
            out_b.cam1_frame = out_b.cam1_frames[0];

            const auto orig_out_f0_raw12 = out_b.cam0_frames[0].raw12_tight;
            const JoinedShotBundle out_clean = BuildBgSubtractedBundle(out_b, true);
            CHECK(out_b.cam0_frames[0].raw12_tight == orig_out_f0_raw12,
                  "BuildBgSubtractedBundle (sk=12.5) must never mutate raw frames");
            CHECK(SampleRaw12Pixel(out_clean.cam0_frames[0], 4, 4) == kOutPed &&
                  SampleRaw12Pixel(out_clean.cam0_frames[0], 32, 24) == kOutPed + 2000u &&
                  out_clean.cam0_frames[0].data[4u * kW + 4u] == 0u,
                  "sk=12.5 BuildBgSubtractedBundle must cancel outdoor ambient on f0 and preserve 2000 ADU ball");
            CHECK(SampleRaw12Pixel(out_clean.cam0_frames[1], 4, 4) == kOutPed &&
                  SampleRaw12Pixel(out_clean.cam0_frames[1], 32, 24) == kOutPed + 2000u,
                  "sk=12.5 BuildBgSubtractedBundle must preserve 1:1 subtraction on f1");

            // GREY8-only SubtractBackgroundFrame with sk > 1.0 (and cap at 25.0)
            RawFrame g_f0 = out_b.cam0_frames[0];
            RawFrame g_bg = out_b.cam0_frames[2];
            g_f0.raw12_tight.clear();
            g_bg.raw12_tight.clear();
            g_f0.data[24u * kW + 32u] = 200u;
            g_bg.data[24u * kW + 32u] = 10u;
            const RawFrame g_sub_125 = SubtractBackgroundFrame(g_f0, g_bg, 12.5);
            CHECK(g_sub_125.data[24u * kW + 32u] == 75u,
                  "Grey8 SubtractBackgroundFrame must support sk=12.5 (200 - 125 = 75)");
            g_f0.data[24u * kW + 32u] = 255u;
            g_bg.data[24u * kW + 32u] = 10u;
            const RawFrame g_sub_cap = SubtractBackgroundFrame(g_f0, g_bg, 40.0);
            CHECK(g_sub_cap.data[24u * kW + 32u] == 5u,
                  "Grey8 SubtractBackgroundFrame must cap scale at 25.0 (255 - 250 = 5)");
        }

        const auto orig_f0_grey = piv_bundle.cam0_frames[0].data;
        const auto orig_f1_raw12 = piv_bundle.cam0_frames[1].raw12_tight;
        const JoinedShotBundle clean_bundle = BuildBgSubtractedBundle(piv_bundle, true);
        CHECK(piv_bundle.cam0_frames[0].data == orig_f0_grey &&
              piv_bundle.cam0_frames[1].raw12_tight == orig_f1_raw12,
              "BuildBgSubtractedBundle must NEVER mutate raw JoinedShotBundle frames");

        // Check static ambient pixel (x=4, y=4) and strobe ball pixel (x=32, y=24) in RAW12 & grey8!
        const uint16_t f0_amb_clean = SampleRaw12Pixel(clean_bundle.cam0_frames[0], 4, 4);
        const uint16_t f0_ball_clean = SampleRaw12Pixel(clean_bundle.cam0_frames[0], 32, 24);
        const uint16_t f1_amb_clean = SampleRaw12Pixel(clean_bundle.cam0_frames[1], 4, 4);
        const uint16_t f1_ball_clean = SampleRaw12Pixel(clean_bundle.cam0_frames[1], 32, 24);
        CHECK(f0_amb_clean == kPed && f0_ball_clean == kPed + 600u &&
              f1_amb_clean == kPed && f1_ball_clean == kPed + 600u,
              "Exposure-scaled RAW12 BG subtraction must zero ambient on both F0 (0.25x) and F1 (1.0x) while preserving 600 ADU strobe signal");
        CHECK(clean_bundle.cam0_frames[1].data[4u * kW + 4u] == 0u &&
              clean_bundle.cam0_frames[1].data[24u * kW + 32u] == 150u &&
              clean_bundle.cam0_frames[0].data[24u * kW + 32u] == 150u,
              "Exposure-scaled grey8 BG subtraction must zero bright ambient and preserve strobe ball");
        RawFrame grey_only = piv_bundle.cam0_frames[0];
        grey_only.raw12_tight.clear();
        const auto grey_clean = SubtractBackgroundFrame(grey_only, piv_bundle.cam0_frames[2], 0.25);
        CHECK(grey_clean.data[24u * kW + 32u] == 159u && grey_only.data[24u * kW + 32u] == 212u,
              "Grey-only fallback must subtract 0.25 * 212 DN without mutating the input");

        // Run ProcessJoinedShotBundle on the 3-frame PIV+BG shot and prove:
        //  (a) 5/5 stereo & pulse match (ignoring cross-frame distractor & stray BG detection)
        //  (b) shortest-dt cross-frame PIV pair (P1[F0], P2[F1]) is invoked FIRST in spin callback!
        //  (c) cross-frame PIV pair locks true 3D spin (6200 RPM backspin, -450 RPM sidespin) with 0 overlap penalty!
        const Vec3d true_omega_piv = {0.0, -6200.0 * rpm_to_rad, -450.0 * rpm_to_rad};
        std::vector<std::pair<uint8_t, uint8_t>> pass1_called_frame_pairs;
        auto find_piv_idx = [&](CameraRole role, const BallDetection2D& d) -> size_t {
            const auto& arr = (role == CameraRole::kCam0) ? det0 : det1;
            for (size_t k = 0; k < 5u; ++k) {
                if (arr[k].frame_index == d.frame_index &&
                    std::abs(arr[k].cx_px - d.cx_px) < 1.5 && std::abs(arr[k].cy_px - d.cy_px) < 1.5) {
                    return k;
                }
            }
            return 99u;
        };
        SameCameraSpinPredictFn piv_spin_cb = [&](CameraRole role,
                                                  const BallDetection2D& d1,
                                                  const BallDetection2D& d2,
                                                  const Vec3d&,
                                                  const Vec3d&) -> SpinPredictionOutput {
            if (role == CameraRole::kCam0) {
                pass1_called_frame_pairs.emplace_back(d1.frame_index, d2.frame_index);
            }
            const size_t i = find_piv_idx(role, d1);
            const size_t j = find_piv_idx(role, d2);
            if (i >= 5u || j >= 5u) return {};
            const double dt = (piv_pulses[j].NominalMidpointUs() - piv_pulses[i].NominalMidpointUs()) * 1e-6;
            // Only return high match_score on the cross-frame PIV pair (i=1, j=2) to prove it locks!
            const float score = (i == 1u && j == 2u) ? 0.88f : 0.25f;
            return {true, world_omega_to_R_mid(role, wpts[i], wpts[j], true_omega_piv, dt), score, 0.25f};
        };

        const V2ProcessedShot piv_shot = ProcessJoinedShotBundle(
            piv_bundle, rig, det0, det1, {}, piv_spin_cb);
        const std::pair<uint8_t, uint8_t> expected_first_pair{static_cast<uint8_t>(0u), static_cast<uint8_t>(1u)};
        CHECK(piv_shot.admissible && piv_shot.publish_eligible &&
              piv_shot.matched_stereo_points == 5u &&
              piv_shot.pulse_status == PulseMatchStatus::kMatchedExact &&
              piv_shot.speed_mps.has_value() && std::abs(*piv_shot.speed_mps - 32.0) < 0.2 &&
              !pass1_called_frame_pairs.empty() &&
              pass1_called_frame_pairs[0] == expected_first_pair &&
              piv_shot.validity.spin && piv_shot.spin_source == "PASS1_STEREO_AGREED" &&
              piv_shot.back_spin_rpm.has_value() && std::abs(*piv_shot.back_spin_rpm - 6200) <= 25,
              "3-frame PIV+BG shot with 8 mm (0.19 D) cross-frame pair must match 5/5, call (F0,F1) PIV pair FIRST, and lock 6200 RPM spin");
        CHECK(piv_shot.refined_points.size() == 5u,
              "3-frame PIV+BG shot must populate 5 refined_points with exact detection indices");
        {
            // Put the distractors at different positions on the two cameras. A pulse
            // ordinal or frame-local offset is not an index into the dumped vectors.
            auto perm0 = det0, perm1 = det1;
            std::reverse(perm0.begin(), perm0.end());
            std::rotate(perm1.begin(), perm1.begin() + 2, perm1.end());
            V2ShotPipelineConfig index_cfg{};
            index_cfg.enable_spin = false;
            const auto perm_shot = ProcessJoinedShotBundle(piv_bundle, rig, perm0, perm1, index_cfg);
            CHECK(perm_shot.refined_points.size() == 5u, "Permutation must retain all 5 matches");
            for (size_t k = 0; k < 5u; ++k) {
                const auto& rp = piv_shot.refined_points[k];
                const auto& pr = perm_shot.refined_points[k];
                CHECK(rp.cam0_det_idx == static_cast<int>(k) && rp.cam1_det_idx == static_cast<int>(k) &&
                      pr.cam0_det_idx == static_cast<int>(det0.size() - 1u - k) &&
                      pr.cam1_det_idx == static_cast<int>((k + det1.size() - 2u) % det1.size()) &&
                      pr.frame_idx == det0[k].frame_index,
                      "Stereo point must index the original per-camera detection, including across frames");
            }
        }

        // End-to-end BoardV4SessionController check: BG frame F2 NEVER enters detect_balls,
        // detect_balls & spin receive BG-subtracted frames, and archive_shot receives UNTOUCHED raw frames!
        {
            struct SynthMultiFrameBackend final : public ICameraCaptureBackend {
                CameraOperatingMode mode = CameraOperatingMode::kClosed;
                std::deque<RawFrame> q0, q1;
                uint32_t last_seq0 = 0, last_seq1 = 0;
                bool OpenAndCommission(const PhysicalCameraWitness&, const PhysicalCameraWitness&, std::string&) override { return true; }
                bool EnterSlaveTriggeredMode(std::string&) override { mode = CameraOperatingMode::kSlaveTriggeredRaw8; return true; }
                bool EnterFreeRunningMode(CapturePixelFormat, uint32_t, uint32_t, std::string&) override { mode = CameraOperatingMode::kFreeRunningPreview; return true; }
                bool ResynchronizeToKnownIdle(bool, std::string&) override { q0.clear(); q1.clear(); return true; }
                bool PollAndDequeue(CameraRole role, int, RawFrame& out) override {
                    auto& q = (role == CameraRole::kCam0) ? q0 : q1;
                    if (q.empty()) return false;
                    out = std::move(q.front());
                    q.pop_front();
                    if (role == CameraRole::kCam0) last_seq0 = out.sequence;
                    else last_seq1 = out.sequence;
                    return true;
                }
                bool DrainToIdle(int, uint32_t& s0, uint32_t& s1, std::string&) override { s0 = last_seq0; s1 = last_seq1; return true; }
                CameraOperatingMode GetMode() const override { return mode; }
                void Close() override { mode = CameraOperatingMode::kClosed; }
            };

            SynthMultiFrameBackend sbe;
            // Readiness probe frames for Start()
            sbe.q0.push_back(make_synth_frame(CameraRole::kCam0, 1, 500000000LL, 0, 0));
            sbe.q1.push_back(make_synth_frame(CameraRole::kCam1, 1, 500000000LL, 0, 0));

            FakeBoardClient sboard;
            sboard.fw_version_str = "1.80";
            sboard.live_attested = true;
            sboard.arm_ack_ns = 900000000LL;
            sboard.on_arm = [&](bool, uint32_t) {
                for (const auto& f : piv_bundle.cam0_frames) sbe.q0.push_back(f);
                for (const auto& f : piv_bundle.cam1_frames) sbe.q1.push_back(f);
                auto r = *piv_bundle.report;
                r.mcu_session = sboard.ticket_session;
                r.shot_seq = 55u;
                sboard.reports.push_back(r);
            };

            int detect_calls = 0;
            bool saw_bg_seq_in_detect = false;
            bool saw_bg_sub_zero_amb_in_detect = false;
            bool saw_clean_spin_bundle = false;
            bool saw_raw_unmutated_archive = false;

            BoardV4SessionConfig scfg{};
            scfg.mode = SessionMode::kLive;
            scfg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
            scfg.pipeline_cfg.enable_bg_subtraction = true;

            BoardV4SessionHooks shooks{};
            shooks.detect_balls = [&](CameraRole role, const RawFrame& f) -> std::vector<BallDetection2D> {
                ++detect_calls;
                if (f.sequence == 12u || f.sequence == 22u) saw_bg_seq_in_detect = true;
                if (f.sequence == 11u && SampleRaw12Pixel(f, 4, 4) == kPed &&
                    SampleRaw12Pixel(f, 32, 24) == kPed + 600u) {
                    saw_bg_sub_zero_amb_in_detect = true;
                }
                std::vector<BallDetection2D> out_d;
                const uint8_t fi = (f.sequence == 10u || f.sequence == 20u) ? 0u : 1u;
                const auto& src = (role == CameraRole::kCam0) ? det0 : det1;
                for (size_t k = 0; k < 5u; ++k) {
                    if (src[k].frame_index == fi) out_d.push_back(src[k]);
                }
                return out_d;
            };
            shooks.spin_predict_on_bundle = [&](const JoinedShotBundle& wb, CameraRole role,
                                                const BallDetection2D& d1, const BallDetection2D& d2,
                                                const Vec3d& v1, const Vec3d& v2) -> SpinPredictionOutput {
                const RawFrame* wf1 = wb.GetCamFrame(role, d1.frame_index);
                const RawFrame* wf2 = wb.GetCamFrame(role, d2.frame_index);
                if (wf1 && wf2 && SampleRaw12Pixel(*wf1, 4, 4) == kPed && SampleRaw12Pixel(*wf2, 4, 4) == kPed) {
                    saw_clean_spin_bundle = true;
                }
                return piv_spin_cb(role, d1, d2, v1, v2);
            };
            shooks.archive_shot = [&](const JoinedShotBundle& rb, const std::vector<BallDetection2D>&,
                                      const std::vector<BallDetection2D>&, const V2ProcessedShot&,
                                      const std::string&) {
                if (rb.cam0_frames.size() == 3u &&
                    SampleRaw12Pixel(rb.cam0_frames[0], 4, 4) == kPed + 200u &&
                    SampleRaw12Pixel(rb.cam0_frames[1], 4, 4) == kPed + 800u &&
                    SampleRaw12Pixel(rb.cam0_frames[2], 4, 4) == kPed + 800u) {
                    saw_raw_unmutated_archive = true;
                }
            };

            BoardV4SessionController sctrl(sbe, sboard, rig, scfg, std::move(shooks));
            std::string serr;
            CHECK(sctrl.Start(serr), serr);
            const auto step = sctrl.StepOnce();
            CHECK(step.shot_processed && step.processed_shot.has_value() &&
                  step.processed_shot->matched_stereo_points == 5u &&
                  step.processed_shot->validity.spin &&
                  detect_calls == 4 && !saw_bg_seq_in_detect &&
                  saw_bg_sub_zero_amb_in_detect && saw_clean_spin_bundle && saw_raw_unmutated_archive,
                  "SessionController must skip BG frame in detect_balls (4 calls = 2 cams x 2 strobe frames), feed BG-subtracted frames to detect+spin, and archive raw untouched frames");
            sctrl.Stop();
        }

        // --- Part 3: Backward-compatible archive write -> reload round-trip (3-frame PIV+BG AND 1-frame) ---
        const std::filesystem::path tmp_root =
            std::filesystem::temp_directory_path() / "pitrac_v4_multiframe_archive_test";
        std::error_code rm_ec;
        std::filesystem::remove_all(tmp_root, rm_ec);

        DatasetArchiveMetadata arch_meta{};
        arch_meta.tag = "mf_piv";
        arch_meta.captured_utc = "2026-12-17T21:00:00Z";
        arch_meta.shot_analogue_gain = kGain;
        arch_meta.flight_dir_horiz_world = Vec3d{1.0, 0.0, 0.0};
        arch_meta.beam_duty_pct = 25;
        arch_meta.enable_c4 = true;
        arch_meta.input_source = "raw12";
        arch_meta.ready_gate = ReadyGateModeName(ReadyGateMode::kP6Required);
        arch_meta.require_ready_ball = true;

        std::string shot_dir_3, arch_err;
        CHECK(ArchiveJoinedShotBundle(tmp_root.string(), piv_bundle, det0, det1, piv_shot, arch_meta, shot_dir_3, arch_err),
              "ArchiveJoinedShotBundle 3-frame failed: " + arch_err);
        const std::filesystem::path sd3(shot_dir_3);
        for (const char* fname : {
                 "cam0.raw12", "cam1.raw12", "cam0_grey8.pgm", "cam1_grey8.pgm",
                 "cam0_f1.raw12", "cam1_f1.raw12", "cam0_f1_grey8.pgm", "cam1_f1_grey8.pgm",
                 "cam0_f2.raw12", "cam1_f2.raw12", "cam0_f2_grey8.pgm", "cam1_f2_grey8.pgm",
                 "meta.json"}) {
            CHECK(std::filesystem::exists(sd3 / fname),
                  std::string("Missing 3-frame compat archive file: ") + fname);
        }

        // Reload 3-frame meta.json & verify full round-trip + ResolveReplayInputs (--use-raw12 & --no-bg-sub)
        std::ifstream ifs3(sd3 / "meta.json", std::ios::binary);
        const std::string meta3_str((std::istreambuf_iterator<char>(ifs3)), std::istreambuf_iterator<char>());
        ReplayShotMetadata rmeta3{};
        CHECK(ParseDatasetShotMetaJson(meta3_str, rmeta3, arch_err), "ParseDatasetShotMetaJson 3-frame failed: " + arch_err);
        CHECK(rmeta3.bundle.report.has_value() &&
              rmeta3.bundle.report->frame_count == 3u &&
              rmeta3.bundle.report->strobe_frames == 2u &&
              rmeta3.bundle.report->bg_frame_index == 2u &&
              rmeta3.bundle.report->hold0_us == 2500u &&
              rmeta3.bundle.report->hold_rest_us == 10000u &&
              rmeta3.frames.size() == 3u &&
              rmeta3.frames[0].cam0_raw12_file == "cam0.raw12" &&
              rmeta3.frames[1].cam0_raw12_file == "cam0_f1.raw12" &&
              rmeta3.frames[2].cam1_grey8_file == "cam1_f2_grey8.pgm" &&
              rmeta3.bundle.report->scheduled_pulses[2].frame_index == 1u &&
              rmeta3.cam0_detections.size() == det0.size() &&
              rmeta3.cam0_detections[2].frame_index == 1u,
              "3-frame meta.json round-trip must preserve shot_frames, compat filenames, and pulse/det frame_index");

        ReplayOverrideOptions ov3{};
        ov3.use_raw12 = true;
        ov3.enable_bg_sub_override = false;
        ReplayResolvedInputs res3{};
        CHECK(ResolveReplayInputs(shot_dir_3, rmeta3, ov3, res3, arch_err) &&
              res3.input_source == "raw12" && !res3.enable_bg_subtraction,
              "ResolveReplayInputs must resolve 3-frame raw12 and --no-bg-sub: " + arch_err);

        // Check actual archived bytes through the CLI's unpack + parity path, not only filenames.
        for (const auto& entry : rmeta3.frames) {
            std::ifstream raw(sd3 / entry.cam0_raw12_file, std::ios::binary);
            std::ifstream pgm(sd3 / entry.cam0_grey8_file, std::ios::binary);
            const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(raw)), std::istreambuf_iterator<char>());
            const auto& original = piv_bundle.cam0_frames[entry.frame_index];
            CHECK(bytes == original.raw12_tight, "RAW12 archive content must be the uncleaned frame");
            RawFrame unpacked = original;
            CHECK(V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                      bytes.data(), entry.cam0_width, entry.cam0_height, kW * 3u / 2u,
                      entry.cam0_digital_gain, unpacked.data, &unpacked.pedestal12),
                  "RAW12 replay unpack failed");
            RawFrame grey = original;
            std::string magic;
            unsigned max_dn = 0;
            pgm >> magic >> grey.width >> grey.height >> max_dn;
            CHECK(magic == "P5" && max_dn == 255u && pgm.get() == '\n', "Invalid archive PGM header");
            grey.data.assign(std::istreambuf_iterator<char>(pgm), std::istreambuf_iterator<char>());
            CHECK(ReplayRaw12MatchesGrey8(unpacked, grey, entry.cam0_pedestal12),
                  "Replay would reject archived grey8/RAW12 parity");
        }
        auto incomplete = rmeta3;
        incomplete.frames.pop_back();
        CHECK(!ResolveReplayInputs(shot_dir_3, incomplete, ov3, res3, arch_err),
              "Missing BG entry cannot silently disable subtraction, even with --use-raw12");
        incomplete = rmeta3;
        incomplete.frames[1].cam1_present = false;
        CHECK(!ResolveReplayInputs(shot_dir_3, incomplete, {}, res3, arch_err),
              "Missing camera in a clean movie cannot silently change the measurement");

        auto altered_meta = [&](const std::string& field, const std::string& replacement) {
            std::string text = meta3_str;
            text.replace(text.find(field), field.size(), replacement);
            return text;
        };
        ReplayShotMetadata parsed{};
        CHECK(!ParseDatasetShotMetaJson(altered_meta("\"bg_frame_index\":2", "\"bg_frame_index\":1"),
                                        parsed, arch_err), "Replay must reject a pulse on the BG frame");
        CHECK(!ParseDatasetShotMetaJson(altered_meta("\"frame_index\":0", "\"missing\":0"), parsed, arch_err),
              "Multi-frame replay requires an explicit frame_index on every pulse");
        CHECK(!ParseDatasetShotMetaJson(altered_meta("\"hold0_us\":2500", "\"hold0_us\":4294967296"),
                                        parsed, arch_err), "Exposure overflow cannot silently disable F0 subtraction");
        CHECK(ParseDatasetShotMetaJson(altered_meta("\"pipeline_config\":null",
                  "\"pipeline_config\":{\"enable_bg_subtraction\":false}"), parsed, arch_err) &&
              ResolveReplayInputs(shot_dir_3, parsed, {}, res3, arch_err) && !res3.enable_bg_subtraction,
              "Replay must restore the archived live BG setting by default");
        ReplayOverrideOptions force_bg{};
        force_bg.enable_bg_sub_override = true;
        CHECK(ResolveReplayInputs(shot_dir_3, parsed, force_bg, res3, arch_err) && res3.enable_bg_subtraction,
              "--bg-sub must override disabled live subtraction");
        auto timing = piv_pulses;
        for (auto& p : timing) p.frame_index = 0;
        timing[2].t_start_us += 1.0;
        CHECK(OverrideReplayPulseTiming(*parsed.bundle.report, timing, arch_err) &&
              parsed.bundle.report->scheduled_pulses[2].frame_index == 1u &&
              !parsed.bundle.report->scheduled_pulses[2].current_verified,
              "A timing override must preserve frame identity without fabricating verification");
        timing.pop_back();
        CHECK(!OverrideReplayPulseTiming(*parsed.bundle.report, timing, arch_err),
              "Reject pulse count overrides without a corresponding frame map");

        // Removing cam0_f2.raw12 MUST fail closed under --use-raw12!
        std::filesystem::remove(sd3 / "cam0_f2.raw12", rm_ec);
        CHECK(!ResolveReplayInputs(shot_dir_3, rmeta3, ov3, res3, arch_err),
              "Missing frame-2 .raw12 must fail closed under --use-raw12");

        // 1-frame compat archive: ONLY cam0.* / cam1.* written (ZERO _f1 files!)
        JoinedShotBundle one_bundle = piv_bundle;
        one_bundle.event_key = "s180:q2:g8";
        one_bundle.cam0_frames = {piv_bundle.cam0_frames[0]};
        one_bundle.cam1_frames = {piv_bundle.cam1_frames[0]};
        one_bundle.cam0_frame = one_bundle.cam0_frames[0];
        one_bundle.cam1_frame = one_bundle.cam1_frames[0];
        one_bundle.report->frame_count = 1;
        one_bundle.report->strobe_frames = 1;
        one_bundle.report->frame_flags = 0;
        one_bundle.report->bg_frame_index.reset();
        one_bundle.report->scheduled_pulses = {{0, 0.0, 20.0, true, 0}, {1, 2000.0, 20.0, true, 0}};

        std::string shot_dir_1;
        CHECK(ArchiveJoinedShotBundle(tmp_root.string(), one_bundle, {}, {}, piv_shot, arch_meta, shot_dir_1, arch_err),
              "ArchiveJoinedShotBundle 1-frame failed: " + arch_err);
        const std::filesystem::path sd1(shot_dir_1);
        CHECK(std::filesystem::exists(sd1 / "cam0.raw12") &&
              std::filesystem::exists(sd1 / "cam1_grey8.pgm") &&
              !std::filesystem::exists(sd1 / "cam0_f1.raw12") &&
              !std::filesystem::exists(sd1 / "cam0_f1_grey8.pgm"),
              "1-frame archive must write ONLY cam0.*/cam1.* with zero _f1 files");
        std::ifstream ifs1(sd1 / "meta.json", std::ios::binary);
        const std::string meta1_str((std::istreambuf_iterator<char>(ifs1)), std::istreambuf_iterator<char>());
        ReplayShotMetadata rmeta1{};
        CHECK(ParseDatasetShotMetaJson(meta1_str, rmeta1, arch_err) &&
              rmeta1.frames.size() == 1u && rmeta1.bundle.report->frame_count == 1u &&
              !rmeta1.bundle.report->bg_frame_index.has_value(),
              "1-frame archive round-trip must reload cleanly as 1-frame");

        std::string legacy = meta1_str;
        const size_t start = legacy.find(",\"shot_frames\":");
        legacy.erase(start, legacy.find(",\"detections\":", start) - start);
        const std::string frame_zero = ",\"frame_index\":0";
        for (size_t pos = legacy.find(frame_zero); pos != std::string::npos; pos = legacy.find(frame_zero)) {
            legacy.erase(pos, frame_zero.size());
        }
        ReplayShotMetadata legacy_meta{};
        CHECK(ParseDatasetShotMetaJson(legacy, legacy_meta, arch_err) &&
              ResolveReplayInputs(shot_dir_1, legacy_meta, ov3, res3, arch_err) &&
              legacy_meta.frames.size() == 1u &&
              legacy_meta.frames[0].cam0_raw12_file == rmeta1.frames[0].cam0_raw12_file &&
              legacy_meta.frames[0].cam1_grey8_file == rmeta1.frames[0].cam1_grey8_file &&
              legacy_meta.frames[0].cam1_pedestal12 == rmeta1.frames[0].cam1_pedestal12 &&
              legacy_meta.bundle.report && legacy_meta.bundle.report->scheduled_pulses.size() == 2u &&
              legacy_meta.bundle.report->scheduled_pulses[1].frame_index == 0u,
              "Pre-1.80 archives without shot_frames or pulse indices must retain Frame 0 inputs");

        std::filesystem::remove_all(tmp_root, rm_ec);
    }

    // --- Part 2: 7-frame 87 fps putt movie (6 single-ball strobe frames + 1 BG) ---
    {
        // Flat rolling putt at 2.8 m/s across 6 single-ball frames + 1 BG (F6):
        // (P0[F0], P1[F1]) straddles the F0->F1 boundary at dt = 2.5 ms (< 3.512 ms unaliased,
        // 7.0 mm apart with ZERO cross-frame overlap!), followed by 87 fps (11.494 ms) P2..P5.
        const Vec3d p0_putt = {-0.15, 0.0, 0.021335};
        const Vec3d v_putt = {2.80, -0.05, 0.0};
        const double putt_t_us[6] = {0.0, 2500.0, 13994.0, 25488.0, 36982.0, 48476.0};
        std::vector<ScheduledPulse> putt_pulses;
        std::vector<Vec3d> wpts;
        std::vector<BallDetection2D> det0, det1;
        for (uint8_t f = 0; f < 6u; ++f) {
            const double t_us = putt_t_us[f];
            putt_pulses.push_back(ScheduledPulse{f, t_us, 40.0, t_us + 40.0 <= kAdcWatchWindowV175Us, f});
            const double t_s = t_us * 1e-6;
            const Vec3d pw = {p0_putt[0] + v_putt[0] * t_s, p0_putt[1] + v_putt[1] * t_s, p0_putt[2]};
            wpts.push_back(pw);
            det0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
            det1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
        }

        JoinedShotBundle putt_bundle{};
        putt_bundle.outcome = JoinOutcome::kJoinedClean;
        putt_bundle.generation = 9;
        putt_bundle.event_key = "s180:q3:g9";
        putt_bundle.trigger_kind = TriggerKind::kDetected;
        putt_bundle.strobe_mode = StrobeMode::kLive;
        putt_bundle.publish_eligible = true;
        putt_bundle.report = MakeCleanReport(0x180u, 3u, StrobeMode::kLive, TriggerKind::kDetected);
        putt_bundle.report->frame_count = 7;
        putt_bundle.report->strobe_frames = 6;
        putt_bundle.report->frame_flags = kShotFrameFlagHasBg | kShotFrameFlagMovieMode;
        putt_bundle.report->frame_period_us = 11494;
        putt_bundle.report->bg_frame_index = static_cast<uint8_t>(6u);
        putt_bundle.report->scheduled_pulses = putt_pulses;

        // Forward roll on a 2.8 m/s putt: omega = v / R = 131.2 rad/s ~ 1253 RPM topspin (backspin = -1253 RPM).
        const Vec3d roll_omega = {0.0, +1253.0 * rpm_to_rad, 0.0};
        std::vector<std::pair<uint8_t, uint8_t>> putt_spin_order;
        SameCameraSpinPredictFn putt_p1 = [&](CameraRole role, const BallDetection2D& d1, const BallDetection2D& d2,
                                              const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            if (role == CameraRole::kCam0) putt_spin_order.emplace_back(d1.frame_index, d2.frame_index);
            const uint8_t i = d1.frame_index;
            const uint8_t j = d2.frame_index;
            const double dt = (putt_pulses[j].NominalMidpointUs() - putt_pulses[i].NominalMidpointUs()) * 1e-6;
            return {true, world_omega_to_R_mid(role, wpts[i], wpts[j], roll_omega, dt), 0.78f, 0.25f};
        };

        const V2ProcessedShot putt_shot = ProcessJoinedShotBundle(
            putt_bundle, rig, det0, det1, {}, putt_p1);
        const std::pair<uint8_t, uint8_t> want_p0_p1{static_cast<uint8_t>(0u), static_cast<uint8_t>(1u)};
        CHECK(putt_shot.admissible &&
              putt_shot.publish_eligible &&
              putt_shot.matched_stereo_points == 6u &&
              putt_shot.pulse_status == PulseMatchStatus::kMatchedExact &&
              putt_shot.trajectory_model == TrajectoryModel::kMatRolling &&
              putt_shot.validity.vla && putt_shot.vla_deg.has_value() && *putt_shot.vla_deg == 0.0 &&
              putt_shot.reason == "MAT_ROLLING_PUTT_SOLVED" &&
              putt_shot.speed_mps.has_value() && std::abs(*putt_shot.speed_mps - 2.80) < 0.05 &&
              !putt_spin_order.empty() && putt_spin_order[0] == want_p0_p1 &&
              putt_shot.validity.spin && putt_shot.spin_source == "PASS1_STEREO_AGREED" &&
              putt_shot.back_spin_rpm.has_value() && std::abs(*putt_shot.back_spin_rpm - (-1253)) <= 30,
              "7-frame 87 fps putt movie must lock 6/6 trajectory at 2.8 m/s, publish vla=0.0, and lock (P0, P1) ~-1253 RPM forward roll spin");

        // FW movie: first two rises at 0/3000 us, then 100 us after each
        // 11500 us frame opens (hold0=50 us, gap=100 us). Both the default
        // 12-frame plan and a full 16-frame plan end in one background frame.
        for (const int count : {12, 16}) {
            std::vector<PulseMatchObservation> obs;
            putt_bundle.report->scheduled_pulses.clear();
            putt_bundle.report->frame_count = static_cast<uint8_t>(count);
            putt_bundle.report->strobe_frames = static_cast<uint8_t>(count - 1);
            putt_bundle.report->bg_frame_index = static_cast<uint8_t>(count - 1);
            putt_bundle.report->frame_period_us = 11500;
            det0.clear();
            det1.clear();
            for (int k = 0; k < count - 1; ++k) {
                const auto fi = static_cast<uint8_t>(k);
                const double rise = k == 0 ? 0.0 : (k == 1 ? 3000.0 : 250.0 + (k - 1) * 11500.0);
                const Vec3d pw = {-0.15 + 2.0 * rise * 1e-6, 0.0, 0.021335};
                putt_bundle.report->scheduled_pulses.push_back({fi, rise, 25.0, rise + 25.0 <= 28000.0, fi});
                obs.push_back({pw, fi});
                det0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, fi));
                det1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, fi));
            }
            const auto& pulses = putt_bundle.report->scheduled_pulses;
            const auto roll = MatchPulsesPhysical3D(obs, pulses);
            CHECK(roll.kinematics_valid && roll.status == PulseMatchStatus::kMatchedExact &&
                  roll.trajectory_model == TrajectoryModel::kMatRolling && !roll.vla_supported &&
                  roll.z_rms_ballistic_mm > 4.0 && roll.rms_residual_mm < 1e-6 &&
                  std::abs(roll.p0_m[2] - 0.021335) < 1e-9,
                  std::to_string(count) + "-frame flat putt: " + roll.reason +
                  " RMS (mm)=" + std::to_string(roll.rms_residual_mm));
            for (const bool stereo : {true, false}) {
                const auto result = ProcessJoinedShotBundle(
                    putt_bundle, rig, det0, stereo ? det1 : std::vector<BallDetection2D>{}, {}, {});
                CHECK(result.admissible &&
                      result.trajectory_model == TrajectoryModel::kMatRolling &&
                      result.publish_eligible == stereo &&
                      result.validity.vla == stereo &&
                      (stereo ? (result.vla_deg.has_value() && *result.vla_deg == 0.0 &&
                                 result.reason == "MAT_ROLLING_PUTT_SOLVED")
                              : !result.vla_deg.has_value()) &&
                      result.validity.hla == stereo && result.validity.speed && result.speed_mps &&
                      std::abs(*result.speed_mps - 2.0) < 1e-6,
                      "Movie roll must publish stereo vla=0.0 and withhold monocular VLA: " + result.reason);
            }
            obs[5].world_m[0] += 0.025;
            CHECK(!MatchPulsesPhysical3D(obs, pulses).kinematics_valid,
                  "A flat Z fit must not bypass the 4 mm 3D residual gate");
            obs[5].world_m[0] -= 0.025;
            for (size_t k = 0; k < obs.size(); ++k) {
                const double t = pulses[k].t_start_us * 1e-6;
                obs[k].world_m[2] += 0.85 * t - 0.5 * 9.80665 * t * t;
            }
            const auto flight = MatchPulsesPhysical3D(obs, pulses);
            CHECK(flight.kinematics_valid && flight.trajectory_model == TrajectoryModel::kAirborneBallistic &&
                  flight.vla_supported && std::abs(flight.velocity_mps[2] - 0.85) < 1e-6,
                  "A real parabolic movie must retain its airborne solution");
            for (auto& ob : obs) ob.world_m = {0.0, 0.0, 0.021335};
            CHECK(!MatchPulsesPhysical3D(obs, pulses).kinematics_valid,
                  "The discarded airborne fit cannot supply motion to a stationary ball");
        }
    }

    // --- Part 4: Stage-D Tier-2 G1 regression test (q29: 72.4 mph, VLA 3.8 deg) ---
    {
        const std::vector<ScheduledPulse> q29_pulses = {
            {0,    0.0, 20.0, true, 0},
            {1, 1600.0, 20.0, true, 0},
            {2, 3400.0, 20.0, true, 0},
            {3, 5500.0, 20.0, true, 0},
            {4, 7200.0, 20.0, true, 0},
        };
        auto run_tier2_neg_case = [&](const std::string& key, const Vec3d& vel_w, double backspin_rpm,
                                      const std::vector<ScheduledPulse>& pulses) -> V2ProcessedShot {
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> d0, d1;
            const Vec3d p0 = {-0.12, 0.0, 0.04};
            for (const auto& p : pulses) {
                const double t = (p.NominalMidpointUs() - pulses[0].NominalMidpointUs()) * 1e-6;
                const Vec3d pw = {p0[0] + vel_w[0] * t, p0[1] + vel_w[1] * t, p0[2] + vel_w[2] * t - 0.5 * 9.80665 * t * t};
                wpts.push_back(pw);
                d0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, p.frame_index));
                d1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, p.frame_index));
            }
            JoinedShotBundle b{};
            b.outcome = JoinOutcome::kJoinedClean;
            b.generation = 1;
            b.event_key = key;
            b.trigger_kind = TriggerKind::kDetected;
            b.strobe_mode = StrobeMode::kLive;
            b.publish_eligible = true;
            b.report = MakeCleanReport(0x180u, 29u, StrobeMode::kLive, TriggerKind::kDetected);
            uint8_t max_fi = 0u;
            for (const auto& p : pulses) max_fi = std::max(max_fi, p.frame_index);
            b.report->frame_count = static_cast<uint8_t>(max_fi + 1u);
            b.report->strobe_frames = b.report->frame_count;
            b.report->scheduled_pulses = pulses;

            auto idx_of = [&](CameraRole role, const BallDetection2D& det) -> size_t {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                for (size_t k = 0; k < arr.size(); ++k) {
                    if (arr[k].frame_index == det.frame_index &&
                        std::abs(arr[k].cx_px - det.cx_px) < 1.5 && std::abs(arr[k].cy_px - det.cy_px) < 1.5) return k;
                }
                return 99u;
            };
            const Vec3d neg_w = {0.0, -backspin_rpm * rpm_to_rad, 0.0};
            SameCameraSpinPredictFn p1_miss = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                                 const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
                return {true, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.20f, 0.0f};
            };
            SameCameraSpinWidePredictFn c4_neg = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                     const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const size_t k = idx_of(role, a);
                const double dt = (pulses[k + 1].NominalMidpointUs() - pulses[k].NominalMidpointUs()) * 1e-6;
                // Force the negative-VLA control past C4 (a seed, not a stereo lock).
                const float margin = vel_w[2] < 0.0 ? 0.02f : 0.18f;
                return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], neg_w, dt), 0.62f, margin};
            };
            V2SpinExtraCallbacks t2_cb{};
            t2_cb.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b_det,
                                            const Vec3d&, const Vec3d&, const std::vector<Mat3d>& cands) {
                const size_t ka = idx_of(role, a);
                const size_t kb = idx_of(role, b_det);
                const double dt = (pulses[kb].NominalMidpointUs() - pulses[ka].NominalMidpointUs()) * 1e-6;
                const Mat3d R_tgt = world_omega_to_R_mid(role, wpts[ka], wpts[kb], neg_w, dt);
                std::vector<float> sc;
                sc.reserve(cands.size());
                for (const auto& R : cands) {
                    sc.push_back(So3GeodesicAngleDeg(R, R_tgt) < 0.8 ? 0.78f : 0.05f);
                }
                return sc;
            };
            return ProcessJoinedShotBundle(b, rig, d0, d1, {}, p1_miss, {}, c4_neg, t2_cb);
        };

        auto has_rej = [](const V2ProcessedShot& s, const std::string& r) {
            return std::count(s.spin_rejection_reasons.begin(), s.spin_rejection_reasons.end(), r) == 1;
        };

        // q29: 72.4 mph (32.366 m/s), VLA 3.8 deg, bogus -20 RPM backspin -> MUST withhold with TIER2_NEGATIVE_BACKSPIN!
        const double q29_spd = 72.4 / 2.23693629;
        const double q29_rad = 3.8 * kPi / 180.0;
        const Vec3d v_q29 = {q29_spd * std::cos(q29_rad), 0.0, q29_spd * std::sin(q29_rad)};
        const V2ProcessedShot s_q29 = run_tier2_neg_case("q29:neg20", v_q29, -20.0, q29_pulses);
        CHECK(s_q29.admissible && !s_q29.validity.spin &&
              has_rej(s_q29, "PASS2_C4_NEGATIVE_BACKSPIN") &&
              has_rej(s_q29, "TIER2_NEGATIVE_BACKSPIN"),
              "q29 (72.4 mph, VLA 3.8 deg, -20 RPM) MUST be rejected by Stage-D Tier-2 G1 with TIER2_NEGATIVE_BACKSPIN");

        // Negative-VLA fast shot (32 m/s, VLA -2.0 deg): Tier-2 negative backspin MUST stay allowed!
        const V2ProcessedShot s_neg_vla = run_tier2_neg_case("q29:negvla", {32.0, 0.0, -1.12}, -1200.0, q29_pulses);
        CHECK(s_neg_vla.admissible && s_neg_vla.validity.spin &&
              s_neg_vla.spin_source.starts_with("TIER2_JOINT_OMEGA_") &&
              s_neg_vla.back_spin_rpm.has_value() && *s_neg_vla.back_spin_rpm < -1000,
              "Negative-VLA fast shot must keep Tier-2 negative backspin allowed");

        // Low-speed shot (6.5 m/s, VLA 8.0 deg, non-overlapping 8 ms pulse spacing): Tier-2 negative backspin MUST stay allowed!
        const std::vector<ScheduledPulse> low_spd_pulses = {
            {0,     0.0, 20.0, true, 0},
            {1,  7500.0, 20.0, true, 0},
            {2, 16000.0, 20.0, true, 0},
            {3, 25500.0, 20.0, true, 0},
        };
        const V2ProcessedShot s_low_spd = run_tier2_neg_case("q29:lowspd", {6.44, 0.0, 0.90}, -1200.0, low_spd_pulses);
        CHECK(s_low_spd.admissible && s_low_spd.validity.spin &&
              s_low_spd.spin_source.starts_with("TIER2_JOINT_OMEGA_") &&
              s_low_spd.back_spin_rpm.has_value() && *s_low_spd.back_spin_rpm < -1000,
              "Low-speed shot (<10 m/s) must keep Tier-2 negative backspin allowed");
    }
}

// ---------------------------------------------------------------------------
// 37. Option 1A Full Multi-Frame Putting Support
//     (Flat-Roll Bounce Separation, Decel v0, Widened Spin Z-Range, Live Publish)
// ---------------------------------------------------------------------------
void TestOption1AMultiFramePuttingSupport() {
    constexpr double kRpmToRad = 2.0 * kPi / 60.0;
    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 2400.0;
    rig.cam0.cx = 800.0;
    rig.cam0.cy = 700.0;
    rig.cam0.width = 1600;
    rig.cam0.height = 1400;
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.70, 0.20};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {0.0, 0.18, 0.0};
    rig.world_registered = true;
    const Mat3d R_c0_w = MatTranspose(rig.R_world_from_cam0);
    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    const Mat3d R_c1_w = MatTranspose(R_wc1);
    const Vec3d shift1 = MatMulVec(R_wc1, rig.t_10);
    const Vec3d t_w_cam1 = {
        rig.t_world_cam0[0] - shift1[0],
        rig.t_world_cam0[1] - shift1[1],
        rig.t_world_cam0[2] - shift1[2],
    };

    auto project_det = [](const CameraIntrinsics& intr, const Mat3d& R_cw, const Vec3d& t_wc,
                          const Vec3d& pw, uint8_t fi) -> BallDetection2D {
        const Vec3d d = {pw[0] - t_wc[0], pw[1] - t_wc[1], pw[2] - t_wc[2]};
        const Vec3d pc = MatMulVec(R_cw, d);
        const Vec2d uv = ProjectDistortedPixel(intr, pc);
        BallDetection2D det{};
        det.cx_px = uv[0];
        det.cy_px = uv[1];
        det.radius_px = intr.fx * 0.021335 / pc[2];
        det.confidence = 0.94f;
        det.texture_score = 0.85;
        det.blur_px = 1.5;
        det.frame_index = fi;
        return det;
    };

    auto world_omega_to_R_mid = [&](CameraRole role, const Vec3d& p1_w, const Vec3d& p2_w,
                                    const Vec3d& omega_w, double dt_s) -> Mat3d {
        const Mat3d& R_wc = (role == CameraRole::kCam0) ? rig.R_world_from_cam0 : R_wc1;
        const Mat3d& R_cw = (role == CameraRole::kCam0) ? R_c0_w : R_c1_w;
        const Vec3d& t_wc = (role == CameraRole::kCam0) ? rig.t_world_cam0 : t_w_cam1;
        const Vec3d p1_c = MatMulVec(R_cw, {p1_w[0] - t_wc[0], p1_w[1] - t_wc[1], p1_w[2] - t_wc[2]});
        const Vec3d p2_c = MatMulVec(R_cw, {p2_w[0] - t_wc[0], p2_w[1] - t_wc[1], p2_w[2] - t_wc[2]});
        const Mat3d R_wm = MatMul(R_wc, BuildCameraFromMidSpinBasis(p1_c, p2_c));
        const Mat3d R_w = RodriguesExp({omega_w[0] * dt_s, omega_w[1] * dt_s, omega_w[2] * dt_s});
        return MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
    };

    // --- Part 1: q10_g10-modeled 11-frame 103.75 ms flat decelerating putt ---
    // v0 = 2.42 m/s, a_along = -3.1 m/s^2, HLA = +2.0 deg, +/-0.4 mm Z jitter creating
    // pairwise raw vz jump ~ 0.17 m/s (> legacy 0.15 m/s gate) and z_rms_linear ~ 0.34 mm.
    {
        const double rises_us[11] = {
            0.0, 3000.0, 11750.0, 23250.0, 34750.0, 46250.0,
            57750.0, 69250.0, 80750.0, 92250.0, 103750.0,
        };
        // Alternating +/-0.4 mm Z jitter across 8.75-11.5 ms steps:
        // seg(1->2): (-0.4 - +0.4)/0.00875 = -0.0914 m/s, seg(2->3): (+0.45 - -0.4)/0.0115 = +0.0739 m/s
        // => max_raw_jump = 0.1653 m/s > 0.15 m/s, while z_rms_linear ~ 0.35 mm << z_rms_bounce!
        const double z_jitter_m[11] = {
            -0.00020, +0.00040, -0.00040, +0.00045, -0.00035, +0.00030,
            -0.00035, +0.00040, -0.00030, +0.00035, -0.00025,
        };
        const double v0_true = 2.42;
        const double a_true = -3.10;
        const double hla_rad = 2.0 * kPi / 180.0;  // +2 deg right -> dir = (cos, -sin) for RH (+X target)
        const double ux = std::cos(hla_rad);
        const double uy = -std::sin(hla_rad);

        std::vector<ScheduledPulse> pulses;
        std::vector<PulseMatchObservation> obs;
        std::vector<BallDetection2D> det0, det1;
        for (uint8_t f = 0; f < 11u; ++f) {
            const double t_us = rises_us[f];
            const double t = t_us * 1e-6;
            const double s = v0_true * t + 0.5 * a_true * t * t;
            const Vec3d pw = {-0.15 + s * ux, s * uy, 0.021335 + z_jitter_m[f]};
            pulses.push_back(ScheduledPulse{f, t_us, 25.0, t_us + 25.0 <= kAdcWatchWindowV175Us, f});
            obs.push_back(PulseMatchObservation{pw, f});
            det0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
            det1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
        }

        const PulseMatchResult pm = MatchPulsesPhysical3D(obs, pulses);
        CHECK(pm.kinematics_valid && pm.status == PulseMatchStatus::kMatchedExact &&
              pm.trajectory_model == TrajectoryModel::kMatRolling &&
              pm.gravity_drop_mm > 50.0 && pm.z_rms_linear_mm <= 0.45 &&
              std::isfinite(pm.z_rms_bounce_mm) && pm.z_rms_bounce_mm > pm.z_rms_linear_mm &&
              std::abs(pm.speed_mps - v0_true) < 0.03 &&
              std::abs(pm.along_track_accel_mps2 - a_true) < 0.20 &&
              std::abs(pm.hla_deg - 2.0) < 0.10 &&
              pm.rms_residual_mm < 0.8,
              "q10_g10 flat decelerating putt must NOT falsely reject as bounce and must recover v0~2.42 m/s, RMS<0.8 mm: " +
              pm.reason + " spd=" + std::to_string(pm.speed_mps) +
              " rms=" + std::to_string(pm.rms_residual_mm));

        JoinedShotBundle b{};
        b.outcome = JoinOutcome::kJoinedClean;
        b.generation = 10;
        b.event_key = "s180:q10:g10";
        b.trigger_kind = TriggerKind::kDetected;
        b.strobe_mode = StrobeMode::kLive;
        b.publish_eligible = true;
        b.report = MakeCleanReport(0x180u, 10u, StrobeMode::kLive, TriggerKind::kDetected);
        b.report->frame_count = 12;
        b.report->strobe_frames = 11;
        b.report->bg_frame_index = static_cast<uint8_t>(11u);
        b.report->frame_flags = kShotFrameFlagHasBg | kShotFrameFlagMovieMode;
        b.report->scheduled_pulses = pulses;

        const V2ProcessedShot shot = ProcessJoinedShotBundle(b, rig, det0, det1);
        CHECK(shot.admissible && shot.publish_eligible &&
              shot.trajectory_model == TrajectoryModel::kMatRolling &&
              shot.matched_stereo_points == 11u &&
              shot.validity.speed && shot.speed_mps.has_value() && std::abs(*shot.speed_mps - v0_true) < 0.03 &&
              shot.validity.hla && shot.hla_deg.has_value() && std::abs(*shot.hla_deg - 2.0) < 0.15 &&
              shot.validity.vla && shot.vla_deg.has_value() && *shot.vla_deg == 0.0 &&
              shot.reason == "MAT_ROLLING_PUTT_SOLVED",
              "q10_g10 stereo pipeline must solve & publish as MAT_ROLLING_PUTT_SOLVED with vla=0.0");

        const std::string json = SerializeShotResultJson(shot);
        CHECK(json.find("\"trajectory_model\":\"MAT_ROLLING\"") != std::string::npos &&
              json.find("\"publish_eligible\":true") != std::string::npos &&
              json.find("\"launch_angle\":0.0000") != std::string::npos &&
              json.find("\"vla\":true") != std::string::npos,
              "Serialized Option 1A MAT_ROLLING JSON must carry launch_angle=0.0000, vla=true, publish_eligible=true");

        // Control: genuine upward bounce inside an 11-frame movie MUST still reject as kNonBallisticBounce!
        std::vector<PulseMatchObservation> bounce_obs = obs;
        for (size_t f = 0; f < bounce_obs.size(); ++f) {
            const double t = rises_us[f] * 1e-6;
            const double tb = 0.045;
            const double zb = 0.040 - 0.55 * t - 0.5 * 9.80665 * t * t + ((t > tb) ? 1.15 * (t - tb) : 0.0);
            bounce_obs[f].world_m[2] = zb;
        }
        const PulseMatchResult pm_b = MatchPulsesPhysical3D(bounce_obs, pulses);
        CHECK(!pm_b.kinematics_valid && pm_b.status == PulseMatchStatus::kNonBallisticBounce &&
              pm_b.trajectory_model == TrajectoryModel::kBounceOrImpulse,
              "Genuine 11-frame upward bounce MUST still fail closed as kNonBallisticBounce");

        // Control: 150 ms slow decelerating putt (a=-4.5 m/s^2, v0=1.80 m/s) exceeds 4 mm const-vel RMS
        // (~4.44 mm) but passes cleanly with the constrained decel model!
        std::vector<ScheduledPulse> p15;
        std::vector<PulseMatchObservation> o15;
        for (uint8_t f = 0; f < 15u; ++f) {
            const double t_us = (f == 0u) ? 0.0 : ((f == 1u) ? 3000.0 : 250.0 + (f - 1u) * 11500.0);
            const double t = t_us * 1e-6;
            const double x = -0.15 + 1.80 * t - 0.5 * 4.5 * t * t;
            p15.push_back(ScheduledPulse{f, t_us, 25.0, t_us + 25.0 <= kAdcWatchWindowV175Us, f});
            o15.push_back(PulseMatchObservation{{x, 0.0, 0.021335}, f});
        }
        const PulseMatchResult pm15 = MatchPulsesPhysical3D(o15, p15);
        CHECK(pm15.kinematics_valid && pm15.observed_span_us == 149750.0 &&
              pm15.trajectory_model == TrajectoryModel::kMatRolling &&
              std::abs(pm15.speed_mps - 1.80) < 0.02 && pm15.rms_residual_mm < 0.2 &&
              std::abs(pm15.along_track_accel_mps2 - (-4.5)) < 0.05,
              "150 ms slow decelerating putt must pass 4 mm residual gate via decel fit and recover v0=1.80 m/s");

        // Six samples from a ball stopping at 100 ms, with 0.05 mm of error at the
        // last sample. The unconstrained v(T) is -0.00147 m/s; the optimum has v(T)=0.
        std::vector<ScheduledPulse> stop_p;
        std::vector<PulseMatchObservation> stop_obs;
        for (uint8_t f = 0; f < 6u; ++f) {
            const double t = f * 0.020;
            stop_p.push_back({f, f * 20000.0, 20.0, f < 2u, f});
            stop_obs.push_back({{0.60 * t - 3.0 * t * t, 0.0, 0.021335}, f});
        }
        stop_obs.back().world_m[0] -= 0.00005;
        const auto stopped = MatchPulsesPhysical3D(stop_obs, stop_p);
        CHECK(stopped.kinematics_valid && std::abs(stopped.speed_mps - 0.599517375) < 1e-6 &&
              std::abs(stopped.velocity_mps[0] + stopped.along_track_accel_mps2 * 0.1) < 1e-9 &&
              stopped.rms_residual_mm < 0.02,
              "Constrained stop must recover v0, not mean speed: " + std::to_string(stopped.speed_mps));

        // A full, unique pulse sequence also fixes the assignment in the one-frame overload.
        std::vector<Vec3d> full_obs;
        for (const auto& ob : o15) full_obs.push_back(ob.world_m);
        for (auto& p : p15) p.frame_index = 0;
        const auto full = MatchPulsesPhysical3D(full_obs, p15);
        CHECK(full.kinematics_valid && std::abs(full.speed_mps - 1.80) < 0.02 &&
              full.rms_residual_mm < 0.2 && std::abs(full.p0_m[2] - 0.021335) < 1e-9,
              "Unique pulse train must gate and report the fitted rolling model: " + full.reason);

        // The -8 m/s² bound must refit the intercept and slope. At 40 ms
        // the constrained v0 is 1.96 m/s; one microsecond earlier use the mean.
        for (const double span_us : {39999.0, 40000.0}) {
            std::vector<ScheduledPulse> ps;
            std::vector<PulseMatchObservation> pts;
            for (uint8_t f = 0; f < 5u; ++f) {
                const double t_us = span_us * f / 4.0;
                const double t = t_us * 1e-6;
                ps.push_back({f, t_us, 20.0, f < 3u, f});
                pts.push_back({{2.0 * t - 5.0 * t * t, 0.0, 0.021335}, f});
            }
            const auto fit = MatchPulsesPhysical3D(pts, ps);
            const bool long_enough = span_us >= 40000.0;
            CHECK(fit.kinematics_valid && fit.trajectory_model == TrajectoryModel::kMatRolling &&
                  fit.along_track_accel_mps2 == (long_enough ? -8.0 : 0.0) &&
                  std::abs(fit.speed_mps - (long_enough ? 1.96 : 1.800005)) < 1e-6,
                  "Deceleration must respect the inclusive 40 ms and -8 m/s^2 limits");
        }

        // Control: positive unconstrained acceleration (a > 0 noise) must fall back cleanly to constant velocity!
        std::vector<ScheduledPulse> p_acc = {
            {0, 0.0, 20.0, true, 0}, {1, 20000.0, 20.0, true, 1},
            {2, 40000.0, 20.0, true, 2}, {3, 60000.0, 20.0, true, 3},
        };
        std::vector<PulseMatchObservation> o_acc;
        for (uint8_t f = 0; f < 4u; ++f) {
            const double t = p_acc[f].NominalMidpointUs() * 1e-6;
            o_acc.push_back(PulseMatchObservation{{-0.10 + 2.0 * t + 0.5 * 1.5 * t * t, 0.0, 0.021335}, f});
        }
        const PulseMatchResult pm_acc = MatchPulsesPhysical3D(o_acc, p_acc);
        CHECK(pm_acc.kinematics_valid && pm_acc.trajectory_model == TrajectoryModel::kMatRolling &&
              pm_acc.along_track_accel_mps2 == 0.0,
              "Unconstrained positive along-track acceleration must fall back to constant velocity");
    }

    // --- Part 2: Widened forward-roll spin Z-range (3.8 m/s putt over 3,000 us PIV straddle, RH & LH) ---
    {
        const Mat3d R_wm0 = MatMul(rig.R_world_from_cam0, SpinSurfaceToOpticalBasis());
        const Mat3d R_wm1 = MatMul(R_wc1, SpinSurfaceToOpticalBasis());
        const auto rh_wide0 = ComputeCameraSpinZRangeDeg(R_wm0, {1.0, 0.0, 0.0}, kRollingPuttSpinReverseZDeg);
        const auto rh_wide1 = ComputeCameraSpinZRangeDeg(R_wm1, {1.0, 0.0, 0.0}, kRollingPuttSpinReverseZDeg);
        const auto lh_wide0 = ComputeCameraSpinZRangeDeg(R_wm0, {-1.0, 0.0, 0.0}, kRollingPuttSpinReverseZDeg);
        const auto lh_wide1 = ComputeCameraSpinZRangeDeg(R_wm1, {-1.0, 0.0, 0.0}, kRollingPuttSpinReverseZDeg);
        const auto rh_def0 = ComputeCameraSpinZRangeDeg(R_wm0, {1.0, 0.0, 0.0});
        const auto lh_def0 = ComputeCameraSpinZRangeDeg(R_wm0, {-1.0, 0.0, 0.0});
        CHECK(rh_wide0.z_min_deg == -55.0 && rh_wide0.z_max_deg == 108.0 &&
              rh_wide1.z_min_deg == -55.0 && rh_wide1.z_max_deg == 108.0 &&
              lh_wide0.z_min_deg == -108.0 && lh_wide0.z_max_deg == 55.0 &&
              lh_wide1.z_min_deg == -108.0 && lh_wide1.z_max_deg == 55.0,
              "Widened rolling putt ComputeCameraSpinZRangeDeg must yield [-55,+108] RH and [-108,+55] LH");
        CHECK(IsSpinZAngleInRange(-30.6, rh_wide0) && IsSpinZAngleInRange(+30.6, lh_wide0) &&
              !IsSpinZAngleInRange(-24.5, rh_def0) && !IsSpinZAngleInRange(+24.5, lh_def0),
              "3.8 m/s rolling Z (-30.6/+30.6 deg) must pass widened range while airborne still rejects +/-24.5 deg");

        // End-to-end 3.8 m/s (8.5 mph) rolling putt over 3,000 us PIV straddle for BOTH RH (+X) and LH (-X)
        const double v_putt = 3.80;
        const double roll_rpm = v_putt / 0.021335 * (60.0 / (2.0 * kPi));  // ~1700.8 RPM forward roll
        const double piv_rises[6] = {0.0, 3000.0, 14500.0, 26000.0, 37500.0, 49000.0};
        for (const double dir_x : {+1.0, -1.0}) {
            std::vector<ScheduledPulse> pulses;
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> det0, det1;
            for (uint8_t f = 0; f < 6u; ++f) {
                const double t_us = piv_rises[f];
                const double t = t_us * 1e-6;
                const Vec3d pw = {-0.12 * dir_x + dir_x * v_putt * t, 0.0, 0.021335};
                pulses.push_back(ScheduledPulse{f, t_us, 25.0, t_us + 25.0 <= kAdcWatchWindowV175Us, f});
                wpts.push_back(pw);
                det0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
                det1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
            }

            JoinedShotBundle pb{};
            pb.outcome = JoinOutcome::kJoinedClean;
            pb.generation = (dir_x > 0.0) ? 21 : 22;
            pb.event_key = (dir_x > 0.0) ? "opt1a:spin:rh" : "opt1a:spin:lh";
            pb.trigger_kind = TriggerKind::kDetected;
            pb.strobe_mode = StrobeMode::kLive;
            pb.publish_eligible = true;
            pb.report = MakeCleanReport(0x180u, pb.generation, StrobeMode::kLive, TriggerKind::kDetected);
            pb.report->frame_count = 7;
            pb.report->strobe_frames = 6;
            pb.report->bg_frame_index = static_cast<uint8_t>(6u);
            pb.report->scheduled_pulses = pulses;

            V2ShotPipelineConfig pcfg{};
            pcfg.flight_dir_horiz_world = {dir_x, 0.0, 0.0};
            // Pure forward roll: RH (+X) -> omega along +Y; LH (-X) -> omega along -Y (backspin = -1701 RPM in both!)
            const Vec3d omega_w = {0.0, dir_x * roll_rpm * kRpmToRad, 0.0};

            // Simulate exact lm_main / v4_replay_cli Z-range gate inside hint-aware Pass-1 & Pass-2 C4 callbacks
            bool saw_wide_p1 = false;
            bool saw_wide_c4 = false;
            auto z_range_for = [&](CameraRole role, const SpinShotHint& hint) -> SpinZRangeDeg {
                const Mat3d R_wm = (role == CameraRole::kCam0) ? R_wm0 : R_wm1;
                return ComputeCameraSpinZRangeDeg(
                    R_wm, pcfg.flight_dir_horiz_world, hint.reverse_z_deg, hint.forward_z_deg);
            };
            SameCameraSpinPredictFn p1_cb = [&](CameraRole role, const BallDetection2D& d1, const BallDetection2D& d2,
                                                const Vec3d&, const Vec3d&, const SpinShotHint& hint) -> SpinPredictionOutput {
                if (hint.allow_wide_forward_roll && hint.reverse_z_deg == kRollingPuttSpinReverseZDeg) {
                    saw_wide_p1 = true;
                }
                const uint8_t i = d1.frame_index;
                const uint8_t j = d2.frame_index;
                const double dt = (pulses[j].NominalMidpointUs() - pulses[i].NominalMidpointUs()) * 1e-6;
                const Mat3d R_mid = world_omega_to_R_mid(role, wpts[i], wpts[j], omega_w, dt);
                const Vec3d eul = SpinMatrixToEulerDeg(R_mid);
                const SpinZRangeDeg zr = z_range_for(role, hint);
                const bool in_range = IsSpinZAngleInRange(eul[2], zr);
                return {in_range, R_mid, 0.80f, 0.25f};
            };
            const V2ProcessedShot p1_shot = ProcessJoinedShotBundle(pb, rig, det0, det1, pcfg, p1_cb);
            CHECK(saw_wide_p1 && p1_shot.admissible && p1_shot.publish_eligible &&
                  p1_shot.validity.spin && p1_shot.spin_source == "PASS1_STEREO_AGREED" &&
                  p1_shot.back_spin_rpm.has_value() && std::abs(*p1_shot.back_spin_rpm - (-1701)) <= 20,
                  "3.8 m/s rolling putt Pass-1 must pass widened [-55,+108]/[-108,+55] Z-range for both RH and LH");

            // Also verify Pass-2 C4 wide fallback receives the widened SpinShotHint when Pass-1 misses
            SameCameraSpinPredictFn p1_miss = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                                 const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
                return {false, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.10f, 0.0f};
            };
            SameCameraSpinWidePredictFn c4_cb = [&](CameraRole role, const BallDetection2D& d1, const BallDetection2D& d2,
                                                    const Vec3d&, const Vec3d&, const Mat3d*,
                                                    const SpinShotHint& hint) -> SpinPredictionOutput {
                if (hint.allow_wide_forward_roll && hint.reverse_z_deg == kRollingPuttSpinReverseZDeg) {
                    saw_wide_c4 = true;
                }
                const uint8_t i = d1.frame_index;
                const uint8_t j = d2.frame_index;
                const double dt = (pulses[j].NominalMidpointUs() - pulses[i].NominalMidpointUs()) * 1e-6;
                const Mat3d R_mid = world_omega_to_R_mid(role, wpts[i], wpts[j], omega_w, dt);
                const Vec3d eul = SpinMatrixToEulerDeg(R_mid);
                const SpinZRangeDeg zr = z_range_for(role, hint);
                return {IsSpinZAngleInRange(eul[2], zr), R_mid, 0.72f, 0.22f};
            };
            const V2ProcessedShot c4_shot = ProcessJoinedShotBundle(pb, rig, det0, det1, pcfg, p1_miss, {}, c4_cb);
            CHECK(saw_wide_c4 && c4_shot.admissible && c4_shot.validity.spin &&
                  c4_shot.spin_source == "PASS2_C4_STEREO_AGREED" &&
                  c4_shot.back_spin_rpm.has_value() && std::abs(*c4_shot.back_spin_rpm - (-1701)) <= 20,
                  "3.8 m/s rolling putt Pass-2 C4 must also receive widened Z-range for both RH and LH");
        }

        // Control: airborne shot MUST keep default reverse_z_deg=24.0 (rejecting -24.5 deg!)
        std::vector<ScheduledPulse> air_p = {
            {0, 0.0, 20.0, true, 0}, {1, 2000.0, 20.0, true, 0},
            {2, 5000.0, 20.0, true, 0}, {3, 7500.0, 20.0, true, 0},
        };
        std::vector<BallDetection2D> ad0, ad1;
        const double vla_12 = 12.0 * kPi / 180.0;
        for (const auto& p : air_p) {
            const double t = p.NominalMidpointUs() * 1e-6;
            const Vec3d pw = {-0.12 + 25.0 * std::cos(vla_12) * t, 0.0,
                              0.04 + 25.0 * std::sin(vla_12) * t - 0.5 * 9.80665 * t * t};
            ad0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, 0));
            ad1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, 0));
        }
        JoinedShotBundle ab{};
        ab.outcome = JoinOutcome::kJoinedClean;
        ab.generation = 23;
        ab.event_key = "opt1a:spin:air";
        ab.trigger_kind = TriggerKind::kDetected;
        ab.strobe_mode = StrobeMode::kLive;
        ab.publish_eligible = true;
        ab.report = MakeCleanReport(0x180u, 23u, StrobeMode::kLive, TriggerKind::kDetected);
        ab.report->scheduled_pulses = air_p;

        bool air_hint_checked = false;
        SameCameraSpinPredictFn air_cb = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                             const Vec3d&, const Vec3d&, const SpinShotHint& hint) -> SpinPredictionOutput {
            air_hint_checked = true;
            CHECK(!hint.allow_wide_forward_roll && hint.reverse_z_deg == kDefaultSpinReverseZDeg &&
                  hint.trajectory_model == TrajectoryModel::kAirborneBallistic,
                  "Airborne shot must keep default reverse_z_deg = 24.0");
            const Mat3d R_wm = (role == CameraRole::kCam0) ? R_wm0 : R_wm1;
            const SpinZRangeDeg zr = ComputeCameraSpinZRangeDeg(R_wm, {1.0, 0.0, 0.0}, hint.reverse_z_deg, hint.forward_z_deg);
            const Mat3d R_neg245 = SpinEulerDegToMatrix({0.0, 0.0, -24.5});
            return {IsSpinZAngleInRange(-24.5, zr), R_neg245, 0.85f, 0.30f};
        };
        const V2ProcessedShot air_shot = ProcessJoinedShotBundle(ab, rig, ad0, ad1, {}, air_cb);
        CHECK(air_hint_checked && air_shot.admissible && air_shot.publish_eligible && !air_shot.validity.spin,
              "Airborne shot must keep -24.5 deg rejected under default [-24,+108] deg Z-range");
        V2ShotPipelineConfig mic_cfg{};
        mic_cfg.is_putt_mode = true;
        air_hint_checked = false;
        const auto mic_air = ProcessJoinedShotBundle(ab, rig, ad0, ad1, mic_cfg, air_cb);
        CHECK(air_hint_checked && !mic_air.validity.spin, "Mic trigger alone must not relax the airborne spin prior");

        // Control: kAmbiguousRollVsFlight slow (< 5 m/s) widens to 55 deg, while >= 5 m/s keeps 24 deg!
        for (const double ambig_v : {3.5, 6.0}) {
            std::vector<ScheduledPulse> ap = {
                {0, 0.0, 20.0, true, 0}, {1, 13000.0, 20.0, true, 0}, {2, 26000.0, 20.0, true, 0},
            };
            std::vector<BallDetection2D> md0, md1;
            for (const auto& p : ap) {
                const double t = p.NominalMidpointUs() * 1e-6;
                const Vec3d pw = {-0.08 + ambig_v * t, 0.0, 0.021335};
                md0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, 0));
                md1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, 0));
            }
            JoinedShotBundle amb{};
            amb.outcome = JoinOutcome::kJoinedClean;
            amb.generation = 24;
            amb.event_key = ambig_v < 5.0 ? "opt1a:ambig:slow" : "opt1a:ambig:fast";
            amb.trigger_kind = TriggerKind::kDetected;
            amb.strobe_mode = StrobeMode::kLive;
            amb.publish_eligible = true;
            amb.report = MakeCleanReport(0x180u, 24u, StrobeMode::kLive, TriggerKind::kDetected);
            amb.report->scheduled_pulses = ap;

            bool checked = false;
            SameCameraSpinPredictFn acb = [&](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                              const Vec3d&, const Vec3d&, const SpinShotHint& hint) -> SpinPredictionOutput {
                checked = true;
                const bool expect_wide = ambig_v < 5.0;
                CHECK(hint.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight &&
                      hint.allow_wide_forward_roll == expect_wide &&
                      hint.reverse_z_deg == (expect_wide ? kRollingPuttSpinReverseZDeg : kDefaultSpinReverseZDeg),
                      "Ambiguous roll spin hint must widen only for speed < 5.0 m/s");
                return {false, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.0f, 0.0f};
            };
            const V2ProcessedShot ashot = ProcessJoinedShotBundle(amb, rig, md0, md1, {}, acb);
            CHECK(checked && ashot.admissible && !ashot.publish_eligible && !ashot.validity.vla &&
                  ashot.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight &&
                  ashot.reason == "AMBIGUOUS_ROLL_VS_FLIGHT_VLA_WITHHELD",
                  "Ambiguous roll vs flight must stay strictly withheld");
        }

        // Control: BoardV4SessionController forwards SpinShotHint through spin_predict_on_bundle!
        {
            struct HintFakeBackend final : public ICameraCaptureBackend {
                CameraOperatingMode mode = CameraOperatingMode::kClosed;
                std::deque<RawFrame> q0, q1;
                uint32_t s0 = 0, s1 = 0;
                bool OpenAndCommission(const PhysicalCameraWitness&, const PhysicalCameraWitness&, std::string&) override { return true; }
                bool EnterSlaveTriggeredMode(std::string&) override { mode = CameraOperatingMode::kSlaveTriggeredRaw8; return true; }
                bool EnterFreeRunningMode(CapturePixelFormat, uint32_t, uint32_t, std::string&) override { mode = CameraOperatingMode::kFreeRunningPreview; return true; }
                bool ResynchronizeToKnownIdle(bool, std::string&) override { q0.clear(); q1.clear(); return true; }
                bool PollAndDequeue(CameraRole role, int, RawFrame& out) override {
                    auto& q = (role == CameraRole::kCam0) ? q0 : q1;
                    if (q.empty()) return false;
                    out = std::move(q.front());
                    q.pop_front();
                    if (role == CameraRole::kCam0) s0 = out.sequence;
                    else s1 = out.sequence;
                    return true;
                }
                bool DrainToIdle(int, uint32_t& a, uint32_t& b, std::string&) override { a = s0; b = s1; return true; }
                CameraOperatingMode GetMode() const override { return mode; }
                void Close() override { mode = CameraOperatingMode::kClosed; }
            };
            auto make_empty_frame = [](CameraRole role, uint32_t seq, int64_t ts_ns) {
                RawFrame f{};
                f.role = role;
                f.sequence = seq;
                f.timestamp_monotonic_ns = ts_ns;
                f.width = 16;
                f.height = 16;
                f.valid = true;
                f.data.assign(256u, 0u);
                return f;
            };
            std::vector<ScheduledPulse> sp;
            std::vector<Vec3d> sw;
            std::vector<BallDetection2D> sd0, sd1;
            for (uint8_t f = 0; f < 4u; ++f) {
                const double t_us = (f == 0u) ? 0.0 : ((f == 1u) ? 3000.0 : 14500.0 * (f - 1u));
                const double t = t_us * 1e-6;
                const Vec3d pw = {-0.12 + 3.80 * t, 0.0, 0.021335};
                sp.push_back(ScheduledPulse{f, t_us, 25.0, t_us + 25.0 <= kAdcWatchWindowV175Us, f});
                sw.push_back(pw);
                sd0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
                sd1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
            }
            HintFakeBackend hbe;
            hbe.q0.push_back(make_empty_frame(CameraRole::kCam0, 1, 500000000LL));
            hbe.q1.push_back(make_empty_frame(CameraRole::kCam1, 1, 500000000LL));
            FakeBoardClient hboard;
            hboard.fw_version_str = "1.80";
            hboard.live_attested = true;
            hboard.arm_ack_ns = 900000000LL;
            hboard.on_arm = [&](bool, uint32_t) {
                for (uint8_t f = 0; f < 4u; ++f) {
                    hbe.q0.push_back(make_empty_frame(CameraRole::kCam0, 10u + f, 1000000000LL + f * 11500000LL));
                    hbe.q1.push_back(make_empty_frame(CameraRole::kCam1, 20u + f, 1000000000LL + f * 11500000LL));
                }
                BoardShotReport r = MakeCleanReport(hboard.ticket_session, 77u, StrobeMode::kLive, TriggerKind::kDetected);
                r.frame_count = 4;
                r.strobe_frames = 4;
                r.scheduled_pulses = sp;
                hboard.reports.push_back(r);
            };
            bool session_saw_wide_hint = false;
            const Vec3d omega_rh = {0.0, roll_rpm * kRpmToRad, 0.0};
            BoardV4SessionConfig hcfg{};
            hcfg.mode = SessionMode::kLive;
            hcfg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
            BoardV4SessionHooks hhooks{};
            hhooks.detect_balls = [&](CameraRole role, const RawFrame& f) -> std::vector<BallDetection2D> {
                const uint32_t base_seq = (role == CameraRole::kCam0) ? 10u : 20u;
                if (f.sequence < base_seq || f.sequence >= base_seq + 4u) return {};
                const size_t idx = f.sequence - base_seq;
                return {(role == CameraRole::kCam0) ? sd0[idx] : sd1[idx]};
            };
            hhooks.spin_predict_on_bundle = [&](const JoinedShotBundle&, CameraRole role,
                                                const BallDetection2D& d1, const BallDetection2D& d2,
                                                const Vec3d&, const Vec3d&,
                                                const SpinShotHint& hint) -> SpinPredictionOutput {
                if (hint.allow_wide_forward_roll && hint.reverse_z_deg == kRollingPuttSpinReverseZDeg) {
                    session_saw_wide_hint = true;
                }
                const double dt = (sp[d2.frame_index].NominalMidpointUs() - sp[d1.frame_index].NominalMidpointUs()) * 1e-6;
                const Mat3d R_mid = world_omega_to_R_mid(role, sw[d1.frame_index], sw[d2.frame_index], omega_rh, dt);
                const Mat3d R_wm = (role == CameraRole::kCam0) ? R_wm0 : R_wm1;
                const SpinZRangeDeg zr = ComputeCameraSpinZRangeDeg(R_wm, {1.0, 0.0, 0.0}, hint.reverse_z_deg, hint.forward_z_deg);
                return {IsSpinZAngleInRange(SpinMatrixToEulerDeg(R_mid)[2], zr), R_mid, 0.80f, 0.25f};
            };
            BoardV4SessionController hctrl(hbe, hboard, rig, hcfg, std::move(hhooks));
            std::string herr;
            CHECK(hctrl.Start(herr), herr);
            const auto hstep = hctrl.StepOnce();
            CHECK(session_saw_wide_hint && hstep.shot_processed && hstep.processed_shot.has_value() &&
                  hstep.processed_shot->publish_eligible &&
                  hstep.processed_shot->trajectory_model == TrajectoryModel::kMatRolling &&
                  hstep.processed_shot->validity.vla && *hstep.processed_shot->vla_deg == 0.0 &&
                  hstep.processed_shot->validity.spin &&
                  std::abs(*hstep.processed_shot->back_spin_rpm - (-1701)) <= 20,
                  "BoardV4SessionController must forward widened SpinShotHint and publish rolling putt with spin");
        }
    }

    // --- Part 3: Option 1A withholding boundaries (n == 3, speed > 8 m/s, z_rms_linear > 1 mm, DRY) ---
    {
        auto make_roll_bundle = [&](const std::string& key, const std::vector<ScheduledPulse>& ps,
                                    bool live_pub) {
            JoinedShotBundle jb{};
            jb.outcome = JoinOutcome::kJoinedClean;
            jb.generation = 30;
            jb.event_key = key;
            jb.trigger_kind = TriggerKind::kDetected;
            jb.strobe_mode = live_pub ? StrobeMode::kLive : StrobeMode::kDry;
            jb.publish_eligible = live_pub;
            jb.report = MakeCleanReport(0x180u, 30u, jb.strobe_mode, TriggerKind::kDetected);
            uint8_t max_f = 0;
            for (const auto& p : ps) max_f = std::max(max_f, p.frame_index);
            jb.report->frame_count = static_cast<uint8_t>(max_f + 1u);
            jb.report->strobe_frames = jb.report->frame_count;
            jb.report->scheduled_pulses = ps;
            return jb;
        };

        // 3a. n == 3 sparse MAT_ROLLING -> MUST remain withheld!
        {
            std::vector<ScheduledPulse> ps = {
                {0, 0.0, 20.0, true, 0}, {1, 30000.0, 20.0, true, 1}, {2, 60000.0, 20.0, true, 2},
            };
            std::vector<BallDetection2D> d0, d1;
            for (uint8_t f = 0; f < 3u; ++f) {
                const double t = ps[f].NominalMidpointUs() * 1e-6;
                const Vec3d pw = {-0.09 + 3.0 * t, 0.0, 0.021335};
                d0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
                d1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
            }
            const V2ProcessedShot s3 = ProcessJoinedShotBundle(
                make_roll_bundle("opt1a:n3", ps, true), rig, d0, d1);
            CHECK(s3.admissible && s3.trajectory_model == TrajectoryModel::kMatRolling &&
                  s3.matched_stereo_points == 3u && !s3.publish_eligible &&
                  !s3.validity.vla && !s3.vla_deg.has_value() &&
                  s3.reason == "MAT_ROLLING_VLA_WITHHELD",
                  "Sparse n==3 MAT_ROLLING must remain publish_eligible=false and vla=nullopt");
        }

        // D001: an early bounce can alias an airborne arc with sparse/wide
        // timing. Neither the full nor the (0,2,4) trace is a rolling putt.
        for (const bool wide : {false, true}) {
            const std::vector<double> mm = wide
                ? std::vector<double>{0, 64, 136, 244, 312}
                : std::vector<double>{0, 54, 114, 210, 268};
            std::vector<ScheduledPulse> ps;
            std::vector<Vec3d> points;
            for (uint8_t i = 0; i < 5u; ++i) {
                const double t = mm[i] * 0.001 / 4.25;
                ps.push_back({i, t * 1e6 - 10.0, 20.0, i < 2u});
                const double dt = t - 0.003;
                const double z = 0.021335 + (dt < 0.0 ? -0.95 : 0.745) * dt - 0.5 * 9.80665 * t * t
                    + 0.5 * 9.80665 * 0.003 * 0.003;
                points.push_back({4.25 * t, 0.0, z});
            }
            const std::vector<Vec3d> sparse = {points[0], points[2], points[4]};
            const auto full = MatchPulsesPhysical3D(points, ps);
            const auto partial = MatchPulsesPhysical3D(sparse, ps);
            CHECK(full.trajectory_model != TrajectoryModel::kMatRolling &&
                  partial.trajectory_model != TrajectoryModel::kMatRolling &&
                  (wide || full.status == PulseMatchStatus::kNonBallisticBounce),
                  "D001 must retain full default bounce veto and never enter the rolling publish path");
        }

        // A shallow physical rebound hidden in a missed 87 fps frame. The hinge
        // beats free fall and fits much better than a line, but the *absolute*
        // advantage is below 0.4 mm: neither a proven bounce nor a verified roll.
        {
            const double rises[] = {0.0, 3000.0, 11750.0, 23250.0, 34750.0, 46250.0};
            std::vector<ScheduledPulse> ps;
            std::vector<BallDetection2D> d0, d1;
            for (uint8_t f = 0; f < 6u; ++f) {
                ps.push_back({f, rises[f], 25.0, f < 4u, f});
                if (f == 2u) continue;
                const double t = rises[f] * 1e-6;
                const double dt = t - 0.0117;
                const double vz = (dt < 0.0 ? -1.0 : 0.8) * (0.56 / 1.8);
                const Vec3d pw = {-0.10 + 4.25 * t, 0.0, 0.021335 + vz * dt - 0.5 * 9.80665 * dt * dt};
                d0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
                d1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
            }
            const auto uncertain = ProcessJoinedShotBundle(
                make_roll_bundle("opt1a:missed-contact", ps, true), rig, d0, d1);
            CHECK(uncertain.matched_stereo_points == 5u && uncertain.admissible &&
                  uncertain.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight &&
                  !uncertain.publish_eligible && !uncertain.validity.vla && !uncertain.vla_deg,
                  "Sub-margin rebound must not become a verified putt: " + uncertain.reason);
        }

        // 3b. Fast 9.0 m/s (> 8.0 m/s) 4-pt MAT_ROLLING -> MUST remain withheld!
        {
            std::vector<ScheduledPulse> ps = {
                {0, 0.0, 20.0, true, 0}, {1, 12000.0, 20.0, true, 1},
                {2, 24000.0, 20.0, true, 2}, {3, 36000.0, 20.0, true, 3},
            };
            std::vector<BallDetection2D> d0, d1;
            for (uint8_t f = 0; f < 4u; ++f) {
                const double t = ps[f].NominalMidpointUs() * 1e-6;
                const Vec3d pw = {-0.16 + 9.0 * t, 0.0, 0.021335};
                d0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
                d1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
            }
            const V2ProcessedShot sf = ProcessJoinedShotBundle(
                make_roll_bundle("opt1a:fast9", ps, true), rig, d0, d1);
            CHECK(sf.admissible && sf.trajectory_model == TrajectoryModel::kMatRolling &&
                  sf.speed_mps.has_value() && *sf.speed_mps > 8.0 &&
                  !sf.publish_eligible && !sf.validity.vla && !sf.vla_deg.has_value() &&
                  sf.reason == "MAT_ROLLING_VLA_WITHHELD",
                  "Fast 9.0 m/s MAT_ROLLING must remain publish_eligible=false and vla=nullopt");
        }

        // 3c. Noisy z_rms_linear > 1.0 mm 6-frame MAT_ROLLING -> MUST remain withheld!
        {
            std::vector<ScheduledPulse> ps;
            std::vector<BallDetection2D> d0, d1;
            // Alternating +/-1.3 mm Z noise over 100 ms (gravity_drop=49 mm -> z_rms_bal~7.3 mm,
            // z_rms_linear~1.3 mm <= 0.5*7.3 mm so still kMatRolling, but > 1.0 mm publish gate!)
            const double z_noisy[6] = {-0.0013, +0.0013, -0.0013, +0.0013, -0.0013, +0.0013};
            for (uint8_t f = 0; f < 6u; ++f) {
                const double t_us = f * 20000.0;
                const double t = t_us * 1e-6;
                const Vec3d pw = {-0.12 + 2.4 * t, 0.0, 0.021335 + z_noisy[f]};
                ps.push_back(ScheduledPulse{f, t_us, 25.0, t_us + 25.0 <= kAdcWatchWindowV175Us, f});
                d0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
                d1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
            }
            const V2ProcessedShot sn = ProcessJoinedShotBundle(
                make_roll_bundle("opt1a:noisyz", ps, true), rig, d0, d1);
            CHECK(sn.admissible && sn.trajectory_model == TrajectoryModel::kMatRolling &&
                  !sn.publish_eligible && !sn.validity.vla && !sn.vla_deg.has_value() &&
                  sn.reason == "MAT_ROLLING_VLA_WITHHELD",
                  "Noisy z_rms_linear > 1.0 mm MAT_ROLLING must remain publish_eligible=false and vla=nullopt");
        }

        // 3d. DRY (!bundle.publish_eligible) 6-frame MAT_ROLLING -> MUST remain withheld!
        {
            std::vector<ScheduledPulse> ps;
            std::vector<BallDetection2D> d0, d1;
            for (uint8_t f = 0; f < 6u; ++f) {
                const double t_us = f * 15000.0;
                const double t = t_us * 1e-6;
                const Vec3d pw = {-0.12 + 2.4 * t, 0.0, 0.021335};
                ps.push_back(ScheduledPulse{f, t_us, 25.0, t_us + 25.0 <= kAdcWatchWindowV175Us, f});
                d0.push_back(project_det(rig.cam0, R_c0_w, rig.t_world_cam0, pw, f));
                d1.push_back(project_det(rig.cam1, R_c1_w, t_w_cam1, pw, f));
            }
            const V2ProcessedShot sd = ProcessJoinedShotBundle(
                make_roll_bundle("opt1a:dry", ps, false), rig, d0, d1);
            CHECK(sd.admissible && sd.trajectory_model == TrajectoryModel::kMatRolling &&
                  !sd.publish_eligible && !sd.validity.vla && !sd.vla_deg.has_value() &&
                  sd.reason == "MAT_ROLLING_VLA_WITHHELD",
                  "DRY MAT_ROLLING (!bundle.publish_eligible) must remain publish_eligible=false and vla=nullopt");
        }
    }
}

// ---------------------------------------------------------------------------
// 38. SW-2: Stage-C (C4) -> Tier-2 Seed Leak Fix (B4), 12-bit Anscombe sqrt
//     Tone-Map (C2) in MakeSurfaceInputNormalized, and adc_asym_q8 End-to-End
// ---------------------------------------------------------------------------
void TestSw2StageCSeedLeakAnscombeAndAdcAsym() {
    // --- Part 1: Stage-C (C4) -> Tier-2 Seed Leak Fix (B4) ---
    {
        constexpr double kRpmToRad = 2.0 * kPi / 60.0;
        StereoRigCalibration rig{};
        rig.cam0.fx = rig.cam0.fy = 2400.0;
        rig.cam0.cx = 800.0;
        rig.cam0.cy = 700.0;
        rig.cam0.width = 1600;
        rig.cam0.height = 1400;
        rig.cam0.validated = true;
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.70, 0.20};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.18, 0.0};
        rig.world_registered = true;
        const Mat3d R_c0_w = MatTranspose(rig.R_world_from_cam0);
        const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
        const Mat3d R_c1_w = MatTranspose(R_wc1);
        const Vec3d shift1 = MatMulVec(R_wc1, rig.t_10);
        const Vec3d t_w_cam1 = {
            rig.t_world_cam0[0] - shift1[0],
            rig.t_world_cam0[1] - shift1[1],
            rig.t_world_cam0[2] - shift1[2],
        };

        auto project_ball = [&](const CameraIntrinsics& cam, const Mat3d& R_cw, const Vec3d& t_wc,
                                const Vec3d& pw, uint8_t frame_idx) {
            const Vec3d pc = MatMulVec(R_cw, {pw[0] - t_wc[0], pw[1] - t_wc[1], pw[2] - t_wc[2]});
            BallDetection2D det{};
            det.cx_px = cam.fx * (pc[0] / pc[2]) + cam.cx;
            det.cy_px = cam.fy * (pc[1] / pc[2]) + cam.cy;
            det.radius_px = cam.fx * (0.021335 / pc[2]);
            det.confidence = 0.96f;
            det.blur_px = 1.8;
            det.texture_score = 32.0;
            det.clipped = false;
            det.frame_index = frame_idx;
            return det;
        };
        auto world_omega_to_R_mid = [&](CameraRole role, const Vec3d& p1_w, const Vec3d& p2_w,
                                        const Vec3d& omega_w, double dt_sec) {
            const Mat3d R_wc = (role == CameraRole::kCam0) ? rig.R_world_from_cam0 : R_wc1;
            const Mat3d R_cw = (role == CameraRole::kCam0) ? R_c0_w : R_c1_w;
            const Vec3d t_wc = (role == CameraRole::kCam0) ? rig.t_world_cam0 : t_w_cam1;
            const Vec3d p1_c = MatMulVec(R_cw, {p1_w[0] - t_wc[0], p1_w[1] - t_wc[1], p1_w[2] - t_wc[2]});
            const Vec3d p2_c = MatMulVec(R_cw, {p2_w[0] - t_wc[0], p2_w[1] - t_wc[1], p2_w[2] - t_wc[2]});
            const Mat3d R_wm = MatMul(R_wc, BuildCameraFromMidSpinBasis(p1_c, p2_c));
            const Vec3d om_mid = MatMulVec(MatTranspose(R_wm), omega_w);
            const Vec3d rvec = {om_mid[0] * dt_sec, om_mid[1] * dt_sec, om_mid[2] * dt_sec};
            const double ang = std::sqrt(rvec[0] * rvec[0] + rvec[1] * rvec[1] + rvec[2] * rvec[2]);
            if (ang < 1e-12) return Mat3d{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
            const double ux = rvec[0] / ang, uy = rvec[1] / ang, uz = rvec[2] / ang;
            const double c = std::cos(ang), s = std::sin(ang), t = 1.0 - c;
            return Mat3d{{
                {t * ux * ux + c,      t * ux * uy - s * uz, t * ux * uz + s * uy},
                {t * ux * uy + s * uz, t * uy * uy + c,      t * uy * uz - s * ux},
                {t * ux * uz - s * uy, t * uy * uz + s * ux, t * uz * uz + c},
            }};
        };
        auto build_airborne = [&](const std::string& key, const Vec3d& vel_w,
                                  const std::vector<ScheduledPulse>& pulses,
                                  std::vector<Vec3d>& wpts_out,
                                  std::vector<BallDetection2D>& d0_out,
                                  std::vector<BallDetection2D>& d1_out) {
            wpts_out.clear();
            d0_out.clear();
            d1_out.clear();
            for (const auto& p : pulses) {
                const double t = p.NominalMidpointUs() * 1e-6;
                const Vec3d pw = {-0.12 + vel_w[0] * t, vel_w[1] * t,
                                  0.04 + vel_w[2] * t - 0.5 * 9.80665 * t * t};
                wpts_out.push_back(pw);
                d0_out.push_back(project_ball(rig.cam0, R_c0_w, rig.t_world_cam0, pw, p.frame_index));
                d1_out.push_back(project_ball(rig.cam1, R_c1_w, t_w_cam1, pw, p.frame_index));
            }
            JoinedShotBundle jb{};
            jb.outcome = JoinOutcome::kJoinedClean;
            jb.generation = 80;
            jb.event_key = key;
            jb.trigger_kind = TriggerKind::kDetected;
            jb.strobe_mode = StrobeMode::kLive;
            jb.publish_eligible = true;
            jb.report = MakeCleanReport(0x181u, 80u, StrobeMode::kLive, TriggerKind::kDetected);
            jb.report->scheduled_pulses = pulses;
            return jb;
        };
        SameCameraSpinPredictFn pass1_miss = [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                                                const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
            return {false, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.15f, 0.0f};
        };

        // 1a. q5_g5-like low-VLA topspin (62.0 mph = 27.72 m/s, VLA = 2.93 deg < 3.0 deg):
        //     - pair 0 (dt=1800 us): BOTH cameras agree on genuine -670 RPM topspin (G1 rejects in C4,
        //       but stereo-agreed G1 MUST forward to Tier 2).
        //     - pair 1 (dt=350 us, evaluated FIRST by shortest-dt): cam0 returns a single-cam G1-rejected
        //       peak (-3500 RPM) with a bogus +1702.5 RPM extra_peak while cam1 misses -> non-agreed G1
        //       MUST NOT leak cam0's R_mid or extra_peak into Tier 2!
        {
            // 2-frame PIV schedule (matching 180_mf): pulses 0,1 on frame 0 (dt=1800 us -> 50 mm,
            // zero overlap), pulses 2,3 on frame 1 (dt=2250 us -> 62 mm, zero overlap), so pair 1
            // crosses frame 0 -> frame 1 with dt=350 us and zero overlap (evaluated FIRST in Stage C).
            const std::vector<ScheduledPulse> pulses = {
                {0,    0.0, 20.0, true, 0},
                {1, 1800.0, 20.0, true, 0},
                {2, 2150.0, 20.0, true, 1},
                {3, 4400.0, 20.0, true, 1},
            };
            const double spd = 62.0 / 2.23693629;
            const double vla_rad = 2.93 * kPi / 180.0;
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> d0, d1;
            auto jb = build_airborne("sw2:b4:q5_g5",
                                     {spd * std::cos(vla_rad), 0.0, spd * std::sin(vla_rad)},
                                     pulses, wpts, d0, d1);
            jb.report->frame_count = 2;
            jb.report->strobe_frames = 2;
            auto idx_of = [&](CameraRole role, const BallDetection2D& det) -> size_t {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                for (size_t k = 0; k < arr.size(); ++k) {
                    if (std::abs(det.cx_px - arr[k].cx_px) < 1.5 && std::abs(det.cy_px - arr[k].cy_px) < 1.5) {
                        return k;
                    }
                }
                return 99u;
            };

            const Vec3d true_omega = {0.0, 670.0 * kRpmToRad, -1091.0 * kRpmToRad};
            const Vec3d bad_g1_omega = {0.0, 3500.0 * kRpmToRad, 0.0};
            const Vec3d leak_omega = {0.0, -1702.5 * kRpmToRad, 0.0};
            const double dt1 = (pulses[2].NominalMidpointUs() - pulses[1].NominalMidpointUs()) * 1e-6;
            const Mat3d R_bad_c0_p1 = world_omega_to_R_mid(CameraRole::kCam0, wpts[1], wpts[2], bad_g1_omega, dt1);
            const Mat3d R_leak_c0_p1 = world_omega_to_R_mid(CameraRole::kCam0, wpts[1], wpts[2], leak_omega, dt1);

            bool saw_pair1_c4_eval = false;
            SameCameraSpinWidePredictFn c4_q5 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                    const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const size_t k = idx_of(role, a);
                const double dt = (pulses[k + 1].NominalMidpointUs() - pulses[k].NominalMidpointUs()) * 1e-6;
                if (k == 1u) {
                    saw_pair1_c4_eval = true;
                    if (role == CameraRole::kCam0) {
                        SpinPredictionOutput sp{};
                        sp.ok = true;
                        sp.R_mid = R_bad_c0_p1;
                        sp.match_score = 0.64f;
                        sp.peak_margin = 0.16f;
                        sp.extra_peaks.push_back({R_leak_c0_p1, 0.61f});
                        return sp;
                    }
                    return {false, {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}, 0.20f, 0.0f};
                }
                return {true, world_omega_to_R_mid(role, wpts[k], wpts[k + 1], true_omega, dt), 0.66f, 0.20f};
            };

            bool saw_leaked_pair1_seed = false;
            V2SpinExtraCallbacks extra{};
            extra.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b_det,
                                            const Vec3d&, const Vec3d&, const std::vector<Mat3d>& cands) {
                const size_t ka = idx_of(role, a);
                const size_t kb = idx_of(role, b_det);
                const double dt = (pulses[kb].NominalMidpointUs() - pulses[ka].NominalMidpointUs()) * 1e-6;
                const Mat3d R_true = world_omega_to_R_mid(role, wpts[ka], wpts[kb], true_omega, dt);
                const Mat3d R_bad = world_omega_to_R_mid(role, wpts[ka], wpts[kb], bad_g1_omega, dt);
                const Mat3d R_leak = world_omega_to_R_mid(role, wpts[ka], wpts[kb], leak_omega, dt);
                std::vector<float> sc;
                sc.reserve(cands.size());
                for (const auto& R : cands) {
                    const bool hits_bad_or_leak = (dt >= 0.0015) &&
                        (So3GeodesicAngleDeg(R, R_bad) < 1.0 || So3GeodesicAngleDeg(R, R_leak) < 1.0);
                    if (hits_bad_or_leak) {
                        saw_leaked_pair1_seed = true;
                        sc.push_back(0.99f);
                    } else if (So3GeodesicAngleDeg(R, R_true) < 1.0) {
                        sc.push_back(0.76f);
                    } else {
                        sc.push_back(0.05f);
                    }
                }
                return sc;
            };

            const V2ProcessedShot s_q5 = ProcessJoinedShotBundle(jb, rig, d0, d1, {}, pass1_miss, {}, c4_q5, extra);
            CHECK(saw_pair1_c4_eval, "Stage C must actually evaluate pair 1 (dt=350 us)");
            CHECK(!saw_leaked_pair1_seed,
                  "Non-agreed Stage-C G1-rejected peak and its extra_peaks MUST NOT leak into Tier-2 seeds");
            CHECK(s_q5.admissible && s_q5.validity.spin &&
                  s_q5.spin_source == "TIER2_JOINT_OMEGA_STEREO" &&
                  s_q5.back_spin_rpm.has_value() && std::abs(*s_q5.back_spin_rpm - (-670)) <= 20,
                  "Blocking non-agreed Stage-C G1 seed leak must rescue stereo-agreed low-VLA topspin via Tier 2");
        }

        // 1b. G2 near-identity alias (fast airborne 62.6 mph, VLA 14.5 deg, all pairs non-aliased
        //     < 3.512 ms so Stage D's aliased harvester does not run) MUST NOT leak R_mid or
        //     extra_peaks into Tier 2 even when both cameras agree on the alias!
        {
            const std::vector<ScheduledPulse> pulses = {
                {0,    0.0, 20.0, true, 0},
                {1, 1600.0, 20.0, true, 0},
                {2, 3400.0, 20.0, true, 0},
            };
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> d0, d1;
            const auto jb = build_airborne("sw2:b4:g2_block", {27.1, 0.0, 7.0}, pulses, wpts, d0, d1);
            const Mat3d I3 = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
            const Vec3d g2_extra_omega = {800.0 * kRpmToRad, -2400.0 * kRpmToRad, 1500.0 * kRpmToRad};
            auto idx_of = [&](CameraRole role, const BallDetection2D& det) -> size_t {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                for (size_t k = 0; k < arr.size(); ++k) {
                    if (std::abs(det.cx_px - arr[k].cx_px) < 1.5 && std::abs(det.cy_px - arr[k].cy_px) < 1.5) {
                        return k;
                    }
                }
                return 99u;
            };

            bool saw_g2_c4_eval = false;
            SameCameraSpinWidePredictFn c4_g2 = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                    const Vec3d& v1, const Vec3d& v2, const Mat3d*) -> SpinPredictionOutput {
                saw_g2_c4_eval = true;
                const size_t k = idx_of(role, a);
                const double dt = (pulses[k + 1].NominalMidpointUs() - pulses[k].NominalMidpointUs()) * 1e-6;
                SpinPredictionOutput sp{};
                sp.ok = true;
                sp.R_mid = ComposeSpinAtMidpoint(I3, v1, v2);
                sp.match_score = (role == CameraRole::kCam0) ? 0.56f : 0.48f;
                sp.peak_margin = 0.22f;
                sp.extra_peaks.push_back({world_omega_to_R_mid(role, wpts[k], wpts[k + 1], g2_extra_omega, dt), 0.54f});
                return sp;
            };

            size_t first_batch_size = 0;
            bool saw_g2_extra_seed = false;
            V2SpinExtraCallbacks extra{};
            extra.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b_det,
                                            const Vec3d&, const Vec3d&, const std::vector<Mat3d>& cands) {
                if (first_batch_size == 0u) first_batch_size = cands.size();
                const size_t ka = idx_of(role, a);
                const size_t kb = idx_of(role, b_det);
                const double dt = (pulses[kb].NominalMidpointUs() - pulses[ka].NominalMidpointUs()) * 1e-6;
                const Mat3d R_extra = world_omega_to_R_mid(role, wpts[ka], wpts[kb], g2_extra_omega, dt);
                std::vector<float> sc;
                sc.reserve(cands.size());
                for (const auto& R : cands) {
                    if (So3GeodesicAngleDeg(R, R_extra) < 1.5) {
                        saw_g2_extra_seed = true;
                        sc.push_back(0.92f);  // Would falsely lock Tier 2 if leaked!
                    } else {
                        sc.push_back(0.05f);
                    }
                }
                return sc;
            };
            const V2ProcessedShot s_g2 = ProcessJoinedShotBundle(jb, rig, d0, d1, {}, pass1_miss, {}, c4_g2, extra);
            CHECK(saw_g2_c4_eval, "Stage C must evaluate the G2 near-identity alias pairs");
            CHECK(s_g2.admissible && !s_g2.validity.spin &&
                  !saw_g2_extra_seed && first_batch_size == 27u &&
                  std::find(s_g2.spin_rejection_reasons.begin(), s_g2.spin_rejection_reasons.end(),
                            "PASS2_C4_NEAR_IDENTITY_ALIAS") != s_g2.spin_rejection_reasons.end(),
                  "G2-rejected near-identity alias (and its extra_peaks) MUST NOT leak seeds into Tier 2");
        }

        // 1c. Invalid ests[ci] (match_score < 0.35 -> ests[ci].valid == false) MUST NOT leak seeds,
        //     while a clean non-rejected valid Stage-C pair (low margin, !reject_g1 && !reject_g2) DOES seed Tier 2.
        {
            // Pair 0 must clear Tier 2's zero-overlap gate (44.8 mm travel vs 42.67 mm diameter).
            const std::vector<ScheduledPulse> pulses = {
                {0,    0.0, 20.0, true, 0},
                {1, 1750.0, 20.0, true, 0},
                {2, 3700.0, 20.0, true, 0},
                {3, 6100.0, 20.0, true, 0},
            };
            std::vector<Vec3d> wpts;
            std::vector<BallDetection2D> d0, d1;
            const auto jb = build_airborne("sw2:b4:valid_vs_invalid", {25.0, 0.0, 5.5}, pulses, wpts, d0, d1);
            auto idx_of = [&](CameraRole role, const BallDetection2D& det) -> size_t {
                const auto& arr = (role == CameraRole::kCam0) ? d0 : d1;
                for (size_t k = 0; k < arr.size(); ++k) {
                    if (std::abs(det.cx_px - arr[k].cx_px) < 1.5 && std::abs(det.cy_px - arr[k].cy_px) < 1.5) {
                        return k;
                    }
                }
                return 99u;
            };
            const Vec3d good_omega = {0.0, -3200.0 * kRpmToRad, 0.0};
            const Vec3d lowsc_omega = {0.0, -5800.0 * kRpmToRad, 0.0};
            bool saw_lowsc_c4 = false;
            bool saw_lowsc_obs = false;

            SameCameraSpinWidePredictFn c4_low = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                                     const Vec3d&, const Vec3d&, const Mat3d*) -> SpinPredictionOutput {
                const size_t k = idx_of(role, a);
                const double dt = (pulses[k + 1].NominalMidpointUs() - pulses[k].NominalMidpointUs()) * 1e-6;
                SpinPredictionOutput sp{};
                sp.ok = true;
                if (k == 0u && role == CameraRole::kCam1) {
                    // Below kMinCorrobScore (0.35) -> ests[1].valid == false -> must not seed Tier 2.
                    saw_lowsc_c4 = true;
                    sp.R_mid = world_omega_to_R_mid(role, wpts[k], wpts[k + 1], lowsc_omega, dt);
                    sp.match_score = 0.22f;
                    sp.peak_margin = 0.02f;
                    return sp;
                }
                // Valid forward backspin, low margin (< 0.08) -> fails Stage-C lock, MUST seed Tier 2.
                sp.R_mid = world_omega_to_R_mid(role, wpts[k], wpts[k + 1], good_omega, dt);
                sp.match_score = 0.56f;
                sp.peak_margin = 0.03f;
                return sp;
            };

            bool saw_lowsc_seed = false;
            V2SpinExtraCallbacks extra{};
            extra.spin_batch_score_fn = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D& b_det,
                                            const Vec3d&, const Vec3d&, const std::vector<Mat3d>& cands) {
                const size_t ka = idx_of(role, a);
                const size_t kb = idx_of(role, b_det);
                if (role == CameraRole::kCam1 && ka == 0u && kb == 1u) saw_lowsc_obs = true;
                const double dt = (pulses[kb].NominalMidpointUs() - pulses[ka].NominalMidpointUs()) * 1e-6;
                const Mat3d R_good = world_omega_to_R_mid(role, wpts[ka], wpts[kb], good_omega, dt);
                const Mat3d R_low = world_omega_to_R_mid(role, wpts[ka], wpts[kb], lowsc_omega, dt);
                std::vector<float> sc;
                sc.reserve(cands.size());
                for (const auto& R : cands) {
                    if (So3GeodesicAngleDeg(R, R_low) < 1.5) saw_lowsc_seed = true;
                    sc.push_back(So3GeodesicAngleDeg(R, R_good) < 1.0 ? 0.78f : 0.05f);
                }
                return sc;
            };
            const V2ProcessedShot s_ok = ProcessJoinedShotBundle(jb, rig, d0, d1, {}, pass1_miss, {}, c4_low, extra);
            CHECK(saw_lowsc_c4 && saw_lowsc_obs,
                  "Invalid-peak fixture must exercise the same cam1 pair in Stage C and Tier 2");
            CHECK(!saw_lowsc_seed,
                  "Invalid ests[ci] (match_score < 0.35) MUST NOT forward seeds into Tier 2");
            CHECK(s_ok.admissible && s_ok.validity.spin &&
                  s_ok.spin_source == "TIER2_JOINT_OMEGA_STEREO" &&
                  s_ok.back_spin_rpm.has_value() && std::abs(*s_ok.back_spin_rpm - 3200) <= 30,
                  "Valid non-rejected Stage-C peaks must continue seeding Tier 2 cleanly");
        }
    }

    // --- Part 2: 12-bit sqrt Anscombe Tone-Map (C2) in MakeSurfaceInputNormalized ---
#ifdef PITRAC_HAVE_OPENCV
    {
        constexpr int kSize = 128;
        constexpr float kRadius = 56.0f;
        const float cx = kSize / 2.0f;
        const float cy = kSize / 2.0f;

        // Synthetic crop containing:
        // - Symmetric +14% bright highlight at (cx-16, cy) and -14% dark dip at (cx+16, cy)
        //   (both strictly below legacy kGlareLevel=1.15 so MakeSurfaceInput stays valid & linear),
        // - Clamped glare spike (> 1.35 * local) at (cx, cy-24),
        // - Negative float pixel (-50.0f) at (cx, cy+24) and zero pixel (0.0f) at (cx+6, cy+24).
        cv::Mat crop(kSize, kSize, CV_32FC1, cv::Scalar(0.0f));
        for (int r = 0; r < kSize; ++r) {
            float* row = crop.ptr<float>(r);
            const float dy = static_cast<float>(r) - cy;
            for (int c = 0; c < kSize; ++c) {
                const float dx = static_cast<float>(c) - cx;
                if (std::hypot(dx, dy) <= kRadius) {
                    const float pos_d2 = (dx + 16.0f) * (dx + 16.0f) + dy * dy;
                    const float neg_d2 = (dx - 16.0f) * (dx - 16.0f) + dy * dy;
                    const float bump = 0.14f * std::exp(-pos_d2 / (2.0f * 2.5f * 2.5f))
                                     - 0.14f * std::exp(-neg_d2 / (2.0f * 2.5f * 2.5f));
                    float v = 400.0f * (1.0f + bump);
                    if (std::hypot(dx, dy + 24.0f) <= 2.5f) {
                        v = 2400.0f;  // glare (> 1.35)
                    }
                    row[c] = v;
                }
            }
        }
        crop.at<float>(static_cast<int>(cy + 24.0f), static_cast<int>(cx)) = -50.0f;
        crop.at<float>(static_cast<int>(cy + 24.0f), static_cast<int>(cx + 6.0f)) = 0.0f;

        const auto leg = golf_sim::spin_surface::MakeSurfaceInput(crop, kRadius, kSize);
        const auto norm = golf_sim::spin_surface::MakeSurfaceInputNormalized(crop, kRadius, kSize);

        for (int r = 0; r < kSize; ++r) {
            for (int c = 0; c < kSize; ++c) {
                const float nv = norm.value.at<float>(r, c);
                const float nm = norm.valid.at<float>(r, c);
                CHECK(std::isfinite(nv) && std::abs(nv) <= 1.0f && (nm == 0.0f || nm == 1.0f) &&
                      (nm > 0.5f || nv == 0.0f),
                      "MakeSurfaceInputNormalized must stay finite, bounded in [-1,1], and zeroed where invalid");
            }
        }
        // Glare (> 1.35) remains strictly masked by exact linear glare detection.
        CHECK(norm.valid.at<float>(static_cast<int>(cy - 24.0f), static_cast<int>(cx)) == 0.0f,
              "Glare spike (> 1.35) must remain masked in MakeSurfaceInputNormalized");

        const int pr = static_cast<int>(cy);
        const int pc = static_cast<int>(cx - 16.0f);
        const int nr = static_cast<int>(cy);
        const int nc = static_cast<int>(cx + 16.0f);
        const float leg_pos = leg.value.at<float>(pr, pc);
        const float leg_neg = leg.value.at<float>(nr, nc);
        const float norm_pos = norm.value.at<float>(pr, pc);
        const float norm_neg = norm.value.at<float>(nr, nc);

        // 1) MakeSurfaceInput remains strictly linear and unchanged (symmetric +/-0.73 on +/-14% bumps).
        CHECK(leg.valid.at<float>(pr, pc) > 0.5f && leg.valid.at<float>(nr, nc) > 0.5f &&
              leg_pos >= 0.68f && std::abs(leg_pos + leg_neg) <= (1.0f / 127.0f) + 1e-4f,
              "MakeSurfaceInput must remain unchanged and linear (leg_pos=" +
              std::to_string(leg_pos) + ", leg_neg=" + std::to_string(leg_neg) + ")");

        // 2) MakeSurfaceInputNormalized compresses bright highlights relative to linear fr
        //    and relative to equal-amplitude dark dips (strict concavity of sqrt).
        CHECK(norm.valid.at<float>(pr, pc) > 0.5f && norm.valid.at<float>(nr, nc) > 0.5f &&
              norm_pos > 0.15f && norm_pos < 0.60f * leg_pos && norm_pos < std::abs(norm_neg),
              "MakeSurfaceInputNormalized Anscombe sqrt must compress bright highlights relative to linear fr (norm_pos=" +
              std::to_string(norm_pos) + ", norm_neg=" + std::to_string(norm_neg) +
              ", leg_pos=" + std::to_string(leg_pos) + ")");
    }
#else
    std::cout << "[INFO] Skipping OpenCV SW-2 Anscombe sqrt checks (host CMake built without OpenCV)\n";
#endif

    // --- Part 3: adc_asym_q8 End-to-End (board client, telemetry log, meta.json round-trip) ---
    {
        const std::string base_rpc =
            R"({"ok":true,"data":{"seq":11,"t_ms":2000100,"mcu_session":42,"host_generation":3,)"
            R"("live":true,"test":false,"end_name":"FIRED","t_cam_ns":1800000,"speed_valid":true,"speed_mps":40.0,)"
            R"("adc_peak":3500,"adc_baseline":55,"adc_sat_samples":12,)";
        const std::string tail_rpc =
            R"("pulses":[{"t_rise_us":0,"width_us":20,"peak_ma":9000}]}})";

        std::optional<BoardShotReport> parsed;
        std::string err;

        // Signed int16 round-trip boundaries in ParseShotReportResponseJson
        for (const int16_t val : {int16_t{-32768}, int16_t{-128}, int16_t{0}, int16_t{32767}}) {
            const std::string rpc = base_rpc + "\"adc_asym_q8\":" + std::to_string(static_cast<int>(val)) + "," + tail_rpc;
            CHECK(ParseShotReportResponseJson(rpc, parsed, err) && parsed.has_value() &&
                  parsed->adc_asym_q8.has_value() && *parsed->adc_asym_q8 == val,
                  "ParseShotReportResponseJson must accept int16 adc_asym_q8=" + std::to_string(val) + ": " + err);
        }

        // Absent and null in ParseShotReportResponseJson -> std::nullopt
        CHECK(ParseShotReportResponseJson(base_rpc + tail_rpc, parsed, err) && parsed.has_value() &&
              !parsed->adc_asym_q8.has_value(),
              "Absent adc_asym_q8 must parse as std::nullopt");
        CHECK(ParseShotReportResponseJson(base_rpc + "\"adc_asym_q8\":null," + tail_rpc, parsed, err) &&
              parsed.has_value() && !parsed->adc_asym_q8.has_value(),
              "Null adc_asym_q8 must parse as std::nullopt");

        // Verify FormatReportTelemetry logs asym_q8=<val> when set and omits it when absent.
        for (const std::optional<int16_t> asym_opt : {std::optional<int16_t>{int16_t{-128}}, std::optional<int16_t>{std::nullopt}}) {
            auto v4l2_u = std::make_unique<FakeV4L2Ops>();
            V4L2Mira220Backend backend(std::move(v4l2_u), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
            PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "f0", true};
            PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "f1", true};
            std::string serr;
            CHECK(backend.OpenAndCommission(c0, c1, serr), serr);

            FakeBoardClient fboard;
            fboard.fw_version_str = "1.81";
            fboard.ticket_session = 889001u;
            fboard.arm_ack_ns = 1000000000LL;
            int64_t sclock = 1000;
            BoardV4SessionConfig scfg{};
            scfg.mode = SessionMode::kLive;
            scfg.ready_gate.require_ready_ball = false;
            scfg.joiner_cfg.join_deadline_ms = 60;
            scfg.joiner_cfg.heartbeat_interval_ms = 200;
            scfg.joiner_cfg.max_idle_wait_ms = 500;

            std::vector<std::string> warnings;
            BoardV4SessionHooks shooks{};
            shooks.log = [&](const std::string& lvl, const std::string& msg) {
                if (lvl == "warning") warnings.push_back(msg);
            };
            StereoRigCalibration srig{};
            srig.cam0.fx = srig.cam0.fy = 2380.0;
            srig.cam0.cx = 800.0;
            srig.cam0.cy = 700.0;
            srig.cam0.validated = true;
            srig.cam1 = srig.cam0;
            srig.world_registered = true;
            BoardV4SessionController ctrl(backend, fboard, srig, scfg, shooks,
                                          [&]() { sclock += 20; return sclock; });
            CHECK(ctrl.Start(serr), serr);
            fboard.on_arm = [&](bool, uint32_t) {
                if (!fboard.reports.empty()) return;
                BoardShotReport r{};
                r.mcu_session = fboard.ticket_session;
                r.shot_seq = 77u;
                r.trigger_kind = TriggerKind::kDetected;
                r.strobe_mode = StrobeMode::kLive;
                r.cam_outcome = CamHandshakeOutcome::kAborted;
                r.completion_state = BurstCompletionState::kAborted;
                r.mcu_end_name = "REFUSED";
                r.adc_sat_samples = uint16_t{4};
                r.adc_asym_q8 = asym_opt;
                fboard.reports.push_back(r);
                fboard.mcu_armed = false;
            };
            const SessionStepReport sr = ctrl.StepOnce();
            CHECK(sr.join_outcome == JoinOutcome::kShotRefusedOrAborted,
                  "Expected non-clean REFUSED join to emit FormatReportTelemetry warning");
            bool found_warn = false;
            for (const auto& w : warnings) {
                if (w.find("Board v4 non-clean join") != std::string::npos && w.find("sat=4") != std::string::npos) {
                    found_warn = true;
                    if (asym_opt.has_value()) {
                        CHECK(w.find(" asym_q8=-128") != std::string::npos,
                              "FormatReportTelemetry must append asym_q8=-128 when present, got: " + w);
                    } else {
                        CHECK(w.find("asym_q8=") == std::string::npos,
                              "FormatReportTelemetry must omit asym_q8 when std::nullopt, got: " + w);
                    }
                }
            }
            CHECK(found_warn, "Missing expected FormatReportTelemetry warning line");
        }

        // Out-of-range and non-integer non-null values MUST fail closed in ParseShotReportResponseJson
        const char* const invalid_asym[] = {
            "32768", "-32769", "12.0", "12e0", "12.0000001", "-32768.0000001", "32767.0000000000001",
            "12.5", "1.5", "9223372036854775808", "-9223372036854775809", "1e500", "1e-500",
            "\"12\"", "true", "{}", "[]"
        };
        for (const char* bad_asym : invalid_asym) {
            const std::string bad_rpc = base_rpc + "\"adc_asym_q8\":" + bad_asym + "," + tail_rpc;
            CHECK(!ParseShotReportResponseJson(bad_rpc, parsed, err) && !parsed.has_value() && !err.empty(),
                  std::string("ParseShotReportResponseJson MUST fail closed on invalid adc_asym_q8=") + bad_asym);
        }

        // meta.json round-trip across [-32768, -128, 0, 32767], null, legacy-absent, and fail-closed OOB/type
        auto make_meta_bundle = [&](std::optional<int16_t> asym) {
            JoinedShotBundle jb{};
            jb.outcome = JoinOutcome::kJoinedClean;
            jb.generation = 5;
            jb.event_key = "sw2:asym";
            jb.trigger_kind = TriggerKind::kDetected;
            jb.strobe_mode = StrobeMode::kLive;
            jb.publish_eligible = true;
            BoardShotReport r = MakeCleanReport(0x181u, 5u, StrobeMode::kLive, TriggerKind::kDetected);
            r.adc_sat_samples = uint16_t{9};
            r.adc_asym_q8 = asym;
            r.scheduled_pulses = {{0, 0.0, 20.0, true}, {1, 1500.0, 20.0, true}};
            jb.report = r;

            V2ProcessedShot shot{};
            shot.event_key = jb.event_key;
            shot.admissible = true;
            shot.publish_eligible = true;
            shot.reconstruction_mode = ReconstructionMode::kStereo;
            shot.trajectory_model = TrajectoryModel::kAirborneBallistic;
            shot.reason = "STEREO_SOLVED";

            DatasetArchiveMetadata ameta{};
            ameta.tag = "sw2_asym";
            ameta.captured_utc = "2026-12-20T00:00:00Z";
            ameta.flight_dir_horiz_world = Vec3d{1.0, 0.0, 0.0};
            ameta.enable_c4 = true;
            ameta.input_source = "raw12";
            ameta.session_id = "sess-sw2";
            DatasetArchiveFileRefs frefs{"cam0.raw12", "cam1.raw12", "cam0_grey8.pgm", "cam1_grey8.pgm", {}};
            return SerializeDatasetShotMetaJson(jb, {}, {}, shot, frefs, ameta);
        };

        for (const int16_t val : {int16_t{-32768}, int16_t{-128}, int16_t{0}, int16_t{32767}}) {
            const std::string mj = make_meta_bundle(val);
            CHECK(mj.find("\"adc_asym_q8\":" + std::to_string(static_cast<int>(val))) != std::string::npos,
                  "meta.json must serialize adc_asym_q8=" + std::to_string(val));
            ReplayShotMetadata pm{};
            CHECK(ParseDatasetShotMetaJson(mj, pm, err) && pm.bundle.report.has_value() &&
                  pm.bundle.report->adc_asym_q8.has_value() && *pm.bundle.report->adc_asym_q8 == val &&
                  pm.legacy_missing_fields.empty(),
                  "meta.json must round-trip adc_asym_q8=" + std::to_string(val) + ": " + err);
        }

        // Null adc_asym_q8 round-trip
        const std::string mj_null = make_meta_bundle(std::nullopt);
        CHECK(mj_null.find("\"adc_asym_q8\":null") != std::string::npos,
              "meta.json must serialize absent adc_asym_q8 as null");
        {
            ReplayShotMetadata pm_null{};
            CHECK(ParseDatasetShotMetaJson(mj_null, pm_null, err) && pm_null.bundle.report.has_value() &&
                  !pm_null.bundle.report->adc_asym_q8.has_value() && pm_null.legacy_missing_fields.empty(),
                  "meta.json null adc_asym_q8 must stay std::nullopt without legacy_missing_fields");
        }

        // Legacy meta.json without "adc_asym_q8" key at all -> std::nullopt AND NOT added to legacy_missing_fields
        {
            std::string mj_legacy = mj_null;
            const std::string needle = ",\"adc_asym_q8\":null";
            const size_t pos = mj_legacy.find(needle);
            CHECK(pos != std::string::npos, "Expected ,\"adc_asym_q8\":null in meta.json");
            mj_legacy.erase(pos, needle.size());
            ReplayShotMetadata pm_leg{};
            CHECK(ParseDatasetShotMetaJson(mj_legacy, pm_leg, err) && pm_leg.bundle.report.has_value() &&
                  !pm_leg.bundle.report->adc_asym_q8.has_value() && pm_leg.legacy_missing_fields.empty(),
                  "Legacy meta.json omitting adc_asym_q8 must parse cleanly with 0 legacy_missing_fields: " + err);
        }

        // Fail-closed rejection of 32768, -32769, fractional, and wrong types in meta.json
        for (const char* bad_val : invalid_asym) {
            std::string mj_bad = mj_null;
            const std::string needle = "\"adc_asym_q8\":null";
            const size_t pos = mj_bad.find(needle);
            CHECK(pos != std::string::npos, "Expected adc_asym_q8:null token");
            mj_bad.replace(pos, needle.size(), std::string("\"adc_asym_q8\":") + bad_val);
            ReplayShotMetadata pm_bad{};
            CHECK(!ParseDatasetShotMetaJson(mj_bad, pm_bad, err) && !err.empty(),
                  std::string("ParseDatasetShotMetaJson MUST fail closed on adc_asym_q8=") + bad_val);
        }
    }
}

// ---------------------------------------------------------------------------
// Suite 39: SW-3 Configurable Mira220 Vertical ROI (H = 1400 | 1000 | 900)
// ---------------------------------------------------------------------------
void TestSw3VerticalRoiIntrinsicsBackendAndArchive() {
    // 1. ApplyRoiToRigCalibration mathematical invariance (< 1e-9 mm 3D, < 1e-9 px projection/Sampson)
    {
        StereoRigCalibration full_rig{};
        full_rig.cam0 = {1600, 1400, 1235.4, 1239.1, 804.2, 698.6, {-0.082, 0.031, 0.0004, -0.0006, -0.005}, true};
        full_rig.cam1 = {1600, 1400, 1231.8, 1236.2, 793.5, 706.4, {-0.079, 0.028, -0.0003, 0.0005, -0.004}, true};
        const double pitch = -21.9 * kPi / 180.0;
        const double cp = std::cos(pitch), sp = std::sin(pitch);
        full_rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, cp, sp}, {0.0, -sp, cp}}};
        full_rig.t_10 = {0.0012, 0.2174, 0.0887};
        full_rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        full_rig.t_world_cam0 = {0.0, 0.0, 0.0616};
        full_rig.world_registered = true;

        // Default (0, 1400, 0, 1400) is an exact bit-identical no-op
        {
            StereoRigCalibration noop_rig = full_rig;
            std::string err;
            CHECK(ApplyRoiToRigCalibration(noop_rig, 0u, 1400u, 0u, 1400u, &err),
                  "Default full-frame ROI must succeed as no-op: " + err);
            CHECK(noop_rig.cam0.cy == full_rig.cam0.cy && noop_rig.cam0.height == 1400 &&
                  noop_rig.cam1.cy == full_rig.cam1.cy && noop_rig.cam1.height == 1400,
                  "Default ROI must leave rig bit-identical");
        }

        // Test asymmetric per-camera vertical offsets for both H=900 and H=1000
        struct RoiCase { uint32_t y0, y1, h; };
        for (const RoiCase rc : {RoiCase{260u, 240u, 900u}, RoiCase{180u, 220u, 1000u}}) {
            StereoRigCalibration roi_rig = full_rig;
            std::string err;
            CHECK(ApplyRoiToRigCalibration(roi_rig, rc.y0, rc.h, rc.y1, rc.h, &err),
                  "ApplyRoiToRigCalibration failed for valid ROI: " + err);
            CHECK(roi_rig.cam0.height == static_cast<int>(rc.h) &&
                  roi_rig.cam1.height == static_cast<int>(rc.h),
                  "ROI rig heights must update");
            CHECK(roi_rig.cam0.fx == full_rig.cam0.fx && roi_rig.cam0.fy == full_rig.cam0.fy &&
                  roi_rig.cam0.cx == full_rig.cam0.cx && roi_rig.cam0.dist == full_rig.cam0.dist &&
                  roi_rig.cam1.fx == full_rig.cam1.fx && roi_rig.cam1.fy == full_rig.cam1.fy &&
                  roi_rig.cam1.cx == full_rig.cam1.cx && roi_rig.cam1.dist == full_rig.cam1.dist &&
                  roi_rig.R_10 == full_rig.R_10 && roi_rig.t_10 == full_rig.t_10 &&
                  roi_rig.R_world_from_cam0 == full_rig.R_world_from_cam0 &&
                  roi_rig.t_world_cam0 == full_rig.t_world_cam0,
                  "ApplyRoiToRigCalibration must leave fx/fy/cx/dist/R_10/t_10/world untouched");

            // Double-applying to an already-cropped rig must fail closed without mutating
            const double cy0_before = roi_rig.cam0.cy;
            CHECK(!ApplyRoiToRigCalibration(roi_rig, rc.y0, rc.h, rc.y1, rc.h, &err) &&
                  roi_rig.cam0.cy == cy0_before,
                  "Double-applying ApplyRoiToRigCalibration must fail closed");

            // Exact 3D world projection -> crop -> stereo reconstruction invariance
            const Vec3d P_w = {0.072, 0.445, 0.085};
            const Vec3d dw = {
                P_w[0] - full_rig.t_world_cam0[0],
                P_w[1] - full_rig.t_world_cam0[1],
                P_w[2] - full_rig.t_world_cam0[2],
            };
            const Vec3d P_cam0 = MatMulVec(MatTranspose(full_rig.R_world_from_cam0), dw);
            const Vec3d R10_P0 = MatMulVec(full_rig.R_10, P_cam0);
            const Vec3d P_cam1 = {
                R10_P0[0] + full_rig.t_10[0],
                R10_P0[1] + full_rig.t_10[1],
                R10_P0[2] + full_rig.t_10[2],
            };

            const Vec2d uv0_full = ProjectDistortedPixel(full_rig.cam0, P_cam0);
            const Vec2d uv1_full = ProjectDistortedPixel(full_rig.cam1, P_cam1);
            const Vec2d uv0_crop = {uv0_full[0], uv0_full[1] - static_cast<double>(rc.y0)};
            const Vec2d uv1_crop = {uv1_full[0], uv1_full[1] - static_cast<double>(rc.y1)};

            // ProjectDistortedPixel on shifted rig matches shifted pixel to < 1e-9 px
            const Vec2d proj0_roi = ProjectDistortedPixel(roi_rig.cam0, P_cam0);
            const Vec2d proj1_roi = ProjectDistortedPixel(roi_rig.cam1, P_cam1);
            CHECK_NEAR(proj0_roi[0], uv0_crop[0], 1e-9, "CAM0 ROI u projection invariance");
            CHECK_NEAR(proj0_roi[1], uv0_crop[1], 1e-9, "CAM0 ROI v projection invariance");
            CHECK_NEAR(proj1_roi[0], uv1_crop[0], 1e-9, "CAM1 ROI u projection invariance");
            CHECK_NEAR(proj1_roi[1], uv1_crop[1], 1e-9, "CAM1 ROI v projection invariance");

            const TriangulatedPoint tri_full = TriangulateStereoPoint(full_rig, uv0_full, uv1_full);
            const TriangulatedPoint tri_roi = TriangulateStereoPoint(roi_rig, uv0_crop, uv1_crop);
            CHECK(tri_full.valid && tri_roi.valid, "Both full and ROI triangulations must succeed");
            for (int axis = 0; axis < 3; ++axis) {
                const double diff_mm = std::abs(tri_roi.point_world_m[axis] - P_w[axis]) * 1000.0;
                CHECK(diff_mm < 1e-9, "ROI reconstructed 3D world point must match P_w to < 1e-9 mm");
                const double delta_mm = std::abs(tri_roi.point_world_m[axis] - tri_full.point_world_m[axis]) * 1000.0;
                CHECK(delta_mm < 1e-9, "ROI vs full 3D point must agree to < 1e-9 mm");
            }
            CHECK_NEAR(tri_roi.sampson_px, tri_full.sampson_px, 1e-9, "Sampson error must match to < 1e-9 px");
            CHECK(tri_roi.reproj_cam0_px < 1e-9 && tri_roi.reproj_cam1_px < 1e-9,
                  "ROI reprojection errors must be < 1e-9 px");
        }

        // Fail-closed invalid ROI inputs never mutate rig
        for (const auto& [y0, h0, y1, h1] : std::vector<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>>{
                 {0u, 63u, 0u, 63u},
                 {0u, 902u, 0u, 902u},
                 {501u, 900u, 0u, 900u},
                 {504u, 900u, 0u, 900u},
                 {0u, 1404u, 0u, 1404u},
             }) {
            StereoRigCalibration bad_rig = full_rig;
            std::string err;
            CHECK(!ApplyRoiToRigCalibration(bad_rig, y0, h0, y1, h1, &err) && !err.empty(),
                  "Invalid ROI must fail closed in ApplyRoiToRigCalibration");
            CHECK(bad_rig.cam0.cy == full_rig.cam0.cy && bad_rig.cam0.height == 1400 &&
                  bad_rig.cam1.cy == full_rig.cam1.cy && bad_rig.cam1.height == 1400,
                  "Rejected ApplyRoiToRigCalibration must leave rig unmutated");
        }
    }

    // 2. V4L2Mira220Backend ROI validation, ValidateBufferMeta at H=900/1000, needed_vblank at H=900,
    //    per-camera roi_y propagation, and unpatched-driver .set_selection fail-closed vs fallback.
    {
        auto v4l2_ptr = std::make_unique<FakeV4L2Ops>();
        auto* v4l2 = v4l2_ptr.get();
        V4L2Mira220Backend backend(
            std::move(v4l2_ptr),
            std::make_unique<FakeI2COps>(),
            std::make_unique<FakeLockOps>(),
            "/tmp/test_sw3_roi.lock");

        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "mira220 10-0054", "", "", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "mira220 11-0054", "", "", true};
        std::string err;
        CHECK(backend.OpenAndCommission(c0, c1, err), "Commission failed: " + err);

        // Valid ROI values
        CHECK(backend.SetVerticalRoi(0u, 1400u, &err) && backend.ActiveHeight() == 1400u && backend.ActiveRoiY() == 0u,
              "1400 ROI valid");
        CHECK(backend.SetVerticalRoi(200u, 1000u, &err) && backend.ActiveHeight() == 1000u && backend.ActiveRoiY() == 200u,
              "1000 ROI valid");
        CHECK(backend.SetVerticalRoi(260u, 240u, 900u, &err) &&
              backend.ActiveWidth() == 1600u && backend.ActiveHeight() == 900u &&
              backend.ActiveRoiY(CameraRole::kCam0) == 260u && backend.ActiveRoiY(CameraRole::kCam1) == 240u,
              "900 asymmetric ROI valid");

        // Fail-closed invalid ROI leaves previous (260, 240, 900) untouched
        for (const auto& [ry, rh] : std::vector<std::pair<uint32_t, uint32_t>>{
                 {0u, 63u}, {0u, 902u}, {501u, 900u}, {504u, 900u}, {0u, 1404u}}) {
            err.clear();
            CHECK(!backend.SetVerticalRoi(ry, rh, &err) && !err.empty(),
                  "Invalid ROI must fail closed in SetVerticalRoi");
            CHECK(backend.ActiveHeight() == 900u &&
                  backend.ActiveRoiY(CameraRole::kCam0) == 260u &&
                  backend.ActiveRoiY(CameraRole::kCam1) == 240u,
                  "Failed SetVerticalRoi must not mutate active ROI");
        }

        // ValidateBufferMeta at H=900 and H=1000 (GREY8 and RAW12 2400*H)
        for (const uint32_t h : {900u, 1000u}) {
            const V4L2BufferMeta g8 = MakeValidMeta(1, 1000LL, CapturePixelFormat::kGrey8, h, 200u);
            CHECK(V4L2Mira220Backend::ValidateBufferMeta(g8, CapturePixelFormat::kGrey8, false, 0, err, h),
                  "Valid GREY8 cropped meta must pass: " + err);
            const V4L2BufferMeta r12 = MakeValidMeta(2, 2000LL, CapturePixelFormat::kRaw12P, h, 200u);
            CHECK(r12.bytes_used == 2400u * h, "RAW12 cropped bytes_used must be 2400 * roi_h");
            CHECK(V4L2Mira220Backend::ValidateBufferMeta(r12, CapturePixelFormat::kRaw12P, false, 0, err, h),
                  "Valid RAW12 cropped meta must pass: " + err);
            V4L2BufferMeta trunc = r12;
            trunc.bytes_used = 2400u * h - 1u;
            CHECK(!V4L2Mira220Backend::ValidateBufferMeta(trunc, CapturePixelFormat::kRaw12P, false, 0, err, h),
                  "Truncated RAW12 cropped buffer must fail");
            V4L2BufferMeta wrong_h = MakeValidMeta(3, 3000LL, CapturePixelFormat::kGrey8, 1400u, 0u);
            CHECK(!V4L2Mira220Backend::ValidateBufferMeta(wrong_h, CapturePixelFormat::kGrey8, false, 0, err, h),
                  "1400-row buffer must fail when active ROI height is cropped");
        }

        // EnterFreeRunningMode needed_vblank at H=900: exposure_us=25000 -> exp_lines=3156 -> vblank=3156+11-900=2267
        CHECK(backend.EnterFreeRunningMode(CapturePixelFormat::kRaw12P, 25000u, 0u, err),
              "EnterFreeRunningMode at H=900 failed: " + err);
        CHECK(v4l2->media_height["/dev/media0"] == 900u && v4l2->media_roi_y["/dev/media0"] == 260u &&
              v4l2->media_height["/dev/media1"] == 900u && v4l2->media_roi_y["/dev/media1"] == 240u,
              "Per-camera ROI height and roi_y must reach ConfigureMediaGraph");
        const auto& crop0 = v4l2->requested_crops.at(c0.media_device);
        const auto& crop1 = v4l2->requested_crops.at(c1.media_device);
        CHECK(crop0.left == 21 && crop0.top == 292 && crop0.width == 1600 && crop0.height == 900 &&
              crop1.left == 21 && crop1.top == 272 && crop1.width == 1600 && crop1.height == 900,
              "S_SELECTION uses native top 32 + per-camera roi_y exactly once");
        CHECK(v4l2->last_exp_lines["/dev/video8"] == 3156u &&
              v4l2->last_vblank["/dev/video8"] == (3156u + 11u - 900u),
              "EnterFreeRunningMode needed_vblank at H=900 must equal exp_lines + 11 - 900");

        // Short exposure at H=900 clamps vblank cleanly to floor 18
        CHECK(backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, 1000u, 0u, err),
              "Short-exposure EnterFreeRunningMode at H=900 failed: " + err);
        CHECK(v4l2->last_vblank["/dev/video8"] == 18u, "Short exposure at H=900 must clamp vblank to 18");

        // The fake's initial zero-offset frames are NOT the requested crop.
        RawFrame rf0{}, rf1{};
        CHECK(backend.PollAndDequeue(CameraRole::kCam0, 50, rf0) && !rf0.valid &&
              rf0.error.find("roi_y") != std::string::npos, "Offset zero must not be treated as missing");
        CHECK(backend.PollAndDequeue(CameraRole::kCam1, 50, rf1) && !rf1.valid,
              "CAM1 mismatched offset must fail closed");

        // Dequeued frames populate per-camera RawFrame::roi_y
        v4l2->queues["/dev/video8"].push_back(MakeValidMeta(100, 5000000LL, CapturePixelFormat::kGrey8, 900u, 260u));
        v4l2->queues["/dev/video0"].push_back(MakeValidMeta(101, 5000000LL, CapturePixelFormat::kGrey8, 900u, 240u));
        CHECK(backend.PollAndDequeue(CameraRole::kCam0, 50, rf0) && rf0.valid && rf0.sequence == 100u &&
              rf0.height == 900u && rf0.roi_y == 260u,
              "CAM0 dequeued frame must carry height=900 and roi_y=260");
        CHECK(backend.PollAndDequeue(CameraRole::kCam1, 50, rf1) && rf1.valid && rf1.sequence == 101u &&
              rf1.height == 900u && rf1.roi_y == 240u,
              "CAM1 dequeued frame must carry height=900 and roi_y=240");
        CHECK(!backend.EnterSlaveTriggeredMode(err) && err.find("roi_y") != std::string::npos,
              "Reject mismatched warmup before switching to slave");
        v4l2->warmup_roi_y[c0.video_device] = 260u;
        v4l2->warmup_roi_y[c1.video_device] = 240u;
        CHECK(backend.EnterSlaveTriggeredMode(err), "Asymmetric cropped slave warmup: " + err);
        v4l2->warmup_roi_y.clear();

        // Fail-closed unpatched driver (.set_selection returns ENOTTY/EINVAL) on non-default ROI
        for (const int unpatched_err : {ENOTTY, EINVAL}) {
            v4l2->selection_errno = unpatched_err;
            CHECK(!backend.EnterSlaveTriggeredMode(err) && err.find("VIDIOC_SUBDEV_S_SELECTION") != std::string::npos,
                  "Unpatched driver ENOTTY/EINVAL must fail closed on non-default ROI");
            CHECK(!backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, 10000u, 0u, err),
                  "Unpatched driver ENOTTY/EINVAL must fail closed in free-running mode on non-default ROI");
        }
        // Driver returning mismatched crop rect on non-default ROI must fail closed
        v4l2->selection_errno = 0;
        v4l2->selection_override_rect = SubdevCropRect{21, 32, 1600u, 1400u};
        CHECK(!backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, 10000u, 0u, err) &&
              err.find("mismatched crop") != std::string::npos,
              "Driver ignoring crop selection must fail closed on non-default ROI");
        v4l2->selection_override_rect.reset();

        // Graceful fallback on default (roi_y=0, roi_h=1400) when unpatched driver returns ENOTTY/EINVAL
        CHECK(backend.SetVerticalRoi(0u, 1400u, &err), "Restore default 1400 ROI");
        for (const int unpatched_err : {ENOTTY, EINVAL}) {
            v4l2->selection_errno = unpatched_err;
            CHECK(backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, 10000u, 0u, err),
                  "Default (0, 1400) must gracefully tolerate ENOTTY/EINVAL from unpatched stock mira220.ko: " + err);
            CHECK(backend.EnterSlaveTriggeredMode(err),
                  "Slave mode at default (0, 1400) must tolerate ENOTTY/EINVAL from unpatched stock mira220.ko: " + err);
        }
        // Unexpected transport error (EIO) fails closed even on default (0, 1400)
        v4l2->selection_errno = EIO;
        CHECK(!backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, 10000u, 0u, err),
              "Unexpected EIO on S_SELECTION must fail closed even on (0, 1400)");
        v4l2->selection_errno = 0;
        backend.Close();
    }

    // 3. Hardware profile + env ROI resolution & IsBallInReadyZone with active cam_height=900
    {
        namespace fs = std::filesystem;
        const fs::path tmp_prof = fs::temp_directory_path() / "pitrac_sw3_hw_profile_test.conf";
        {
            std::ofstream ofs(tmp_prof);
            ofs << "HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n"
                << "PITRAC_V4_ROI_HEIGHT=1000\nPITRAC_V4_CAM0_ROI_Y=180\nPITRAC_V4_CAM1_ROI_Y=200\n";
        }
        const auto hp = ResolveRuntimeHardwareProfile(4, tmp_prof.string());
        fs::remove(tmp_prof);
        CHECK(hp.ok && hp.IsBoardV4() && hp.roi_configured &&
              hp.roi_height == 1000u && hp.cam0_roi_y == 180u && hp.cam1_roi_y == 200u,
              "Hardware profile must parse optional vertical ROI keys: " + hp.error);

        uint32_t rh = 0, y0 = 0, y1 = 0;
        std::string err;
        CHECK(ResolveBoardV4VerticalRoi(hp, nullptr, nullptr, nullptr, rh, y0, y1, err) &&
              rh == 1000u && y0 == 180u && y1 == 200u,
              "ResolveBoardV4VerticalRoi should inherit profile defaults");
        CHECK(ResolveBoardV4VerticalRoi(hp, "900", "260", "240", rh, y0, y1, err) &&
              rh == 900u && y0 == 260u && y1 == 240u,
              "Env must override profile ROI values");
        CHECK(!ResolveBoardV4VerticalRoi(hp, "902", "260", "240", rh, y0, y1, err),
              "Invalid env roi_h=902 must fail closed");
        CHECK(!ResolveBoardV4VerticalRoi(hp, "900", "501", "240", rh, y0, y1, err),
              "Odd env roi_y=501 must fail closed");
        CHECK(!ResolveBoardV4VerticalRoi(hp, "900", "502", "240", rh, y0, y1, err),
              "OOB env roi_y+roi_h=1402 must fail closed");
        CHECK(!ResolveBoardV4VerticalRoi(hp, "", nullptr, nullptr, rh, y0, y1, err) &&
              !ResolveBoardV4VerticalRoi(hp, nullptr, "", nullptr, rh, y0, y1, err) &&
              !ResolveBoardV4VerticalRoi(hp, nullptr, nullptr, "", rh, y0, y1, err),
              "Empty ROI overrides are invalid, not absent");
        CHECK(ResolveBoardV4VerticalRoi(hp, "64", "1336", "0", rh, y0, y1, err) &&
              rh == 64u && y0 == 1336u && y1 == 0u, "Minimum height and last legal offset");
        bool found = false;
        const std::string prefix = R"({"ok":true,"data":{"roi_height":900,"cam0_roi_y":260,"cam1_roi_y":)";
        CHECK(LoadCamdStatusRoiFromJson(prefix + "240}}\n", rh, y0, y1, found, err) &&
              found && rh == 900u && y0 == 260u && y1 == 240u, "Adopt complete daemon ROI");
        for (const char* suffix : {"2", "240.5}}", "-2}}", "241}}", "502}}", "null}}"}) {
            CHECK(!LoadCamdStatusRoiFromJson(prefix + suffix, rh, y0, y1, found, err) &&
                  !found && y1 == 240u, "Never adopt a partial or invalid daemon ROI");
        }
        CHECK(LoadCamdStatusRoiFromJson(R"({"ok":true,"data":{"discovered":true}})",
                                       rh, y0, y1, found, err) && !found && rh == 900u,
              "Legacy daemon must leave local configuration untouched");

        ReadyBallGateConfig rg{};
        BallDetection2D det{};
        det.cx_px = 600.0;
        det.cy_px = 870.0;
        det.radius_px = 40.0;
        det.confidence = 0.90f;
        CHECK(IsBallInReadyZone(det, rg, 1400u), "Ball at y=870,r=40 fits in 1400");
        CHECK(!IsBallInReadyZone(det, rg, 900u), "Ball at y=870,r=40 clips bottom of 900 ROI");
        det.cy_px = 840.0;
        CHECK(IsBallInReadyZone(det, rg, 900u), "Ball at y=840,r=40 fits cleanly inside 900 ROI");
    }

    // 4. meta.json round-trip (cam0_roi_y=260, cam1_roi_y=240, height=900), legacy absent/null compat,
    //    fail-closed OOB/invalid roi_y, and ApplyReplayShotRoiToRig cross-frame disagreement fail-closed.
    {
        auto make_roi_bundle = [&](uint32_t h, uint32_t y0, uint32_t y1, bool multiframe) {
            JoinedShotBundle jb{};
            jb.outcome = JoinOutcome::kJoinedClean;
            jb.generation = 7;
            jb.event_key = "sw3:roi";
            jb.trigger_kind = TriggerKind::kDetected;
            jb.strobe_mode = StrobeMode::kLive;
            jb.publish_eligible = true;

            BoardShotReport r = MakeCleanReport(0x182u, 7u, StrobeMode::kLive, TriggerKind::kDetected);
            r.frame_count = multiframe ? 2u : 1u;
            r.strobe_frames = multiframe ? 2u : 1u;
            r.frame_period_us = 7550u;
            r.scheduled_pulses = {{0, 0.0, 15.0, true, 0}, {1, 7550.0, 15.0, true, multiframe ? uint8_t{1} : uint8_t{0}}};
            jb.report = r;

            auto mk_frame = [&](CameraRole role, uint32_t ry, uint32_t seq) {
                RawFrame f{};
                f.role = role;
                f.width = 1600u;
                f.height = h;
                f.roi_y = ry;
                f.bytes_per_line = 1600u;
                f.bytes_used = 1600u * h;
                f.format = CapturePixelFormat::kGrey8;
                f.sequence = seq;
                f.timestamp_monotonic_ns = 1000000LL * static_cast<int64_t>(seq);
                f.bit_depth = 12;
                f.is_linear = true;
                f.pedestal12 = 228;
                f.digital_gain = 4;
                f.valid = true;
                return f;
            };
            jb.cam0_frame = mk_frame(CameraRole::kCam0, y0, 10u);
            jb.cam1_frame = mk_frame(CameraRole::kCam1, y1, 10u);
            if (multiframe) {
                jb.cam0_frames = {*jb.cam0_frame, mk_frame(CameraRole::kCam0, y0, 11u)};
                jb.cam1_frames = {*jb.cam1_frame, mk_frame(CameraRole::kCam1, y1, 11u)};
            }

            V2ProcessedShot shot{};
            shot.event_key = jb.event_key;
            shot.admissible = true;
            shot.publish_eligible = true;
            shot.reconstruction_mode = ReconstructionMode::kStereo;
            shot.trajectory_model = TrajectoryModel::kAirborneBallistic;
            shot.reason = "STEREO_SOLVED";

            DatasetArchiveMetadata ameta{};
            ameta.tag = "sw3_roi";
            ameta.captured_utc = "2026-12-20T20:00:00Z";
            ameta.flight_dir_horiz_world = Vec3d{1.0, 0.0, 0.0};
            ameta.enable_c4 = true;
            ameta.input_source = "raw12";
            ameta.session_id = "sess-sw3";

            DatasetArchiveFileRefs frefs{};
            frefs.cam0_raw12_file = "cam0.raw12";
            frefs.cam1_raw12_file = "cam1.raw12";
            frefs.cam0_grey8_file = "cam0_grey8.pgm";
            frefs.cam1_grey8_file = "cam1_grey8.pgm";
            if (multiframe) {
                frefs.frames = {
                    {0, "cam0.raw12", "cam1.raw12", "cam0_grey8.pgm", "cam1_grey8.pgm"},
                    {1, "cam0_f1.raw12", "cam1_f1.raw12", "cam0_f1_grey8.pgm", "cam1_f1_grey8.pgm"},
                };
            }
            return SerializeDatasetShotMetaJson(jb, {}, {}, shot, frefs, ameta);
        };

        // Round-trip cropped multi-frame shot (cam0_roi_y=260, cam1_roi_y=240, height=900)
        const std::string mj_crop = make_roi_bundle(900u, 260u, 240u, true);
        CHECK(mj_crop.find("\"roi_y\":260") != std::string::npos &&
              mj_crop.find("\"roi_y\":240") != std::string::npos &&
              mj_crop.find("\"cam0_roi_y\":260") != std::string::npos &&
              mj_crop.find("\"cam1_roi_y\":240") != std::string::npos,
              "Serialized meta.json must include roi_y and cam0_roi_y/cam1_roi_y");
        ReplayShotMetadata pm_crop{};
        std::string err;
        CHECK(ParseDatasetShotMetaJson(mj_crop, pm_crop, err), "Parse cropped meta.json failed: " + err);
        CHECK(pm_crop.cam0_height == 900u && pm_crop.cam0_roi_y == 260u &&
              pm_crop.cam1_height == 900u && pm_crop.cam1_roi_y == 240u &&
              pm_crop.frames.size() == 2u &&
              pm_crop.frames[0].cam0_roi_y == 260u && pm_crop.frames[0].cam1_roi_y == 240u &&
              pm_crop.frames[1].cam0_roi_y == 260u && pm_crop.frames[1].cam1_roi_y == 240u &&
              pm_crop.legacy_missing_fields.empty(),
              "Parsed cropped meta.json must round-trip all ROI fields with 0 legacy_missing_fields");

        // ApplyReplayShotRoiToRig succeeds once and shifts cy cleanly
        StereoRigCalibration replay_rig{};
        replay_rig.cam0 = {1600, 1400, 1235.0, 1239.0, 800.0, 700.0, {}, true};
        replay_rig.cam1 = {1600, 1400, 1232.0, 1236.0, 795.0, 705.0, {}, true};
        CHECK(ApplyReplayShotRoiToRig(pm_crop, replay_rig, err), "ApplyReplayShotRoiToRig failed: " + err);
        CHECK(replay_rig.cam0.height == 900 && replay_rig.cam0.cy == 440.0 &&
              replay_rig.cam1.height == 900 && replay_rig.cam1.cy == 465.0,
              "ApplyReplayShotRoiToRig must apply exact per-camera ROI shift");

        // Cross-frame ROI disagreement within one shot fails closed
        ReplayShotMetadata pm_conflict = pm_crop;
        pm_conflict.frames[1].cam0_roi_y = 280u;
        StereoRigCalibration conflict_rig{};
        conflict_rig.cam0 = {1600, 1400, 1235.0, 1239.0, 800.0, 700.0, {}, true};
        conflict_rig.cam1 = {1600, 1400, 1232.0, 1236.0, 795.0, 705.0, {}, true};
        CHECK(!ApplyReplayShotRoiToRig(pm_conflict, conflict_rig, err) && !err.empty() &&
              conflict_rig.cam0.height == 1400,
              "Conflicting per-frame ROI within a single shot must fail closed");
        for (const char* replacement : {"", ",\"cam1_roi_y\":null"}) {
            std::string mixed = mj_crop;
            const std::string field = ",\"cam1_roi_y\":240";
            mixed.replace(mixed.rfind(field), field.size(), replacement);
            ReplayShotMetadata parsed{};
            CHECK(ParseDatasetShotMetaJson(mixed, parsed, err) && parsed.frames.size() == 2u &&
                  parsed.frames[1].cam1_roi_y == 0u && parsed.legacy_missing_fields.empty(),
                  "Missing/null per-frame offset must default to zero, not inherit another frame");
            CHECK(!ApplyReplayShotRoiToRig(parsed, conflict_rig, err) && conflict_rig.cam1.height == 1400,
                  "Missing nonzero offset must trip the cross-frame check before mutating the rig");
        }
        for (const char* bad_h : {"900.5", "902", "4294968196", "-900", "\"900\""}) {
            std::string mixed = mj_crop;
            const std::string field = "\"cam0_height\":900";
            mixed.replace(mixed.rfind(field), field.size(), std::string("\"cam0_height\":") + bad_h);
            ReplayShotMetadata parsed{};
            CHECK(!ParseDatasetShotMetaJson(mixed, parsed, err),
                  "Invalid frame height must not inherit the parent height or wrap to 900");
        }
        pm_conflict = pm_crop;
        pm_conflict.frames[1].cam0_width = 800;
        CHECK(!ApplyReplayShotRoiToRig(pm_conflict, conflict_rig, err),
              "A resized view is not a full-width vertical ROI");

        // Legacy 1600x1400 meta.json with absent or null roi_y -> defaults to 0 without legacy_missing_fields
        const std::string mj_full = make_roi_bundle(1400u, 0u, 0u, false);
        {
            std::string mj_absent = mj_full;
            for (const std::string needle : {",\"roi_y\":0", ",\"cam0_roi_y\":0", ",\"cam1_roi_y\":0"}) {
                size_t p = 0;
                while ((p = mj_absent.find(needle, p)) != std::string::npos) {
                    mj_absent.erase(p, needle.size());
                }
            }
            ReplayShotMetadata pm_leg{};
            CHECK(ParseDatasetShotMetaJson(mj_absent, pm_leg, err) &&
                  pm_leg.cam0_roi_y == 0u && pm_leg.cam1_roi_y == 0u &&
                  pm_leg.cam0_height == 1400u && pm_leg.cam1_height == 1400u &&
                  pm_leg.legacy_missing_fields.empty(),
                  "Legacy meta.json omitting roi_y must default to 0 with 0 legacy_missing_fields: " + err);
            StereoRigCalibration leg_rig{};
            leg_rig.cam0 = {1600, 1400, 1235.0, 1239.0, 800.0, 700.0, {}, true};
            leg_rig.cam1 = {1600, 1400, 1232.0, 1236.0, 795.0, 705.0, {}, true};
            CHECK(ApplyReplayShotRoiToRig(pm_leg, leg_rig, err) &&
                  leg_rig.cam0.cy == 700.0 && leg_rig.cam0.height == 1400,
                  "Legacy 1600x1400 replay must be an exact no-op");
        }
        {
            std::string mj_null_roi = mj_full;
            size_t p = mj_null_roi.find("\"roi_y\":0");
            CHECK(p != std::string::npos, "Expected roi_y:0 in serialized full meta.json");
            mj_null_roi.replace(p, 9, "\"roi_y\":null");
            ReplayShotMetadata pm_null{};
            CHECK(ParseDatasetShotMetaJson(mj_null_roi, pm_null, err) &&
                  pm_null.cam0_roi_y == 0u && pm_null.legacy_missing_fields.empty(),
                  "null roi_y must default to 0 without legacy_missing_fields: " + err);
        }

        // Fail-closed OOB (roi_y + height > 1400), odd, negative, fractional, and non-integer roi_y
        for (const char* bad_roi : {"502", "600", "261", "-2", "260.5", "\"260\"", "true"}) {
            std::string mj_bad = mj_crop;
            const size_t p = mj_bad.find("\"roi_y\":260");
            CHECK(p != std::string::npos, "Expected roi_y:260");
            mj_bad.replace(p, 11, std::string("\"roi_y\":") + bad_roi);
            ReplayShotMetadata pm_bad{};
            CHECK(!ParseDatasetShotMetaJson(mj_bad, pm_bad, err) && !err.empty(),
                  std::string("ParseDatasetShotMetaJson MUST fail closed on roi_y=") + bad_roi);
        }
    }
}

void TestFirmwareV183ShotFramesTelemetryRoundTrip() {
    std::string err;

    auto make_rpc = [](const std::string& extra_sf_fields) {
        return std::string(R"({
            "ok": true,
            "data": {
                "seq": 31, "mcu_session": 1511506048, "host_generation": 7, "t_ms": 51000,
                "live": true, "test": false, "end_name": "FIRED", "t_cam_ns": 150000,
                "fw_version_str": "1.83",
                "pulses": [
                    {"t_rise_us": 0, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 0},
                    {"t_rise_us": 1800, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 0},
                    {"t_rise_us": 2100, "width_us": 20, "peak_ma": 9000, "unwatched": false, "frame_index": 1}
                ],
                "shot_frames": {
                    "frames_version": 1, "boot_session_id": 1511506048, "seq": 31,
                    "frame_count": 3, "strobe_frames": 2, "flags": 3, "n_pulses": 3,
                    "frame_gap_us": 280, "frame_period_us": 11500,
                    "hold0_us": 2400, "hold_rest_us": 10800, "bg_frame_index": 2,
                    "pulse_frame_idx": [0, 0, 1])") +
               extra_sf_fields +
               R"(
                }
            }
        })";
    };

    // 1) ParseShotReportResponseJson: positive lead_us, negative lead_us, extreme bounds
    {
        std::optional<BoardShotReport> rep;
        const std::string rpc_pos = make_rpc(
            R"(,"refine_reject_mask": 21, "mic_stalta_q8": 1280, "mic_200ms_peak_dev": 1840, )"
            R"("mic_200ms_lead_us": 14250, "mic_200ms_flags": 3, "reject_peak_dev": 912)");
        CHECK(ParseShotReportResponseJson(rpc_pos, rep, err) && rep.has_value(),
              "ParseShotReportResponseJson must accept v1.83 shot_frames telemetry: " + err);
        CHECK(rep->refine_reject_mask == 21u &&
              rep->mic_stalta_q8 == 1280u &&
              rep->mic_200ms_peak_dev == 1840u &&
              rep->mic_200ms_lead_us == 14250 &&
              rep->mic_200ms_flags == 3u &&
              rep->reject_peak_dev == 912u,
              "Parsed v1.83 positive telemetry fields must match exact values");

        const std::string rpc_neg = make_rpc(
            R"(,"refine_reject_mask": 65535, "mic_stalta_q8": 65535, "mic_200ms_peak_dev": 65535, )"
            R"("mic_200ms_lead_us": -2147483648, "mic_200ms_flags": 255, "reject_peak_dev": 65535)");
        CHECK(ParseShotReportResponseJson(rpc_neg, rep, err) && rep.has_value(),
              "ParseShotReportResponseJson must accept v1.83 boundary & INT32_MIN lead_us: " + err);
        CHECK(rep->refine_reject_mask == 65535u &&
              rep->mic_stalta_q8 == 65535u &&
              rep->mic_200ms_peak_dev == 65535u &&
              rep->mic_200ms_lead_us == std::numeric_limits<int32_t>::min() &&
              rep->mic_200ms_flags == 255u &&
              rep->reject_peak_dev == 65535u,
              "Parsed v1.83 boundary telemetry fields must match exact limits");

        const std::string rpc_max_lead = make_rpc(R"(,"mic_200ms_lead_us": 2147483647)");
        CHECK(ParseShotReportResponseJson(rpc_max_lead, rep, err) && rep.has_value() &&
              rep->mic_200ms_lead_us == std::numeric_limits<int32_t>::max() &&
              rep->refine_reject_mask == 0u && rep->mic_200ms_flags == 0u,
              "ParseShotReportResponseJson must accept INT32_MAX lead_us and default omitted keys to 0");

        // Legacy v1.80-v1.82 shot_frames JSON omitting all 6 keys -> clean 0 defaults
        CHECK(ParseShotReportResponseJson(make_rpc(""), rep, err) && rep.has_value(),
              "Legacy v1.80-v1.82 shot_frames omitting 1.83 keys must parse cleanly: " + err);
        CHECK(rep->refine_reject_mask == 0u &&
              rep->mic_stalta_q8 == 0u &&
              rep->mic_200ms_peak_dev == 0u &&
              rep->mic_200ms_lead_us == 0 &&
              rep->mic_200ms_flags == 0u &&
              rep->reject_peak_dev == 0u,
              "Legacy shot_frames without v1.83 keys must default all 6 fields to 0");

        // Fail-closed validation on out-of-range, negative unsigned, fractional, and wrong types
        const std::pair<const char*, const char*> bad_cases[] = {
            {"refine_reject_mask", "-1"},
            {"refine_reject_mask", "65536"},
            {"refine_reject_mask", "1.5"},
            {"refine_reject_mask", "1.0"},
            {"refine_reject_mask", "null"},
            {"refine_reject_mask", "\"1\""},
            {"mic_stalta_q8", "-1"},
            {"mic_stalta_q8", "65536"},
            {"mic_200ms_peak_dev", "65536"},
            {"mic_200ms_lead_us", "-2147483649"},
            {"mic_200ms_lead_us", "2147483648"},
            {"mic_200ms_lead_us", "-12.5"},
            {"mic_200ms_lead_us", "-01"},
            {"mic_200ms_lead_us", "1e0"},
            {"mic_200ms_lead_us", "null"},
            {"mic_200ms_lead_us", "true"},
            {"mic_200ms_flags", "01"},
            {"mic_200ms_flags", "-1"},
            {"mic_200ms_flags", "256"},
            {"reject_peak_dev", "-1"},
            {"reject_peak_dev", "65536"},
        };
        for (const auto& [field, val] : bad_cases) {
            std::optional<BoardShotReport> bad_rep;
            const std::string bad_rpc = make_rpc(std::string(",\"") + field + "\":" + val);
            CHECK(!ParseShotReportResponseJson(bad_rpc, bad_rep, err) && !bad_rep.has_value() && !err.empty(),
                  std::string("ParseShotReportResponseJson MUST fail closed on ") + field + "=" + val);
        }
    }

    // 2) SerializeDatasetShotMetaJson + ParseDatasetShotMetaJson round-trip & legacy compat
    {
        auto make_meta = [](uint16_t rej_mask, uint16_t stalta, uint16_t peak_dev,
                            int32_t lead_us, uint8_t mflags, uint16_t rej_peak) {
            JoinedShotBundle jb{};
            jb.outcome = JoinOutcome::kJoinedClean;
            jb.generation = 8;
            jb.event_key = "v183:telemetry";
            jb.trigger_kind = TriggerKind::kDetected;
            jb.strobe_mode = StrobeMode::kLive;
            jb.publish_eligible = true;

            BoardShotReport r = MakeCleanReport(0x183u, 8u, StrobeMode::kLive, TriggerKind::kDetected);
            r.frame_count = 3;
            r.strobe_frames = 2;
            r.frame_flags = kShotFrameFlagHasBg | kShotFrameFlagPivStraddle;
            r.frame_gap_us = 280;
            r.frame_period_us = 11500;
            r.hold0_us = 2400;
            r.hold_rest_us = 10800;
            r.bg_frame_index = uint8_t{2};
            r.refine_reject_mask = rej_mask;
            r.mic_stalta_q8 = stalta;
            r.mic_200ms_peak_dev = peak_dev;
            r.mic_200ms_lead_us = lead_us;
            r.mic_200ms_flags = mflags;
            r.reject_peak_dev = rej_peak;
            r.scheduled_pulses = {
                {0, 0.0, 20.0, true, 0},
                {1, 1800.0, 20.0, true, 0},
                {2, 2100.0, 20.0, true, 1},
            };
            jb.report = r;

            V2ProcessedShot shot{};
            shot.event_key = jb.event_key;
            shot.admissible = true;
            shot.publish_eligible = true;
            shot.reconstruction_mode = ReconstructionMode::kStereo;
            shot.trajectory_model = TrajectoryModel::kAirborneBallistic;
            shot.reason = "STEREO_SOLVED";

            DatasetArchiveMetadata ameta{};
            ameta.tag = "v183_telem";
            ameta.captured_utc = "2026-12-21T15:00:00Z";
            ameta.flight_dir_horiz_world = Vec3d{1.0, 0.0, 0.0};
            ameta.enable_c4 = true;
            ameta.input_source = "raw12";
            ameta.session_id = "sess-v183";
            DatasetArchiveFileRefs frefs{"cam0.raw12", "cam1.raw12", "cam0_grey8.pgm", "cam1_grey8.pgm", {}};
            return SerializeDatasetShotMetaJson(jb, {}, {}, shot, frefs, ameta);
        };

        struct Case {
            uint16_t rej_mask;
            uint16_t stalta;
            uint16_t peak_dev;
            int32_t lead_us;
            uint8_t mflags;
            uint16_t rej_peak;
        };
        const Case cases[] = {
            {0x0015u, 1280u, 1840u, 14250, 0x03u, 912u},
            {0x0123u, 0x0456u, 0x0789u, -123456, 0x07u, 0x0ABCu},
            {65535u, 65535u, 65535u, std::numeric_limits<int32_t>::min(), 255u, 65535u},
            {0u, 0u, 0u, std::numeric_limits<int32_t>::max(), 0u, 0u},
            {0u, 0u, 0u, 0, 0u, 0u},
        };
        for (const auto& tc : cases) {
            const std::string mj = make_meta(
                tc.rej_mask, tc.stalta, tc.peak_dev, tc.lead_us, tc.mflags, tc.rej_peak);
            CHECK(mj.find("\"refine_reject_mask\":" + std::to_string(tc.rej_mask)) != std::string::npos &&
                  mj.find("\"mic_stalta_q8\":" + std::to_string(tc.stalta)) != std::string::npos &&
                  mj.find("\"mic_200ms_peak_dev\":" + std::to_string(tc.peak_dev)) != std::string::npos &&
                  mj.find("\"mic_200ms_lead_us\":" + std::to_string(tc.lead_us)) != std::string::npos &&
                  mj.find("\"mic_200ms_flags\":" + std::to_string(static_cast<unsigned int>(tc.mflags))) != std::string::npos &&
                  mj.find("\"reject_peak_dev\":" + std::to_string(tc.rej_peak)) != std::string::npos,
                  "SerializeDatasetShotMetaJson must emit all 6 v1.83 telemetry keys under shot_frames");

            ReplayShotMetadata pm{};
            CHECK(ParseDatasetShotMetaJson(mj, pm, err) && pm.bundle.report.has_value() &&
                  pm.legacy_missing_fields.empty(),
                  "ParseDatasetShotMetaJson must reload v1.83 meta.json cleanly: " + err);
            const auto& rr = *pm.bundle.report;
            CHECK(rr.refine_reject_mask == tc.rej_mask &&
                  rr.mic_stalta_q8 == tc.stalta &&
                  rr.mic_200ms_peak_dev == tc.peak_dev &&
                  rr.mic_200ms_lead_us == tc.lead_us &&
                  rr.mic_200ms_flags == tc.mflags &&
                  rr.reject_peak_dev == tc.rej_peak,
                  "v1.83 meta.json round-trip must preserve all 6 telemetry fields exactly");
        }

        // Legacy pre-1.83 meta.json with shot_frames present but omitting all 6 new keys
        const std::string mj_zero = make_meta(0u, 0u, 0u, 0, 0u, 0u);
        const std::string block_6 =
            ",\"refine_reject_mask\":0,\"mic_stalta_q8\":0,\"mic_200ms_peak_dev\":0,"
            "\"mic_200ms_lead_us\":0,\"mic_200ms_flags\":0,\"reject_peak_dev\":0";
        const size_t bpos = mj_zero.find(block_6);
        CHECK(bpos != std::string::npos, "Expected exact 6-field v1.83 telemetry block in meta.json");
        std::string mj_legacy_182 = mj_zero;
        mj_legacy_182.erase(bpos, block_6.size());
        {
            ReplayShotMetadata pm_leg{};
            CHECK(ParseDatasetShotMetaJson(mj_legacy_182, pm_leg, err) &&
                  pm_leg.bundle.report.has_value() && pm_leg.legacy_missing_fields.empty(),
                  "Pre-1.83 meta.json omitting v1.83 keys must load cleanly with 0 legacy_missing_fields: " + err);
            const auto& rr = *pm_leg.bundle.report;
            CHECK(rr.refine_reject_mask == 0u && rr.mic_stalta_q8 == 0u &&
                  rr.mic_200ms_peak_dev == 0u && rr.mic_200ms_lead_us == 0 &&
                  rr.mic_200ms_flags == 0u && rr.reject_peak_dev == 0u,
                  "Pre-1.83 meta.json must default all 6 v1.83 telemetry fields to 0");
        }

        // Single-frame metadata can legitimately have no report. Its zero placeholders
        // must stay readable, but invalid telemetry must not bypass validation.
        ReplayShotMetadata no_report{};
        const std::string no_report_prefix = R"({"report":null,"shot_frames":{"frame_count":1)";
        CHECK(ParseDatasetShotMetaJson(no_report_prefix + block_6 + "}}", no_report, err) &&
              !no_report.bundle.report, "Zero telemetry must not create a missing report");
        CHECK(!ParseDatasetShotMetaJson(no_report_prefix + R"(,"mic_200ms_lead_us":42}})", no_report, err),
              "Nonzero telemetry cannot be silently discarded when the report is missing");

        // Fail-closed validation in ParseDatasetShotMetaJson for out-of-range / fractional / wrong types
        const std::pair<const char*, const char*> bad_meta_cases[] = {
            {"\"refine_reject_mask\":0", "\"refine_reject_mask\":-1"},
            {"\"refine_reject_mask\":0", "\"refine_reject_mask\":65536"},
            {"\"refine_reject_mask\":0", "\"refine_reject_mask\":1.0"},
            {"\"refine_reject_mask\":0", "\"refine_reject_mask\":null"},
            {"\"mic_stalta_q8\":0", "\"mic_stalta_q8\":65536"},
            {"\"mic_200ms_peak_dev\":0", "\"mic_200ms_peak_dev\":-5"},
            {"\"mic_200ms_lead_us\":0", "\"mic_200ms_lead_us\":-2147483649"},
            {"\"mic_200ms_lead_us\":0", "\"mic_200ms_lead_us\":2147483648"},
            {"\"mic_200ms_lead_us\":0", "\"mic_200ms_lead_us\":1.5"},
            {"\"mic_200ms_lead_us\":0", "\"mic_200ms_lead_us\":1e0"},
            {"\"mic_200ms_lead_us\":0", "\"mic_200ms_lead_us\":\"0\""},
            {"\"mic_200ms_flags\":0", "\"mic_200ms_flags\":256"},
            {"\"mic_200ms_flags\":0", "\"mic_200ms_flags\":-1"},
            {"\"reject_peak_dev\":0", "\"reject_peak_dev\":65536"},
        };
        for (const auto& [needle, repl] : bad_meta_cases) {
            std::string mj_bad = mj_zero;
            const size_t pos = mj_bad.find(needle);
            CHECK(pos != std::string::npos, std::string("Expected token in meta.json: ") + needle);
            mj_bad.replace(pos, std::strlen(needle), repl);
            ReplayShotMetadata pm_bad{};
            CHECK(!ParseDatasetShotMetaJson(mj_bad, pm_bad, err) && !err.empty(),
                  std::string("ParseDatasetShotMetaJson MUST fail closed on ") + repl);
            err.clear();
            CHECK(!ParseDatasetShotMetaJson(no_report_prefix + "," + repl + "}}", no_report, err) &&
                  !err.empty(), std::string("Missing report must not hide invalid telemetry: ") + repl);
        }

        // The old layout reader accepted integral JSON numbers without requiring
        // integer tokens. Only the new telemetry fields require the stricter syntax.
        err.clear();
        ReplayShotMetadata legacy{};
        CHECK(ParseDatasetShotMetaJson(
                  R"({"report":{},"shot_frames":{"frame_count":1,"strobe_frames":1.0,"hold0_us":2.4e3}})",
                  legacy, err) &&
              legacy.bundle.report && legacy.bundle.report->strobe_frames == 1u &&
              legacy.bundle.report->hold0_us == 2400u && legacy.bundle.report->mic_200ms_lead_us == 0,
              "Legacy frame layout must retain its pre-1.83 numeric compatibility: " + err);
    }
}

void TestMultiFrameShotHistoryCompositeAndTimingLog() {
    // 1) Multi-frame stroboscopic composite pixel-wise max strictly excludes bg_frame_index
    auto make_frame = [](CameraRole role, uint32_t w, uint32_t h, uint8_t fill) {
        RawFrame f{};
        f.role = role;
        f.width = w;
        f.height = h;
        f.bytes_per_line = w;
        f.bytes_used = w * h;
        f.format = CapturePixelFormat::kGrey8;
        f.valid = true;
        f.data.assign(static_cast<size_t>(w) * static_cast<size_t>(h), fill);
        return f;
    };

    JoinedShotBundle multi{};
    multi.outcome = JoinOutcome::kJoinedClean;
    multi.event_key = "v4:s1:g9/0";
    BoardShotReport rep = MakeCleanReport(0x182u, 9u, StrobeMode::kLive, TriggerKind::kDetected);
    rep.frame_count = 4;
    rep.strobe_frames = 3;
    rep.bg_frame_index = uint8_t{3};
    multi.report = rep;

    RawFrame c0_f0 = make_frame(CameraRole::kCam0, 4u, 2u, 10u);
    c0_f0.data[0] = 180u;
    RawFrame c0_f1 = make_frame(CameraRole::kCam0, 4u, 2u, 12u);
    c0_f1.data[3] = 210u;
    RawFrame c0_f2 = make_frame(CameraRole::kCam0, 4u, 2u, 15u);
    c0_f2.data[7] = 195u;
    RawFrame c0_bg = make_frame(CameraRole::kCam0, 4u, 2u, 250u);  // Bright marker in BG must be excluded!
    multi.cam0_frames = {c0_f0, c0_f1, c0_f2, c0_bg};
    multi.cam0_frame = c0_f0;

    RawFrame c1_f0 = make_frame(CameraRole::kCam1, 4u, 2u, 20u);
    c1_f0.data[1] = 160u;
    RawFrame c1_f1 = make_frame(CameraRole::kCam1, 4u, 2u, 25u);
    c1_f1.data[5] = 220u;
    RawFrame c1_f2 = make_frame(CameraRole::kCam1, 4u, 2u, 18u);
    RawFrame c1_bg = make_frame(CameraRole::kCam1, 4u, 2u, 255u);
    multi.cam1_frames = {c1_f0, c1_f1, c1_f2, c1_bg};
    multi.cam1_frame = c1_f0;

    const auto comp0 = BuildStroboscopicCompositeFrame(multi, CameraRole::kCam0);
    CHECK(comp0.has_value() && comp0->valid && comp0->width == 4u && comp0->height == 2u,
          "Multi-frame cam0 composite must be generated");
    CHECK(comp0->data[0] == 180u && comp0->data[1] == 15u && comp0->data[3] == 210u && comp0->data[7] == 195u,
          "cam0 composite must equal pixel-wise max of f0..f2 and exclude bg_frame_index=3 (250)");

    const auto comp1 = BuildStroboscopicCompositeFrame(multi, CameraRole::kCam1);
    CHECK(comp1.has_value() && comp1->data[1] == 160u && comp1->data[5] == 220u && comp1->data[0] == 25u,
          "cam1 composite must equal pixel-wise max of f0..f2 and exclude bg_frame_index=3 (255)");

    // PlanShotHistoryImages (empty-detection fallback): f0..fN first, then bg, then composite last
    const auto plan = PlanShotHistoryImages(multi);
    CHECK(plan.size() == 10u, "Expected 6 strobe frames + 2 bg frames + 2 composites");
    CHECK(plan[0].filename == "v4_shot_v4_s1_g9_0_cam0_f0.jpg" && plan[0].frame_index == uint8_t{0} && !plan[0].is_composite,
          "f0 cam0 must be first (never composite)");
    CHECK(plan[1].filename == "v4_shot_v4_s1_g9_0_cam1_f0.jpg" && plan[1].frame_index == uint8_t{0},
          "f0 cam1 must be second");
    CHECK(plan[6].filename == "v4_shot_v4_s1_g9_0_cam0_bg.jpg" && plan[6].is_bg,
          "bg cam0 must follow strobe frames");
    CHECK(plan[7].filename == "v4_shot_v4_s1_g9_0_cam1_bg.jpg" && plan[7].is_bg,
          "bg cam1 must follow bg cam0");
    CHECK(plan[8].filename == "v4_shot_v4_s1_g9_0_cam0_composite.jpg" && plan[8].is_composite,
          "Optional composite cam0 must be at tail");
    CHECK(plan[9].filename == "v4_shot_v4_s1_g9_0_cam1_composite.jpg" && plan[9].is_composite,
          "Optional composite cam1 must be last");

    // Ball-frame filtering: detections on f0 (cam0) and f2 (cam1) + ignored bg=3 & out-of-range=9
    BallDetection2D bd0{}; bd0.frame_index = 0;
    BallDetection2D bd2{}; bd2.frame_index = 2;
    BallDetection2D bd_bg{}; bd_bg.frame_index = 3;
    BallDetection2D bd_oob{}; bd_oob.frame_index = 9;
    const auto det_indices = CollectDetectedBallFrameIndices(multi, {bd0, bd_bg}, {bd2, bd0, bd_oob});
    CHECK(det_indices.size() == 2u && det_indices[0] == uint8_t{0} && det_indices[1] == uint8_t{2},
          "CollectDetectedBallFrameIndices must return sorted unique union excluding bg and OOB");

    const auto ball_plan = PlanShotHistoryImages(multi, det_indices);
    CHECK(ball_plan.size() == 8u, "Ball-filtered plan must omit blank f1 (4 ball + 2 bg + 2 composite)");
    CHECK(ball_plan[0].filename == "v4_shot_v4_s1_g9_0_cam0_f0.jpg" && ball_plan[0].frame_index == uint8_t{0},
          "First hero-eligible entry must be cam0_f0.jpg");
    CHECK(ball_plan[2].filename == "v4_shot_v4_s1_g9_0_cam0_f2.jpg" && ball_plan[2].frame_index == uint8_t{2},
          "Blank f1 must be omitted; f2 follows f0");
    CHECK(ball_plan[4].is_bg && ball_plan[6].is_composite,
          "bg precedes optional composite at tail");
    for (const auto& entry : ball_plan) {
        CHECK(entry.image_type != "f1", "Blank frame f1 must never appear in ball-filtered plan");
    }

    // Single ball-bearing frame omits redundant composite!
    const auto one_ball_plan = PlanShotHistoryImages(multi, {1});
    CHECK(one_ball_plan.size() == 4u &&
          one_ball_plan[0].filename == "v4_shot_v4_s1_g9_0_cam0_f1.jpg" &&
          one_ball_plan[1].filename == "v4_shot_v4_s1_g9_0_cam1_f1.jpg" &&
          one_ball_plan[2].is_bg && one_ball_plan[3].is_bg,
          "Single detected ball frame must emit only that frame pair + bg (no composite)");

    // Single-frame shot skips duplicate composite
    JoinedShotBundle single{};
    single.outcome = JoinOutcome::kJoinedClean;
    single.event_key = "v4:single";
    single.cam0_frame = make_frame(CameraRole::kCam0, 4u, 2u, 40u);
    single.cam1_frame = make_frame(CameraRole::kCam1, 4u, 2u, 50u);
    CHECK(!BuildStroboscopicCompositeFrame(single, CameraRole::kCam0).has_value(),
          "Single-frame shot must not produce duplicate composite");
    const auto single_plan = PlanShotHistoryImages(single);
    CHECK(single_plan.size() == 2u &&
          single_plan[0].filename == "v4_shot_v4_single_cam0_f0.jpg" &&
          single_plan[1].filename == "v4_shot_v4_single_cam1_f0.jpg",
          "Single-frame plan must contain only f0 pair");

    // 2) Session controller runs detect_balls -> save_images (with detected ball frames) ->
    //    publish_result -> save_images_post_publish (with same detected ball frames, strictly post-publish)
    auto v4l2 = std::make_unique<FakeV4L2Ops>();
    auto* v4l2_raw = v4l2.get();
    auto i2c = std::make_unique<FakeI2COps>();
    auto lock = std::make_unique<FakeLockOps>();
    V4L2Mira220Backend backend(std::move(v4l2), std::move(i2c), std::move(lock));
    PhysicalCameraWitness w0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "F1", true};
    PhysicalCameraWitness w1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "F1", true};
    std::string init_err;
    CHECK(backend.OpenAndCommission(w0, w1, init_err), "OpenAndCommission failed: " + init_err);

    FakeBoardClient board;
    board.ticket_session = 88;
    int64_t now_ms = 50000;
    uint32_t next_seq = 10;
    board.on_arm = [&](bool live, uint32_t gen) {
        board.arm_ack_ns = now_ms * 1000000LL;
        const int64_t ts = board.arm_ack_ns + 5000000LL;
        for (uint32_t fi = 0; fi < 3u; ++fi) {
            v4l2_raw->queues["/dev/video8"].push_back(
                MakeValidMeta(next_seq, ts + static_cast<int64_t>(fi) * 10000000LL, CapturePixelFormat::kGrey8));
            v4l2_raw->queues["/dev/video0"].push_back(
                MakeValidMeta(next_seq, ts + static_cast<int64_t>(fi) * 10000000LL + 100000LL, CapturePixelFormat::kGrey8));
            ++next_seq;
        }
        auto rep = MakeCleanReport(88u, gen, live ? StrobeMode::kLive : StrobeMode::kDry);
        rep.frame_count = 3;
        rep.strobe_frames = 2;
        rep.frame_flags = kShotFrameFlagHasBg;
        rep.bg_frame_index = uint8_t{2};
        rep.scheduled_pulses = {{0, 0.0, 20.0, false, 0}, {1, 8000.0, 20.0, false, 1}};
        board.reports.push_back(std::move(rep));
        board.mcu_armed = false;
    };

    StereoRigCalibration rig{};
    rig.cam0.fx = 2380.0; rig.cam0.fy = 2380.0; rig.cam0.cx = 800.0; rig.cam0.cy = 700.0; rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.70, 0.20};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {-0.18, 0.0, 0.0};
    rig.world_registered = true;

    BoardV4SessionConfig cfg{};
    cfg.mode = SessionMode::kDry;
    cfg.ready_gate.SetRequireReadyBall(false);
    cfg.joiner_cfg.max_idle_wait_ms = 50;
    cfg.joiner_cfg.join_deadline_ms = 100;
    cfg.joiner_cfg.poll_step_ms = 5;

    std::vector<std::string> call_order;
    std::vector<std::string> info_logs;
    std::vector<uint8_t> planned_ball_frames;
    std::vector<uint8_t> post_publish_ball_frames;
    int detect_calls = 0;
    bool publish_available = true;
    std::vector<std::string> attempted_keys;
    using Clock = std::chrono::steady_clock;
    Clock::time_point before_post{};
    double detector_elapsed_ms = 0.0;
    BoardV4SessionHooks hooks{};
    hooks.save_images = [&](const JoinedShotBundle& b, const std::vector<uint8_t>& ball_frames) {
        call_order.push_back("save_images_plan");
        planned_ball_frames = ball_frames;
        std::vector<std::string> names;
        for (const auto& e : PlanShotHistoryImages(b, ball_frames)) names.push_back(e.filename);
        return names;
    };
    hooks.detect_balls = [&](CameraRole role, const RawFrame&) -> std::vector<BallDetection2D> {
        call_order.push_back("detect_balls");
        const auto begin = Clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        detector_elapsed_ms += std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        const int idx = detect_calls++;
        // Return a ball only on frame 1 (calls 2 & 3), leaving frame 0 blank!
        if (idx >= 2 && role == CameraRole::kCam0) {
            BallDetection2D d{};
            d.cx_px = 800.0; d.cy_px = 700.0; d.radius_px = 45.0; d.confidence = 0.9f;
            return {d};
        }
        return {};
    };
    hooks.publish_result = [&](const V2ProcessedShot& s, const std::string&) {
        attempted_keys.push_back(s.event_key);
        call_order.push_back("publish_result");
        return publish_available;
    };
    hooks.save_images_post_publish = [&](const JoinedShotBundle& b, const std::vector<uint8_t>& ball_frames) {
        CHECK(!attempted_keys.empty() && attempted_keys.back() == b.event_key,
              "History JPEG work must follow a publish attempt for THIS shot, even behind a failed retry");
        before_post = Clock::now();
        post_publish_ball_frames = ball_frames;
        call_order.push_back("save_images_post_publish");
    };
    hooks.log = [&](const std::string& level, const std::string& message) {
        if (level == "info") info_logs.push_back(message);
    };

    BoardV4SessionController ctrl(backend, board, rig, cfg, hooks, [&]() { now_ms += 5; return now_ms; });
    CHECK(ctrl.Start(init_err), "Session Start failed: " + init_err);
    const auto before_step = Clock::now();
    const auto r1 = ctrl.StepOnce();
    CHECK(r1.shot_processed && r1.shot_published, "Expected clean joined and published shot");

    auto it_det = std::find(call_order.begin(), call_order.end(), "detect_balls");
    auto it_plan = std::find(call_order.begin(), call_order.end(), "save_images_plan");
    auto it_pub = std::find(call_order.begin(), call_order.end(), "publish_result");
    auto it_post = std::find(call_order.begin(), call_order.end(), "save_images_post_publish");
    CHECK(it_det != call_order.end() && it_plan != call_order.end() && it_det < it_plan && it_plan < it_pub,
          "save_images planning must run AFTER detect_balls and BEFORE publish_result");
    CHECK(it_pub != call_order.end() && it_post != call_order.end() && it_pub < it_post,
          "save_images_post_publish must execute strictly AFTER publish_result");
    CHECK(planned_ball_frames.size() == 1u && planned_ball_frames[0] == uint8_t{1},
          "save_images must receive exact detected ball frame index {1} (omitting blank f0)");
    CHECK(post_publish_ball_frames == planned_ball_frames,
          "save_images_post_publish must receive identical detected ball frame indices");
    CHECK(r1.processed_shot.has_value() && r1.processed_shot->images.size() == 4u &&
          r1.processed_shot->images[0].find("_cam0_f1.jpg") != std::string::npos,
          "Published shot images must start with ball-bearing cam0_f1.jpg and omit blank f0");

    bool saw_timing_log = false;
    for (const auto& msg : info_logs) {
        if (msg.find("Board v4 joined shot ") != std::string::npos &&
            msg.find("detect_ms=") != std::string::npos &&
            msg.find("spin_ms=") != std::string::npos &&
            msg.find("total_ms=") != std::string::npos) {
            const auto ms = [&](const std::string& key) {
                return std::stod(msg.substr(msg.find(key) + key.size()));
            };
            CHECK(detector_elapsed_ms >= 3.9 && ms("detect_ms=") >= detector_elapsed_ms - 0.1,
                  "detect_ms must include both camera callbacks, in milliseconds");
            const double until_post_ms = std::chrono::duration<double, std::milli>(before_post - before_step).count();
            CHECK(ms("spin_ms=") == 0.0 && ms("total_ms=") >= ms("detect_ms=") &&
                  ms("total_ms=") <= until_post_ms + 0.1,
                  "No spin work expected; total must end before post-publish encoding");
            saw_timing_log = true;
            break;
        }
    }
    CHECK(saw_timing_log, "Board v4 joined shot log must include detect_ms, spin_ms, and total_ms");
    publish_available = false;
    for (size_t pending = 1; pending <= 2; ++pending) {
        now_ms += 3000;
        const auto shot = ctrl.StepOnce();
        CHECK(shot.shot_processed && !shot.shot_published && ctrl.PendingPublishCount() == pending,
              "Two consecutive shots during an HTTP outage must both be retained for retry");
    }
    CHECK(std::count(call_order.begin(), call_order.end(), "save_images_post_publish") == 3,
          "Each shot must have exactly one post-publish save");
    publish_available = true;
    ctrl.Stop();
    CHECK(ctrl.ShotsPublished() == 3 && ctrl.PendingPublishCount() == 0, "Restore pending publishes without losing shots");
}

// ---------------------------------------------------------------------------
// 42. SW v1.86 A3-C4: Pass-2 C4 Stereo-Agreed Resolves Pass-1 Conflict (Solo Stays Blocked)
// ---------------------------------------------------------------------------
void TestV186A3C4ConflictResolution() {
    StereoRigCalibration rig{};
    rig.cam0.fx = rig.cam0.fy = 1235.0;
    rig.cam0.cx = 800.0;
    rig.cam0.cy = 500.0;
    rig.cam0.width = 1600;
    rig.cam0.height = 1000;
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.45, 0.12};
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    rig.t_10 = {0.0, 0.20, 0.0};
    rig.world_registered = true;

    const Mat3d R_w0 = rig.R_world_from_cam0;
    const Mat3d R_w1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    const Mat3d R_c0_w = MatTranspose(R_w0);

    // Build 3-pulse stereo ballistic shot (dt = 1.5 ms, 2.0 ms — non-aliased)
    const Vec3d p0_w = {-0.05, 0.0, 0.05};
    const Vec3d v0_w = {25.0, 0.0, 8.0};
    const std::vector<double> t_us = {0.0, 1500.0, 3500.0};

    JoinedShotBundle jb{};
    jb.outcome = JoinOutcome::kJoinedClean;
    jb.generation = 1;
    jb.event_key = "v186:a3c4";
    jb.trigger_kind = TriggerKind::kDetected;
    jb.strobe_mode = StrobeMode::kLive;
    jb.publish_eligible = true;
    BoardShotReport rep = MakeCleanReport(0x186u, 1u, StrobeMode::kLive, TriggerKind::kDetected);
    rep.frame_count = 1;
    rep.strobe_frames = 1;
    rep.scheduled_pulses.clear();
    std::vector<BallDetection2D> det0, det1;
    std::vector<Vec3d> p_cam0, p_cam1;
    for (size_t k = 0; k < t_us.size(); ++k) {
        const double ts = t_us[k] * 1e-6;
        rep.scheduled_pulses.push_back(ScheduledPulse{static_cast<uint8_t>(k), t_us[k], 20.0, true, 0u});
        const Vec3d pw = {
            p0_w[0] + v0_w[0] * ts,
            p0_w[1] + v0_w[1] * ts,
            p0_w[2] + v0_w[2] * ts - 0.5 * 9.80665 * ts * ts,
        };
        const Vec3d pc0 = MatMulVec(R_c0_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
        const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
        const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
        p_cam0.push_back(pc0);
        p_cam1.push_back(pc1);

        auto mk_det = [&](const CameraIntrinsics& cam, const Vec3d& pc) {
            const Vec2d uv = ProjectDistortedPixel(cam, pc);
            BallDetection2D d{};
            d.cx_px = uv[0];
            d.cy_px = uv[1];
            d.radius_px = cam.fx * 0.021335 / pc[2];
            d.confidence = 0.95f;
            d.texture_score = 0.8;
            d.blur_px = 2.0;
            d.frame_index = 0;
            return d;
        };
        det0.push_back(mk_det(rig.cam0, pc0));
        det1.push_back(mk_det(rig.cam1, pc1));
    }
    jb.report = rep;

    auto make_R_mid_for_world_omega = [&](CameraRole role, size_t i, size_t j, double back_rpm) {
        const double dt_s = (t_us[j] - t_us[i]) * 1e-6;
        // World backspin axis for +X flight (+Z up): v_hat x up = (1,0,0) x (0,0,1) = (0, -1, 0)
        const double omega_rad = back_rpm * (2.0 * kPi / 60.0);
        const Mat3d R_w = RodriguesExp({0.0, -omega_rad * dt_s, 0.0});
        const Mat3d R_wc = (role == CameraRole::kCam0) ? R_w0 : R_w1;
        const Vec3d p1 = (role == CameraRole::kCam0) ? p_cam0[i] : p_cam1[i];
        const Vec3d p2 = (role == CameraRole::kCam0) ? p_cam0[j] : p_cam1[j];
        const Mat3d R_wm = MatMul(R_wc, BuildCameraFromMidSpinBasis(p1, p2));
        return MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
    };

    // Pass-1 creates a huge stereo disagreement on both pairs (CAM0=1000 RPM vs CAM1=6000 RPM).
    SameCameraSpinPredictFn pass1_conflict_fn = [&](CameraRole role,
                                                    const BallDetection2D& d1,
                                                    const BallDetection2D& d2,
                                                    const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
        const size_t i = (std::abs(d1.cx_px - det0[0].cx_px) < 15.0) ? 0u : 1u;
        const size_t j = i + 1u;
        (void)d2;
        SpinPredictionOutput sp{};
        sp.ok = true;
        sp.match_score = 0.72f;
        sp.R_mid = make_R_mid_for_world_omega(role, i, j, (role == CameraRole::kCam0) ? 1000.0 : 6000.0);
        return sp;
    };

    V2ShotPipelineConfig pcfg{};
    pcfg.flight_dir_horiz_world = {1.0, 0.0, 0.0};

    // (a) Pass-1 conflict + Pass-2 C4 stereo agreement (both cameras agree on 2500 RPM) -> resolves PASS2_C4_STEREO_AGREED!
    SameCameraSpinWidePredictFn c4_stereo_agree_fn = [&](CameraRole role,
                                                         const BallDetection2D& d1,
                                                         const BallDetection2D&,
                                                         const Vec3d&, const Vec3d&,
                                                         const Mat3d*) -> SpinPredictionOutput {
        const size_t i = (std::abs(d1.cx_px - det0[0].cx_px) < 15.0) ? 0u : 1u;
        SpinPredictionOutput sp{};
        sp.ok = true;
        sp.match_score = 0.76f;
        sp.peak_margin = 0.22f;
        sp.distinct_competitors_evaluated = 8;
        sp.R_mid = make_R_mid_for_world_omega(role, i, i + 1u, 2500.0);
        return sp;
    };
    const V2ProcessedShot resolved = ProcessJoinedShotBundle(
        jb, rig, det0, det1, pcfg, pass1_conflict_fn, {}, c4_stereo_agree_fn);
    CHECK(resolved.admissible && resolved.validity.spin && resolved.back_spin_rpm.has_value(),
          "A3-C4 stereo agreement must resolve Pass-1 conflict");
    CHECK(resolved.spin_source == "PASS2_C4_STEREO_AGREED",
          "Expected PASS2_C4_STEREO_AGREED, got: " + resolved.spin_source);
    CHECK_NEAR(static_cast<double>(*resolved.back_spin_rpm), 2500.0, 15.0, "Resolved backspin RPM");
    CHECK(resolved.spin_stereo_diff_3d_rpm.has_value() && *resolved.spin_stereo_diff_3d_rpm < 5.0,
          "Resolved stereo diff must be near zero");

    V2ShotPipelineConfig putter = pcfg;
    putter.is_putt_mode = true;
    SameCameraSpinPredictFn wedge = [&](CameraRole role, const BallDetection2D& a, const BallDetection2D&,
                                         const Vec3d&, const Vec3d&) {
        const size_t i = std::abs(a.cx_px - det0[0].cx_px) < 15.0 ? 0u : 1u;
        SpinPredictionOutput sp{};
        sp.ok = true;
        sp.match_score = 0.85f;
        sp.R_mid = make_R_mid_for_world_omega(role, i, i + 1u, 3500.0);
        return sp;
    };
    CHECK(ProcessJoinedShotBundle(jb, rig, det0, det1, pcfg, wedge).validity.spin &&
          !ProcessJoinedShotBundle(jb, rig, det0, det1, putter, wedge).validity.spin,
          "A 3500 RPM airborne wedge is valid in full swing, not putter mode");

    SameCameraSpinWidePredictFn c4_seeded = [&](CameraRole role, const BallDetection2D& a,
                                                const BallDetection2D& b, const Vec3d& v1,
                                                const Vec3d& v2, const Mat3d* seed) {
        if (role == CameraRole::kCam1 && !seed) return SpinPredictionOutput{};
        auto sp = c4_stereo_agree_fn(role, a, b, v1, v2, seed);
        if (seed) sp.R_mid = *seed;
        return sp;
    };
    const auto seeded = ProcessJoinedShotBundle(jb, rig, det0, det1, pcfg, pass1_conflict_fn, {}, c4_seeded);
    CHECK(seeded.validity.spin && seeded.spin_used_peer_seed && seeded.spin_source == "PASS2_C4_STEREO_SEEDED",
          "A3-C4 must also allow a real peer-seeded stereo lock to resolve a conflict");

    // (b1) Pass-1 conflict + Pass-2 C4 solo-only (only CAM0 locks, CAM1 fails) -> stays WITHHELD_STEREO_DISAGREEMENT!
    SameCameraSpinWidePredictFn c4_solo_only_fn = [&](CameraRole role,
                                                      const BallDetection2D& d1,
                                                      const BallDetection2D&,
                                                      const Vec3d&, const Vec3d&,
                                                      const Mat3d*) -> SpinPredictionOutput {
        const size_t i = (std::abs(d1.cx_px - det0[0].cx_px) < 15.0) ? 0u : 1u;
        SpinPredictionOutput sp{};
        if (role == CameraRole::kCam0) {
            sp.ok = true;
            sp.match_score = 0.85f;
            sp.peak_margin = 0.30f;
            sp.distinct_competitors_evaluated = 8;
            sp.R_mid = make_R_mid_for_world_omega(role, i, i + 1u, 2500.0);
        }
        return sp;
    };
    const V2ProcessedShot withheld_b1 = ProcessJoinedShotBundle(
        jb, rig, det0, det1, pcfg, pass1_conflict_fn, {}, c4_solo_only_fn);
    CHECK(!withheld_b1.validity.spin && withheld_b1.spin_source == "WITHHELD_STEREO_DISAGREEMENT",
          "A3-C4 must NEVER accept solo C4 on Pass-1 conflict (got: " + withheld_b1.spin_source + ")");
    CHECK(withheld_b1.spin_stereo_diff_3d_rpm.has_value() && *withheld_b1.spin_stereo_diff_3d_rpm > 4500.0,
          "Pass-1 conflict diff must be preserved when C4 finds no stereo agreement");

    // (b2) Pass-1 conflict on pair 0->1 + only CAM0 passes pre-gates on pair 1->2 -> solo pair 1->2 never evaluated
    auto det1_clip = det1;
    det1_clip[2].clipped = true;  // Pair 1->2 becomes solo-only in Stage C
    SameCameraSpinPredictFn pass1_conflict_p01_only_fn = [&](CameraRole role,
                                                             const BallDetection2D& d1,
                                                             const BallDetection2D& d2,
                                                             const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
        (void)d2;
        if (std::abs(d1.cx_px - det0[0].cx_px) >= 15.0) return SpinPredictionOutput{};
        SpinPredictionOutput sp{};
        sp.ok = true;
        sp.match_score = 0.72f;
        sp.R_mid = make_R_mid_for_world_omega(role, 0u, 1u, (role == CameraRole::kCam0) ? 1000.0 : 6000.0);
        return sp;
    };
    int c4_pair12_calls = 0;
    SameCameraSpinWidePredictFn c4_spy_fn = [&](CameraRole role,
                                                const BallDetection2D& d1,
                                                const BallDetection2D&,
                                                const Vec3d&, const Vec3d&,
                                                const Mat3d*) -> SpinPredictionOutput {
        const bool is_pair12 = std::abs(d1.cx_px - det0[1].cx_px) < 15.0;
        if (is_pair12) ++c4_pair12_calls;
        (void)role;
        return SpinPredictionOutput{};  // Pair 0->1 fails to agree
    };
    const V2ProcessedShot withheld_b2 = ProcessJoinedShotBundle(
        jb, rig, det0, det1_clip, pcfg, pass1_conflict_p01_only_fn, {}, c4_spy_fn);
    CHECK(c4_pair12_calls == 0 && !withheld_b2.validity.spin &&
          withheld_b2.spin_source == "WITHHELD_STEREO_DISAGREEMENT",
          "Solo C4 pair must be completely skipped when have_conflict is true (got: " + withheld_b2.spin_source + ")");
}

// ---------------------------------------------------------------------------
// 43. SW v1.86 Hardened st>=3 Classical strobe_bg Detector & Hybrid Fallback
// ---------------------------------------------------------------------------
void TestV186ClassicalStrobeBgAndHybridFallback() {
    auto pack_y12p = [](const std::vector<uint16_t>& img, uint32_t w, uint32_t h) {
        const size_t row_bytes = (static_cast<size_t>(w) * 3u) / 2u;
        std::vector<uint8_t> out(row_bytes * static_cast<size_t>(h), 0u);
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* dst = out.data() + static_cast<size_t>(y) * row_bytes;
            const uint16_t* src = img.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; x += 2u) {
                const uint16_t r0 = std::min<uint16_t>(src[x], 4095u);
                const uint16_t r1 = std::min<uint16_t>(src[x + 1u], 4095u);
                dst[0] = static_cast<uint8_t>(r0 >> 4);
                dst[1] = static_cast<uint8_t>(r1 >> 4);
                dst[2] = static_cast<uint8_t>((r0 & 0x0Fu) | ((r1 & 0x0Fu) << 4));
                dst += 3;
            }
        }
        return out;
    };

    auto make_raw12_frame = [&](CameraRole role, uint32_t w, uint32_t h, const std::vector<uint16_t>& img,
                                uint32_t seq, int64_t ts_ns) {
        RawFrame f{};
        f.role = role;
        f.width = w;
        f.height = h;
        f.bytes_per_line = w;
        f.bytes_used = w * h;
        f.format = CapturePixelFormat::kGrey8;
        f.bit_depth = 12;
        f.is_linear = true;
        f.pedestal12 = 64;
        f.digital_gain = 8;
        f.sequence = seq;
        f.timestamp_monotonic_ns = ts_ns;
        f.valid = true;
        f.raw12_tight = pack_y12p(img, w, h);
        f.data.resize(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
        for (size_t i = 0; i < f.data.size(); ++i) {
            const int v = (static_cast<int>(img[i]) - 64) * 8 / 16;
            f.data[i] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
        return f;
    };

    // These production primitives do not require the OpenCV SDK.
    {
        std::vector<ClassicalDetectTimings::IntervalMs> tasks{{8, 10}, {2, 6}, {3, 4}, {1, 5}};
        CHECK_NEAR(ClassicalDetectTimings::ActiveWallMs(tasks), 7.0, 1e-9,
                   "Parallel Stage-1 wall time is [1,6] + [8,10], not summed worker durations");

        std::vector<uint16_t> pixels(64u * 64u, 200u);
        pixels[32u * 64u + 32u] = 3900u;
        auto frame = make_raw12_frame(CameraRole::kCam0, 64u, 64u, pixels, 1u, 1000);
        auto bg = frame;  // Identical background erases the clipped tap without a pre-subtraction mask.
        for (bool grey : {false, true}) {
            if (grey) {
                frame.raw12_tight.clear();
                bg.raw12_tight.clear();
                frame.data[32u * 64u + 32u] = 252u;
            }
            int side = 0;
            float radius = 0.0f, threshold = 0.0f;
            std::vector<float> crop;
            CHECK(ExtractSquareBallCropLinearWithSat(frame, &bg, 1.0, 32.25, 32.25, 12.0,
                                                     side, radius, threshold, crop),
                  "Saturation boundary crop failed");
            for (int y = 0; y < side; ++y) {
                for (int x = 0; x < side; ++x) {
                    // Pixel centers sample at 32.25 + (i + 0.5 - side/2);
                    // 31.75 and 32.75 are the two footprints containing 32.
                    const bool touches = (x == side / 2 - 1 || x == side / 2) &&
                                         (y == side / 2 - 1 || y == side / 2);
                    CHECK((crop[static_cast<size_t>(y * side + x)] >= threshold) == touches,
                          "Exactly the four bilinear taps must preserve pre-subtraction saturation");
                }
            }
        }
    }

    // 1) Eligibility gate CanRunClassicalStrobeBg: st>=2 with BG and RAW12.
    {
        const std::vector<uint16_t> flat(64u * 64u, 80u);
        auto make_bundle = [&](uint8_t n_strobe, bool with_bg, bool with_raw12) {
            JoinedShotBundle jb{};
            BoardShotReport rep = MakeCleanReport(0x186u, 10u, StrobeMode::kLive, TriggerKind::kDetected);
            rep.strobe_frames = n_strobe;
            rep.frame_count = static_cast<uint8_t>(n_strobe + (with_bg ? 1u : 0u));
            if (with_bg) {
                rep.frame_flags = kShotFrameFlagHasBg;
                rep.bg_frame_index = n_strobe;
            }
            rep.scheduled_pulses.clear();
            for (uint8_t k = 0; k < n_strobe; ++k) {
                rep.scheduled_pulses.push_back(ScheduledPulse{k, static_cast<double>(k) * 8350.0, 15.0, true, k});
            }
            jb.report = rep;
            for (uint8_t k = 0; k < rep.frame_count; ++k) {
                RawFrame f0 = make_raw12_frame(CameraRole::kCam0, 64u, 64u, flat, 1u + k, 1000LL + k);
                RawFrame f1 = make_raw12_frame(CameraRole::kCam1, 64u, 64u, flat, 1u + k, 1000LL + k);
                if (!with_raw12) {
                    f0.raw12_tight.clear();
                    f1.raw12_tight.clear();
                }
                jb.cam0_frames.push_back(std::move(f0));
                jb.cam1_frames.push_back(std::move(f1));
            }
            return jb;
        };
        CHECK(!CanRunClassicalStrobeBg(make_bundle(1u, true, true)), "st==1 single-frame MUST stay on YOLO26");
        CHECK(CanRunClassicalStrobeBg(make_bundle(2u, true, true)), "Track 4: st==2 + BG + RAW12 must be eligible");
        auto inconsistent = make_bundle(3u, true, true);
        inconsistent.report->strobe_frames = 2u;
        CHECK(!CanRunClassicalStrobeBg(inconsistent), "A third pulse index cannot override a two-frame report");
        auto truncated_bg = make_bundle(3u, true, true);
        truncated_bg.cam1_frames.back().raw12_tight.pop_back();
        CHECK(!CanRunClassicalStrobeBg(truncated_bg), "A single truncated background must disable classical");
        CHECK(!CanRunClassicalStrobeBg(make_bundle(3u, false, true)), "Missing BG frame must disable classical");
        CHECK(!CanRunClassicalStrobeBg(make_bundle(3u, true, false)), "Missing RAW12 must disable classical");
        CHECK(CanRunClassicalStrobeBg(make_bundle(3u, true, true)), "st==3 + BG + RAW12 must be eligible");
    }

    // 2) Session Hybrid dispatch + automatic YOLO26 fallback when classical finds < 2 stereo frames
    {
        auto v4l2_ptr = std::make_unique<FakeV4L2Ops>();
        auto* v4l2 = v4l2_ptr.get();
        V4L2Mira220Backend be(std::move(v4l2_ptr), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "f0", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "f1", true};
        std::string err;
        CHECK(be.OpenAndCommission(c0, c1, err), err);
        be.SetShotAnalogueGain(8);
        be.SetRetainRaw12(true);

        FakeBoardClient board;
        board.fw_version_str = "1.86";
        board.ticket_session = 0x1860u;
        board.live_applied_beam_duty_pct = 25;

        StereoRigCalibration rig{};
        rig.cam0 = {1600, 1400, 1235.0, 1235.0, 800.0, 700.0, {}, true};
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.45, 0.12};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.20, 0.0};
        rig.world_registered = true;

        const Mat3d R_c0_w = MatTranspose(rig.R_world_from_cam0);
        auto proj_ball = [&](CameraRole role, const Vec3d& pw, uint8_t fi) {
            const Vec3d pc0 = MatMulVec(
                R_c0_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
            Vec3d pc = pc0;
            if (role == CameraRole::kCam1) {
                const Vec3d r10 = MatMulVec(rig.R_10, pc0);
                pc = {r10[0] + rig.t_10[0], r10[1] + rig.t_10[1], r10[2] + rig.t_10[2]};
            }
            const auto& cam = (role == CameraRole::kCam0) ? rig.cam0 : rig.cam1;
            const Vec2d uv = ProjectDistortedPixel(cam, pc);
            BallDetection2D b{};
            b.cx_px = uv[0];
            b.cy_px = uv[1];
            b.radius_px = cam.fx * 0.021335 / pc[2];
            b.confidence = 0.92f;
            b.frame_index = fi;
            return b;
        };
        // Valid 3-point moving ball trajectory (v ~= 12 m/s along +X, VLA ~= 15 deg, dt = 8.35 ms)
        const std::vector<Vec3d> valid_traj = {
            {-0.10, 0.0, 0.060},
            { 0.00, 0.0, 0.086},
            { 0.10, 0.0, 0.111},
        };
        // Realistic PIV multi-pulse f0 trajectory (2 pulses in f0 @ 0 & 2500 us, f1 @ 8350 us, f2 @ 16700 us):
        // Missing one f0 ball + f2 degrades classical to admissible=1, publish_eligible=0, matched_3d=2
        // (STEREO_2BALL_ANGLES_ONLY), while YOLO recovers all 4 points!
        auto piv_pos_at_us = [](double t_us) -> Vec3d {
            const double t = t_us * 1e-6;
            constexpr double vx = 14.0;
            constexpr double vz = 3.8;
            return Vec3d{-0.11 + vx * t, 0.0, 0.055 + vz * t - 0.5 * 9.80665 * t * t};
        };
        const std::vector<ScheduledPulse> piv_double_f0_pulses = {
            {0,     0.0, 15.0, true, 0u},
            {1,  2500.0, 15.0, true, 0u},
            {2,  8350.0, 15.0, true, 1u},
            {3, 16700.0, 15.0, true, 2u},
        };

        int64_t clk_ms = 5000;
        BoardV4SessionConfig scfg{};
        scfg.mode = SessionMode::kLive;
        scfg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
        scfg.pipeline_cfg.enable_classical_strobe_bg = true;
        scfg.joiner_cfg.join_deadline_ms = 200;
        scfg.joiner_cfg.poll_step_ms = 10;

        enum class HybridCase {
            kClassicalValid3,
            kClassicalOnly1Stereo,
            kClassical3NonEpipolarYoloValid,
            kClassicalDegraded2BallYoloValid,
            kClassicalInadmissibleYoloAlsoEmpty,
            kSt2DirectYolo,
            kSt2SteepDownwardYoloEmpty,
        };
        HybridCase hcase = HybridCase::kClassicalValid3;
        int classical_calls = 0;
        int yolo_calls = 0;
        int raw_bg_calls = 0;
        double stage1_ms = 0.0;
        int save_images_order = 0;
        int publish_order = 0;
        int save_post_order = 0;
        int order_tick = 0;
        std::vector<uint8_t> last_saved_frames;
        std::vector<uint8_t> last_saved_post_frames;
        std::vector<std::string> info_logs;

        BoardV4SessionHooks hooks{};
        hooks.take_stage1_refine_ms = [&]() { return std::exchange(stage1_ms, 0.0); };
        hooks.log = [&](const std::string& lvl, const std::string& msg) {
            if (lvl == "info") info_logs.push_back(msg);
        };
        hooks.save_images = [&](const JoinedShotBundle&, const std::vector<uint8_t>& ball_frames) {
            save_images_order = ++order_tick;
            last_saved_frames = ball_frames;
            std::vector<std::string> names;
            for (uint8_t fi : ball_frames) {
                names.push_back("f" + std::to_string(fi) + ".jpg");
            }
            return names;
        };
        hooks.publish_result = [&](const V2ProcessedShot&, const std::string&) {
            publish_order = ++order_tick;
            return true;
        };
        hooks.save_images_post_publish = [&](const JoinedShotBundle&, const std::vector<uint8_t>& ball_frames) {
            save_post_order = ++order_tick;
            last_saved_post_frames = ball_frames;
        };
        hooks.detect_balls_classical = [&](const JoinedShotBundle&, const JoinedShotBundle&,
                                           std::vector<BallDetection2D>& d0,
                                           std::vector<BallDetection2D>& d1) {
            ++classical_calls;
            stage1_ms += 2.0;
            if (hcase == HybridCase::kClassicalValid3) {
                for (size_t f = 0; f < 3u; ++f) {
                    d0.push_back(proj_ball(CameraRole::kCam0, valid_traj[f], static_cast<uint8_t>(f)));
                    d1.push_back(proj_ball(CameraRole::kCam1, valid_traj[f], static_cast<uint8_t>(f)));
                }
            } else if (hcase == HybridCase::kClassicalOnly1Stereo) {
                d0.push_back(proj_ball(CameraRole::kCam0, valid_traj[0], 0u));
                d1.push_back(proj_ball(CameraRole::kCam1, valid_traj[0], 0u));
            } else if (hcase == HybridCase::kClassical3NonEpipolarYoloValid ||
                       hcase == HybridCase::kClassicalInadmissibleYoloAlsoEmpty) {
                // >=2 stereo frame indices (f0, f1), non-epipolar AND zero displacement -> fails both stereo and mono (!admissible)!
                for (uint8_t f : {uint8_t{0u}, uint8_t{1u}}) {
                    BallDetection2D bad{};
                    bad.cx_px = 600.0;
                    bad.cy_px = 500.0;
                    bad.radius_px = 55.0;
                    bad.confidence = 0.9f;
                    bad.frame_index = f;
                    d0.push_back(bad);
                    d1.push_back(bad);
                }
            } else if (hcase == HybridCase::kClassicalDegraded2BallYoloValid) {
                // 2 valid stereo points (1 in f0 + 1 in f1) on a double-pulse-f0 schedule ->
                // timing-ambiguous STEREO_2BALL_ANGLES_ONLY (admissible=1, publish_eligible=0, matched_3d=2)!
                d0.push_back(proj_ball(CameraRole::kCam0, piv_pos_at_us(piv_double_f0_pulses[0].NominalMidpointUs()), 0u));
                d1.push_back(proj_ball(CameraRole::kCam1, piv_pos_at_us(piv_double_f0_pulses[0].NominalMidpointUs()), 0u));
                d0.push_back(proj_ball(CameraRole::kCam0, piv_pos_at_us(piv_double_f0_pulses[2].NominalMidpointUs()), 1u));
                d1.push_back(proj_ball(CameraRole::kCam1, piv_pos_at_us(piv_double_f0_pulses[2].NominalMidpointUs()), 1u));
            } else if (hcase == HybridCase::kSt2SteepDownwardYoloEmpty) {
                // T4-R1-04: st==2 steep downward trajectory (VLA ~= -6 deg < -4 deg) across 3 pulses
                // in f0/f1 (vx = 25 m/s, vz = -2.65 m/s at dt = 0, 2500, 8350 us) while YOLO returns empty.
                const double ts_us[3] = {0.0, 2500.0, 8350.0};
                const uint8_t fis[3]  = {0u, 0u, 1u};
                for (int k = 0; k < 3; ++k) {
                    const double t = ts_us[k] * 1e-6;
                    const Vec3d pw{-0.10 + 25.0 * t, 0.0, 0.14 - 2.65 * t - 0.5 * 9.80665 * t * t};
                    d0.push_back(proj_ball(CameraRole::kCam0, pw, fis[k]));
                    d1.push_back(proj_ball(CameraRole::kCam1, pw, fis[k]));
                }
            }
            return true;
        };
        hooks.detect_balls = [&](CameraRole role, const RawFrame& frame) {
            ++yolo_calls;
            stage1_ms += 0.5;
            const uint8_t fi = static_cast<uint8_t>((frame.sequence - 100u) % 4u);
            if (hcase == HybridCase::kClassical3NonEpipolarYoloValid) {
                if (fi < valid_traj.size()) {
                    return std::vector<BallDetection2D>{proj_ball(role, valid_traj[fi], fi)};
                }
            } else if (hcase == HybridCase::kClassicalDegraded2BallYoloValid) {
                std::vector<BallDetection2D> out;
                for (const auto& p : piv_double_f0_pulses) {
                    if (p.frame_index == fi) {
                        out.push_back(proj_ball(role, piv_pos_at_us(p.NominalMidpointUs()), fi));
                    }
                }
                return out;
            }
            return std::vector<BallDetection2D>{};
        };
        hooks.detect_balls_with_bg = [&](CameraRole role, const RawFrame& work, const RawFrame& raw,
                                         const RawFrame& bg, double scale) {
            const uint32_t fi = (raw.sequence - 100u) % 4u;
            CHECK(&work != &raw && work.sequence == raw.sequence && raw.role == role &&
                  bg.role == role && bg.sequence > raw.sequence && HasValidRaw12(raw) && HasValidRaw12(bg),
                  "YOLO fallback must retain the original strobe and background for Stage 1");
            CHECK_NEAR(scale, fi == 0u ? 0.25 : 1.0, 1e-9, "Live YOLO Stage-1 exposure ratio mismatch");
            ++raw_bg_calls;
            return hooks.detect_balls(role, work);
        };

        BoardV4SessionController ctrl(be, board, rig, scfg, hooks, [&]() { clk_ms += 10; return clk_ms; });
        CHECK(ctrl.Start(err), err);

        uint32_t next_seq = 100u;
        uint32_t shot_seq = 1u;
        auto run_burst = [&](uint8_t n_strobe, bool double_f0_piv = false,
                             BoardV4SessionController* other = nullptr) -> SessionStepReport {
            info_logs.clear();
            save_images_order = publish_order = save_post_order = 0;
            last_saved_frames.clear();
            last_saved_post_frames.clear();
            clk_ms += 3000;
            board.arm_ack_ns = (clk_ms + 50) * 1000000LL;
            const uint32_t burst_base_seq = next_seq;
            board.on_arm = [&](bool, uint32_t) {
                const int64_t t0_ns = board.arm_ack_ns + 5000000LL;
                const uint8_t total_f = static_cast<uint8_t>(n_strobe + 1u);
                for (uint8_t k = 0; k < total_f; ++k) {
                    const uint32_t seq_k = burst_base_seq + k;
                    auto m0 = MakeValidMeta(seq_k, t0_ns + k * 8350000LL, CapturePixelFormat::kRaw12P);
                    auto m1 = MakeValidMeta(seq_k, t0_ns + k * 8350000LL + 10000LL, CapturePixelFormat::kRaw12P);
                    v4l2->queues["/dev/video8"].push_back(m0);
                    v4l2->queues["/dev/video0"].push_back(m1);
                }
                next_seq = burst_base_seq + 4u;  // keep % 4u aligned with frame_index k
                BoardShotReport r = MakeCleanReport(board.ticket_session, shot_seq++, StrobeMode::kLive, TriggerKind::kDetected);
                r.frame_count = total_f;
                r.strobe_frames = n_strobe;
                r.hold0_us = 2000u;
                r.hold_rest_us = 8000u;
                r.frame_flags = kShotFrameFlagHasBg;
                r.bg_frame_index = n_strobe;
                r.scheduled_pulses.clear();
                if (double_f0_piv) {
                    for (const auto& sp : piv_double_f0_pulses) {
                        if (sp.frame_index < n_strobe) r.scheduled_pulses.push_back(sp);
                    }
                } else {
                    for (uint8_t k = 0; k < n_strobe; ++k) {
                        r.scheduled_pulses.push_back(ScheduledPulse{k, k * 8350.0, 15.0, true, k});
                    }
                }
                board.reports.push_back(r);
                board.mcu_armed = false;
            };
            const auto rep = (other ? *other : ctrl).StepOnce();
            CHECK(rep.join_outcome == JoinOutcome::kJoinedClean, "Expected clean join: " + rep.detail);
            return rep;
        };

        // 2a: st==3 with clean admissible+publishable classical solve -> classical only, 0 YOLO calls!
        hcase = HybridCase::kClassicalValid3;
        const auto rep2a = run_burst(3u);
        CHECK(classical_calls == 1 && yolo_calls == 0 && rep2a.processed_shot.has_value() &&
              rep2a.processed_shot->admissible && rep2a.processed_shot->publish_eligible,
              "st==3 with clean classical solve must not invoke YOLO");

        // 2b: st==3 with only 1 classical stereo frame -> pre-pipeline YOLO26 fallback (6 cam-frames) + log!
        hcase = HybridCase::kClassicalOnly1Stereo;
        run_burst(3u);
        CHECK(classical_calls == 2 && yolo_calls == 6, "st==3 with <2 stereo frames must fall back to YOLO26");
        bool saw_fb_log = false;
        for (const auto& l : info_logs) {
            if (l.find("falling back to YOLO26") != std::string::npos) saw_fb_log = true;
        }
        CHECK(saw_fb_log, "Fallback to YOLO26 must be logged");

        // 2c: Fix C post-pipeline fallback on inadmissible classical (>=2 stereo frames fail RunV2ShotPipeline):
        //     YOLO recovers 3 points, is promoted, and Shot History filenames list YOLO's winning frames {0,1,2}
        //     strictly BEFORE publish_result (while post-publish JPEG encoding runs AFTER publish_result)!
        hcase = HybridCase::kClassical3NonEpipolarYoloValid;
        const auto rep2c = run_burst(3u);
        CHECK(classical_calls == 3 && yolo_calls == 12,
              "Fix C: inadmissible classical (>=2 stereo frames) must trigger post-pipeline YOLO fallback");
        CHECK(raw_bg_calls == 12, "Both pre- and post-pipeline fallbacks must preserve raw saturation");
        CHECK(rep2c.processed_shot.has_value() && rep2c.processed_shot->admissible &&
              rep2c.processed_shot->publish_eligible && rep2c.processed_shot->matched_stereo_points == 3u,
              "Fix C: strictly better YOLO result must be promoted");
        CHECK((last_saved_frames == std::vector<uint8_t>{0u, 1u, 2u}) &&
              (last_saved_post_frames == std::vector<uint8_t>{0u, 1u, 2u}) &&
              (rep2c.processed_shot->images == std::vector<std::string>{"f0.jpg", "f1.jpg", "f2.jpg"}),
              "Fix C: Shot History filenames must reflect promoted YOLO ball frames {0,1,2}, not classical {0,1}");
        CHECK(save_images_order > 0 && save_images_order < publish_order && publish_order < save_post_order,
              "Fix C: save_images must run AFTER fallback and BEFORE publish_result; post-publish strictly AFTER");

        // 2d: Fix C post-pipeline fallback on degraded 2-ball (!publish_eligible && matched_stereo_points < 3):
        //     YOLO recovers all 4 points + speed -> strictly promoted and published!
        hcase = HybridCase::kClassicalDegraded2BallYoloValid;
        const auto rep2d = run_burst(3u, /*double_f0_piv=*/true);
        CHECK(std::any_of(info_logs.begin(), info_logs.end(), [](const std::string& line) {
                  return line.find("post-pipeline fallback triggered (admissible=1 publish_eligible=0 matched_3d=2)") !=
                         std::string::npos;
              }), "Fix C: the degraded fixture must exercise the admissible two-point branch, not !admissible");
        CHECK(classical_calls == 4 && yolo_calls == 18,
              "Fix C: degraded 2-ball on st>=3 must trigger post-pipeline YOLO fallback");
        CHECK(rep2d.processed_shot.has_value() && rep2d.processed_shot->admissible &&
              rep2d.processed_shot->publish_eligible && rep2d.processed_shot->matched_stereo_points == 4u &&
              (last_saved_frames == std::vector<uint8_t>{0u, 1u, 2u}),
              "Fix C: YOLO 4-point publishable result must replace classical 2-ball degradation");

        // 2e: Fix C non-promotion when YOLO does NOT strictly improve outcome -> keeps classical result & frames {0,1}!
        hcase = HybridCase::kClassicalInadmissibleYoloAlsoEmpty;
        const auto rep2e = run_burst(3u);
        CHECK(classical_calls == 5 && yolo_calls == 24 && rep2e.processed_shot.has_value() &&
              !rep2e.processed_shot->admissible &&
              (last_saved_frames == std::vector<uint8_t>{0u, 1u}),
              "Fix C: non-improving YOLO fallback must keep classical result and detections intact");
        CHECK(std::any_of(info_logs.begin(), info_logs.end(), [](const std::string& line) {
                  return line.find(" s1_ref_ms=5.0 ") != std::string::npos;
              }), "Stage-1 timing must include both classical (2 ms) and discarded YOLO (6 x 0.5 ms)");

        // 2f: st==1 -> classical skipped completely (2 cam-frames); st==2 -> classical runs and falls back on empty (4 cam-frames)
        hcase = HybridCase::kSt2DirectYolo;
        run_burst(1u);
        CHECK(classical_calls == 5 && yolo_calls == 26, "st==1 must bypass classical strobe_bg completely");
        run_burst(2u);
        CHECK(classical_calls == 6 && yolo_calls == 30, "Track 4: st==2 must dispatch classical and fall back to YOLO when empty");

        // 2f-bis (T4-R1-04): st==2 steep-downward (VLA < -4 deg) classical acceptance with EMPTY YOLO
        // fallback MUST fail closed (withhold/reject, never publish unconfirmed steep downward shot).
        hcase = HybridCase::kSt2SteepDownwardYoloEmpty;
        const auto rep2f_steep = run_burst(2u, /*double_f0_piv=*/true);
        CHECK(classical_calls == 7 && yolo_calls == 34 &&
              rep2f_steep.processed_shot.has_value() &&
              !rep2f_steep.processed_shot->admissible &&
              !rep2f_steep.processed_shot->publish_eligible,
              "T4-R1-04: st==2 steep-downward classical shot must fail closed when YOLO fallback is empty");

        ctrl.Stop();
        scfg.pipeline_cfg.detector_mode = DetectorMode::kClassical;
        BoardV4SessionController only(be, board, rig, scfg, hooks, [&]() { clk_ms += 10; return clk_ms; });
        CHECK(only.Start(err), err);
        hcase = HybridCase::kSt2DirectYolo;
        const auto unsupported = run_burst(1u, false, &only);
        CHECK(yolo_calls == 34 && classical_calls == 7 && unsupported.processed_shot &&
              !unsupported.processed_shot->publish_eligible,
              "Forced classical must not silently measure YOLO on an ineligible burst");
        run_burst(2u, false, &only);
        CHECK(yolo_calls == 34 && classical_calls == 8,
              "Forced classical must not fall back to YOLO on an empty classical result");
        only.Stop();
        be.Close();

        // 2g: v1.86.2 post-pipeline fallback predicate check:
        //     MAT_ROLLING_VLA_WITHHELD on st >= 3 must trigger YOLO safety net even with >= 3 stereo points,
        //     while DRY_PASS, TEST_TRIGGER, NO_MOVEMENT, and st == 2 must NOT trigger.
        {
            V2ProcessedShot putt_withheld{};
            putt_withheld.admissible = true;
            putt_withheld.publish_eligible = false;
            putt_withheld.matched_stereo_points = 8u;
            putt_withheld.reason = "MAT_ROLLING_VLA_WITHHELD";
            CHECK(ShouldAttemptPostPipelineYoloFallback(putt_withheld, 3u),
                  "v1.86.2: MAT_ROLLING_VLA_WITHHELD (st>=3, matched_3d=8) must attempt post-pipeline YOLO fallback");
            CHECK(!ShouldAttemptPostPipelineYoloFallback(putt_withheld, 2u),
                  "v1.86.2: st==2 must not trigger non-publishable post-pipeline fallback");

            for (const char* no_fb_reason : {"DRY_PASS", "TEST_TRIGGER", "NO_MOVEMENT"}) {
                V2ProcessedShot non_pub{};
                non_pub.admissible = true;
                non_pub.publish_eligible = false;
                non_pub.matched_stereo_points = 8u;
                non_pub.reason = no_fb_reason;
                CHECK(!ShouldAttemptPostPipelineYoloFallback(non_pub, 11u),
                      std::string("v1.86.2: must NOT trigger YOLO fallback on ") + no_fb_reason);
            }

            // Track 4 st == 2 fail-closed safety net:
            V2ProcessedShot st2_incomplete{};
            st2_incomplete.admissible = true;
            st2_incomplete.publish_eligible = true;
            st2_incomplete.matched_stereo_points = 4u;
            st2_incomplete.vla_deg = 12.0;
            CHECK(ShouldAttemptPostPipelineYoloFallback(st2_incomplete, 2u, 5u),
                  "Track 4: st==2 with 4/5 matched pulses must trigger YOLO fallback");
            CHECK(!ShouldAttemptPostPipelineYoloFallback(st2_incomplete, 2u, 4u),
                  "Track 4: st==2 with complete positive-VLA match must NOT trigger YOLO fallback");

            V2ProcessedShot st2_steep{};
            st2_steep.admissible = true;
            st2_steep.publish_eligible = true;
            st2_steep.matched_stereo_points = 5u;
            st2_steep.vla_deg = -5.0;
            CHECK(ShouldAttemptPostPipelineYoloFallback(st2_steep, 2u, 5u),
                  "Track 4: st==2 steep downward VLA < -4 deg must trigger D001 bounce double-check");
            V2ProcessedShot yolo_bounce{};
            yolo_bounce.admissible = false;
            yolo_bounce.publish_eligible = false;
            yolo_bounce.trajectory_model = TrajectoryModel::kBounceOrImpulse;
            CHECK(ShouldPromoteYoloFallbackShot(st2_steep, yolo_bounce, 2u, 5u),
                  "Track 4: YOLO BOUNCE_OR_IMPULSE must veto steep-downward classical accept");

            V2ProcessedShot yolo_empty{};
            yolo_empty.admissible = false;
            yolo_empty.publish_eligible = false;
            yolo_empty.matched_stereo_points = 0u;
            CHECK(ShouldPromoteYoloFallbackShot(st2_steep, yolo_empty, 2u, 5u),
                  "T4-R1-04: empty YOLO fallback must withhold unconfirmed steep-downward st==2 classical accept");

            V2ProcessedShot yolo_2ball{};
            yolo_2ball.admissible = true;
            yolo_2ball.publish_eligible = false;
            yolo_2ball.matched_stereo_points = 2u;
            CHECK(ShouldPromoteYoloFallbackShot(st2_steep, yolo_2ball, 2u, 5u),
                  "T4-R1-04: inconclusive 2-ball non-publishable YOLO must withhold steep-downward st==2 accept");

            V2ProcessedShot cls_bounce{};
            cls_bounce.admissible = false;
            cls_bounce.publish_eligible = false;
            cls_bounce.matched_stereo_points = 5u;
            cls_bounce.trajectory_model = TrajectoryModel::kBounceOrImpulse;
            CHECK(!ShouldAttemptPostPipelineYoloFallback(cls_bounce, 2u, 5u),
                  "Track 4: 5-ball classical BOUNCE_OR_IMPULSE on st==2 must skip redundant YOLO fallback");
            CHECK(ShouldAttemptPostPipelineYoloFallback(cls_bounce, 3u, 5u),
                  "T4-R1-04: >=4-ball bounce shortcut must NOT alter st>=3 fallback behavior");
        }

        // 2h (T4-R1-02): Exact baseline residual rounding in SubtractBackgroundFrame on half-integer ties
        //     (scale = 50 / 11400, bg - ped_bg = 114 -> scale * bd = 0.5; (241 - 240) - 0.5 = +0.5 -> llround = 1 -> 241).
        {
            const uint32_t rw = 16u, rh = 8u;
            std::vector<uint16_t> s_img(rw * rh, 240u);
            std::vector<uint16_t> b_img(rw * rh, 240u);
            for (size_t i = 0; i < s_img.size(); ++i) {
                s_img[i] = static_cast<uint16_t>(240u + (i % 17u));
                b_img[i] = static_cast<uint16_t>(240u + ((i % 4u == 0u) ? 114u : (i * 37u) % 600u));
            }
            s_img[0] = 241u; b_img[0] = 354u;  // (241 - 240) - (50/11400)*114 = 0.5 -> 241, NOT 240!
            s_img[1] = 242u; b_img[1] = 354u;  // (242 - 240) - 0.5 = 1.5 -> 242, NOT 241!
            s_img[2] = 240u; b_img[2] = 354u;  // max(0, -0.5) = 0 -> 240
            RawFrame sf = make_raw12_frame(CameraRole::kCam0, rw, rh, s_img, 1u, 1000LL);
            RawFrame bf = make_raw12_frame(CameraRole::kCam0, rw, rh, b_img, 2u, 2000LL);
            sf.pedestal12 = 240;
            bf.pedestal12 = 240;
            for (double sc : {50.0 / 11400.0, 881.0 / 8250.0, 1.0, 0.0}) {
                const RawFrame out = SubtractBackgroundFrame(sf, bf, sc);
                CHECK(out.raw12_tight.size() == (static_cast<size_t>(rw) * 3u / 2u) * rh,
                      "T4-R1-02: output RAW12 size");
                for (uint32_t y = 0; y < rh; ++y) {
                    const uint8_t* pd = out.raw12_tight.data() + static_cast<size_t>(y) * (rw * 3u / 2u);
                    for (uint32_t x = 0; x < rw; x += 2u) {
                        const uint16_t got0 = static_cast<uint16_t>((static_cast<uint16_t>(pd[0]) << 4) | (pd[2] & 0x0Fu));
                        const uint16_t got1 = static_cast<uint16_t>((static_cast<uint16_t>(pd[1]) << 4) | ((pd[2] >> 4) & 0x0Fu));
                        auto ref_px = [&](uint16_t f, uint16_t b) {
                            const double c = std::max(0.0,
                                (static_cast<double>(f) - 240.0) - sc * std::max(0.0, static_cast<double>(b) - 240.0));
                            return static_cast<uint16_t>(std::clamp<long long>(std::llround(c) + 240LL, 0, 4095));
                        };
                        const uint16_t exp0 = ref_px(s_img[y * rw + x], b_img[y * rw + x]);
                        const uint16_t exp1 = ref_px(s_img[y * rw + x + 1u], b_img[y * rw + x + 1u]);
                        CHECK(got0 == exp0 && got1 == exp1,
                              "T4-R1-02: SubtractBackgroundFrame must be bit-exact with baseline residual rounding");
                        pd += 3;
                    }
                }
                if (sc == 50.0 / 11400.0) {
                    const uint8_t* pd = out.raw12_tight.data();
                    const uint16_t r0 = static_cast<uint16_t>((static_cast<uint16_t>(pd[0]) << 4) | (pd[2] & 0x0Fu));
                    const uint16_t r1 = static_cast<uint16_t>((static_cast<uint16_t>(pd[1]) << 4) | ((pd[2] >> 4) & 0x0Fu));
                    CHECK(r0 == 241u && r1 == 242u,
                          "T4-R1-02: exact 0.5 residual tie at scale=50/11400 must produce 241 and 242");
                }
            }
        }

        // 2i (T4-R1-03): Parallel CAM0 || CAM1 spin exception safety in both Stage A and Stage C
        //     (throwing callback on either camera must join th1 cleanly and propagate exception, never std::terminate).
        {
            JoinedShotBundle ex_jb{};
            ex_jb.outcome = JoinOutcome::kJoinedClean;
            ex_jb.trigger_kind = TriggerKind::kDetected;
            ex_jb.strobe_mode = StrobeMode::kLive;
            ex_jb.publish_eligible = true;
            BoardShotReport ex_rep = MakeCleanReport(0x186u, 91u, StrobeMode::kLive, TriggerKind::kDetected);
            ex_rep.frame_count = 3u;
            ex_rep.strobe_frames = 3u;
            ex_rep.scheduled_pulses = {
                {0,    0.0, 10.0, true, 0u},
                {1, 2500.0, 10.0, true, 1u},
                {2, 5000.0, 10.0, true, 2u},
            };
            ex_jb.report = ex_rep;
            std::vector<BallDetection2D> ex_d0, ex_d1;
            for (int k = 0; k < 3; ++k) {
                const double t = k * 0.0025;
                const Vec3d pw{-0.08 + 22.0 * t, 0.0, 0.08 + 4.5 * t - 0.5 * 9.80665 * t * t};
                auto b0 = proj_ball(CameraRole::kCam0, pw, static_cast<uint8_t>(k));
                auto b1 = proj_ball(CameraRole::kCam1, pw, static_cast<uint8_t>(k));
                b0.texture_score = 0.9; b0.blur_px = 1.0;
                b1.texture_score = 0.9; b1.blur_px = 1.0;
                ex_d0.push_back(b0);
                ex_d1.push_back(b1);
            }
            V2ShotPipelineConfig ex_pcfg{};
            ex_pcfg.enable_parallel_cam_spin = true;

            for (CameraRole throw_role : {CameraRole::kCam0, CameraRole::kCam1}) {
                bool caught_a = false;
                try {
                    (void)ProcessJoinedShotBundle(
                        ex_jb, rig, ex_d0, ex_d1, ex_pcfg,
                        [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                            const Vec3d&, const Vec3d&, const SpinShotHint&) -> SpinPredictionOutput {
                            if (role == throw_role) {
                                throw std::runtime_error("stageA_throw");
                            }
                            SpinPredictionOutput sp{};
                            sp.ok = false;
                            return sp;
                        });
                } catch (const std::runtime_error& e) {
                    caught_a = (std::string(e.what()) == "stageA_throw");
                }
                CHECK(caught_a, "T4-R1-03: Stage A parallel spin must join cleanly and propagate camera exception");

                bool caught_c = false;
                try {
                    (void)ProcessJoinedShotBundle(
                        ex_jb, rig, ex_d0, ex_d1, ex_pcfg,
                        [](CameraRole, const BallDetection2D&, const BallDetection2D&,
                           const Vec3d&, const Vec3d&, const SpinShotHint&) -> SpinPredictionOutput {
                            return SpinPredictionOutput{};  // Force Stage C wide fallback
                        },
                        {},
                        [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                            const Vec3d&, const Vec3d&, const Mat3d*, const SpinShotHint&) -> SpinPredictionOutput {
                            if (role == throw_role) {
                                throw std::runtime_error("stageC_throw");
                            }
                            return SpinPredictionOutput{};
                        });
                } catch (const std::runtime_error& e) {
                    caught_c = (std::string(e.what()) == "stageC_throw");
                }
                CHECK(caught_c, "T4-R1-03: Stage C parallel spin must join cleanly and propagate camera exception");
            }
        }
    }

#ifdef PITRAC_HAVE_OPENCV
    // 3) Real OpenCV synthetic 4-frame (3 strobe + 1 BG) RAW12 test:
    //    moving Lambertian sphere on bright static background, including:
    //    - f0: clean interior ball,
    //    - f1: bright mat-reflection lobe directly below ball (q18 guard),
    //    - f2: border-clipped ball touching top image edge (q22 f4 guard),
    //    - plus empty static BG control -> 0 FP!
    {
        const uint32_t W = 800u;
        const uint32_t H = 600u;
        StereoRigCalibration rig{};
        rig.cam0 = {static_cast<int>(W), static_cast<int>(H), 1200.0, 1200.0, 400.0, 300.0, {}, true};
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.45, 0.12};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        // 60 mm projects the interior CAM1 centers to y=460 (120 mm put them
        // outside at y=620 and clipped away the mat lobe being measured).
        rig.t_10 = {0.0, 0.06, 0.0};
        rig.world_registered = true;

        const Mat3d R_c0_w = MatTranspose(rig.R_world_from_cam0);
        // Bright textured static background (ambient + strobe-lit turf stripes)
        std::vector<uint16_t> static_bg(static_cast<size_t>(W) * static_cast<size_t>(H), 180u);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                static_bg[y * W + x] = static_cast<uint16_t>(180u + ((x / 20u + y / 20u) % 2u) * 140u);
            }
        }
        auto draw_sphere = [&](std::vector<uint16_t>& img, double cx, double cy, double r,
                               bool add_mat_glare, double glare_extent = 1.75) {
            const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - 2.0)));
            const int y1 = std::min(static_cast<int>(H) - 1, static_cast<int>(std::ceil(cy + r + (add_mat_glare ? 0.85 * r : 2.0))));
            const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - 2.0)));
            const int x1 = std::min(static_cast<int>(W) - 1, static_cast<int>(std::ceil(cx + r + 2.0)));
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x) {
                    const double dx = static_cast<double>(x) - cx;
                    const double dy = static_cast<double>(y) - cy;
                    const double d2 = dx * dx + dy * dy;
                    if (d2 <= r * r) {
                        const double cos_th = std::sqrt(std::max(0.0, 1.0 - d2 / (r * r)));
                        const int add = static_cast<int>(std::lround(420.0 * (0.35 + 0.65 * cos_th)));
                        img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] =
                            static_cast<uint16_t>(std::min(4095, static_cast<int>(img[static_cast<size_t>(y) * W + static_cast<size_t>(x)]) + add));
                    } else if (add_mat_glare && dy > 0.6 * r && dy <= glare_extent * r && std::abs(dx) <= 0.78 * r) {
                        // Dimmer mat-reflection lobe directly below ball (~46 DN, > 22 DN low thresh, < 72 DN high thresh)
                        img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] =
                            static_cast<uint16_t>(std::min(4095, static_cast<int>(img[static_cast<size_t>(y) * W + static_cast<size_t>(x)]) + 46));
                    }
                }
            }
        };

        // 3 ball world positions: f0 clean interior, f1 with mat glare lobe below, f2 touching top border!
        const std::vector<Vec3d> pts_w = {
            {-0.06, 0.0, 0.12},
            { 0.01, 0.0, 0.12},
            { 0.08, 0.0, 0.23175},  // y=2 px: half disk, aspect > 1.85, needs the border gate
        };

        JoinedShotBundle raw_b{};
        BoardShotReport rep = MakeCleanReport(0x186u, 50u, StrobeMode::kLive, TriggerKind::kDetected);
        rep.frame_count = 4;
        rep.strobe_frames = 3;
        rep.frame_flags = kShotFrameFlagHasBg;
        rep.bg_frame_index = static_cast<uint8_t>(3u);
        rep.hold0_us = 10000;
        rep.hold_rest_us = 10000;
        rep.scheduled_pulses = {
            {0, 0.0, 15.0, true, 0u},
            {1, 8350.0, 15.0, true, 1u},
            {2, 16700.0, 15.0, true, 2u},
        };
        raw_b.report = rep;
        std::vector<Vec2d> true_uv0, true_uv1;

        for (size_t k = 0; k < 3u; ++k) {
            std::vector<uint16_t> im0 = static_bg;
            std::vector<uint16_t> im1 = static_bg;
            const Vec3d pc0 = MatMulVec(R_c0_w, {pts_w[k][0] - rig.t_world_cam0[0], pts_w[k][1] - rig.t_world_cam0[1], pts_w[k][2] - rig.t_world_cam0[2]});
            const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
            const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
            const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
            const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
            true_uv0.push_back(uv0);
            true_uv1.push_back(uv1);
            const double r0 = rig.cam0.fx * 0.021335 / pc0[2];
            const double r1 = rig.cam1.fx * 0.021335 / pc1[2];
            draw_sphere(im0, uv0[0], uv0[1], r0, /*add_mat_glare=*/(k == 1u));
            draw_sphere(im1, uv1[0], uv1[1], r1, /*add_mat_glare=*/(k == 1u));
            raw_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 1u + static_cast<uint32_t>(k), 1000LL + static_cast<int64_t>(k)));
            raw_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 1u + static_cast<uint32_t>(k), 1000LL + static_cast<int64_t>(k)));
        }
        // Frame 3 = BG frame (ambient only: dark pedestal + static ambient)
        std::vector<uint16_t> ambient_bg(static_cast<size_t>(W) * static_cast<size_t>(H), 90u);
        raw_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, ambient_bg, 4u, 1004LL));
        raw_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, ambient_bg, 4u, 1004LL));
        const JoinedShotBundle work_b = BuildBgSubtractedBundle(raw_b, true);

        std::vector<BallDetection2D> det0, det1;
        std::vector<ClassicalDetRecord> rec0, rec1;
        ClassicalDetectTimings tim{};
        DetectBallsClassicalStrobeBg(raw_b, work_b, rig, ClassicalDetectorConfig{}, det0, det1, rec0, rec1, tim);
        CHECK(CountStereoConsistentBallFrames(det0, det1) == 3u,
              "Hardened classical strobe_bg must recover all 3 frames incl. q18 reflection & q22 border clip");
        CHECK(det0.size() == 3u && det1.size() == 3u, "Reflection must not create a second ball");
        CHECK(tim.raw_prop_cam0 == 3 && tim.raw_prop_cam1 == 3,
              "A dim second distance peak below a bright ball must be removed before stereo matching");
        for (const auto& d : det1) {
            CHECK_NEAR(d.cy_px, true_uv1.at(d.frame_index)[1], 3.0, "CAM1 stereo mate Y");
        }
        for (const auto& d : det0) {
            if (d.frame_index == 1u) {
                CHECK_NEAR(d.cy_px, true_uv0[1][1], 3.0, "q18 mat-reflection guard must prevent downward pull on f1");
            } else if (d.frame_index == 2u) {
                CHECK_NEAR(d.cx_px, true_uv0[2][0], 5.0, "q22 border-clipping fix must recover clipped ball on f2");
                CHECK_NEAR(d.cy_px, true_uv0[2][1], 3.0, "q22 clipped center Y");
            }
        }

        // The long f1 lobe above can split at the distance-transform stage, leaving
        // an already centered upper seed. A shorter lobe yields one stretched low
        // seed below the high core. Check the proposal BEFORE subpixel refinement.
        {
            JoinedShotBundle lobe_b = raw_b;
            auto im0 = static_bg;
            auto im1 = static_bg;
            const double radius = rig.cam0.fx * 0.021335 / 0.45;
            draw_sphere(im0, true_uv0[0][0], true_uv0[0][1], radius, true, 1.50);
            draw_sphere(im1, true_uv1[0][0], true_uv1[0][1], radius, true, 1.50);
            lobe_b.cam0_frames[0] = make_raw12_frame(CameraRole::kCam0, W, H, im0, 1u, 1000LL);
            lobe_b.cam1_frames[0] = make_raw12_frame(CameraRole::kCam1, W, H, im1, 1u, 1000LL);
            const auto work = BuildBgSubtractedBundle(lobe_b, true);
            DetectBallsClassicalStrobeBg(lobe_b, work, rig, ClassicalDetectorConfig{}, det0, det1, rec0, rec1, tim);
            CHECK(tim.raw_prop_cam0 == 3 && tim.raw_prop_cam1 == 3 &&
                  CountStereoConsistentBallFrames(det0, det1) == 3u,
                  "Fix A: stretched reflection must yield just one proposal per frame and camera");
            CHECK_NEAR(rec0.at(0).raw_cy, true_uv0[0][1], 2.0, "Fix A: stretched CAM0 low seed must yield to high core");
            CHECK_NEAR(rec1.at(0).raw_cy, true_uv1[0][1], 2.0, "Fix A: stretched CAM1 low seed must yield to high core");
        }

        // Empty static background control -> 0 FP!
        JoinedShotBundle empty_b = raw_b;
        for (size_t k = 0; k < 3u; ++k) {
            empty_b.cam0_frames[k] = make_raw12_frame(CameraRole::kCam0, W, H, static_bg, 10u + static_cast<uint32_t>(k), 2000LL + static_cast<int64_t>(k));
            empty_b.cam1_frames[k] = make_raw12_frame(CameraRole::kCam1, W, H, static_bg, 10u + static_cast<uint32_t>(k), 2000LL + static_cast<int64_t>(k));
        }
        const JoinedShotBundle empty_work = BuildBgSubtractedBundle(empty_b, true);
        DetectBallsClassicalStrobeBg(empty_b, empty_work, rig, ClassicalDetectorConfig{}, det0, det1, rec0, rec1, tim);
        CHECK(det0.empty() && det1.empty(), "Empty static background must produce 0 false positives");

        // 4) Fix A regression test: unstretched round ball with strong upper-hemisphere specular
        //    high_seed (hs.cy < ls.cy - 0.12*ls.r) must NOT overwrite full-disk low_seed!
        {
            std::vector<uint16_t> dark_bg(static_cast<size_t>(W) * static_cast<size_t>(H), 94u);
            auto draw_overhead_spec_ball = [&](std::vector<uint16_t>& img, double cx, double cy, double r) {
                const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - 2.0)));
                const int y1 = std::min(static_cast<int>(H) - 1, static_cast<int>(std::ceil(cy + r + 2.0)));
                const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - 2.0)));
                const int x1 = std::min(static_cast<int>(W) - 1, static_cast<int>(std::ceil(cx + r + 2.0)));
                for (int y = y0; y <= y1; ++y) {
                    for (int x = x0; x <= x1; ++x) {
                        const double dx = static_cast<double>(x) - cx;
                        const double dy = static_cast<double>(y) - cy;
                        const double d2 = dx * dx + dy * dy;
                        if (d2 <= r * r) {
                            // Full round disk >= 46 DN (> 22 DN low thresh, < 72 DN high thresh) with
                            // bright overhead specular cap (> 72 DN) strictly in the upper hemisphere
                            // so hs.cy < ls.cy - 0.25*r while bb_height ~= bb_width (unstretched).
                            const double cap_d2 = dx * dx + (dy + 0.36 * r) * (dy + 0.36 * r);
                            const int dn = (cap_d2 <= (0.56 * r) * (0.56 * r)) ? 240 : 58;
                            img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] =
                                static_cast<uint16_t>(90 + dn);
                        }
                    }
                }
            };

            const std::vector<Vec3d> spec_pts = {
                {-0.07, 0.0, 0.12},
                { 0.00, 0.0, 0.12},
                { 0.07, 0.0, 0.12},
            };
            JoinedShotBundle spec_b{};
            spec_b.report = rep;
            std::vector<Vec2d> suv0;
            std::vector<double> sr0;
            for (size_t k = 0; k < 3u; ++k) {
                std::vector<uint16_t> im0 = dark_bg;
                std::vector<uint16_t> im1 = dark_bg;
                const Vec3d pc0 = MatMulVec(R_c0_w, {spec_pts[k][0] - rig.t_world_cam0[0], spec_pts[k][1] - rig.t_world_cam0[1], spec_pts[k][2] - rig.t_world_cam0[2]});
                const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
                const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
                const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                const double rad0 = rig.cam0.fx * 0.021335 / pc0[2];
                const double rad1 = rig.cam1.fx * 0.021335 / pc1[2];
                suv0.push_back(uv0);
                sr0.push_back(rad0);
                draw_overhead_spec_ball(im0, uv0[0], uv0[1], rad0);
                draw_overhead_spec_ball(im1, uv1[0], uv1[1], rad1);
                spec_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 20u + static_cast<uint32_t>(k), 3000LL + static_cast<int64_t>(k)));
                spec_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 20u + static_cast<uint32_t>(k), 3000LL + static_cast<int64_t>(k)));
            }
            spec_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, ambient_bg, 24u, 3004LL));
            spec_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, ambient_bg, 24u, 3004LL));
            const JoinedShotBundle spec_work = BuildBgSubtractedBundle(spec_b, true);

            std::vector<BallDetection2D> sd0, sd1;
            std::vector<ClassicalDetRecord> srec0, srec1;
            ClassicalDetectTimings stim{};
            DetectBallsClassicalStrobeBg(spec_b, spec_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
            CHECK(sd0.size() == 3u && sd1.size() == 3u && CountStereoConsistentBallFrames(sd0, sd1) == 3u,
                  "Fix A: unstretched overhead-specular ball must recover all 3 frames");
            for (const auto& r : srec0) {
                CHECK_NEAR(r.raw_cy, suv0[r.fi][1], 2.5,
                           "Fix A: overhead specular high_seed must NOT pull unstretched round ball upward");
                CHECK_NEAR(r.raw_r, sr0[r.fi], 3.5,
                           "Fix A: overhead specular high_seed must NOT shrink unstretched round ball radius");
            }
        }

        // 5) v1.86.2 dim mat-reflection halo + frame-to-frame stability test (!seed.from_high):
        //    A 14 DN (< 22 DN fg threshold, > 0.08*core_ref) mat-reflection halo extending 8 px
        //    below the lower limb on f0 and f2 (absent on f1) must NOT pull raw_cy downward or
        //    induce a frame-to-frame sawtooth (preventing putt HLA bias & f0->f1 spin disagreement).
        //    At 140 DN the restored 0.18*core_ref scan rejects the halo even without the
        //    from_high gate. At 76 DN the core median is ~65 DN, so the scan's 14 DN floor
        //    admits the halo and an accidental radial pass on low seeds fails this check.
        for (const double peak_dn : {140.0, 76.0}) {
            std::vector<uint16_t> dark_bg(static_cast<size_t>(W) * static_cast<size_t>(H), 94u);
            auto draw_ball_with_optional_halo = [&](std::vector<uint16_t>& img,
                                                    double cx, double cy, double r, bool add_dim_halo) {
                const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - 2.0)));
                const int y1 = std::min(static_cast<int>(H) - 1, static_cast<int>(std::ceil(cy + r + 10.0)));
                const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - 2.0)));
                const int x1 = std::min(static_cast<int>(W) - 1, static_cast<int>(std::ceil(cx + r + 2.0)));
                for (int y = y0; y <= y1; ++y) {
                    for (int x = x0; x <= x1; ++x) {
                        const double dx = static_cast<double>(x) - cx;
                        const double dy = static_cast<double>(y) - cy;
                        const double d2 = dx * dx + dy * dy;
                        if (d2 <= r * r) {
                            const double cos_th = std::sqrt(std::max(0.0, 1.0 - d2 / (r * r)));
                            const int ball_dn = static_cast<int>(std::lround(peak_dn * (0.28 + 0.72 * cos_th)));
                            img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] =
                                static_cast<uint16_t>(90 + ball_dn);
                        } else if (add_dim_halo && dy > 0.55 * r && dy <= r + 8.0 && std::abs(dx) <= 0.85 * r) {
                            // 14 DN above dark_bg (clean_2x = 14 DN: < 22 DN fg thresh, > 0.08*core_ref)
                            img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] =
                                static_cast<uint16_t>(94 + 14);
                        }
                    }
                }
            };

            const std::vector<Vec3d> halo_pts = {
                {-0.07, 0.0, 0.12},
                { 0.00, 0.0, 0.12},
                { 0.07, 0.0, 0.12},
            };
            JoinedShotBundle halo_b{};
            halo_b.report = rep;
            std::vector<Vec2d> huv0;
            for (size_t k = 0; k < 3u; ++k) {
                std::vector<uint16_t> im0 = dark_bg;
                std::vector<uint16_t> im1 = dark_bg;
                const Vec3d pc0 = MatMulVec(R_c0_w, {halo_pts[k][0] - rig.t_world_cam0[0], halo_pts[k][1] - rig.t_world_cam0[1], halo_pts[k][2] - rig.t_world_cam0[2]});
                const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
                const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
                const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                const double rad0 = rig.cam0.fx * 0.021335 / pc0[2];
                const double rad1 = rig.cam1.fx * 0.021335 / pc1[2];
                huv0.push_back(uv0);
                const bool halo_on = (k == 0u || k == 2u);
                draw_ball_with_optional_halo(im0, uv0[0], uv0[1], rad0, halo_on);
                draw_ball_with_optional_halo(im1, uv1[0], uv1[1], rad1, false);
                halo_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 30u + static_cast<uint32_t>(k), 4000LL + static_cast<int64_t>(k)));
                halo_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 30u + static_cast<uint32_t>(k), 4000LL + static_cast<int64_t>(k)));
            }
            halo_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, ambient_bg, 34u, 4004LL));
            halo_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, ambient_bg, 34u, 4004LL));
            const JoinedShotBundle halo_work = BuildBgSubtractedBundle(halo_b, true);

            std::vector<BallDetection2D> hd0, hd1;
            std::vector<ClassicalDetRecord> hrec0, hrec1;
            ClassicalDetectTimings htim{};
            DetectBallsClassicalStrobeBg(halo_b, halo_work, rig, ClassicalDetectorConfig{}, hd0, hd1, hrec0, hrec1, htim);
            CHECK(hd0.size() == 3u && hd1.size() == 3u && CountStereoConsistentBallFrames(hd0, hd1) == 3u,
                  "v1.86.2: dim mat-reflection halo fixture must recover all 3 frames");
            double cy_err[3] = {0.0, 0.0, 0.0};
            for (const auto& r : hrec0) {
                const double err_y = r.raw_cy - huv0[r.fi][1];
                CHECK(std::abs(err_y) <= 1.2,
                      "v1.86.2: 14 DN mat-reflection halo must NOT pull !from_high raw_cy downward by >1.2 px");
                cy_err[r.fi] = err_y;
            }
            CHECK(std::abs(cy_err[1] - cy_err[0]) <= 0.6 && std::abs(cy_err[2] - cy_err[1]) <= 0.6,
                  "v1.86.2: toggling 14 DN halo across f0/f1/f2 must NOT induce >0.6 px frame-to-frame sawtooth");
        }

        // 6) v1.86.2 from_high radial expansion test:
        //    When a stretched reflection lobe forces from_high == true on a ball whose high-threshold
        //    core is shrunk (0.80*r, -11.4 px smaller than true_r), RefineSeedRadialOnClean2x must
        //    still expand raw_r back out to within +-1.5 px of true_r!
        {
            std::vector<uint16_t> dark_bg(static_cast<size_t>(W) * static_cast<size_t>(H), 94u);
            auto draw_shrunk_high_core_with_lobe = [&](std::vector<uint16_t>& img,
                                                       double cx, double cy, double r, bool add_lobe) {
                const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - 2.0)));
                const int y1 = std::min(static_cast<int>(H) - 1, static_cast<int>(std::ceil(cy + r + (add_lobe ? 0.60 * r : 2.0))));
                const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - 2.0)));
                const int x1 = std::min(static_cast<int>(W) - 1, static_cast<int>(std::ceil(cx + r + 2.0)));
                const double r_core_sq = (0.80 * r) * (0.80 * r);
                for (int y = y0; y <= y1; ++y) {
                    for (int x = x0; x <= x1; ++x) {
                        const double dx = static_cast<double>(x) - cx;
                        const double dy = static_cast<double>(y) - cy;
                        const double d2 = dx * dx + dy * dy;
                        if (d2 <= r_core_sq) {
                            // High-threshold core (clean_2x = 180 DN >= 72 DN -> shrunk 0.80*r high_seed)
                            img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] = static_cast<uint16_t>(94 + 180);
                        } else if (d2 <= r * r) {
                            // Outer ball shell (clean_2x = 54 DN: > 22 DN low & > 32.4 DN limb_thr, < 72 DN high)
                            img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] = static_cast<uint16_t>(94 + 54);
                        } else if (add_lobe && dy > 0.5 * r && dy <= 1.52 * r && std::abs(dx) <= 0.88 * r) {
                            // Stretched lower mat-reflection lobe (clean_2x = 42 DN) forcing ls = hs (from_high=true)
                            img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] = static_cast<uint16_t>(94 + 42);
                        }
                    }
                }
            };

            const std::vector<Vec3d> exp_pts = {
                {-0.07, 0.0, 0.12},
                { 0.00, 0.0, 0.12},
                { 0.07, 0.0, 0.12},
            };
            JoinedShotBundle exp_b{};
            exp_b.report = rep;
            std::vector<Vec2d> euv0;
            std::vector<double> er0;
            for (size_t k = 0; k < 3u; ++k) {
                std::vector<uint16_t> im0 = dark_bg;
                std::vector<uint16_t> im1 = dark_bg;
                const Vec3d pc0 = MatMulVec(R_c0_w, {exp_pts[k][0] - rig.t_world_cam0[0], exp_pts[k][1] - rig.t_world_cam0[1], exp_pts[k][2] - rig.t_world_cam0[2]});
                const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
                const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
                const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                const double rad0 = rig.cam0.fx * 0.021335 / pc0[2];
                const double rad1 = rig.cam1.fx * 0.021335 / pc1[2];
                euv0.push_back(uv0);
                er0.push_back(rad0);
                draw_shrunk_high_core_with_lobe(im0, uv0[0], uv0[1], rad0, /*add_lobe=*/(k == 1u));
                draw_shrunk_high_core_with_lobe(im1, uv1[0], uv1[1], rad1, /*add_lobe=*/(k == 1u));
                exp_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 40u + static_cast<uint32_t>(k), 5000LL + static_cast<int64_t>(k)));
                exp_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 40u + static_cast<uint32_t>(k), 5000LL + static_cast<int64_t>(k)));
            }
            exp_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, ambient_bg, 44u, 5004LL));
            exp_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, ambient_bg, 44u, 5004LL));
            const JoinedShotBundle exp_work = BuildBgSubtractedBundle(exp_b, true);

            std::vector<BallDetection2D> ed0, ed1;
            std::vector<ClassicalDetRecord> erec0, erec1;
            ClassicalDetectTimings etim{};
            DetectBallsClassicalStrobeBg(exp_b, exp_work, rig, ClassicalDetectorConfig{}, ed0, ed1, erec0, erec1, etim);
            CHECK(ed0.size() == 3u && ed1.size() == 3u && CountStereoConsistentBallFrames(ed0, ed1) == 3u,
                  "v1.86.2: from_high radial expansion fixture must recover all 3 frames");
            bool checked_f1 = false;
            for (const auto& r : erec0) {
                if (r.fi == 1u) {
                    checked_f1 = true;
                    CHECK_NEAR(r.raw_cy, euv0[1][1], 2.0,
                               "v1.86.2: from_high replacement must stay centered on true ball Y");
                    CHECK_NEAR(r.raw_r, er0[1], 1.5,
                               "v1.86.2: RefineSeedRadialOnClean2x must expand shrunk from_high core back to +-1.5 px of true_r");
                }
            }
            CHECK(checked_f1, "v1.86.2: expected f1 record in from_high expansion fixture");
        }

        // 4) Track 4 st == 2 Localized-Overlap (pf=[0,0,1,1,1] with ~75% p1 ? p2 overlap)
        //    + Outdoor saturated-BG exposure-ratio + T3.1/T3.3 band-pass + direct-sun 0-FP check.
        {
            auto make_st2_bundle = [&](bool outdoor_sat, bool include_balls) {
                JoinedShotBundle jb{};
                jb.outcome = JoinOutcome::kJoinedClean;
                jb.trigger_kind = TriggerKind::kDetected;
                jb.strobe_mode = StrobeMode::kLive;
                jb.publish_eligible = true;
                BoardShotReport r2 = MakeCleanReport(0x186u, 77u, StrobeMode::kLive, TriggerKind::kDetected);
                r2.frame_count = 3u;
                r2.strobe_frames = 2u;
                r2.frame_flags = kShotFrameFlagHasBg;
                r2.bg_frame_index = static_cast<uint8_t>(2u);
                r2.hold0_us = 881u;
                r2.hold_rest_us = 8250u;
                const uint8_t pfs[5] = {0u, 0u, 1u, 1u, 1u};
                r2.scheduled_pulses.clear();
                for (uint8_t k = 0; k < 5u; ++k) {
                    r2.scheduled_pulses.push_back(ScheduledPulse{k, static_cast<double>(k) * 1000.0, 10.0, true, pfs[k]});
                }
                jb.report = r2;
                const double r0 = static_cast<double>(r2.hold0_us) / static_cast<double>(r2.hold_rest_us);
                const std::vector<Vec3d> ball_pts = {
                    {-0.10, 0.0, 0.12}, // p0 in f0
                    {-0.03, 0.0, 0.12}, // p1 in f0 (heavily overlaps p2 in f1!)
                    {-0.02, 0.0, 0.12}, // p2 in f1 (~76% overlap with p1!)
                    { 0.05, 0.0, 0.12}, // p3 in f1
                    { 0.12, 0.0, 0.12}, // p4 in f1
                };
                for (uint8_t fi = 0; fi < 3u; ++fi) {
                    std::vector<uint16_t> im0(static_cast<size_t>(W) * static_cast<size_t>(H), 240u);
                    std::vector<uint16_t> im1(static_cast<size_t>(W) * static_cast<size_t>(H), 240u);
                    const double amb_scale = (fi == 0u) ? r0 : 1.0;
                    const double flash_e = (fi == 0u) ? 2.0 : ((fi == 1u) ? 3.0 : 0.0);
                    for (uint32_t y = 0; y < H; ++y) {
                        for (uint32_t x = 0; x < W; ++x) {
                            double amb = 0.0;
                            if (outdoor_sat) {
                                amb = (x >= 600u) ? 5500.0 : (400.0 + 0.8 * static_cast<double>(y));
                                if (x >= 680u && x <= 740u && y >= 80u && y <= 140u) amb = 50000.0;
                            }
                            const double turf = flash_e * (25.0 + 15.0 * (static_cast<double>(y) / static_cast<double>(H)));
                            const uint16_t v = static_cast<uint16_t>(std::clamp(240.0 + amb_scale * amb + turf, 0.0, 4095.0));
                            im0[static_cast<size_t>(y) * W + x] = v;
                            im1[static_cast<size_t>(y) * W + x] = v;
                        }
                    }
                    if (include_balls && fi < 2u) {
                        for (size_t pi = 0; pi < ball_pts.size(); ++pi) {
                            if (pfs[pi] != fi) continue;
                            const Vec3d pc0 = MatMulVec(R_c0_w, {ball_pts[pi][0] - rig.t_world_cam0[0],
                                                                 ball_pts[pi][1] - rig.t_world_cam0[1],
                                                                 ball_pts[pi][2] - rig.t_world_cam0[2]});
                            const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
                            const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
                            const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                            const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                            const double rad0 = rig.cam0.fx * 0.021335 / pc0[2];
                            const double rad1 = rig.cam1.fx * 0.021335 / pc1[2];
                            draw_sphere(im0, uv0[0], uv0[1], rad0, false);
                            draw_sphere(im1, uv1[0], uv1[1], rad1, false);
                        }
                    }
                    jb.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 200u + fi, 9000LL + fi));
                    jb.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 200u + fi, 9000LL + fi));
                }
                jb.cam0_frame = jb.cam0_frames[0];
                jb.cam1_frame = jb.cam1_frames[0];
                return jb;
            };

            const JoinedShotBundle st2_in = make_st2_bundle(false, true);
            const JoinedShotBundle st2_in_work = BuildBgSubtractedBundle(st2_in, true);
            std::vector<BallDetection2D> sd0, sd1;
            std::vector<ClassicalDetRecord> srec0, srec1;
            ClassicalDetectTimings stim{};
            DetectBallsClassicalStrobeBg(st2_in, st2_in_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
            CHECK(sd0.size() == 5u && sd1.size() == 5u,
                  "Track 4: st==2 Localized-Overlap must detect all 5 balls incl. ~76% p1/p2 overlap");

            const JoinedShotBundle st2_sun_empty = make_st2_bundle(true, false);
            const JoinedShotBundle st2_sun_empty_work = BuildBgSubtractedBundle(st2_sun_empty, true);
            DetectBallsClassicalStrobeBg(st2_sun_empty, st2_sun_empty_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
            CHECK(sd0.empty() && sd1.empty(),
                  "Track 4: outdoor saturated-BG + direct sun disk empty frame must produce 0 FP");

            const JoinedShotBundle st2_sun_balls = make_st2_bundle(true, true);
            const JoinedShotBundle st2_sun_balls_work = BuildBgSubtractedBundle(st2_sun_balls, true);
            DetectBallsClassicalStrobeBg(st2_sun_balls, st2_sun_balls_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
            CHECK(sd0.size() >= 4u && sd1.size() >= 4u,
                  "Track 4: outdoor exposure-ratio + T3.1 band-pass must recover strobe balls in direct sun");

            // D010: Matched-exposure (ratio == 1.0, FW 1.86 Outdoor 120 us all frames) with
            // saturated BG patch (BG >= 3900 DN) must STILL engage T3.1 band-pass to recover a
            // strobe-lit ball over the saturated BG patch while suppressing a direct-sun disk (0 FP).
            {
                JoinedShotBundle d010_b{};
                d010_b.outcome = JoinOutcome::kJoinedClean;
                d010_b.trigger_kind = TriggerKind::kDetected;
                d010_b.strobe_mode = StrobeMode::kLive;
                d010_b.publish_eligible = true;
                BoardShotReport r_out = MakeCleanReport(0x186u, 78u, StrobeMode::kLive, TriggerKind::kDetected);
                r_out.frame_count = 3u;
                r_out.strobe_frames = 2u;
                r_out.frame_flags = kShotFrameFlagHasBg;
                r_out.bg_frame_index = static_cast<uint8_t>(2u);
                r_out.hold0_us = 120u;
                r_out.hold_rest_us = 120u;  // ratio == 1.0 (matched exposure)
                r_out.scheduled_pulses = {
                    {0,    0.0, 10.0, true, 0u},
                    {1, 1000.0, 10.0, true, 0u},
                    {2, 2000.0, 10.0, true, 1u},
                };
                d010_b.report = r_out;
                const std::vector<Vec3d> out_pts = {
                    { 0.08, 0.0, 0.12},  // f0: projects inside x >= 500 saturated BG!
                    {-0.06, 0.0, 0.12},  // f0: unsaturated BG
                    {-0.01, 0.0, 0.12},  // f1: unsaturated BG
                };
                const uint8_t out_pfs[3] = {0u, 0u, 1u};
                Vec2d p0_uv0{}, p0_uv1{};
                for (uint8_t fi = 0; fi < 3u; ++fi) {
                    std::vector<uint16_t> im0(static_cast<size_t>(W) * static_cast<size_t>(H), 420u);
                    std::vector<uint16_t> im1(static_cast<size_t>(W) * static_cast<size_t>(H), 420u);
                    for (uint32_t y = 0; y < H; ++y) {
                        for (uint32_t x = 0; x < W; ++x) {
                            uint16_t v = static_cast<uint16_t>(420u + (y / 4u));
                            // Direct-sun disk saturating ALL frames (f0, f1, BG) in top-left corner -> 0 FP
                            if (x >= 40u && x <= 100u && y >= 40u && y <= 100u) v = 4095u;
                            // Saturated-BG patch on right side (x >= 500): clipped at 4050 DN in BG
                            // while strobe frames are locally unsaturated (600 DN) so naive f - BG <= 0
                            // would completely erase p0 without the D010 T3.1 fallback!
                            if (x >= 500u) v = (fi == 2u) ? 4050u : 600u;
                            im0[static_cast<size_t>(y) * W + x] = v;
                            im1[static_cast<size_t>(y) * W + x] = v;
                        }
                    }
                    if (fi < 2u) {
                        for (size_t pi = 0; pi < out_pts.size(); ++pi) {
                            if (out_pfs[pi] != fi) continue;
                            const Vec3d pc0 = MatMulVec(R_c0_w, {out_pts[pi][0] - rig.t_world_cam0[0],
                                                                 out_pts[pi][1] - rig.t_world_cam0[1],
                                                                 out_pts[pi][2] - rig.t_world_cam0[2]});
                            const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
                            const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
                            const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                            const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                            if (pi == 0u) { p0_uv0 = uv0; p0_uv1 = uv1; }
                            const double rad0 = rig.cam0.fx * 0.021335 / pc0[2];
                            const double rad1 = rig.cam1.fx * 0.021335 / pc1[2];
                            draw_sphere(im0, uv0[0], uv0[1], rad0, false);
                            draw_sphere(im1, uv1[0], uv1[1], rad1, false);
                        }
                    }
                    d010_b.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 220u + fi, 9500LL + fi));
                    d010_b.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 220u + fi, 9500LL + fi));
                }
                d010_b.cam0_frame = d010_b.cam0_frames[0];
                d010_b.cam1_frame = d010_b.cam1_frames[0];
                const JoinedShotBundle d010_work = BuildBgSubtractedBundle(d010_b, true);
                DetectBallsClassicalStrobeBg(d010_b, d010_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
                CHECK(sd0.size() == 3u && sd1.size() == 3u,
                      "D010: ratio==1.0 matched exposure with saturated BG must recover all 3 balls and 0 sun FPs");
                bool found_sat_ball0 = false, found_sat_ball1 = false;
                for (const auto& d : sd0) {
                    if (d.frame_index == 0u && std::hypot(d.cx_px - p0_uv0[0], d.cy_px - p0_uv0[1]) < 4.0) found_sat_ball0 = true;
                }
                for (const auto& d : sd1) {
                    if (d.frame_index == 0u && std::hypot(d.cx_px - p0_uv1[0], d.cy_px - p0_uv1[1]) < 4.0) found_sat_ball1 = true;
                }
                CHECK(found_sat_ball0 && found_sat_ball1,
                      "D010: matched-exposure T3.1 fallback must recover ball inside BG>=3900 saturated region on both cameras");
            }

            // SW v1.87.1: FW 1.86 Outdoor sk > 1.0 (hold0=1200, hold_rest=120 -> sk=10.0) with
            // UNSATURATED BG (bg_sat_count == 0):
            // - True hardware black level bl_true=60 (< ped=64) exercises EstimateTrueBlackLevelScaleGt1
            //   (naive ped=64 would leave +36 DN fake background floor across the whole frame!).
            // - Direct-sun patch (bg=500, f0=4095 -> amb_sat==true) must produce 0 false detections.
            // - Bright strobe-lit ball over moderate grass (bg=200, amb_sat==false) whose center highlight
            //   clips f0=4095 MUST be detected accurately in stereo (proving amb_sat does not erase balls!).
            {
                auto draw_clipped_highlight_sphere = [&](std::vector<uint16_t>& img, double cx, double cy, double r) {
                    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r - 2.0)));
                    const int y1 = std::min(static_cast<int>(H) - 1, static_cast<int>(std::ceil(cy + r + 2.0)));
                    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r - 2.0)));
                    const int x1 = std::min(static_cast<int>(W) - 1, static_cast<int>(std::ceil(cx + r + 2.0)));
                    for (int y = y0; y <= y1; ++y) {
                        for (int x = x0; x <= x1; ++x) {
                            const double dx = static_cast<double>(x) - cx;
                            const double dy = static_cast<double>(y) - cy;
                            const double d2 = dx * dx + dy * dy;
                            if (d2 <= r * r) {
                                const double cos_th = std::sqrt(std::max(0.0, 1.0 - d2 / (r * r)));
                                // Center highlight clips f0=4095 (1460 + 2800 -> 4095) while outer limb stays unsaturated.
                                const int add = static_cast<int>(std::lround(2800.0 * (0.25 + 0.75 * cos_th)));
                                img[static_cast<size_t>(y) * W + static_cast<size_t>(x)] =
                                    static_cast<uint16_t>(std::min(4095, static_cast<int>(img[static_cast<size_t>(y) * W + static_cast<size_t>(x)]) + add));
                            }
                        }
                    }
                };

                const std::vector<Vec3d> out10_pts = {
                    {-0.06, 0.0, 0.12},  // f0: clipped-highlight strobe ball over moderate grass (bg=200)
                    { 0.00, 0.0, 0.12},  // f0: normal strobe ball over moderate grass
                    { 0.06, 0.0, 0.12},  // f1: normal strobe ball over moderate grass
                };
                const uint8_t out10_pfs[3] = {0u, 0u, 1u};
                Vec2d clip_uv0{}, clip_uv1{};

                auto build_sk10_unsat_bg = [&](bool include_balls) {
                    JoinedShotBundle jb{};
                    jb.outcome = JoinOutcome::kJoinedClean;
                    jb.trigger_kind = TriggerKind::kDetected;
                    jb.strobe_mode = StrobeMode::kLive;
                    jb.publish_eligible = true;
                    BoardShotReport r_out = MakeCleanReport(0x186u, 79u, StrobeMode::kLive, TriggerKind::kDetected);
                    r_out.frame_count = 3u;
                    r_out.strobe_frames = 2u;
                    r_out.frame_flags = kShotFrameFlagHasBg;
                    r_out.bg_frame_index = static_cast<uint8_t>(2u);
                    r_out.hold0_us = 1200u;
                    r_out.hold_rest_us = 120u;  // sk = 10.0 on f0, 1.0 on f1
                    r_out.scheduled_pulses = {
                        {0,    0.0, 10.0, true, 0u},
                        {1, 1000.0, 10.0, true, 0u},
                        {2, 2000.0, 10.0, true, 1u},
                    };
                    jb.report = r_out;

                    constexpr int kBlTrue = 60;
                    for (uint8_t fi = 0; fi < 3u; ++fi) {
                        std::vector<uint16_t> im0(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
                        std::vector<uint16_t> im1(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
                        for (uint32_t y = 0; y < H; ++y) {
                            for (uint32_t x = 0; x < W; ++x) {
                                const bool sun_patch = (x >= 40u && x <= 100u && y >= 40u && y <= 100u);
                                const int bg_dn = sun_patch ? 500 : 200;
                                const int dn = (fi == 0u)
                                    ? std::min(4095, kBlTrue + 10 * (bg_dn - kBlTrue))
                                    : bg_dn;
                                im0[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(dn);
                                im1[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(dn);
                            }
                        }
                        if (include_balls && fi < 2u) {
                            for (size_t pi = 0; pi < out10_pts.size(); ++pi) {
                                if (out10_pfs[pi] != fi) continue;
                                const Vec3d pc0 = MatMulVec(R_c0_w, {out10_pts[pi][0] - rig.t_world_cam0[0],
                                                                     out10_pts[pi][1] - rig.t_world_cam0[1],
                                                                     out10_pts[pi][2] - rig.t_world_cam0[2]});
                                const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
                                const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
                                const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                                const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                                const double rad0 = rig.cam0.fx * 0.021335 / pc0[2];
                                const double rad1 = rig.cam1.fx * 0.021335 / pc1[2];
                                if (pi == 0u) {
                                    clip_uv0 = uv0;
                                    clip_uv1 = uv1;
                                    draw_clipped_highlight_sphere(im0, uv0[0], uv0[1], rad0);
                                    draw_clipped_highlight_sphere(im1, uv1[0], uv1[1], rad1);
                                } else {
                                    draw_sphere(im0, uv0[0], uv0[1], rad0, false);
                                    draw_sphere(im1, uv1[0], uv1[1], rad1, false);
                                }
                            }
                        }
                        jb.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 240u + fi, 9700LL + fi));
                        jb.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 240u + fi, 9700LL + fi));
                    }
                    jb.cam0_frame = jb.cam0_frames[0];
                    jb.cam1_frame = jb.cam1_frames[0];
                    return jb;
                };

                // Empty frame with direct-sun patch -> 0 FPs
                const JoinedShotBundle sk10_empty = build_sk10_unsat_bg(false);
                const JoinedShotBundle sk10_empty_work = BuildBgSubtractedBundle(sk10_empty, true);
                DetectBallsClassicalStrobeBg(sk10_empty, sk10_empty_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
                CHECK(sd0.empty() && sd1.empty() && stim.raw_prop_cam0 == 0 && stim.raw_prop_cam1 == 0,
                      "v1.87.1 sk=10.0 unsat-BG empty frame with direct-sun patch must produce 0 FPs");

                // Clipped-highlight ball over moderate grass + direct-sun patch -> 3/3 balls, 0 sun FPs
                const JoinedShotBundle sk10_balls = build_sk10_unsat_bg(true);
                const JoinedShotBundle sk10_balls_work = BuildBgSubtractedBundle(sk10_balls, true);
                DetectBallsClassicalStrobeBg(sk10_balls, sk10_balls_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
                CHECK(sd0.size() == 3u && sd1.size() == 3u,
                      "v1.87.1 sk=10.0 unsat-BG must detect all 3 balls (incl. 4095-clipped highlight) with 0 sun FPs");
                bool found_clip0 = false, found_clip1 = false;
                for (const auto& d : sd0) {
                    CHECK(std::hypot(d.cx_px - 70.0, d.cy_px - 70.0) > 80.0,
                          "v1.87.1 sk=10.0 unsat-BG must have 0 detections near direct-sun patch on CAM0");
                    if (d.frame_index == 0u && std::hypot(d.cx_px - clip_uv0[0], d.cy_px - clip_uv0[1]) < 4.0) found_clip0 = true;
                }
                for (const auto& d : sd1) {
                    CHECK(std::hypot(d.cx_px - 70.0, d.cy_px - 70.0) > 80.0,
                          "v1.87.1 sk=10.0 unsat-BG must have 0 detections near direct-sun patch on CAM1");
                    if (d.frame_index == 0u && std::hypot(d.cx_px - clip_uv1[0], d.cy_px - clip_uv1[1]) < 4.0) found_clip1 = true;
                }
                CHECK(found_clip0 && found_clip1,
                      "v1.87.1 sk=10.0 unsat-BG must preserve and detect 4095-clipped strobe ball highlight in stereo");

                // A bright sphere saturates proposal confidence at 0.99 even if the
                // black-level estimate is wrong. A flat 100 DN disk measures the actual
                // clean interior median via confidence = median / 150 (not clamped).
                auto check_disk = [&](uint32_t hold0, uint32_t hold_rest, uint16_t bg_dn, uint16_t f0_dn,
                                      bool sun_halo = false) {
                    JoinedShotBundle disk = sk10_empty;
                    disk.report->hold0_us = hold0;
                    disk.report->hold_rest_us = hold_rest;
                    for (CameraRole role : {CameraRole::kCam0, CameraRole::kCam1}) {
                        const auto& center = role == CameraRole::kCam0 ? clip_uv0 : clip_uv1;
                        auto& frames = role == CameraRole::kCam0 ? disk.cam0_frames : disk.cam1_frames;
                        std::vector<uint16_t> bg(static_cast<size_t>(W) * H, bg_dn);
                        std::vector<uint16_t> f0(bg.size(), f0_dn);
                        for (uint32_t y = 0; y < H; ++y) {
                            for (uint32_t x = 0; x < W; ++x) {
                                const double dx = x - center[0], dy = y - center[1];
                                if (dx * dx + dy * dy <= 57.0 * 57.0) f0[y * W + x] += 100u;
                                // One clipped tap per 24 px: bm=445 predicts 3910 DN
                                // although br is unsaturated. Only the dilated mask
                                // removes the surrounding ball-shaped 100 DN halo.
                                if (sun_halo && x % 24u == 0u && y % 24u == 0u && dx * dx + dy * dy <= 80.0 * 80.0) {
                                    bg[y * W + x] = 445u;
                                    f0[y * W + x] = 4095u;
                                }
                            }
                        }
                        frames[0] = make_raw12_frame(role, W, H, f0, 250u, 9800LL);
                        frames[1] = make_raw12_frame(role, W, H, bg, 251u, 9801LL);
                        frames[2] = make_raw12_frame(role, W, H, bg, 252u, 9802LL);
                    }
                    disk.cam0_frame = disk.cam0_frames[0];
                    disk.cam1_frame = disk.cam1_frames[0];
                    const auto work = BuildBgSubtractedBundle(disk, true);
                    DetectBallsClassicalStrobeBg(disk, work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
                    if (sun_halo) {
                        CHECK(stim.raw_prop_cam0 == 0 && stim.raw_prop_cam1 == 0 && sd0.empty() && sd1.empty(),
                              "Predicted ambient saturation must suppress the halo before stereo filtering");
                        return;
                    }
                    CHECK(srec0.size() == 1u && srec1.size() == 1u && srec0[0].fi == 0u && srec1[0].fi == 0u,
                          "Flat disk must yield exactly one stereo proposal in f0");
                    CHECK_NEAR(srec0[0].conf * 150.0, 100.0, 1e-4, "CAM0 clean disk median must be 100 DN");
                    CHECK_NEAR(srec1[0].conf * 150.0, 100.0, 1e-4, "CAM1 clean disk median must be 100 DN");
                };
                check_disk(1001u, 1000u, 3064u, 3064u);  // legacy unit scale, not 1.001 (97 DN)
                check_disk(1200u, 120u, 200u, 1460u);    // bl=60, not ped=64 (136 DN)
                check_disk(1200u, 120u, 200u, 1460u, true);

                // SW v1.87.1: FW 1.86 Outdoor sk > 1.0 (sk=10.0) with SATURATED BG (bg_sat_count > 0):
                // - Gradient sunlit grass (bg=180..254, bl_true=60) proves it takes Branch 5 instead of
                //   falling into D010 matched-exposure 1:1 branch.
                // - Saturated-BG sun patch (bg=4095, f0=4095, f1=4095) AND unsaturated-BG sun patch
                //   (bg=500, f0=4095, f1=500) must produce 0 FPs.
                // - Transient bright BG patch (x>=500: bg=4050, f0=600) exercises lazy T3 band-pass fallback.
                const std::vector<Vec3d> out10_sat_pts = {
                    {-0.06, 0.0, 0.12},  // f0: clipped-highlight ball over gradient grass
                    { 0.00, 0.0, 0.12},  // f1: ball over gradient grass
                    { 0.08, 0.0, 0.12},  // f0: ball inside x>=500 transient saturated-BG patch
                };
                const uint8_t out10_sat_pfs[3] = {0u, 1u, 0u};
                Vec2d sat_clip_uv0{}, sat_clip_uv1{}, sat_bp_uv0{}, sat_bp_uv1{};

                auto build_sk10_sat_bg = [&](bool include_balls) {
                    JoinedShotBundle jb{};
                    jb.outcome = JoinOutcome::kJoinedClean;
                    jb.trigger_kind = TriggerKind::kDetected;
                    jb.strobe_mode = StrobeMode::kLive;
                    jb.publish_eligible = true;
                    BoardShotReport r_out = MakeCleanReport(0x186u, 80u, StrobeMode::kLive, TriggerKind::kDetected);
                    r_out.frame_count = 3u;
                    r_out.strobe_frames = 2u;
                    r_out.frame_flags = kShotFrameFlagHasBg;
                    r_out.bg_frame_index = static_cast<uint8_t>(2u);
                    r_out.hold0_us = 1200u;
                    r_out.hold_rest_us = 120u;  // sk = 10.0 on f0, 1.0 on f1
                    r_out.scheduled_pulses = {
                        {0,    0.0, 10.0, true, 0u},
                        {1, 1000.0, 10.0, true, 0u},
                        {2, 2000.0, 10.0, true, 1u},
                    };
                    jb.report = r_out;

                    constexpr int kBlTrue = 60;
                    for (uint8_t fi = 0; fi < 3u; ++fi) {
                        std::vector<uint16_t> im0(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
                        std::vector<uint16_t> im1(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
                        for (uint32_t y = 0; y < H; ++y) {
                            for (uint32_t x = 0; x < W; ++x) {
                                int dn = 0;
                                if (x >= 40u && x <= 100u && y >= 40u && y <= 100u) {
                                    // Saturated-BG sun patch (bg=4095, f0=4095, f1=4095) -> bg_sat_count > 0
                                    dn = 4095;
                                } else if (x >= 40u && x <= 100u && y >= 480u && y <= 540u) {
                                    // Unsaturated-BG direct-sun patch (bg=500, f0=4095, f1=500)
                                    dn = (fi == 0u) ? 4095 : 500;
                                } else if (x >= 500u) {
                                    // Transient bright BG patch (bg=4050, f0=600, f1=220) -> exercises lazy T3 band-pass
                                    dn = (fi == 2u) ? 4050 : ((fi == 0u) ? 600 : 220);
                                } else {
                                    const int bg_dn = 180 + static_cast<int>(y / 8u);
                                    dn = (fi == 0u)
                                        ? std::min(4095, kBlTrue + 10 * (bg_dn - kBlTrue))
                                        : bg_dn;
                                }
                                im0[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(dn);
                                im1[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(dn);
                            }
                        }
                        if (include_balls && fi < 2u) {
                            for (size_t pi = 0; pi < out10_sat_pts.size(); ++pi) {
                                if (out10_sat_pfs[pi] != fi) continue;
                                const Vec3d pc0 = MatMulVec(R_c0_w, {out10_sat_pts[pi][0] - rig.t_world_cam0[0],
                                                                     out10_sat_pts[pi][1] - rig.t_world_cam0[1],
                                                                     out10_sat_pts[pi][2] - rig.t_world_cam0[2]});
                                const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
                                const Vec3d pc1 = {R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
                                const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, pc0);
                                const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, pc1);
                                const double rad0 = rig.cam0.fx * 0.021335 / pc0[2];
                                const double rad1 = rig.cam1.fx * 0.021335 / pc1[2];
                                if (pi == 0u) {
                                    sat_clip_uv0 = uv0;
                                    sat_clip_uv1 = uv1;
                                    draw_clipped_highlight_sphere(im0, uv0[0], uv0[1], rad0);
                                    draw_clipped_highlight_sphere(im1, uv1[0], uv1[1], rad1);
                                } else {
                                    if (pi == 2u) {
                                        sat_bp_uv0 = uv0;
                                        sat_bp_uv1 = uv1;
                                    }
                                    draw_sphere(im0, uv0[0], uv0[1], rad0, false);
                                    draw_sphere(im1, uv1[0], uv1[1], rad1, false);
                                }
                            }
                        }
                        jb.cam0_frames.push_back(make_raw12_frame(CameraRole::kCam0, W, H, im0, 260u + fi, 9900LL + fi));
                        jb.cam1_frames.push_back(make_raw12_frame(CameraRole::kCam1, W, H, im1, 260u + fi, 9900LL + fi));
                    }
                    jb.cam0_frame = jb.cam0_frames[0];
                    jb.cam1_frame = jb.cam1_frames[0];
                    return jb;
                };

                const JoinedShotBundle sk10_sat_empty = build_sk10_sat_bg(false);
                const JoinedShotBundle sk10_sat_empty_work = BuildBgSubtractedBundle(sk10_sat_empty, true);
                DetectBallsClassicalStrobeBg(sk10_sat_empty, sk10_sat_empty_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
                CHECK(sd0.empty() && sd1.empty() && stim.raw_prop_cam0 == 0 && stim.raw_prop_cam1 == 0,
                      "v1.87.1 sk=10.0 sat-BG empty frame must produce 0 FPs on gradient grass & both sun patches");

                const JoinedShotBundle sk10_sat_balls = build_sk10_sat_bg(true);
                const JoinedShotBundle sk10_sat_balls_work = BuildBgSubtractedBundle(sk10_sat_balls, true);
                DetectBallsClassicalStrobeBg(sk10_sat_balls, sk10_sat_balls_work, rig, ClassicalDetectorConfig{}, sd0, sd1, srec0, srec1, stim);
                CHECK(sd0.size() == 3u && sd1.size() == 3u,
                      "v1.87.1 sk=10.0 sat-BG must detect all 3 balls with 0 sun FPs (must not fall into D010 1:1 branch)");
                bool found_sc0 = false, found_sc1 = false, found_bp0 = false, found_bp1 = false;
                for (const auto& d : sd0) {
                    if (d.frame_index == 0u && std::hypot(d.cx_px - sat_clip_uv0[0], d.cy_px - sat_clip_uv0[1]) < 4.0) found_sc0 = true;
                    if (d.frame_index == 0u && std::hypot(d.cx_px - sat_bp_uv0[0], d.cy_px - sat_bp_uv0[1]) < 4.0) found_bp0 = true;
                }
                for (const auto& d : sd1) {
                    if (d.frame_index == 0u && std::hypot(d.cx_px - sat_clip_uv1[0], d.cy_px - sat_clip_uv1[1]) < 4.0) found_sc1 = true;
                    if (d.frame_index == 0u && std::hypot(d.cx_px - sat_bp_uv1[0], d.cy_px - sat_bp_uv1[1]) < 4.0) found_bp1 = true;
                }
                CHECK(found_sc0 && found_sc1 && found_bp0 && found_bp1,
                      "v1.87.1 sk=10.0 sat-BG must recover both clipped-highlight grass ball and transient-BG T3 band-pass ball in stereo");
            }
        }
    }
#else
    std::cout << "[INFO] Skipping OpenCV DetectBallsClassicalStrobeBg image checks (host CMake built without OpenCV)\n";
#endif
}

// ---------------------------------------------------------------------------
// 44. SW v1.86 SW-1/SW-4 Putt Mode: Mode Switch, Probe Lock, NO_MOVEMENT, v_impact & Roll-Spin
// ---------------------------------------------------------------------------
void TestV186Sw1Sw4PuttModeAndMetrology() {
    // 1) Putt-only spin-aliasing relaxation: 8.35 ms & 11.5 ms NOT aliased in putt mode, still aliased in full swing!
    {
        SpinGateConfig air_cfg{};
        CHECK(IsSingleIntervalSpinAliased(0.003512, air_cfg), "Airborne 3.512 ms must stay aliased");
        CHECK(IsSingleIntervalSpinAliased(0.008350, air_cfg), "Airborne 8.35 ms must stay aliased");

        SpinGateConfig putt_cfg{};
        putt_cfg.is_putt_mode = true;
        CHECK(!IsSingleIntervalSpinAliased(0.008350, putt_cfg), "Putt 8.35 ms (<=2500 RPM) must NOT be aliased");
        CHECK(!IsSingleIntervalSpinAliased(0.011500, putt_cfg), "Putt 11.5 ms (<=2500 RPM) must NOT be aliased");
        CHECK(!IsSingleIntervalSpinAliased(0.016700, putt_cfg), "Putt 16.7 ms 1-skip must NOT be aliased");
        CHECK(IsSingleIntervalSpinAliased(0.020000, putt_cfg), "Putt 20 ms (>19.67 ms) must alias");
        SameCameraSpinInput sample{};
        sample.dt_sec = 0.006;  // 2500 RPM -> 90 deg (< 115 deg step gate)
        sample.R_mid = RodriguesExp({0.0, 2500.0 * (2.0 * kPi / 60.0) * sample.dt_sec, 0.0});
        CHECK(EstimateSameCameraSpin(sample, putt_cfg).valid, "2500 RPM is within the putt prior");
        sample.R_mid = RodriguesExp({0.0, 2501.0 * (2.0 * kPi / 60.0) * sample.dt_sec, 0.0});
        CHECK(!EstimateSameCameraSpin(sample, putt_cfg).valid && EstimateSameCameraSpin(sample, air_cfg).valid,
              "Relaxed intervals must not accept >2500 RPM, or change the full-swing estimator");
        // The interval alone is eligible, but both +248.496 and -111.504 degrees
        // are plausible under the same 2500 RPM bound. Stereo agrees on either.
        sample.dt_sec = 0.0167;
        sample.R_mid = RodriguesExp({0.0, 2480.0 * (2.0 * kPi / 60.0) * sample.dt_sec, 0.0});
        CHECK(!EstimateSameCameraSpin(sample, putt_cfg).valid, "One skipped frame must not reverse the reported spin");
        sample.R_mid = RodriguesExp({0.0, 895.0 * (2.0 * kPi / 60.0) * sample.dt_sec, 0.0});
        CHECK(EstimateSameCameraSpin(sample, putt_cfg).valid, "Unambiguous one-skip putt remains usable");

        // Tier 2 searches rotations above the single-pair step cap. At 14 ms
        // +2000 and -2285.714 RPM have exactly the same R in both cameras.
        auto joint = [&](double dt) {
            std::vector<JointOmegaObservation> obs(2);
            obs[1].role = CameraRole::kCam1;
            obs[0].dt_sec = obs[1].dt_sec = dt;
            const Mat3d target = RodriguesExp({0.0, 2000.0 * (2.0 * kPi / 60.0) * dt, 0.0});
            return SolveJointWorldOmegaSpin(obs, {}, {1.0, 0.0, 0.0}, putt_cfg, {},
                [&](size_t, const std::vector<Mat3d>& rotations) {
                    std::vector<float> scores;
                    for (const auto& r : rotations) {
                        scores.push_back(So3GeodesicAngleDeg(r, target) < 0.01 ? 0.90f : 0.01f);
                    }
                    return scores;
                });
        };
        CHECK(joint(0.0115).valid, "Unambiguous putter Tier 2 must remain usable");
        CHECK(!joint(0.014).valid, "Tier 2 cannot resolve a plausible opposite branch using identical dt");
    }

    // 2) Full LIVE session Putt Mode state machine:
    //    full_swing -> putt (zero strobe recal) -> rate-limited probe -> resting-ball 3D lock ->
    //    stops probing immediately -> arm mic_putter beam_duty=0 -> NO_MOVEMENT (<25 mm) discard ->
    //    real moving MAT_ROLLING putt with v_impact extrapolation & SW-4 roll-spin ratio -> back to full_swing!
    {
        auto v4l2_ptr = std::make_unique<FakeV4L2Ops>();
        auto* v4l2 = v4l2_ptr.get();
        V4L2Mira220Backend be(std::move(v4l2_ptr), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "f0", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "f1", true};
        std::string err;
        CHECK(be.OpenAndCommission(c0, c1, err), err);
        be.SetShotAnalogueGain(8);
        be.SetRetainRaw12(true);

        StereoRigCalibration rig{};
        rig.cam0 = {1600, 1400, 1235.0, 1235.0, 800.0, 700.0, {}, true};
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        rig.t_world_cam0 = {0.0, -0.45, 0.12};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.10, 0.0};  // keep the resting ball inside both sensors
        rig.world_registered = true;

        const Mat3d R_w0 = rig.R_world_from_cam0;
        const Mat3d R_w1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
        const Mat3d R_c0_w = MatTranspose(R_w0);

        auto project_ball = [&](CameraRole role, const Vec3d& pw, uint8_t fi = 0u) {
            const Vec3d pc0 = MatMulVec(R_c0_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
            const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
            const Vec3d pc = (role == CameraRole::kCam0) ? pc0 : Vec3d{R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
            const auto& cam = (role == CameraRole::kCam0) ? rig.cam0 : rig.cam1;
            const Vec2d uv = ProjectDistortedPixel(cam, pc);
            BallDetection2D d{};
            d.cx_px = uv[0];
            d.cy_px = uv[1];
            d.radius_px = cam.fx * 0.021335 / pc[2];
            d.confidence = 0.96f;
            d.texture_score = 0.9;
            d.blur_px = 1.5;
            d.frame_index = fi;
            return d;
        };

        FakeBoardClient board;
        board.fw_version_str = "1.86";
        board.ticket_session = 0x1861u;
        board.live_applied_beam_duty_pct = 25;

        int64_t clk_ms = 10000;
        BoardV4SessionConfig scfg{};
        scfg.mode = SessionMode::kLive;
        scfg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
        scfg.pipeline_cfg.enable_classical_strobe_bg = true;
        scfg.play_mode_poll_interval_ms = 0;  // Poll every step for deterministic unit test
        CHECK(scfg.shot_analogue_gain == 8u, "Default LM gain must agree with the cockpit and daemon");
        scfg.putt_probe_interval_ms = 100;  // production floor still 1600 ms
        scfg.putt_no_movement_threshold_mm = 25.0;
        scfg.joiner_cfg.join_deadline_ms = 300;
        scfg.joiner_cfg.max_idle_wait_ms = 40;
        scfg.joiner_cfg.poll_step_ms = 10;

        std::optional<EffectivePlayMode> desired_mode = std::nullopt;
        const Vec3d P_rest_true = {-0.12, 0.0, 0.021335};

        // Scenario switches what detections are emitted
        enum class DetScenario { kProbeBall, kStationaryBall, kStationaryClassical, kMovingPutt };
        DetScenario scenario = DetScenario::kProbeBall;
        int yolo_calls = 0;
        int published_count = 0;
        int disarms_at_publish = -1;
        V2ProcessedShot last_published{};
        std::string last_published_json;

        // Moving putt truth: 11 strobe frames @ 12 ms (120 ms span, matching putt_12f -> MAT_ROLLING + decel fit!),
        // v0 = 2.00 m/s (~895 pure-roll RPM — exact SW-4 spec example!), a_x = -1.20 m/s^2, d_pre = 0.080 m
        const Vec3d P_f0_putt = {-0.04, 0.0, 0.021335};
        const double v_f0_true = 2.00;
        const double a_x_true = -1.20;
        const double putt_dt_us = 12000.0;  // 12 ms (> 3.512 ms full-swing cutoff, non-aliased in putt mode!)
        std::vector<Vec3d> moving_putt_pts;
        for (int k = 0; k < 11; ++k) {
            const double ts = k * putt_dt_us * 1e-6;
            const double x = P_f0_putt[0] + v_f0_true * ts + 0.5 * a_x_true * ts * ts;
            moving_putt_pts.push_back({x, 0.0, 0.021335});
        }

        BoardV4SessionHooks hooks{};
        hooks.poll_play_mode = [&]() -> std::optional<EffectivePlayMode> { return desired_mode; };
        hooks.detect_balls_classical = [&](const JoinedShotBundle&, const JoinedShotBundle&,
                                           std::vector<BallDetection2D>& d0,
                                           std::vector<BallDetection2D>& d1) {
            if (scenario == DetScenario::kStationaryBall) {
                // Stationary ball subtracted out by strobe_bg median -> 0 moving detections!
                return true;
            }
            if (scenario == DetScenario::kStationaryClassical) {
                for (uint8_t fi : {uint8_t{0}, uint8_t{10}}) {
                    const Vec3d pt = {P_rest_true[0] + 0.0002 * fi, P_rest_true[1], P_rest_true[2]};
                    d0.push_back(project_ball(CameraRole::kCam0, pt, fi));
                    d1.push_back(project_ball(CameraRole::kCam1, pt, fi));
                }
            }
            if (scenario == DetScenario::kMovingPutt) {
                for (size_t k = 0; k < moving_putt_pts.size(); ++k) {
                    d0.push_back(project_ball(CameraRole::kCam0, moving_putt_pts[k], static_cast<uint8_t>(k)));
                    d1.push_back(project_ball(CameraRole::kCam1, moving_putt_pts[k], static_cast<uint8_t>(k)));
                }
            }
            return true;
        };
        hooks.detect_balls = [&](CameraRole role, const RawFrame&) {
            ++yolo_calls;
            if (scenario == DetScenario::kProbeBall) {
                return std::vector<BallDetection2D>{project_ball(role, P_rest_true, 0u)};
            }
            if (scenario == DetScenario::kStationaryBall) {
                // Tiny 2 mm jitter (< 25 mm NO_MOVEMENT threshold)
                return std::vector<BallDetection2D>{project_ball(role, {P_rest_true[0] + 0.002, 0.0, P_rest_true[2]}, 0u)};
            }
            return std::vector<BallDetection2D>{};
        };
        hooks.spin_predict = [&](CameraRole role,
                                 const BallDetection2D& d1,
                                 const BallDetection2D& d2,
                                 const Vec3d&, const Vec3d&, const SpinShotHint& hint) -> SpinPredictionOutput {
            // Pure-roll topspin = negative backspin: omega_roll = (v_f0 / R_ball) rad/s
            const double omega_roll_rad_s = v_f0_true / 0.021335;
            const double dt_s = putt_dt_us * 1e-6;
            // Pure forward roll for +X flight: backspin < 0 -> omega along +Y (+(0, +omega_roll, 0))
            const Mat3d R_w = RodriguesExp({0.0, +omega_roll_rad_s * dt_s, 0.0});
            const size_t i = d1.frame_index;
            const size_t j = d2.frame_index;
            const Mat3d R_wc = (role == CameraRole::kCam0) ? R_w0 : R_w1;
            auto to_cam = [&](const Vec3d& pw) {
                const Vec3d pc0 = MatMulVec(R_c0_w, {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
                if (role == CameraRole::kCam0) return pc0;
                const Vec3d r10 = MatMulVec(rig.R_10, pc0);
                return Vec3d{r10[0] + rig.t_10[0], r10[1] + rig.t_10[1], r10[2] + rig.t_10[2]};
            };
            const Mat3d R_wm = MatMul(R_wc, BuildCameraFromMidSpinBasis(to_cam(moving_putt_pts[i]), to_cam(moving_putt_pts[j])));
            SpinPredictionOutput sp{};
            sp.match_score = 0.80f;
            sp.R_mid = MatMul(MatMul(MatTranspose(R_wm), R_w), R_wm);
            // Mirror PredictContinuous and both production callers, not an
            // unconstrained oracle: evaluate the actual midpoint Euler Z.
            const auto range = ComputeCameraSpinZRangeDeg(
                MatMul(R_wc, SpinSurfaceToOpticalBasis()), scfg.pipeline_cfg.flight_dir_horiz_world,
                hint.reverse_z_deg, hint.forward_z_deg);
            sp.ok = IsSpinZAngleInRange(SpinMatrixToEulerDeg(sp.R_mid)[2], range);
            return sp;
        };
        hooks.publish_result = [&](const V2ProcessedShot& s, const std::string& j) {
            ++published_count;
            disarms_at_publish = board.disarm_calls;
            last_published = s;
            last_published_json = j;
            return true;
        };
        hooks.archive_shot = [&](const JoinedShotBundle& bundle, const std::vector<BallDetection2D>& a,
                                 const std::vector<BallDetection2D>& b, const V2ProcessedShot& shot,
                                 const std::string&) {
            CHECK(bundle.live_applied_beam_duty_pct == 0, "Mic putt must not archive the optical session duty");
            if (!shot.publish_eligible) return;
            CHECK(shot.velocity_reference == "IMPACT_EXTRAPOLATED", "Published speed is not f0");
            ReplayShotMetadata loaded{};
            const auto meta = SerializeDatasetShotMetaJson(bundle, a, b, shot, {}, {});
            CHECK(ParseDatasetShotMetaJson(meta, loaded, err), err);
            V2ShotPipelineConfig replay{};
            replay.is_putt_mode = loaded.live_result.is_putt_mode;
            replay.resting_ball_world_m = loaded.live_result.resting_ball_world_m;
            CHECK(replay.is_putt_mode && replay.resting_ball_world_m && loaded.live_result.v_first_image_mps &&
                  loaded.live_result.v_impact_mps && loaded.live_result.putt_roll_spin_ratio,
                  "Archive must retain the putt inputs and diagnostics");
            const auto reprocessed = ProcessJoinedShotBundle(bundle, rig, a, b, replay, hooks.spin_predict);
            CHECK(CompareReplayParity(reprocessed, loaded.live_result, &err), err);
            replay.is_putt_mode = false;
            replay.resting_ball_world_m.reset();
            const auto full = ProcessJoinedShotBundle(bundle, rig, a, b, replay, hooks.spin_predict);
            CHECK(!full.validity.spin, "A full-swing roll cannot authorize relaxed 12 ms single-interval spin");
            replay.is_putt_mode = true;
            for (const double distance : {0.001, 0.30}) {
                replay.resting_ball_world_m = Vec3d{P_f0_putt[0] - distance, 0.0, P_f0_putt[2]};
                const auto bounded = ProcessJoinedShotBundle(bundle, rig, a, b, replay, {});
                CHECK(bounded.speed_mps && bounded.v_first_image_mps, "Missing bounded speed");
                const double delta = (distance < 0.002) ? 0.0 : 2.0 * 1.20 * 0.25;
                CHECK_NEAR(*bounded.speed_mps, std::sqrt(v_f0_true * v_f0_true + delta), 0.001,
                           "Sub-2 mm fallback and 250 mm cap");
            }
        };

        BoardV4SessionController ctrl(be, board, rig, scfg, hooks, [&]() { clk_ms += 10; return clk_ms; });
        CHECK(ctrl.Start(err), err);

        // Step 0: Unavailable poll_play_mode (std::nullopt) at startup MUST fail safe to unchanged (arms Full Swing)!
        board.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        const auto s_outage = ctrl.StepOnce();
        CHECK(s_outage.armed_this_step && ctrl.ActivePlayMode() == EffectivePlayMode::kFullSwing &&
              s_outage.join_outcome == JoinOutcome::kIdleWaitSliceExpired,
              "Unavailable poll_play_mode at startup must fail safe and arm Full Swing: " + s_outage.detail);

        // Step 1: Switches from armed Full Swing -> Putt Mode via SetLiveTriggerMode(kMicPutter) with ZERO strobe recal!
        desired_mode = EffectivePlayMode::kPutt;
        const auto s_sw = ctrl.StepOnce();
        CHECK(ctrl.ActivePlayMode() == EffectivePlayMode::kPutt &&
              ctrl.ActiveTriggerMode() == LiveTriggerMode::kMicPutter &&
              board.set_trigger_mode_calls == 1 && board.last_trigger_mode == LiveTriggerMode::kMicPutter &&
              board.disarm_live_for_sleep_calls == 0 && board.rearm_live_from_sleep_calls == 0,
              "Switching to Putt Mode must call SetLiveTriggerMode(kMicPutter) with zero strobe recal: " + s_sw.detail);

        // Step 2: Rate-limited probe backs off cleanly without latching recovery
        board.probe_rate_limit_wait_ms = 1200;
        const auto s_rl = ctrl.StepOnce();
        CHECK(s_rl.detail.find("putt_probe_rate_limited") != std::string::npos &&
              !ctrl.PuttRestingBallWorldM().has_value() && board.probe_calls == 1,
              "Rate-limited probe must back off cleanly: " + s_rl.detail);
        board.probe_rate_limit_wait_ms = 0;

        clk_ms += 1510;
        CHECK(ctrl.StepOnce().detail == "putt_probe_cooldown" && board.probe_calls == 1,
              "Probe must wait >=1600 ms even after a shorter firmware backoff");
        // Step 3: After cooldown, probe fires, locks P_rest_world, STOPS PROBING, and arms mic_putter with beam=0!
        clk_ms += 2000;
        uint32_t seq_num = 200u;
        uint32_t rep_seq = 10u;
        board.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        board.on_probe = [&](uint32_t width_us, uint32_t) {
            const int64_t t_ns = board.arm_ack_ns + 2000000LL;
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq_num, t_ns, CapturePixelFormat::kRaw12P));
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(seq_num, t_ns + 5000LL, CapturePixelFormat::kRaw12P));
            ++seq_num;
            BoardShotReport pr = MakeCleanReport(board.ticket_session, rep_seq++, StrobeMode::kLive, TriggerKind::kDetected);
            pr.is_probe = true;
            pr.scheduled_pulses = {{0, 0.0, static_cast<double>(width_us), true, 0u}};
            pr.frame_count = 1;
            pr.strobe_frames = 1;
            board.reports.push_back(pr);
        };
        board.on_arm = {};  // Idle slice first so we verify armed beam_duty_pct == 0 and no extra probe!
        const auto s_lock = ctrl.StepOnce();
        CHECK(ctrl.PuttRestingBallWorldM().has_value() && board.probe_calls == 2 &&
              s_lock.armed_this_step && board.last_arm_beam_duty_pct == 0 &&
              s_lock.join_outcome == JoinOutcome::kIdleWaitSliceExpired,
              "Probe must acquire 3D lock, stop probing, and arm mic_putter with beam_duty=0: " + s_lock.detail);
        CHECK_NEAR((*ctrl.PuttRestingBallWorldM())[0], P_rest_true[0], 0.002, "Locked P_rest_world X");

        // Another idle step while locked & armed -> ZERO additional probe flashes!
        clk_ms += 5000;
        const auto s_idle2 = ctrl.StepOnce();
        CHECK(board.probe_calls == 2 && s_idle2.join_outcome == JoinOutcome::kIdleWaitSliceExpired,
              "Must NEVER fire probe flashes once resting ball is locked");

        // Step 4: Stationary 11-frame putt_12f false trigger -> NO_MOVEMENT discard, 0 published, fast f0/f_last YOLO!
        scenario = DetScenario::kStationaryBall;
        yolo_calls = 0;
        {
            const int64_t t0_ns = board.arm_ack_ns + 5000000000LL;
            for (uint8_t k = 0; k < 12u; ++k) {
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq_num, t0_ns + k * 8350000LL, CapturePixelFormat::kRaw12P));
                v4l2->queues["/dev/video0"].push_back(MakeValidMeta(seq_num, t0_ns + k * 8350000LL + 5000LL, CapturePixelFormat::kRaw12P));
                ++seq_num;
            }
            BoardShotReport r = MakeCleanReport(board.ticket_session, rep_seq++, StrobeMode::kLive, TriggerKind::kDetected);
            r.frame_count = 12;
            r.strobe_frames = 11;
            r.frame_flags = kShotFrameFlagHasBg | kShotFrameFlagMovieMode;
            r.bg_frame_index = static_cast<uint8_t>(11u);
            r.scheduled_pulses.clear();
            for (uint8_t k = 0; k < 11u; ++k) {
                r.scheduled_pulses.push_back(ScheduledPulse{k, k * 8350.0, 15.0, true, k});
            }
            board.reports.push_back(r);
            board.mcu_armed = false;
        }
        const auto s_nomove = ctrl.StepOnce();
        CHECK(s_nomove.shot_processed && !s_nomove.shot_published && published_count == 0 &&
              s_nomove.processed_shot.has_value() && s_nomove.processed_shot->reason == "NO_MOVEMENT" &&
              !s_nomove.processed_shot->publish_eligible &&
              yolo_calls == 4 &&  // Fast f0 + f_last only (2 frames x 2 cams), NOT 22!
              ctrl.PuttRestingBallWorldM().has_value() && board.probe_calls == 2,
              "Stationary ball must discard as NO_MOVEMENT without publishing or clearing resting lock");

        // Step 5: Real moving MAT_ROLLING putt -> re-arms with ZERO new probes, extrapolates v_impact,
        //         relaxes putt spin aliasing at 12 ms, and computes SW-4 putt_roll_spin_ratio ~= 1.0!
        CHECK(ctrl.StepOnce().detail.find("post_live_shot_cooldown") == 0u &&
              ctrl.PuttRestingBallWorldM() && board.probe_calls == 2 && !board.shot_obligation,
              "NO_MOVEMENT must not waive the mandatory bypass cooldown");
        clk_ms += 2000;
        board.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        board.on_arm = [&](bool, uint32_t) {
            const int64_t t0_ns = board.arm_ack_ns + 5000000LL;
            for (uint8_t k = 0; k < 12u; ++k) {
                v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq_num, t0_ns + k * 12000000LL, CapturePixelFormat::kRaw12P));
                v4l2->queues["/dev/video0"].push_back(MakeValidMeta(seq_num, t0_ns + k * 12000000LL + 5000LL, CapturePixelFormat::kRaw12P));
                ++seq_num;
            }
            BoardShotReport r = MakeCleanReport(board.ticket_session, rep_seq++, StrobeMode::kLive, TriggerKind::kDetected);
            r.frame_count = 12;
            r.strobe_frames = 11;
            r.frame_flags = kShotFrameFlagHasBg | kShotFrameFlagMovieMode;
            r.bg_frame_index = static_cast<uint8_t>(11u);
            r.scheduled_pulses.clear();
            for (uint8_t k = 0; k < 11u; ++k) {
                r.scheduled_pulses.push_back(ScheduledPulse{k, k * putt_dt_us, 15.0, true, k});
            }
            board.reports.push_back(r);
            board.mcu_armed = false;
        };
        // Two stationary classical stereo frames clear the pre-pipeline gate.
        // NO_MOVEMENT must still short-circuit before the post-pipeline retry.
        scenario = DetScenario::kStationaryClassical;
        yolo_calls = 0;
        const auto s_static = ctrl.StepOnce();
        CHECK(s_static.shot_processed && !s_static.shot_published && s_static.processed_shot &&
              s_static.processed_shot->reason == "NO_MOVEMENT" && yolo_calls == 0 && published_count == 0 &&
              ctrl.PuttRestingBallWorldM() && board.probe_calls == 2 && !board.shot_obligation,
              "Fix C: a valid classical NO_MOVEMENT discard must not invoke YOLO or lose the lock");
        clk_ms += 2000;
        scenario = DetScenario::kMovingPutt;
        board.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        const int disarms_before_putt = board.disarm_calls;
        const auto s_putt = ctrl.StepOnce();
        CHECK(disarms_at_publish == disarms_before_putt && board.disarm_calls == disarms_before_putt + 1 && !board.shot_obligation,
              "Post-shot IDLE disarm must run strictly AFTER publish_result (zero publish latency overhead)");
        CHECK(board.probe_calls == 2, "Re-arm after NO_MOVEMENT must reuse retained resting lock (0 new probes)");
        CHECK(s_putt.shot_processed && s_putt.shot_published && published_count == 1 &&
              last_published.trajectory_model == TrajectoryModel::kMatRolling &&
              last_published.publish_eligible &&
              last_published.v_first_image_mps.has_value() && last_published.v_impact_mps.has_value() &&
              last_published.speed_mps.has_value(),
              "Real moving putt must publish MAT_ROLLING with v_first_image & v_impact");
        const double expected_v_imp = std::sqrt(v_f0_true * v_f0_true + 2.0 * 1.20 * 0.080);
        CHECK_NEAR(*last_published.v_first_image_mps, v_f0_true, 0.03, "v_first_image_mps");
        CHECK_NEAR(*last_published.v_impact_mps, expected_v_imp, 0.03, "v_impact_mps backward extrapolation");
        CHECK_NEAR(*last_published.speed_mps, *last_published.v_impact_mps, 1e-9, "Published speed_mps == v_impact_mps");
        CHECK(last_published.validity.spin && last_published.spin_source == "PASS1_STEREO_AGREED",
              "Putt spin-aliasing relaxation must allow 12 ms PASS1_STEREO_AGREED (got: " + last_published.spin_source + ")");
        CHECK(last_published.putt_roll_spin_ratio.has_value(), "SW-4 putt_roll_spin_ratio must be populated");
        CHECK_NEAR(*last_published.putt_roll_spin_ratio, 1.0, 0.05, "SW-4 pure-roll spin ratio");
        CHECK(last_published_json.find("\"v_first_image_mps\":") != std::string::npos &&
              last_published_json.find("\"v_impact_mps\":") != std::string::npos &&
              last_published_json.find("\"putt_roll_spin_ratio\":") != std::string::npos,
              "Serialized shot JSON must include v_first_image_mps, v_impact_mps, and putt_roll_spin_ratio");
        CHECK(!ctrl.PuttRestingBallWorldM().has_value(), "Resting lock must clear after real moving putt");
        CHECK(!board.shot_obligation, "Clean putt must retire the boardd arm before probing again");

        // Step 6: Switch back to Full Swing -> SetLiveTriggerMode(kOpticalShort) with ZERO strobe recal!
        desired_mode = EffectivePlayMode::kFullSwing;
        board.set_trigger_mode_succeeds = false;
        CHECK(ctrl.StepOnce().detail.find("play_mode_switch_refused") != std::string::npos,
              "Trigger change refusal must block the arm");
        board.set_trigger_mode_succeeds = true;
        const auto s_back = ctrl.StepOnce();
        CHECK(ctrl.ActivePlayMode() == EffectivePlayMode::kFullSwing &&
              ctrl.ActiveTriggerMode() == LiveTriggerMode::kOpticalShort &&
              board.set_trigger_mode_calls == 3 && board.last_trigger_mode == LiveTriggerMode::kOpticalShort &&
              board.disarm_live_for_sleep_calls == 0 && board.rearm_live_from_sleep_calls == 0,
              "Switching back to Full Swing must call SetLiveTriggerMode(kOpticalShort) without strobe recal: " + s_back.detail);
        CHECK(ctrl.StepOnce().detail.find("post_live_shot_cooldown") == 0u && !board.shot_obligation,
              "Switching to optical must preserve the moving putt cooldown");
        desired_mode = EffectivePlayMode::kPutt;
        clk_ms += 2000;
        CHECK(ctrl.StepOnce().detail == "switched_to_putt_mode", "Must allow a new putt cycle");
        scenario = DetScenario::kProbeBall;
        const auto good_probe = board.on_probe;
        board.on_probe = [&](uint32_t width, uint32_t gen) {
            good_probe(width, gen);
            ++board.transport_epoch;
        };
        CHECK(ctrl.StepOnce().detail.find("putt_probe_failed") == 0u &&
              !ctrl.PuttRestingBallWorldM() && !board.shot_obligation && board.probe_calls == 3,
              "Never accept a stereo resting lock across a probe transport reset");
        ctrl.Stop();

        desired_mode.reset();
        FakeBoardClient retained;
        retained.last_trigger_mode = LiveTriggerMode::kMicPutter;
        BoardV4SessionController restarted(be, retained, rig, scfg, hooks, [&]() { clk_ms += 10; return clk_ms; });
        CHECK(restarted.Start(err), err);
        CHECK(!restarted.StepOnce().armed_this_step && retained.arm_calls == 0 && retained.probe_calls == 0,
              "An unavailable initial mode poll must not arm or probe a retained MCU putter session");
        restarted.Stop();
        be.Close();
    }
}


void TestExactSphereConeRefinerAndStage2Stereo() {
    // 1. Exact 3D sphere tangent-cone off-axis perspective ellipse (dx ~ +590 px -> aspect ~ 1.18):
    //    legacy 2D circle fails/distorts while Stage-1 monocular cone recovers center < 0.15 px.
    CameraIntrinsics cam{};
    cam.width = 1600;
    cam.height = 1400;
    cam.fx = 1235.0;
    cam.fy = 1235.0;
    cam.cx = 800.0;
    cam.cy = 700.0;
    cam.dist = {-0.05, 0.01, 0.0, 0.0, 0.0};
    cam.validated = true;

    const double R_ball = 0.021335;
    const Vec3d X_true = {0.20, 0.03, 0.42};  // ~+590 px off-axis!
    const Vec2d uv_true = ProjectDistortedPixel(cam, X_true);

    auto render_ball = [&](const CameraIntrinsics& c, const Vec3d& Xc, bool clip_bottom_40) {
        RawFrame rf{};
        rf.role = CameraRole::kCam0;
        rf.width = c.width;
        rf.height = c.height;
        rf.bytes_per_line = c.width;
        rf.bytes_used = c.width * c.height;
        rf.format = CapturePixelFormat::kGrey8;
        rf.valid = true;
        rf.data.assign(rf.bytes_used, 12u);
        const Vec2d ctr = ProjectDistortedPixel(c, Xc);
        const double r_approx = c.fx * R_ball / Xc[2];
        const int x0 = std::max(0, static_cast<int>(std::floor(ctr[0] - 1.6 * r_approx)));
        const int x1 = std::min(static_cast<int>(c.width) - 1, static_cast<int>(std::ceil(ctr[0] + 1.6 * r_approx)));
        const int y0 = std::max(0, static_cast<int>(std::floor(ctr[1] - 1.6 * r_approx)));
        const int y1 = std::min(static_cast<int>(c.height) - 1, static_cast<int>(std::ceil(ctr[1] + 1.6 * r_approx)));
        const double y_cut = clip_bottom_40 ? (ctr[1] + 0.20 * r_approx) : 1e9;
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                double acc = 0.0;
                for (int sy = 0; sy < 3; ++sy) {
                    const double uy = static_cast<double>(y) + (static_cast<double>(sy) + 0.5) / 3.0 - 0.5;
                    for (int sx = 0; sx < 3; ++sx) {
                        const double ux = static_cast<double>(x) + (static_cast<double>(sx) + 0.5) / 3.0 - 0.5;
                        if (uy >= y_cut) { acc += 75.0; continue; }
                        const Vec2d nd = UndistortToNormalized(c, {ux, uy});
                        const double inv = 1.0 / std::sqrt(nd[0] * nd[0] + nd[1] * nd[1] + 1.0);
                        const Vec3d ray = {nd[0] * inv, nd[1] * inv, inv};
                        const double b = ray[0] * Xc[0] + ray[1] * Xc[1] + ray[2] * Xc[2];
                        const double ct = Xc[0] * Xc[0] + Xc[1] * Xc[1] + Xc[2] * Xc[2] - R_ball * R_ball;
                        const double disc = b * b - ct;
                        if (disc > 0.0) {
                            const double t = b - std::sqrt(disc);
                            const Vec3d n = {(t * ray[0] - Xc[0]) / R_ball, (t * ray[1] - Xc[1]) / R_ball, (t * ray[2] - Xc[2]) / R_ball};
                            const double lx = 0.0 - t * ray[0], ly = -0.095 - t * ray[1], lz = 0.0 - t * ray[2];
                            const double ln = std::sqrt(lx * lx + ly * ly + lz * lz);
                            const double ndl = std::max(0.0, (n[0] * lx + n[1] * ly + n[2] * lz) / std::max(1e-9, ln));
                            acc += 12.0 + 210.0 * (0.06 + 0.94 * ndl);
                        } else {
                            acc += 12.0;
                        }
                    }
                }
                rf.data[static_cast<size_t>(y) * c.width + static_cast<size_t>(x)] =
                    static_cast<uint8_t>(std::clamp(std::llround(acc / 9.0), 0ll, 255ll));
            }
        }
        // Apply separable 3-tap lens PSF [0.25, 0.50, 0.25] (~0.70 px sigma) inside the ball ROI
        std::vector<double> tmp(rf.data.size(), 12.0);
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0 + 1; x < x1; ++x) {
                const size_t idx = static_cast<size_t>(y) * c.width + static_cast<size_t>(x);
                tmp[idx] = 0.25 * rf.data[idx - 1] + 0.50 * rf.data[idx] + 0.25 * rf.data[idx + 1];
            }
        }
        for (int y = y0 + 1; y < y1; ++y) {
            for (int x = x0 + 1; x < x1; ++x) {
                const size_t idx = static_cast<size_t>(y) * c.width + static_cast<size_t>(x);
                const double v = 0.25 * tmp[idx - c.width] + 0.50 * tmp[idx] + 0.25 * tmp[idx + c.width];
                rf.data[idx] = static_cast<uint8_t>(std::clamp(std::llround(v), 0ll, 255ll));
            }
        }
        return rf;
    };

    const RawFrame f_off = render_ball(cam, X_true, false);
    BallDetection2D coarse{};
    coarse.cx_px = uv_true[0] + 2.5;
    coarse.cy_px = uv_true[1] - 2.0;
    coarse.radius_px = cam.fx * R_ball / X_true[2] + 2.0;
    coarse.confidence = 0.95f;

    // 1a. Stage-1 exact cone via RefineBallCircleSubpixel with CameraIntrinsics*
    const RefinedBallCircle s1 = RefineBallCircleSubpixel(f_off, coarse, {}, nullptr, &cam);
    CHECK(s1.refined, "Stage-1 cone must refine +590 px off-axis perspective sphere");
    const double err_s1 = std::hypot(s1.detection.cx_px - uv_true[0], s1.detection.cy_px - uv_true[1]);
    CHECK(err_s1 < 0.25, "Stage-1 off-axis cone center error must be < 0.25 px");
    CHECK(s1.rms_radial_residual_px < 0.25, "Stage-1 off-axis cone radial RMS must be < 0.25 px");

    // 1b. Backward-compatible RefineBallCircleSubpixel without CameraIntrinsics leaves cone fields untouched
    const RefinedBallCircle leg = RefineBallCircleSubpixel(f_off, coarse);
    CHECK(!leg.detection.refined_stereo, "Legacy 2D path must not set refined_stereo");

    // 2. Stage-2 depth-locked 2-DOF exact cone recovers 40%-occluded ball with 5.5 px coarse shift
    const RawFrame f_occ = render_ball(cam, X_true, true);
    BallDetection2D coarse_occ{};
    coarse_occ.cx_px = uv_true[0] + 0.5;
    coarse_occ.cy_px = uv_true[1] - 5.5;
    coarse_occ.radius_px = cam.fx * R_ball / X_true[2] - 4.0;
    coarse_occ.confidence = 0.90f;
    ConeRefinerConfig ccfg{};
    ccfg.bias_px = 0.50;
    ccfg.use_adaptive_limb_bias = true;
    const RefinedBallCircle s2 = RefineBallConeDepthLocked(f_occ, coarse_occ, cam, X_true, ccfg);
    CHECK(s2.refined && s2.detection.refined_stereo, "Stage-2 depth-locked cone must recover 40%-occluded ball");
    const double err_s2 = std::hypot(s2.detection.cx_px - uv_true[0], s2.detection.cy_px - uv_true[1]);
    CHECK(err_s2 < 0.25, "Stage-2 40%-occluded center error must be < 0.25 px");

    // 3. Fail-closed on invalid depth / blank frame
    RawFrame blank{};
    blank.width = 64; blank.height = 64; blank.bytes_per_line = 64; blank.bytes_used = 4096;
    blank.format = CapturePixelFormat::kGrey8; blank.valid = true; blank.data.assign(4096, 20u);
    const RefinedBallCircle bad_depth = RefineBallConeDepthLocked(f_occ, coarse_occ, cam, {0.0, 0.0, 0.01}, ccfg);
    CHECK(!bad_depth.refined && bad_depth.reject_reason == "bad_depth", "Stage-2 must fail-closed on bad depth");
    const RefinedBallCircle bad_ctr = RefineBallConeMonocular(blank, {32.0, 32.0, 12.0, 0.9f}, cam, ccfg);
    CHECK(!bad_ctr.refined && bad_ctr.reject_reason == "low_contrast", "Stage-1 must fail-closed on blank frame");
}

void TestV187SlowPuttMatTroughAndBackendConfig() {
    // 1. 185_q1 slow-putt foam-mat trough recovery:
    //    11-frame rolling putt (~2.2 m/s, 83.5 ms span -> gravity_drop = 34.2 mm >= 10 mm)
    //    rolling across a genuine 2.6 mm foam-mat dip (z_range_mm = 2.6 <= 4.0, z_rms_linear ~ 0.78 mm,
    //    small raw vz jump < 0.35 m/s) where EvaluateInteriorBounce returns kInconclusive with
    //    z_bounce slightly < z_rms_linear. Must classify MAT_ROLLING (NOT kAmbiguousRollVsFlight!).
    {
        std::vector<ScheduledPulse> pulses;
        std::vector<PulseMatchObservation> obs;
        // Subtle 2.6 mm bowl dip across 11 frames @ 8.35 ms spacing (~83.5 ms total span)
        const double z_dip_mm[11] = {0.0, -0.5, -1.2, -1.9, -2.4, -2.6, -2.3, -1.7, -1.1, -0.6, -0.2};
        for (int k = 0; k < 11; ++k) {
            const double t_s = k * 0.00835;
            ScheduledPulse p{};
            p.slot_index = static_cast<uint8_t>(k);
            p.frame_index = static_cast<uint8_t>(k);
            p.t_start_us = 1000.0 + t_s * 1e6;
            p.width_us = 15.0;
            p.current_verified = true;
            pulses.push_back(p);
            obs.push_back(PulseMatchObservation{
                Vec3d{-0.08 + 2.2 * t_s - 0.25 * t_s * t_s, 0.0, -0.104 + z_dip_mm[k] * 1e-3},
                static_cast<uint8_t>(k)});
        }
        PulseMatchConfig mcfg{};
        const auto pm = MatchPulsesPhysical3D(obs, pulses, mcfg);
        CHECK((pm.status == PulseMatchStatus::kMatchedExact ||
               pm.status == PulseMatchStatus::kMatchedRelativeOnly) && pm.kinematics_valid,
              "185_q1-like 2.6 mm foam-mat trough putt must match cleanly");
        CHECK(pm.trajectory_model == TrajectoryModel::kMatRolling,
              "185_q1-like strong rolling putt with 2.6 mm trough must stay MAT_ROLLING (not demoted)");
        CHECK(pm.gravity_drop_mm >= 10.0 && pm.z_rms_linear_mm <= 1.0,
              "185_q1-like putt satisfies Option 1A publish_eligible gates");
        CHECK(pm.z_rms_bounce_mm < pm.z_rms_linear_mm,
              "Trough fixture must exercise the exception to the better-bounce-fit veto");

        // D001: same speed, cadence and number of frames, but contact occurs
        // halfway between f4 and f5. A single +0.4 mm stereo error on f3
        // leaves the bounce fit only slightly better than linear Z, despite
        // a measured upward velocity jump of 0.416 m/s.
        for (size_t k = 0; k < obs.size(); ++k) {
            const double dt = (static_cast<double>(k) - 4.5) * 0.00835;
            const double vz = dt < 0.0 ? -0.280 : 0.252;
            obs[k].world_m[2] = -0.104 + vz * dt - 0.5 * mcfg.gravity_mps2 * dt * dt
                                + (k == 3u ? 0.0004 : 0.0);
        }
        const auto rebound = MatchPulsesPhysical3D(obs, pulses, mcfg);
        CHECK(rebound.z_rms_linear_mm < 1.0 && rebound.z_rms_bounce_mm < rebound.z_rms_linear_mm &&
              rebound.z_rms_linear_mm - rebound.z_rms_bounce_mm < 0.4,
              "Missed-contact fixture must fall inside the putt RMS gate with inconclusive bounce evidence");
        CHECK(rebound.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight &&
              !rebound.vla_supported, "D001: a shallow missed-contact rebound must not publish as a putt");
    }

    // 2. Genuine interior bounce (183_q19 / 184_q4 analog) with real upward velocity jump
    //    MUST remain strictly rejected (kNonBallisticBounce / kBounceOrImpulse or kAmbiguousRollVsFlight)!
    {
        std::vector<ScheduledPulse> pulses;
        std::vector<PulseMatchObservation> obs;
        const double g = 9.80665;
        // Ball hits mat at t = 0.020 s with vz = -1.8 m/s, rebounds with vz = +1.4 m/s (dvz = +3.2 m/s)
        for (int k = 0; k < 7; ++k) {
            const double t_s = k * 0.008;
            ScheduledPulse p{};
            p.slot_index = static_cast<uint8_t>(k);
            p.frame_index = static_cast<uint8_t>(k);
            p.t_start_us = 1000.0 + t_s * 1e6;
            p.width_us = 12.0;
            p.current_verified = true;
            pulses.push_back(p);
            double z = 0.0;
            if (t_s <= 0.020) {
                const double dt = t_s - 0.020;
                z = -0.104 - 1.8 * dt - 0.5 * g * dt * dt;
            } else {
                const double dt = t_s - 0.020;
                z = -0.104 + 1.4 * dt - 0.5 * g * dt * dt;
            }
            obs.push_back(PulseMatchObservation{Vec3d{-0.05 + 12.0 * t_s, 0.0, z}, static_cast<uint8_t>(k)});
        }
        const auto pm = MatchPulsesPhysical3D(obs, pulses, PulseMatchConfig{});
        CHECK(pm.trajectory_model != TrajectoryModel::kMatRolling &&
              pm.trajectory_model != TrajectoryModel::kAirborneBallistic,
              "Real interior mat bounce must remain strictly rejected");
        CHECK(!pm.kinematics_valid || !pm.vla_supported,
              "Real interior mat bounce must never publish");
    }

    // 3. Shallow bounce with >= 5 mm z_range and real upward raw velocity jump (> 0.35 m/s)
    //    must NOT be promoted to MAT_ROLLING even on n >= 6 points!
    {
        std::vector<ScheduledPulse> pulses;
        std::vector<PulseMatchObservation> obs;
        const double z_bnc_mm[7] = {3.2, 1.4, 0.0, 2.2, 4.1, 5.2, 5.4};
        for (int k = 0; k < 7; ++k) {
            const double t_s = k * 0.0085;
            ScheduledPulse p{};
            p.slot_index = static_cast<uint8_t>(k);
            p.frame_index = static_cast<uint8_t>(k);
            p.t_start_us = 1000.0 + t_s * 1e6;
            p.width_us = 12.0;
            p.current_verified = true;
            pulses.push_back(p);
            obs.push_back(PulseMatchObservation{
                Vec3d{-0.05 + 3.0 * t_s, 0.0, -0.104 + z_bnc_mm[k] * 1e-3},
                static_cast<uint8_t>(k)});
        }
        const auto pm = MatchPulsesPhysical3D(obs, pulses, PulseMatchConfig{});
        CHECK(pm.trajectory_model != TrajectoryModel::kMatRolling,
              "Shallow >5mm bounce with real upward vz jump must NOT promote to MAT_ROLLING");
    }

    // 4. Default V2ShotPipelineConfig backend & lazy SpinCNN opt-in checks
    {
        V2ShotPipelineConfig def_cfg{};
        CHECK(def_cfg.spin_backend == SpinBackend::kZeroMl, "Default spin backend must be kZeroMl");
        CHECK(def_cfg.detector_mode == DetectorMode::kHybrid, "Default detector mode must be kHybrid");
        CHECK(def_cfg.enable_spin, "Default enable_spin must be true");
        CHECK(std::abs(def_cfg.zero_ml_stereo_conflict_max_rpm - 650.0) < 1e-9,
              "Default stereo-conflict veto threshold must be 650.0 RPM");
        const double limit = def_cfg.zero_ml_stereo_conflict_max_rpm;
        V2ProcessedShot at_limit{}, conflict{};
        CHECK(CheckZeroMlStereoAgreement(at_limit, limit, limit) &&
              at_limit.spin_stereo_diff_3d_rpm == limit, "Exactly 650 RPM is allowed");
        CHECK(!CheckZeroMlStereoAgreement(conflict, 650.01, limit) &&
              conflict.spin_source == "WITHHELD_ZERO_ML_STEREO_CONFLICT" &&
              conflict.spin_stereo_diff_3d_rpm == 650.01, "Veto even slightly over 650 RPM");
        for (double invalid : {-1.0, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
            V2ProcessedShot missing{}, bad_limit{};
            CHECK(!CheckZeroMlStereoAgreement(missing, invalid, limit) &&
                  !missing.spin_stereo_diff_3d_rpm && !missing.validity.spin &&
                  missing.spin_source == "WITHHELD_ZERO_ML_STEREO_UNVERIFIED",
                  "A failed independent fit is not stereo agreement");
            CHECK(!CheckZeroMlStereoAgreement(bad_limit, 3193.9, invalid),
                  "An invalid threshold cannot turn off the veto");
        }
    }
}

// ---------------------------------------------------------------------------
// 47. Configurable cam0_height_above_mat_m (Rev B / Rev C) & Unified Putt z_mat
// ---------------------------------------------------------------------------
void TestCam0HeightAboveMatAndUnifiedPuttZMat() {
    // 1) JSON config parsing + bounds validation ([0.005, 0.50] m) preserving default 0.0616
    {
        BoardV4SessionConfig def_cfg{};
        CHECK_NEAR(def_cfg.ready_gate.cam0_height_above_mat_m, 0.0616, 1e-9,
                   "Default cam0_height_above_mat_m must remain 0.0616 m (MidB200)");

        BoardV4SessionConfig rev_b{};
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":0.0436}}}})",
                  rev_b),
              "Rev B cam0_height_above_mat_m=0.0436 must parse");
        CHECK_NEAR(rev_b.ready_gate.cam0_height_above_mat_m, 0.0436, 1e-9, "Rev B height");

        BoardV4SessionConfig rev_c{};
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":0.0334}}}})",
                  rev_c),
              "Rev C cam0_height_above_mat_m=0.0334 must parse");
        CHECK_NEAR(rev_c.ready_gate.cam0_height_above_mat_m, 0.0334, 1e-9, "Rev C height");

        // Exact inclusive bounds 0.005 and 0.50
        BoardV4SessionConfig lo_cfg{}, hi_cfg{};
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":0.005}}}})",
                  lo_cfg) &&
              std::abs(lo_cfg.ready_gate.cam0_height_above_mat_m - 0.005) < 1e-9,
              "Lower bound 0.005 m must be accepted");
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":0.50}}}})",
                  hi_cfg) &&
              std::abs(hi_cfg.ready_gate.cam0_height_above_mat_m - 0.50) < 1e-9,
              "Upper bound 0.50 m must be accepted");

        // Invalid / out-of-range / non-finite JSON values must be ignored, preserving 0.0616
        const char* bad_jsons[] = {
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":-0.01}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":0.0}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":0.0049}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":0.5001}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":1.5}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":"NaN"}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":NaN}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":1e309}}}})",
            R"({"gs_config":{"board_v4":{"session":{"cam0_height_above_mat_m":null}}}})",
        };
        for (const char* j : bad_jsons) {
            BoardV4SessionConfig bad_cfg{};
            (void)LoadBoardV4SessionConfigFromJson(j, bad_cfg);
            CHECK_NEAR(bad_cfg.ready_gate.cam0_height_above_mat_m, 0.0616, 1e-9,
                       std::string("Invalid cam0_height JSON must preserve 0.0616: ") + j);
        }

        // Mixed JSON with valid sibling field + out-of-range cam0_height preserves prior cam0_height
        BoardV4SessionConfig mixed_cfg{};
        CHECK(LoadBoardV4SessionConfigFromJson(
                  R"({"gs_config":{"board_v4":{"session":{"beam_duty_pct":20,"cam0_height_above_mat_m":1.5}}}})",
                  mixed_cfg),
              "Valid sibling fields must still parse when cam0_height_above_mat_m is out of range");
        CHECK(mixed_cfg.beam_duty_pct == 20, "Valid sibling beam_duty_pct must apply");
        CHECK_NEAR(mixed_cfg.ready_gate.cam0_height_above_mat_m, 0.0616, 1e-9,
                   "Out-of-range cam0_height_above_mat_m in mixed JSON must preserve default 0.0616");

        // Environment override helper (PITRAC_V4_CAM0_HEIGHT_ABOVE_MAT_M)
        ReadyBallGateConfig rg{};
        CHECK(rg.ApplyCam0HeightEnvironment(nullptr) &&
              rg.ApplyCam0HeightEnvironment("") &&
              std::abs(rg.cam0_height_above_mat_m - 0.0616) < 1e-9,
              "Unset/empty env must preserve default");
        CHECK(rg.ApplyCam0HeightEnvironment("0.0436") &&
              std::abs(rg.cam0_height_above_mat_m - 0.0436) < 1e-9,
              "Valid Rev B env override must apply");
        CHECK(rg.ApplyCam0HeightEnvironment(" 0.0334 ") &&
              std::abs(rg.cam0_height_above_mat_m - 0.0334) < 1e-9,
              "Valid Rev C env override with whitespace must apply");
        for (const char* bad_env : {"-0.01", "0.0", "1.5", "NaN", "inf", "0.04m", "   ", "abc"}) {
            CHECK(!rg.ApplyCam0HeightEnvironment(bad_env) &&
                  std::abs(rg.cam0_height_above_mat_m - 0.0334) < 1e-9,
                  std::string("Invalid env override must return false and preserve prior value: ") + bad_env);
        }
    }

    // 2) IsBallInReadyZone3D: Rev C (0.0334 m) accepts high-teed driver (~92 mm above true mat)
    //    that fails OFF MAT Z under hardcoded MidB200 0.0616 m.
    {
        StereoRigCalibration rig_revc{};
        rig_revc.cam0 = {1600, 1400, 1230.0, 1230.0, 800.0, 700.0, {}, true};
        rig_revc.cam1 = rig_revc.cam0;
        const double yaw = 12.0 * kPi / 180.0;
        rig_revc.R_world_from_cam0 = {{
            { std::cos(yaw), 0.0, std::sin(yaw)},
            {-std::sin(yaw), 0.0, std::cos(yaw)},
            { 0.0,          -1.0, 0.0},
        }};
        // True mat at world Z = 0.0; Rev C CAM0 optical axis sits 33.4 mm above mat.
        rig_revc.t_world_cam0 = {0.0, -0.37, 0.0334};
        rig_revc.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig_revc.t_10 = {0.0, 0.20, 0.0};
        rig_revc.world_registered = true;

        ReadyBallGateConfig g_default{};
        g_default.use_3d_physical_zone = true;
        g_default.sheet_x_boundary_px = 538.0;
        g_default.tee_side_is_left = true;
        g_default.min_depth_m = 0.27;
        g_default.max_depth_m = 0.53;
        g_default.min_behind_sheet_m = 0.042;
        g_default.max_behind_sheet_m = 0.22;

        // High-teed driver ball center at 92 mm above true mat (world Z = 0.092 m)
        const Vec3d pw_driver = {-0.085, 0.02, 0.092};
        const Mat3d R_cw = MatTranspose(rig_revc.R_world_from_cam0);
        const Vec3d pc = MatMulVec(
            R_cw,
            {pw_driver[0] - rig_revc.t_world_cam0[0],
             pw_driver[1] - rig_revc.t_world_cam0[1],
             pw_driver[2] - rig_revc.t_world_cam0[2]});
        const Vec2d uv = ProjectDistortedPixel(rig_revc.cam0, pc);
        const double dist = VecNorm(pc);
        const double cos_a = pc[2] / dist;
        const double r_px = (1230.0 * g_default.ball_radius_m) / (dist * cos_a);
        const BallDetection2D b_driver{uv[0], uv[1], r_px, 0.96f, false, false, 1.0, 0.0};

        ReadyBall3DInfo info_default{};
        CHECK(!IsBallInReadyZone3D(b_driver, CameraRole::kCam0, rig_revc, g_default, &info_default) &&
              info_default.reason == "OFF MAT Z",
              "High-teed driver on Rev C must fail OFF MAT Z under hardcoded 0.0616 m (got " +
                  info_default.reason + ")");

        ReadyBallGateConfig g_revc = g_default;
        g_revc.cam0_height_above_mat_m = 0.0334;
        ReadyBall3DInfo info_revc{};
        CHECK(IsBallInReadyZone3D(b_driver, CameraRole::kCam0, rig_revc, g_revc, &info_revc) &&
              info_revc.reason == "READY",
              "High-teed driver on Rev C must pass READY when cam0_height_above_mat_m=0.0334 (got " +
                  info_revc.reason + ")");
        CHECK_NEAR(info_revc.height_above_mat_m, 0.092, 0.002, "Rev C driver height above mat");
    }

    // 3) TryAcquirePuttRestingBallLock / FindBestStereoBall3D uses z_mat = t_world_cam0[2] - cam0_height
    {
        auto v4l2_ptr = std::make_unique<FakeV4L2Ops>();
        auto* v4l2 = v4l2_ptr.get();
        V4L2Mira220Backend be(std::move(v4l2_ptr), std::make_unique<FakeI2COps>(), std::make_unique<FakeLockOps>());
        PhysicalCameraWitness c0{CameraRole::kCam0, 10, 0x54, "/dev/video8", "/dev/media0", "m0", "l0", "f0", true};
        PhysicalCameraWitness c1{CameraRole::kCam1, 11, 0x54, "/dev/video0", "/dev/media1", "m1", "l1", "f1", true};
        std::string err;
        CHECK(be.OpenAndCommission(c0, c1, err), err);
        be.SetShotAnalogueGain(8);
        be.SetRetainRaw12(true);

        StereoRigCalibration rig{};
        rig.cam0 = {1600, 1400, 1235.0, 1235.0, 800.0, 700.0, {}, true};
        rig.cam1 = rig.cam0;
        rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
        // Shifted world Z origin: t_world_cam0[2] = -0.050, cam0_height = 0.0334 => z_mat = -0.0834
        rig.t_world_cam0 = {0.0, -0.45, -0.050};
        rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        rig.t_10 = {0.0, 0.10, 0.0};
        rig.world_registered = true;

        const Mat3d R_c0_w = MatTranspose(rig.R_world_from_cam0);
        auto project_ball = [&](CameraRole role, const Vec3d& pw) {
            const Vec3d pc0 = MatMulVec(
                R_c0_w,
                {pw[0] - rig.t_world_cam0[0], pw[1] - rig.t_world_cam0[1], pw[2] - rig.t_world_cam0[2]});
            const Vec3d R10_pc0 = MatMulVec(rig.R_10, pc0);
            const Vec3d pc = (role == CameraRole::kCam0)
                                 ? pc0
                                 : Vec3d{R10_pc0[0] + rig.t_10[0], R10_pc0[1] + rig.t_10[1], R10_pc0[2] + rig.t_10[2]};
            const auto& cam = (role == CameraRole::kCam0) ? rig.cam0 : rig.cam1;
            const Vec2d uv = ProjectDistortedPixel(cam, pc);
            BallDetection2D d{};
            d.cx_px = uv[0];
            d.cy_px = uv[1];
            d.radius_px = cam.fx * 0.021335 / pc[2];
            d.confidence = 0.96f;
            d.texture_score = 0.9;
            d.blur_px = 1.5;
            d.frame_index = 0u;
            return d;
        };

        FakeBoardClient board;
        board.fw_version_str = "1.86";
        board.ticket_session = 0x1862u;
        board.live_applied_beam_duty_pct = 25;

        int64_t clk_ms = 20000;
        BoardV4SessionConfig scfg{};
        scfg.mode = SessionMode::kLive;
        scfg.ready_gate.SetMode(ReadyGateMode::kMatMarkBypass);
        scfg.ready_gate.cam0_height_above_mat_m = 0.0334;
        scfg.play_mode_poll_interval_ms = 0;
        scfg.putt_probe_interval_ms = 100;
        scfg.joiner_cfg.join_deadline_ms = 300;
        scfg.joiner_cfg.max_idle_wait_ms = 40;
        scfg.joiner_cfg.poll_step_ms = 10;

        const double z_mat = -0.050 - 0.0334;  // -0.0834 m
        const Vec3d P_off_mat = {-0.12, 0.0, 0.021335};              // 83.4 mm above true mat ball center (> 80 mm)
        const Vec3d P_true_mat = {-0.12, 0.0, z_mat + 0.021335};     // -0.062065 m (0 mm error from true mat!)
        Vec3d active_ball_pt = P_off_mat;

        BoardV4SessionHooks hooks{};
        hooks.poll_play_mode = [&]() -> std::optional<EffectivePlayMode> { return EffectivePlayMode::kPutt; };
        hooks.detect_balls = [&](CameraRole role, const RawFrame&) {
            return std::vector<BallDetection2D>{project_ball(role, active_ball_pt)};
        };

        BoardV4SessionController ctrl(be, board, rig, scfg, hooks, [&]() { clk_ms += 10; return clk_ms; });
        CHECK(ctrl.Start(err), err);

        uint32_t seq_num = 400u;
        uint32_t rep_seq = 50u;
        board.on_probe = [&](uint32_t width_us, uint32_t) {
            const int64_t t_ns = board.arm_ack_ns + 2000000LL;
            v4l2->queues["/dev/video8"].push_back(MakeValidMeta(seq_num, t_ns, CapturePixelFormat::kRaw12P));
            v4l2->queues["/dev/video0"].push_back(MakeValidMeta(seq_num, t_ns + 5000LL, CapturePixelFormat::kRaw12P));
            ++seq_num;
            BoardShotReport pr = MakeCleanReport(board.ticket_session, rep_seq++, StrobeMode::kLive, TriggerKind::kDetected);
            pr.is_probe = true;
            pr.scheduled_pulses = {{0, 0.0, static_cast<double>(width_us), true, 0u}};
            pr.frame_count = 1;
            pr.strobe_frames = 1;
            board.reports.push_back(pr);
        };

        // Step 0: Switch into Putt Mode
        const SessionStepReport s_sw = ctrl.StepOnce();
        CHECK(ctrl.ActivePlayMode() == EffectivePlayMode::kPutt &&
              s_sw.detail == "switched_to_putt_mode",
              "Expected initial transition to Putt Mode (got " + s_sw.detail + ")");

        // Probe 1: ball at legacy Z=+0.021335 (>80 mm above shifted z_mat = -0.0834) -> MUST be rejected!
        clk_ms += 2000;
        board.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        const SessionStepReport s_reject = ctrl.StepOnce();
        CHECK(!ctrl.PuttRestingBallWorldM().has_value() && s_reject.detail == "putt_probe_no_ball" &&
              board.probe_calls == 1,
              "Ball >80mm above shifted z_mat must be rejected by TryAcquirePuttRestingBallLock (got " +
                  s_reject.detail + ")");

        // Probe 2: true resting mat ball at world Z = z_mat + 0.021335 = -0.062065 -> MUST lock!
        active_ball_pt = P_true_mat;
        clk_ms += 2000;
        board.arm_ack_ns = (clk_ms + 50) * 1000000LL;
        const SessionStepReport s_lock = ctrl.StepOnce();
        CHECK(ctrl.PuttRestingBallWorldM().has_value() && board.probe_calls == 2,
              "Resting mat ball at world Z = z_mat + R_ball (-0.062065 m) must acquire putt lock (detail=" +
                  s_lock.detail + ")");
        CHECK_NEAR((*ctrl.PuttRestingBallWorldM())[0], P_true_mat[0], 0.002, "Shifted z_mat locked X");
        CHECK_NEAR((*ctrl.PuttRestingBallWorldM())[1], P_true_mat[1], 0.002, "Shifted z_mat locked Y");
        CHECK_NEAR((*ctrl.PuttRestingBallWorldM())[2], P_true_mat[2], 0.002, "Shifted z_mat locked Z");
    }
}

}  // namespace

int main() {
    try {
        TestHardwareProfileFailClosed();
        std::cout << "[PASS] TestHardwareProfileFailClosed\n";
        TestV4L2Mira220BackendFakeIO();
        std::cout << "[PASS] TestV4L2Mira220BackendFakeIO\n";
        TestShotJoinerDecisiveCrossGenAndHeartbeat();
        std::cout << "[PASS] TestShotJoinerDecisiveCrossGenAndHeartbeat\n";
        TestV2PulseMatcherPhysicalAndTieRule();
        std::cout << "[PASS] TestV2PulseMatcherPhysicalAndTieRule\n";
        TestStereoReconstructorAndStage1Mono();
        std::cout << "[PASS] TestStereoReconstructorAndStage1Mono\n";
        TestSameCameraSpinOffAxisNonzeroRotation();
        std::cout << "[PASS] TestSameCameraSpinOffAxisNonzeroRotation\n";
        TestEndToEndV2ShotPipelineStereoAndMonoWithholding();
        std::cout << "[PASS] TestEndToEndV2ShotPipelineStereoAndMonoWithholding\n";
        TestReadyBallGateGeometryAndModes();
        std::cout << "[PASS] TestReadyBallGateGeometryAndModes\n";
        TestSessionControllerDryLiveAndRecoveryLoop();
        std::cout << "[PASS] TestSessionControllerDryLiveAndRecoveryLoop\n";
        TestSubpixelBallRefinerAndCrop();
        std::cout << "[PASS] TestSubpixelBallRefinerAndCrop\n";
        TestBoardV4RigAndSessionConfigLoader();
        std::cout << "[PASS] TestBoardV4RigAndSessionConfigLoader\n";
        TestBestSameCameraSpinSelection();
        std::cout << "[PASS] TestBestSameCameraSpinSelection\n";
        TestSlaveRaw12DigitalGainUnpackAndLambertianRefiner();
        std::cout << "[PASS] TestSlaveRaw12DigitalGainUnpackAndLambertianRefiner\n";
        TestWave3StereoPermutationInvarianceAndAmbiguityRejection();
        std::cout << "[PASS] TestWave3StereoPermutationInvarianceAndAmbiguityRejection\n";
        TestWave3LeftHandedHlaAndSpinViewCompensation();
        std::cout << "[PASS] TestWave3LeftHandedHlaAndSpinViewCompensation\n";
        TestWave3BlurWindowRejectionAndUnknownBlur();
        std::cout << "[PASS] TestWave3BlurWindowRejectionAndUnknownBlur\n";
        TestWave3ShotJoinerBaselineModeDeadlineDupsAndIdleRetry();
        std::cout << "[PASS] TestWave3ShotJoinerBaselineModeDeadlineDupsAndIdleRetry\n";
        TestWave3RigLoaderRmsWitnessesAndBoundsChecks();
        std::cout << "[PASS] TestWave3RigLoaderRmsWitnessesAndBoundsChecks\n";
        TestWave3ReadyBallFrameTimestampFreshness();
        std::cout << "[PASS] TestWave3ReadyBallFrameTimestampFreshness\n";
        TestSwapCamerasRoleAssignmentAndConfig();
        std::cout << "[PASS] TestSwapCamerasRoleAssignmentAndConfig\n";
        TestBallRefinerNeighborExclusionAndTurfGuard();
        std::cout << "[PASS] TestBallRefinerNeighborExclusionAndTurfGuard\n";
        TestNonUniform169PulseScheduleAndMultiPairSpin();
        std::cout << "[PASS] TestNonUniform169PulseScheduleAndMultiPairSpin\n";
        TestDatasetArchiveRaw12AndMetaSidecar();
        std::cout << "[PASS] TestDatasetArchiveRaw12AndMetaSidecar\n";
        TestPhaseBBeamDutyIdleSleepAndWake();
        std::cout << "[PASS] TestPhaseBBeamDutyIdleSleepAndWake\n";
        TestPhase2ClusterAReplayAmbiguityBounceRollAndVelRef();
        std::cout << "[PASS] TestPhase2ClusterAReplayAmbiguityBounceRollAndVelRef\n";
        TestPhase2ClusterBSpinRefinerAndStalePublish();
        std::cout << "[PASS] TestPhase2ClusterBSpinRefinerAndStalePublish\n";
        TestPhase2R2BlockersRegression();
        std::cout << "[PASS] TestPhase2R2BlockersRegression\n";
        TestPhase2R3BlockersRegression();
        std::cout << "[PASS] TestPhase2R3BlockersRegression\n";
        TestFirmwareV174BoardClientAndArchiveRoundTrip();
        std::cout << "[PASS] TestFirmwareV174BoardClientAndArchiveRoundTrip\n";
        TestBlurGateC4ShortestDtOrderAndTwoBallAngles();
        std::cout << "[PASS] TestBlurGateC4ShortestDtOrderAndTwoBallAngles\n";
        TestFirmwareV175RefusedJoinDiagnosticsAndWatchWindow();
        std::cout << "[PASS] TestFirmwareV175RefusedJoinDiagnosticsAndWatchWindow\n";
        TestSpinSolverSw1Sw2Sw3();
        std::cout << "[PASS] TestSpinSolverSw1Sw2Sw3\n";
        TestRaw12LinearRefinerCropAndReadyGateMatMarkBypass();
        std::cout << "[PASS] TestRaw12LinearRefinerCropAndReadyGateMatMarkBypass\n";
        TestNormalizedSurfaceWideXYStageCGuardsAndTotalSkipCap();
        std::cout << "[PASS] TestNormalizedSurfaceWideXYStageCGuardsAndTotalSkipCap\n";
        TestMultiFrameBoardClientAndShotJoiner();
        std::cout << "[PASS] TestMultiFrameBoardClientAndShotJoiner\n";
        TestMultiFramePipelineBgSubSpinArchiveAndTier2G1();
        std::cout << "[PASS] TestMultiFramePipelineBgSubSpinArchiveAndTier2G1\n";
        TestOption1AMultiFramePuttingSupport();
        std::cout << "[PASS] TestOption1AMultiFramePuttingSupport\n";
        TestSw2StageCSeedLeakAnscombeAndAdcAsym();
        std::cout << "[PASS] TestSw2StageCSeedLeakAnscombeAndAdcAsym\n";
        TestSw3VerticalRoiIntrinsicsBackendAndArchive();
        std::cout << "[PASS] TestSw3VerticalRoiIntrinsicsBackendAndArchive\n";
        TestFirmwareV183ShotFramesTelemetryRoundTrip();
        std::cout << "[PASS] TestFirmwareV183ShotFramesTelemetryRoundTrip\n";
        TestMultiFrameShotHistoryCompositeAndTimingLog();
        std::cout << "[PASS] TestMultiFrameShotHistoryCompositeAndTimingLog\n";
        TestV186A3C4ConflictResolution();
        std::cout << "[PASS] TestV186A3C4ConflictResolution\n";
        TestV186ClassicalStrobeBgAndHybridFallback();
        std::cout << "[PASS] TestV186ClassicalStrobeBgAndHybridFallback\n";
        TestV186Sw1Sw4PuttModeAndMetrology();
        std::cout << "[PASS] TestV186Sw1Sw4PuttModeAndMetrology\n";
        TestExactSphereConeRefinerAndStage2Stereo();
        std::cout << "[PASS] TestExactSphereConeRefinerAndStage2Stereo\n";
        TestV187SlowPuttMatTroughAndBackendConfig();
        std::cout << "[PASS] TestV187SlowPuttMatTroughAndBackendConfig\n";
        TestCam0HeightAboveMatAndUnifiedPuttZMat();
        std::cout << "[PASS] TestCam0HeightAboveMatAndUnifiedPuttZMat\n";
        std::cout << "ALL 47 C++ M1/M2/M3/M4/M5 + WAVE 3 + 1.69 + DATASET + PHASE B + PHASE2 + 1.74 + V4-SW + 1.75 + SPIN-SW + RAW12-RG + NORM-DOG-G1G2 + MULTI-FRAME-PIV-BG-T2G1 + OPTION1A-PUTT + SW2 + SW3 + V183-TELEM + HISTORY-COMPOSITE + V186 + V187 + REV-BC-ZMAT REPLAY SUITES PASSED.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
