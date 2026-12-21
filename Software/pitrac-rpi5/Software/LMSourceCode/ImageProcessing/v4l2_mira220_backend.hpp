/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4l2_mira220_backend.hpp -- Native C++ V4L2/RP1-CFE + I2C Mira220 capture backend (M2).
 *
 * Enforces Rev 3.1 §6 C1/C2:
 * - Machine-wide camera lease lock (/run/pitrac-camera/camera.lock, never $XDG_RUNTIME_DIR).
 * - Native 1600xH GREY (Y8_1X8) & Y12P (Y12_1X12) validation (H defaults to 1400):
 *   bytesperline >= expected (16-byte aligned), bytesused >= bytesperline * height,
 *   V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC set, V4L2_BUF_FLAG_ERROR clear, monotonic sequence.
 * - Safe mode-switch sequence (STREAMOFF -> reconfigure -> STREAMON -> >=1 free-running
 *   frame -> native I2C slave switch -> verify (reg 0x1001 & 0x41) == 0 -> drain startup
 *   frames -> verify free-running watchdog quiet).
 * - Injectable IV4L2DeviceOps / II2CDeviceOps / ICameraLockOps for deterministic fake-V4L2
 *   & fake-I2C testing on any host.
 */

#pragma once

#include "camera_backend.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace golf_sim::v4 {

constexpr uint32_t kMira220Width = 1600;
constexpr uint32_t kMira220Height = 1400;
constexpr uint32_t kMira220MinRoiHeight = 64;
constexpr uint32_t kMira220RoiHeightStep = 4;
constexpr uint32_t kMira220RoiYStep = 2;
constexpr uint32_t kMira220PixelArrayLeft = 21;
constexpr uint32_t kMira220PixelArrayTop = 32;
constexpr uint16_t kMira220RegSlaveStatus = 0x1001;
constexpr uint8_t kMira220SlaveVerifyMask = 0x41;  // (reg 0x1001 & 0x41) == 0 confirms slave mode

struct Mira220VerticalRoi {
    uint32_t roi_y = 0;
    uint32_t roi_h = kMira220Height;
};

struct SubdevCropRect {
    int32_t left = static_cast<int32_t>(kMira220PixelArrayLeft);
    int32_t top = static_cast<int32_t>(kMira220PixelArrayTop);
    uint32_t width = kMira220Width;
    uint32_t height = kMira220Height;
};

// Validate Mira220 vertical ROI bounds and step alignment:
//   roi_h in [64, 1400], roi_h % 4 == 0, roi_y % 2 == 0, roi_y + roi_h <= 1400.
bool ValidateMira220VerticalRoi(uint32_t roi_y, uint32_t roi_h, std::string* err = nullptr);

struct V4L2BufferMeta {
    uint32_t width = kMira220Width;
    uint32_t height = kMira220Height;
    uint32_t roi_y = 0;
    uint32_t bytes_per_line = kMira220Width;
    uint32_t bytes_used = kMira220Width * kMira220Height;
    CapturePixelFormat format = CapturePixelFormat::kGrey8;
    uint32_t sequence = 0;
    int64_t timestamp_monotonic_ns = 0;
    V4L2TstampSource tstamp_src = V4L2TstampSource::kUnknown;
    bool has_monotonic_flag = true;
    bool has_error_flag = false;
    std::vector<uint8_t> payload;
};

enum class DequeueStatus {
    kFrame = 0,
    kTimeout = 1,
    kError = 2,
};

class IV4L2DeviceOps {
public:
    virtual ~IV4L2DeviceOps() = default;
    // Issue VIDIOC_SUBDEV_S_SELECTION (V4L2_SEL_TGT_CROP, V4L2_SUBDEV_FORMAT_ACTIVE) on the
    // sensor subdev attached to media_dev. Returns 0 on success (updating rect_inout to the
    // driver-applied rectangle) or a positive POSIX errno (e.g. ENOTTY/EINVAL on unpatched driver).
    virtual int SetSensorCropSelection(const std::string& media_dev, SubdevCropRect& rect_inout) = 0;
    virtual bool ConfigureMediaGraph(const std::string& media_dev, CapturePixelFormat fmt,
                                     uint32_t width, uint32_t height, uint32_t roi_y,
                                     std::string& err) = 0;
    virtual bool OpenStream(const std::string& video_dev, CapturePixelFormat fmt,
                            uint32_t width, uint32_t height, uint32_t& bytes_per_line_out, std::string& err) = 0;
    virtual bool SetFreeRunningExposure(const std::string& video_dev, uint32_t vblank,
                                        uint32_t exposure_lines, uint32_t analogue_gain, std::string& err) = 0;
    virtual bool StreamOn(const std::string& video_dev, std::string& err) = 0;
    virtual bool StreamOff(const std::string& video_dev) = 0;
    virtual bool DequeueFrame(const std::string& video_dev, int timeout_ms, V4L2BufferMeta& out) = 0;
    virtual DequeueStatus DequeueFrameEx(const std::string& video_dev, int timeout_ms,
                                         V4L2BufferMeta& out, std::string& err_out) {
        err_out.clear();
        return DequeueFrame(video_dev, timeout_ms, out) ? DequeueStatus::kFrame : DequeueStatus::kTimeout;
    }
    virtual void CloseStream(const std::string& video_dev) = 0;
};

