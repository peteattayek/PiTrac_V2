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
#include "v4_hardware_profile.hpp"
#include "v4_rig_loader.hpp"
#include "v4_shot_session.hpp"
#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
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

V4L2BufferMeta MakeValidMeta(uint32_t seq, int64_t ts_ns, CapturePixelFormat fmt = CapturePixelFormat::kGrey8) {
    V4L2BufferMeta m{};
    m.width = kMira220Width;
    m.height = kMira220Height;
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
    std::map<std::string, CapturePixelFormat> open_formats;
    std::vector<std::string> call_log;
    int stream_on_count = 0;
    int stream_off_count = 0;
    bool auto_warmup_on_streamon = true;
    uint32_t next_warmup_seq = 1;

    bool ConfigureMediaGraph(const std::string& media_dev, CapturePixelFormat, std::string&) override {
        call_log.push_back("media:" + media_dev);
        return true;
    }
    bool OpenStream(const std::string& dev, CapturePixelFormat fmt, uint32_t w, uint32_t,
                    uint32_t& stride_out, std::string&) override {
        open_formats[dev] = fmt;
        stride_out = (fmt == CapturePixelFormat::kRaw12P) ? (w * 3u / 2u) : w;
        call_log.push_back("open:" + dev);
        return true;
    }
    bool SetFreeRunningExposure(const std::string& dev, uint32_t vblank, uint32_t exp, uint32_t, std::string&) override {
        // Mira220 sensor frame length is (1400 + vblank) lines, which must exceed exp + 7 with vblank >= 18.
        CHECK(vblank >= 18u && (kMira220Height + vblank) >= (exp + 7u),
              "Mira220 frame length (1400 + vblank) must cover exposure_lines + margin");
        call_log.push_back("exp:" + dev);
        return true;
    }
    bool StreamOn(const std::string& dev, std::string&) override {
        ++stream_on_count;
        call_log.push_back("streamon:" + dev);
        if (auto_warmup_on_streamon) {
            const auto fmt = open_formats.count(dev) ? open_formats[dev] : CapturePixelFormat::kGrey8;
            queues[dev].push_back(MakeValidMeta(next_warmup_seq++, 1000000LL, fmt));
        }
        return true;
    }
    bool StreamOff(const std::string& dev) override {
        ++stream_off_count;
        call_log.push_back("streamoff:" + dev);
        queues[dev].clear();
        return true;
    }
    bool DequeueFrame(const std::string& dev, int, V4L2BufferMeta& out) override {
        auto& q = queues[dev];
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
    bool mcu_armed = false;
    bool cameras_ready = false;
    bool detected_dry_pass_arm = true;
    bool live_strobe_attestation = true;
    bool live_attested = true;
    std::string fw_version_str = "1.64";
    int arm_calls = 0;
    int disarm_calls = 0;
    int set_cameras_ready_calls = 0;
    bool disarm_succeeds = true;
    uint32_t transport_epoch = 1;
    int fault_code = 0;
    std::deque<BoardShotReport> reports;
    std::function<void(bool, uint32_t)> on_arm;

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
    bool ArmOneShot(bool live, uint32_t& gen_out, int64_t& ack_ns_out, std::string&) override {
        ++arm_calls;
        mcu_armed = true;
        gen_out = next_gen++;
        ack_ns_out = arm_ack_ns;
        if (on_arm) on_arm(live, gen_out);
        return true;
    }
    bool DisarmAndVerifyIdle(std::string& err_out) override {
        ++disarm_calls;
        if (!disarm_succeeds) {
            err_out = "UART lost during disarm verify";
            return false;
        }
        mcu_armed = false;
        return true;
    }
    bool PollFreshStatus(BoardStatusSnapshot& status_out) override {
        status_out.reachable = true;
        status_out.stale = false;
        status_out.fault_code = fault_code;
        status_out.mcu_armed = mcu_armed;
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
    CHECK(joiner.ArmNextGeneration(true, genA, err), err);
    v4l2->queues["/dev/video0"].push_back(MakeValidMeta(50, 1005000000LL));
    auto resA = joiner.WaitAndJoinGeneration();
    CHECK(resA.outcome == JoinOutcome::kTimeoutMissingInputs, "A must time out with missing CAM1 & report");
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

    // 4. Quality & wrap-ambiguity rejection gates!
    auto wrap = make_synthetic_input(CameraRole::kCam0, {1.0, 0.0, 0.0}, 8500.0, 0.0, 0.0);  // 91.8 deg in 1.8 ms!
    CHECK(!EstimateSameCameraSpin(wrap).valid, "Wrap ambiguity (> 65 deg/step) must be rejected");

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

    // Synthesize a 4-pulse golf shot: 55 m/s, VLA = 14 deg, HLA = +3 deg (right of target)
    const double speed = 55.0;
    const double vla = 14.0 * 3.14159265358979323846 / 180.0;
    const double hla = 3.0 * 3.14159265358979323846 / 180.0;
    const Vec3d v0 = {
        speed * std::cos(vla) * std::cos(hla),
        speed * std::cos(vla) * std::sin(hla),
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
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, 2000000LL));
    auto r1 = ctrl.StepOnce();
    CHECK(!r1.ready_ball_seen && ctrl.State() == SessionState::kWaitingForReadyBall, "Wrong-side ball must not ready");

    // Preview steps 2 & 3: 2 consecutive tee-side hits -> transitions to ARMED
    wrong_side_phase = false;
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, 3000000LL));
    auto r2 = ctrl.StepOnce();
    CHECK(r2.ready_ball_seen && ctrl.State() == SessionState::kWaitingForReadyBall, "Need 2 consecutive ready hits");
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, 4000000LL));
    auto r3 = ctrl.StepOnce();
    CHECK(r3.ready_ball_seen && ctrl.State() == SessionState::kArmed, "2nd hit must transition to ARMED");

    // Live arm MUST be blocked while live_attested == false
    auto r_blk = ctrl.StepOnce();
    CHECK(!r_blk.armed_this_step && board.arm_calls == 0, "Unattested live mode must NOT arm MCU");

    // Attest live -> arm, join, compute stereo 50 m/s, publish_eligible=true, return to WAITING_FOR_BALL
    board.live_attested = true;
    auto r_live = ctrl.StepOnce();
    CHECK(r_live.armed_this_step && r_live.shot_processed && r_live.shot_published, "Attested live shot must succeed");
    CHECK(published.size() == 1 && published[0].publish_eligible, "Live stereo shot must be publish_eligible");
    CHECK_NEAR(*published[0].speed_mps, 50.0, 0.3, "Session live stereo speed");
    CHECK(ctrl.State() == SessionState::kWaitingForReadyBall, "Must return to WAITING_FOR_BALL for next shot");

    // Next cycle: trigger CAM_TIMEOUT -> ZERO hit published, automatic full recovery, next shot succeeds!
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, 5000000LL));
    (void)ctrl.StepOnce();
    v4l2_raw->queues["/dev/video8"].push_back(MakeValidMeta(next_seq++, 6000000LL));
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
            st.reachable = true; st.stale = false; st.fault_code = 0; st.mcu_armed = armed; st.transport_epoch = 1;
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
    CHECK(rb.outcome == JoinOutcome::kTimeoutMissingInputs &&
          rb.reason.find("no shot activity") != std::string::npos,
          "Pre-existing retained report must be ignored until idle wait expires, got: " + rb.reason);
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

    int cam1_calls = 0;
    SameCameraSpinPredictFn spin_cb = [&](CameraRole role, const BallDetection2D&, const BallDetection2D&,
                                          const Vec3d&, const Vec3d&) -> SpinPredictionOutput {
        SpinPredictionOutput out{};
        out.ok = true;
        out.match_score = 0.94f;
        if (role == CameraRole::kCam1) {
            ++cam1_calls;
            out.R_mid = R_mid1;
        }
        return out;
    };

    V2ProcessedShot shot = ProcessJoinedShotBundle(bundle, rig, det0, det1, {}, spin_cb);
    CHECK(shot.admissible && shot.validity.spin, "CAM1 fallback must recover valid spin when CAM0 is clipped");
    CHECK(cam1_calls == 1, "Spin callback must have evaluated CAM1 same-camera pair");
    CHECK(shot.back_spin_rpm.has_value() && std::abs(*shot.back_spin_rpm - 3000) <= 5,
          "Expected ~3000 RPM backspin from CAM1 fallback");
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
        std::cout << "ALL 13 C++ M1/M2/M3/M4/M5 REPLAY SUITES PASSED.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
