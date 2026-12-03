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

#include "stereo_reconstructor.hpp"
#include "v4_shot_session.hpp"

#include <string>

namespace golf_sim::v4 {

struct BoardV4CalibrationLoadStatus {
    bool cam0_loaded = false;
    bool cam1_loaded = false;
    bool stereo_world_loaded = false;
    double cam0_holdout_rms_px = -1.0;
    double cam1_holdout_rms_px = -1.0;
    double stereo_holdout_rms_px = -1.0;
    std::string summary;
};

// Parse `gs_config.board_v4.calibration.{cam0.intrinsics, cam1.intrinsics, stereo}`
// from the `/api/internal/config` JSON payload.
// Strictly fail-closed: only records with status=="validated", holdout_rms_px<=0.50,
// native 1600x1400 sensor size, positive finite focal lengths, and orthonormal R /
// non-zero stereo baseline enable validated / world_registered flags.
BoardV4CalibrationLoadStatus LoadBoardV4CalibrationFromJson(
    const std::string& config_json,
    StereoRigCalibration& rig_out,
    double max_holdout_rms_px = 0.50);

// Parse `gs_config.board_v4.session.*` and `gs_config.player.kGolferOrientation`
// from the `/api/internal/config` JSON payload into BoardV4SessionConfig.
// Missing keys cleanly leave defaults intact.
bool LoadBoardV4SessionConfigFromJson(
    const std::string& config_json,
    BoardV4SessionConfig& scfg_out);

}  // namespace golf_sim::v4