class II2CDeviceOps {
public:
    virtual ~II2CDeviceOps() = default;
    virtual bool WriteMira220SlaveSequence(int i2c_bus, uint8_t addr, std::string& err) = 0;
    virtual bool ReadReg16(int i2c_bus, uint8_t addr, uint16_t reg, uint8_t& val_out, std::string& err) = 0;
};

class ICameraLockOps {
public:
    virtual ~ICameraLockOps() = default;
    virtual bool AcquireExclusive(const std::string& lock_path, std::string& err) = 0;
    virtual void Release() = 0;
};

// Production Linux implementations (compiled under __linux__; stubs fail-closed on non-Linux).
std::unique_ptr<IV4L2DeviceOps> CreateLinuxV4L2Ops();
std::unique_ptr<II2CDeviceOps> CreateLinuxI2COps();
std::unique_ptr<ICameraLockOps> CreatePosixCameraLockOps();

class V4L2Mira220Backend final : public ICameraCaptureBackend {
public:
    explicit V4L2Mira220Backend(
        std::unique_ptr<IV4L2DeviceOps> v4l2_ops = nullptr,
        std::unique_ptr<II2CDeviceOps> i2c_ops = nullptr,
        std::unique_ptr<ICameraLockOps> lock_ops = nullptr,
        std::string lock_path = "/run/pitrac-camera/camera.lock");
    ~V4L2Mira220Backend() override;

    bool OpenAndCommission(const PhysicalCameraWitness& cam0,
                           const PhysicalCameraWitness& cam1,
                           std::string& error_out) override;
    bool EnterSlaveTriggeredMode(std::string& error_out) override;
    bool EnterFreeRunningMode(CapturePixelFormat format,
                              uint32_t exposure_us,
                              uint32_t analogue_gain,
                              std::string& error_out) override;
    bool ResynchronizeToKnownIdle(bool full_stream_reset,
                                  std::string& error_out) override;
    bool PollAndDequeue(CameraRole role, int timeout_ms, RawFrame& frame_out) override;
    bool DrainToIdle(int max_drain_ms, uint32_t& seq0_base_out, uint32_t& seq1_base_out,
                     std::string& error_out) override;
    CameraOperatingMode GetMode() const override { return mode_; }
    void Close() override;

    // Validate one V4L2 buffer against all Rev 3.1 §6 C2 frame-integrity invariants.
    static bool ValidateBufferMeta(const V4L2BufferMeta& meta,
                                   CapturePixelFormat expected_fmt,
                                   bool has_prev_seq,
                                   uint32_t prev_seq,
                                   std::string& error_out,
                                   uint32_t expected_height = kMira220Height);

    // Configure shared vertical ROI height with either a shared roi_y or independent per-camera
    // vertical offsets (cam0_roi_y, cam1_roi_y). Fails closed without mutating active ROI on invalid input.
    bool SetVerticalRoi(uint32_t roi_y, uint32_t roi_h, std::string* err = nullptr);
    bool SetVerticalRoi(uint32_t cam0_roi_y, uint32_t cam1_roi_y, uint32_t roi_h, std::string* err = nullptr);
    uint32_t ActiveWidth() const { return kMira220Width; }
    uint32_t ActiveHeight() const { return roi_h_; }
    uint32_t ActiveRoiY() const { return cam0_roi_y_; }
    uint32_t ActiveRoiY(CameraRole role) const {
        return role == CameraRole::kCam0 ? cam0_roi_y_ : cam1_roi_y_;
    }

