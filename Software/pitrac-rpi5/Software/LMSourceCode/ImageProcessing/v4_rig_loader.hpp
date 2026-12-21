/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_rig_loader.hpp -- Fail-closed Board v4 calibration & session configuration
 * JSON loader for pitrac_lm (Rev 3.1 §7 D4).
 *
 * Pure C++20 (zero Boost/OpenCV dependencies) so every fail-closed rejection
 * path is unit-tested under MSVC /W4 /WX and GCC/Clang on Raspberry Pi 5.
 */

#pragma once

#include "camera_backend.hpp"
#include "stereo_reconstructor.hpp"
#include "v4_shot_session.hpp"

#include <string>

namespace golf_sim::v4 {

struct CalibratedCameraWitness {
    bool present = false;
    int i2c_bus = -1;
    std::string module_id;
    std::string lens_id;
    std::string focus_mark;
};

struct BoardV4CalibrationLoadStatus {
    bool cam0_loaded = false;
    bool cam1_loaded = false;
    bool stereo_world_loaded = false;
    double cam0_holdout_rms_px = -1.0;
    double cam1_holdout_rms_px = -1.0;
    double stereo_holdout_rms_px = -1.0;
    double stereo_world_3d_rms_mm = -1.0;
    CalibratedCameraWitness cam0_witness{};
    CalibratedCameraWitness cam1_witness{};
    CalibratedCameraWitness stereo_cam0_witness{};
    CalibratedCameraWitness stereo_cam1_witness{};
    std::string summary;
};

// Parse `gs_config.board_v4.calibration.{cam0.intrinsics, cam1.intrinsics, stereo}`
// from the `/api/internal/config` JSON payload.
// Strictly fail-closed: only records with status=="validated", finite in-bound
// holdout_rms_px <= max_holdout_rms_px AND finite in-bound world_3d_rms_mm <= max_world_3d_rms_mm,
// native 1600x1400 sensor size, positive finite focal lengths, and orthonormal R /
// non-zero stereo baseline enable validated / world_registered flags.
BoardV4CalibrationLoadStatus LoadBoardV4CalibrationFromJson(
    const std::string& config_json,
    StereoRigCalibration& rig_out,
    double max_holdout_rms_px = 0.50,
    double max_world_3d_rms_mm = 3.0);

// Cross-check discovered physical CAM0/CAM1 witnesses against loaded calibration witnesses.
// On any missing or mismatched witness, disables validated / world_registered flags fail-closed
// so swapped or altered cameras never emit registered stereo/world metrics.
bool VerifyAndApplyPhysicalWitnesses(
    const BoardV4CalibrationLoadStatus& cal_status,
    const PhysicalCameraWitness& discovered_cam0,
    const PhysicalCameraWitness& discovered_cam1,
    StereoRigCalibration& rig_inout,
    std::string& reason_out);

// Parse `gs_config.board_v4.session.*` and `gs_config.player.kGolferOrientation`
// from the `/api/internal/config` JSON payload into BoardV4SessionConfig.
// Missing keys cleanly leave defaults intact.
bool LoadBoardV4SessionConfigFromJson(
    const std::string& config_json,
    BoardV4SessionConfig& scfg_out);

// Only adopt a complete camd status tuple. Legacy status has no ROI fields.
bool LoadCamdStatusRoiFromJson(const std::string& response, uint32_t& height,
                               uint32_t& y0, uint32_t& y1, bool& found, std::string& err);

// Apply active Mira220 vertical ROI to an in-memory runtime StereoRigCalibration loaded
// from a full raw [1600, 1400] rig.json. Shifts ONLY cy' = cy - roi_y and height' = roi_h
// per camera; leaves fx, fy, cx, dist, R_10, t_10, R_world_from_cam0, t_world_cam0 untouched.
// Exact no-op when (0, 1400, 0, 1400). Fails closed without mutating `rig` on invalid ROI
// or if `rig` is not in raw 1400-row base coordinates. Never mutate on-disk rig.json!
bool ApplyRoiToRigCalibration(
    StereoRigCalibration& rig,
    uint32_t cam0_roi_y,
    uint32_t cam0_roi_h,
    uint32_t cam1_roi_y,
    uint32_t cam1_roi_h,
    std::string* err = nullptr);

}  // namespace golf_sim::v4
