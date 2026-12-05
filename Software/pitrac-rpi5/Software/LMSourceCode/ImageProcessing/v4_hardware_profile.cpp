/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_hardware_profile.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <set>

namespace golf_sim::v4 {

namespace {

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
            out.ok = true;
            out.kind = HardwareProfileKind::kBoardV4;
            out.board_version = 4;
            out.v2_power_contract = (power_contract_str.empty() || power_contract_str == "1");
            return out;
        }

        if (hp_name == "legacy") {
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
