/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * camera_backend.hpp -- Abstract capture backend (Rev 3.1 §0 & §6).
 *
 * Board v4 uses native V4L2Mira220Backend (direct RP1-CFE V4L2 + native I2C slave switch);
 * legacy Boards 1/2/3/IMX296 retain libcamera untouched.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace golf_sim::v4 {

enum class CameraRole {
    kCam0 = 0,
    kCam1 = 1,
};

enum class CapturePixelFormat {
    kGrey8 = 0,   // V4L2_PIX_FMT_GREY (Y8_1X8) — triggered shot mode
    kRaw12P = 1,  // V4L2_PIX_FMT_Y12P (Y12_1X12) — offline ChArUco intrinsics mode
};

enum class V4L2TstampSource {
    kUnknown = 0,
    kSoe = 1,     // V4L2_BUF_FLAG_TSTAMP_SRC_SOE
    kEof = 2,     // V4L2_BUF_FLAG_TSTAMP_SRC_EOF
};

enum class CameraOperatingMode {
    kClosed = 0,
    kFreeRunningPreview = 1,
    kFreeRunningRaw12Cal = 2,
    kSlaveTriggeredRaw8 = 3,
};

struct PhysicalCameraWitness {
    CameraRole role = CameraRole::kCam0;
    int i2c_bus = -1;
    uint8_t i2c_addr = 0x54;  // Mira220 default 7-bit I2C address
    std::string video_device;
    std::string media_device;
    std::string module_id;
    std::string lens_id;
    std::string focus_mark;
    bool witness_verified = false;
};

struct RawFrame {
    CameraRole role = CameraRole::kCam0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t roi_y = 0;
    uint32_t bytes_per_line = 0;
    uint32_t bytes_used = 0;
    CapturePixelFormat format = CapturePixelFormat::kGrey8;
    uint32_t sequence = 0;
    int64_t timestamp_monotonic_ns = 0;
    V4L2TstampSource tstamp_src = V4L2TstampSource::kUnknown;
    bool valid = false;
    std::string error;
    // Honest one-copy contiguous buffer (row stride = bytes_per_line)
    std::vector<uint8_t> data;
    // Optional tight-packed MIPI RAW12 (Y12P, width*3/2 bytes/row) retained alongside
    // unpacked 8-bit `data` when native 12-bit shot capture or lossless dataset archival
    // is active (empty by default).
    std::vector<uint8_t> raw12_tight;
    int pedestal12 = -1;
    uint32_t digital_gain = 1;
    // Sensor-agnostic radiometric descriptors for downstream vision & archival:
    // bit_depth is the native sensor capture depth (8, 10, 12, 16); is_linear is true
    // for raw sensor/V4L2 linear captures and false for ISP gamma-encoded frames.
    uint8_t bit_depth = 8;
    bool is_linear = true;
};

class ICameraCaptureBackend {
public:
    virtual ~ICameraCaptureBackend() = default;

    virtual bool OpenAndCommission(const PhysicalCameraWitness& cam0,
                                   const PhysicalCameraWitness& cam1,
                                   std::string& error_out) = 0;
    virtual bool EnterSlaveTriggeredMode(std::string& error_out) = 0;
    virtual bool EnterFreeRunningMode(CapturePixelFormat format,
                                      uint32_t exposure_us,
                                      uint32_t analogue_gain,
                                      std::string& error_out) = 0;
    virtual bool ResynchronizeToKnownIdle(bool full_stream_reset,
                                          std::string& error_out) = 0;
    virtual bool PollAndDequeue(CameraRole role, int timeout_ms, RawFrame& frame_out) = 0;
    virtual bool DrainToIdle(int max_drain_ms, uint32_t& seq0_base_out, uint32_t& seq1_base_out,
                             std::string& error_out) = 0;
    virtual CameraOperatingMode GetMode() const = 0;
    virtual void Close() = 0;
};

}  // namespace golf_sim::v4
