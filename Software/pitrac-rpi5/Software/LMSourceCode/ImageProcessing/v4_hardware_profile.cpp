/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_hardware_profile.hpp"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <set>

namespace golf_sim::v4 {

namespace {

constexpr uint32_t kProfileMira220MaxHeight = 1400u;
constexpr uint32_t kProfileMira220MinHeight = 64u;
constexpr uint32_t kProfileMira220HeightStep = 4u;
constexpr uint32_t kProfileMira220RoiYStep = 2u;

HardwareProfileResult g_active_profile{};

std::string Trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string Unquote(const std::string& s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

bool ParseStrictUint32(const std::string& raw, uint32_t& out) {
    const std::string s = Trim(raw);
    if (s.empty()) return false;
    uint64_t val = 0;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
        val = val * 10u + static_cast<uint64_t>(c - '0');
        if (val > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) return false;
    }
    out = static_cast<uint32_t>(val);
    return true;
}

bool ValidateRoiPair(uint32_t roi_y, uint32_t roi_h, const char* label, std::string& err_out) {
    if (roi_h < kProfileMira220MinHeight || roi_h > kProfileMira220MaxHeight ||
        (roi_h % kProfileMira220HeightStep) != 0u) {
        err_out = "FAIL-CLOSED: invalid vertical ROI height=" + std::to_string(roi_h) +
                  " (must be in [64, 1400] and divisible by 4)";
        return false;
    }
    if ((roi_y % kProfileMira220RoiYStep) != 0u) {
        err_out = std::string("FAIL-CLOSED: invalid ") + label + "=" + std::to_string(roi_y) +
                  " (must be even)";
        return false;
    }
    if (static_cast<uint64_t>(roi_y) + static_cast<uint64_t>(roi_h) > kProfileMira220MaxHeight) {
        err_out = std::string("FAIL-CLOSED: ") + label + " (" + std::to_string(roi_y) +
                  ") + roi_height (" + std::to_string(roi_h) + ") exceeds 1400";
        return false;
    }
    return true;
}

std::string GetEnvOrDefault(const char* name, const char* fallback) {
    const char* val = std::getenv(name);
    if (val != nullptr && val[0] != '\0') return std::string(val);
    return std::string(fallback);
}

}  // namespace

HardwareProfileResult ResolveRuntimeHardwareProfile(
    std::optional<int> configured_board_version,
    const std::string& profile_path_override,
    const std::string& v4_marker_path_override) {

    const std::string profile_path = profile_path_override.empty()
        ? GetEnvOrDefault("PITRAC_HARDWARE_PROFILE_FILE", "/etc/pitrac/hardware-profile.conf")
        : profile_path_override;
    const std::string marker_path = v4_marker_path_override.empty()
        ? GetEnvOrDefault("PITRAC_V4_MARKER_FILE", "/etc/pitrac/v4-provisioned")
        : v4_marker_path_override;

    HardwareProfileResult out{};
    const bool profile_exists = std::filesystem::exists(profile_path);
    const bool marker_exists = std::filesystem::exists(marker_path);

    if (profile_exists) {
        std::ifstream in(profile_path);
        if (!in.is_open()) {
            out.ok = false;
            out.error = "FAIL-CLOSED: cannot open hardware profile file " + profile_path;
            return out;
        }

        std::string hp_name;
        std::string board_ver_str;
        std::string power_contract_str;
        std::string roi_height_str;
        std::string cam0_roi_y_str;
        std::string cam1_roi_y_str;
        std::string line;
        int lineno = 0;
        std::set<std::string> keys;

        while (std::getline(in, line)) {
            ++lineno;
            std::string trimmed = Trim(line);
            if (trimmed.empty() || trimmed[0] == '#') continue;
            auto eq = trimmed.find('=');
            if (eq == std::string::npos) {
                out.ok = false;
                out.error = "FAIL-CLOSED: malformed line " + std::to_string(lineno) + " in " + profile_path;
                return out;
            }
            std::string key = Trim(trimmed.substr(0, eq));
            std::string val = Unquote(Trim(trimmed.substr(eq + 1)));
            if (val.empty() || !keys.insert(key).second) {
                out.error = "FAIL-CLOSED: duplicate or empty profile field " + key;
                return out;
            }
            if (key == "HARDWARE_PROFILE") {
                hp_name = val;
            } else if (key == "BOARD_VERSION") {
                board_ver_str = val;
            } else if (key == "V2_POWER_CONTRACT") {
                power_contract_str = val;
            } else if (key == "PITRAC_V4_ROI_HEIGHT") {
                roi_height_str = val;
            } else if (key == "PITRAC_V4_CAM0_ROI_Y") {
                cam0_roi_y_str = val;
            } else if (key == "PITRAC_V4_CAM1_ROI_Y") {
                cam1_roi_y_str = val;
            } else if (key == "PROVISIONED_AT" || key == "PROVISIONED_BY") {
                // allowed metadata
            } else {
                out.ok = false;
                out.error = "FAIL-CLOSED: unknown key '" + key + "' in " + profile_path;
                return out;
            }
        }

        if (hp_name == "board_v4") {
            int bv = 4;
            if (!board_ver_str.empty()) {
                try {
                    size_t idx = 0;
                    bv = std::stoi(board_ver_str, &idx);
                    if (idx != board_ver_str.size()) {
                        out.ok = false;
                        out.error = "FAIL-CLOSED: trailing characters in BOARD_VERSION in " + profile_path;
                        return out;
                    }
                } catch (...) {
                    out.ok = false;
                    out.error = "FAIL-CLOSED: invalid BOARD_VERSION in " + profile_path;
                    return out;
                }
            }
            if (!power_contract_str.empty() && power_contract_str != "1") {
                out.error = "FAIL-CLOSED: conflicting board_v4 power contract";
                return out;
            }
            if (bv != 4) {
                out.ok = false;
                out.error = "FAIL-CLOSED: HARDWARE_PROFILE=board_v4 conflicts with BOARD_VERSION=" + std::to_string(bv);
                return out;
            }
            if (configured_board_version.has_value() && *configured_board_version != 4) {
                out.ok = false;
                out.error = "FAIL-CLOSED: profile is board_v4 but runtime config sets kConnectionBoardVersion=" +
                            std::to_string(*configured_board_version);
                return out;
            }
            uint32_t roi_h = kProfileMira220MaxHeight;
            uint32_t y0 = 0u;
            uint32_t y1 = 0u;
            if (!roi_height_str.empty() && !ParseStrictUint32(roi_height_str, roi_h)) {
                out.ok = false;
                out.error = "FAIL-CLOSED: invalid PITRAC_V4_ROI_HEIGHT in " + profile_path;
                return out;
            }
            if (!cam0_roi_y_str.empty() && !ParseStrictUint32(cam0_roi_y_str, y0)) {
                out.ok = false;
                out.error = "FAIL-CLOSED: invalid PITRAC_V4_CAM0_ROI_Y in " + profile_path;
                return out;
            }
            if (!cam1_roi_y_str.empty() && !ParseStrictUint32(cam1_roi_y_str, y1)) {
                out.ok = false;
                out.error = "FAIL-CLOSED: invalid PITRAC_V4_CAM1_ROI_Y in " + profile_path;
                return out;
            }
            if (!ValidateRoiPair(y0, roi_h, "PITRAC_V4_CAM0_ROI_Y", out.error) ||
                !ValidateRoiPair(y1, roi_h, "PITRAC_V4_CAM1_ROI_Y", out.error)) {
                out.ok = false;
                return out;
            }
            out.ok = true;
            out.kind = HardwareProfileKind::kBoardV4;
            out.board_version = 4;
            out.v2_power_contract = (power_contract_str.empty() || power_contract_str == "1");
            out.roi_configured = !roi_height_str.empty() || !cam0_roi_y_str.empty() || !cam1_roi_y_str.empty();
            out.roi_height = roi_h;
            out.cam0_roi_y = y0;
            out.cam1_roi_y = y1;
            return out;
        }

        if (hp_name == "legacy") {
            if (!roi_height_str.empty() || !cam0_roi_y_str.empty() || !cam1_roi_y_str.empty()) {
                out.ok = false;
                out.error = "FAIL-CLOSED: Board v4 ROI keys are invalid in legacy profile " + profile_path;
                return out;
            }
            if (marker_exists) {
                out.ok = false;
                out.error = "FAIL-CLOSED: HARDWARE_PROFILE=legacy conflicts with Board v4 marker " + marker_path;
                return out;
            }
            int bv = 3;
            if (!board_ver_str.empty()) {
                try {
                    size_t idx = 0;
                    bv = std::stoi(board_ver_str, &idx);
                    if (idx != board_ver_str.size()) {
                        out.ok = false;
                        out.error = "FAIL-CLOSED: trailing characters in BOARD_VERSION in " + profile_path;
                        return out;
                    }
                } catch (...) {
                    out.ok = false;
                    out.error = "FAIL-CLOSED: invalid BOARD_VERSION in " + profile_path;
                    return out;
                }
            }
            if (bv < 1 || bv > 3) {
                out.ok = false;
                out.error = "FAIL-CLOSED: HARDWARE_PROFILE=legacy conflicts with BOARD_VERSION=" + std::to_string(bv);
                return out;
            }
            if ((!power_contract_str.empty() && power_contract_str != "0") ||
                (configured_board_version && (*configured_board_version < 1 || *configured_board_version > 3 ||
                 (!board_ver_str.empty() && *configured_board_version != bv)))) {
                out.ok = false;
                out.error = "FAIL-CLOSED: conflicting legacy board version or power contract";
                return out;
            }
            out.ok = true;
            out.kind = HardwareProfileKind::kLegacy;
            out.board_version = configured_board_version.value_or(bv);
            out.v2_power_contract = false;
            return out;
        }

        out.ok = false;
        out.error = "FAIL-CLOSED: invalid HARDWARE_PROFILE='" + hp_name + "' in " + profile_path;
        return out;
    }

    // Profile file missing: fail closed if ANY Board v4 evidence exists!
    if (marker_exists || (configured_board_version && (*configured_board_version < 1 || *configured_board_version > 3))) {
        out.ok = false;
        out.error = "FAIL-CLOSED: " + profile_path +
                    " is missing on a Board v4 host (refusing silent fallback to legacy GPIO/SPI)";
        return out;
    }

    out.ok = true;
    out.kind = HardwareProfileKind::kLegacy;
    out.board_version = configured_board_version.value_or(3);
    out.v2_power_contract = false;
    return out;
}

bool ResolveBoardV4VerticalRoi(
    const HardwareProfileResult& profile,
    const char* env_roi_height,
    const char* env_cam0_roi_y,
    const char* env_cam1_roi_y,
    uint32_t& roi_height_out,
    uint32_t& cam0_roi_y_out,
    uint32_t& cam1_roi_y_out,
    std::string& error_out) {

    error_out.clear();
    uint32_t roi_h = profile.roi_height;
    uint32_t y0 = profile.cam0_roi_y;
    uint32_t y1 = profile.cam1_roi_y;

    if (env_roi_height != nullptr) {
        if (!ParseStrictUint32(env_roi_height, roi_h)) {
            error_out = std::string("FAIL-CLOSED: invalid PITRAC_V4_ROI_HEIGHT='") + env_roi_height + "'";
            return false;
        }
    }
    if (env_cam0_roi_y != nullptr) {
        if (!ParseStrictUint32(env_cam0_roi_y, y0)) {
            error_out = std::string("FAIL-CLOSED: invalid PITRAC_V4_CAM0_ROI_Y='") + env_cam0_roi_y + "'";
            return false;
        }
    }
    if (env_cam1_roi_y != nullptr) {
        if (!ParseStrictUint32(env_cam1_roi_y, y1)) {
            error_out = std::string("FAIL-CLOSED: invalid PITRAC_V4_CAM1_ROI_Y='") + env_cam1_roi_y + "'";
            return false;
        }
    }

    if (!ValidateRoiPair(y0, roi_h, "PITRAC_V4_CAM0_ROI_Y", error_out) ||
        !ValidateRoiPair(y1, roi_h, "PITRAC_V4_CAM1_ROI_Y", error_out)) {
        return false;
    }

    roi_height_out = roi_h;
    cam0_roi_y_out = y0;
    cam1_roi_y_out = y1;
    return true;
}

void SetActiveHardwareProfile(const HardwareProfileResult& profile) {
    g_active_profile = profile;
}

const HardwareProfileResult& GetActiveHardwareProfile() {
    return g_active_profile;
}

bool IsBoardV4Active() {
    return g_active_profile.IsBoardV4();
}

}  // namespace golf_sim::v4
