/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_hardware_profile.hpp -- Early, fail-closed hardware profile resolution for pitrac_lm.
 *
 * Rev 3.1 §2.1 & §2.2: Must execute BEFORE any lgpio/spidev/Pico/libcamera access.
 * On a Board v4 host (PiTrac V2 RP2354B), pitrac_lm MUST NEVER touch BCM25 (SWCLK),
 * BCM24 (SWDIO), BCM26 (RPI5_SHUTDOWN), BCM22 (RPI5_ON), BCM10, or SPI1.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace golf_sim::v4 {

enum class HardwareProfileKind {
    kLegacy = 0,
    kBoardV4 = 4,
};

struct HardwareProfileResult {
    bool ok = false;
    HardwareProfileKind kind = HardwareProfileKind::kLegacy;
    int board_version = 3;
    bool v2_power_contract = false;
    bool roi_configured = false;
    uint32_t roi_height = 1400;
    uint32_t cam0_roi_y = 0;
    uint32_t cam1_roi_y = 0;
    std::string error;

    bool IsBoardV4() const {
        return ok && kind == HardwareProfileKind::kBoardV4 && board_version == 4;
    }
};

// Resolve active Board v4 Mira220 vertical ROI from hardware profile defaults plus
// optional environment overrides (PITRAC_V4_ROI_HEIGHT, PITRAC_V4_CAM0_ROI_Y,
// PITRAC_V4_CAM1_ROI_Y). Fails closed on malformed, negative, unaligned, or
// out-of-bounds values (roi_h in [64, 1400] mod 4, roi_y mod 2, roi_y + roi_h <= 1400).
bool ResolveBoardV4VerticalRoi(
    const HardwareProfileResult& profile,
    const char* env_roi_height,
    const char* env_cam0_roi_y,
    const char* env_cam1_roi_y,
    uint32_t& roi_height_out,
    uint32_t& cam0_roi_y_out,
    uint32_t& cam1_roi_y_out,
    std::string& error_out);

// Resolve /etc/pitrac/hardware-profile.conf (or env PITRAC_HARDWARE_PROFILE_FILE)
// and cross-check against configured kConnectionBoardVersion (fetched over HTTP
// from pitrac-web; pitrac_lm never opens SQLite directly).
// Fails closed (ok=false) on missing/corrupt v4 profile or profile/config mismatch.
HardwareProfileResult ResolveRuntimeHardwareProfile(
    std::optional<int> configured_board_version,
    const std::string& profile_path_override = "",
    const std::string& v4_marker_path_override = "");

// Global latched hardware profile checked by PulseStrobe / legacy GPIO guards
// so no shutdown, exception teardown, or calibration path can accidentally touch
// BCM25/26/10/SPI1 on a Board v4 host.
void SetActiveHardwareProfile(const HardwareProfileResult& profile);
const HardwareProfileResult& GetActiveHardwareProfile();
bool IsBoardV4Active();

}  // namespace golf_sim::v4