    // Assign two bus-sorted Mira220 witnesses to logical CAM0 (Lower/Level) and CAM1 (Upper/-22 deg).
    // When swap_cameras is false: lower I2C bus -> CAM0, higher -> CAM1.
    // When swap_cameras is true:  higher I2C bus -> CAM0, lower -> CAM1.
    static void AssignDualMira220Roles(const PhysicalCameraWitness& low_bus,
                                       const PhysicalCameraWitness& high_bus,
                                       bool swap_cameras,
                                       PhysicalCameraWitness& cam0_out,
                                       PhysicalCameraWitness& cam1_out);

    // Auto-discover two live Mira220 cameras from /dev/media*.
    static bool DiscoverDualMira220Witnesses(PhysicalCameraWitness& cam0_out,
                                             PhysicalCameraWitness& cam1_out,
                                             std::string& error_out,
                                             bool swap_cameras = false);

    const PhysicalCameraWitness& GetWitness(CameraRole role) const {
        return role == CameraRole::kCam0 ? cam0_ : cam1_;
    }

    // Shot digital gain applied in EnterSlaveTriggeredMode:
    //   0 or 1 -> native RAW8 (Y8_1X8 / GREY) passthrough (Mira220 hardware analog gain is fixed 1x).
    //   2..8   -> native RAW12 (Y12_1X12 / Y12P) slave capture unpacked with per-frame dark-pedestal
    //             subtraction and linear digital gain into 8-bit kGrey8 (4x empirically optimal at 9 A x 9-15 us).
    void SetShotAnalogueGain(uint32_t gain) { shot_analogue_gain_ = gain; }
    uint32_t ShotAnalogueGain() const { return shot_analogue_gain_; }
    // Opt-in retention of tightly packed MIPI RAW12 (Y12P) alongside unpacked 8-bit kGrey8
    // in RawFrame::raw12_tight for offline dataset archival (default false -> zero overhead).
    void SetRetainRaw12(bool enable) { retain_raw12_ = enable; }
    bool RetainRaw12() const { return retain_raw12_; }
    bool IsSlaveRaw12UnpackActive() const { return slave_raw12_unpack_; }
    bool IsCommissioned() const { return commissioned_; }
    uint64_t StreamEpoch() const { return stream_epoch_; }

    // Pure helper: repack a (possibly stride-padded) MIPI RAW12 (Y12P) frame into
    // canonical tight rows of (width * 3 / 2) bytes/row (3,360,000 B at 1600x1400).
    static bool RepackRaw12PToTight(const uint8_t* src,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t bytes_per_line,
                                    std::vector<uint8_t>& out_tight);

    // Pure helper: unpack MIPI RAW12 (Y12P) frame with fast strided dark-pedestal estimation
    // and integer linear gain into an 8-bit grayscale buffer (floor +12 DN, clamped [0, 255]).
    static bool UnpackRaw12PToScaledGrey8(const uint8_t* src,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t bytes_per_line,
                                          uint32_t digital_gain,
                                          std::vector<uint8_t>& out_grey8,
                                          int* pedestal12_out = nullptr);

private:
    bool ConfigureCameraMediaAndCrop(const PhysicalCameraWitness& cam,
                                     CapturePixelFormat fmt,
                                     uint32_t roi_y,
                                     std::string& error_out);
    bool SwitchOneCameraToSlave(const PhysicalCameraWitness& cam, std::string& error_out);

    std::unique_ptr<IV4L2DeviceOps> v4l2_ops_;
    std::unique_ptr<II2CDeviceOps> i2c_ops_;
    std::unique_ptr<ICameraLockOps> lock_ops_;
    std::string lock_path_;

    bool lock_held_ = false;
    bool commissioned_ = false;
    CameraOperatingMode mode_ = CameraOperatingMode::kClosed;
    CapturePixelFormat active_format_ = CapturePixelFormat::kGrey8;
    uint32_t shot_analogue_gain_ = 0;
    bool retain_raw12_ = false;
    bool slave_raw12_unpack_ = false;
    uint32_t roi_h_ = kMira220Height;
    uint32_t cam0_roi_y_ = 0;
    uint32_t cam1_roi_y_ = 0;

    PhysicalCameraWitness cam0_{};
    PhysicalCameraWitness cam1_{};
    bool has_seq_[2] = {false, false};
    uint32_t last_seq_[2] = {0, 0};
    uint64_t stream_epoch_ = 0;
};

}  // namespace golf_sim::v4
