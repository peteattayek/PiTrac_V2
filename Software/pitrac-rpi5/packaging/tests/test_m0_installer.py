# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""M0 installer & hardware-profile regression tests (runnable on any host)."""

from __future__ import annotations

import pathlib
import re
import unittest

PACKAGING_DIR = pathlib.Path(__file__).resolve().parents[1]
BUILD_SH = PACKAGING_DIR / "build.sh"
CONFIGURE_CAMERAS_SH = PACKAGING_DIR / "scripts" / "configure-cameras.sh"
HARDWARE_PROFILE_SH = PACKAGING_DIR / "lib" / "hardware-profile.sh"
VERIFY_BOOT_SH = PACKAGING_DIR / "scripts" / "verify-v4-boot.sh"
BOARDD_UNIT = PACKAGING_DIR / "templates" / "pitrac-boardd.service.template"
LM_UNIT = PACKAGING_DIR / "templates" / "pitrac-lm.service.template"
WEB_V4_UNIT = PACKAGING_DIR / "templates" / "pitrac-web-v4.service.template"
POLKIT_RULES = PACKAGING_DIR / "polkit" / "50-pitrac-web.rules"
POLKIT_BOARD_POWEROFF_RULES = PACKAGING_DIR / "polkit" / "50-pitrac-board-poweroff.rules"


def _strip_comments(text: str, prefix: str = "#") -> str:
    return "\n".join(
        line for line in text.splitlines()
        if not line.lstrip().startswith(prefix)
    )


class TestM0InstallerInvariants(unittest.TestCase):
    def test_profile_resolution_precedes_all_legacy_side_effects_in_build_sh(self) -> None:
        code = _strip_comments(BUILD_SH.read_text(encoding="utf-8"), "#")
        idx_resolve = code.index("resolve_hardware_profile")
        for danger in (
            "pin_libcamera_workaround",
            "configure_libcamera",
            "/sys/class/gpio/gpio25",
            "usermod -a -G video,gpio,i2c,spi,dialout",
            "/etc/sudoers.d/pitrac-update",
            "manage_service_restart",
            "configure-cameras.sh",
        ):
            idx = code.index(danger)
            self.assertLess(
                idx_resolve,
                idx,
                f"resolve_hardware_profile must run BEFORE {danger}",
            )

    def test_v4_branch_skips_pin_libcamera_gpio25_and_broad_groups(self) -> None:
        text = BUILD_SH.read_text(encoding="utf-8")
        self.assertIn("unpin_arducam_libcamera", text)
        self.assertIn("NEVER touching BCM25", text)
        self.assertIn("provision_board_v4_identities", text)
        self.assertIn("strip_serial_console_cmdline", text)
        self.assertIn("configure_board_v4_boot_config", text)
        self.assertIn("PITRAC_REBOOT_FLAG_PATH", text)

    def test_configure_cameras_checks_board_v4_before_legacy_overlays(self) -> None:
        text = CONFIGURE_CAMERAS_SH.read_text(encoding="utf-8")
        self.assertIn("resolve_hardware_profile", text)
        self.assertIn("configure_board_v4_boot_config", text)
        # Ensure Board v4 boot config strips legacy spi1-2cs and imx296
        hp_text = HARDWARE_PROFILE_SH.read_text(encoding="utf-8")
        self.assertIn("/^dtoverlay=spi1-2cs/d", hp_text)
        self.assertIn("/^dtparam=spi=on/d", hp_text)
        self.assertIn("/^dtoverlay=imx296/d", hp_text)
        self.assertIn("dtoverlay=mira220-nir\n", hp_text)
        self.assertIn("dtoverlay=mira220-nir,cam0", hp_text)
        self.assertIn("dtoverlay=nospi10", hp_text)
        self.assertIn("dtoverlay=gpio-shutdown,gpio_pin=26,active_low=1,gpio_pull=up", hp_text)
        self.assertIn("dtparam=uart0=on", hp_text)

    def test_fail_closed_rules_present_in_hardware_profile_sh(self) -> None:
        hp_text = HARDWARE_PROFILE_SH.read_text(encoding="utf-8")
        self.assertIn("FAIL-CLOSED", hp_text)
        self.assertIn("PITRAC_ALLOW_OFFBOARD_REPROVISION", hp_text)
        self.assertIn("db_records_board_v4", hp_text)
        self.assertIn("serial-getty@ttyAMA0.service", hp_text)

    def test_boot_verification_checks_live_cmdline_and_swd_pins(self) -> None:
        txt = VERIFY_BOOT_SH.read_text(encoding="utf-8")
        self.assertIn("/proc/cmdline", txt)
        self.assertIn("pitrac-reboot-required", txt)
        self.assertIn("gpio26", txt)
        self.assertIn("(24|25)", txt)

    def test_three_service_identities_least_privilege_isolation(self) -> None:
        boardd = _strip_comments(BOARDD_UNIT.read_text(encoding="utf-8"), "#")
        lm = _strip_comments(LM_UNIT.read_text(encoding="utf-8"), "#")
        web = _strip_comments(WEB_V4_UNIT.read_text(encoding="utf-8"), "#")

        self.assertIn("User=pitrac-board", boardd)
        self.assertIn("SupplementaryGroups=dialout gpio pitrac-board-ipc", boardd)
        self.assertNotIn("video", boardd)
        self.assertNotIn("i2c", boardd)
        self.assertNotIn("spi", boardd)

        self.assertIn("User=pitrac-cam", lm)
        self.assertIn("SupplementaryGroups=video i2c pitrac-board-ipc", lm)
        self.assertNotIn("dialout", lm)
        self.assertNotIn("gpio", lm)
        self.assertNotIn("spi", lm)

        self.assertIn("User=pitrac-web", web)
        self.assertIn("SupplementaryGroups=pitrac-board-ipc", web)
        self.assertNotIn("dialout", web)
        self.assertNotIn("video", web)
        self.assertNotIn("i2c", web)
        self.assertNotIn("gpio", web)
        self.assertNotIn("spi", web)
        self.assertNotIn("AmbientCapabilities", web)

    def test_polkit_rule_scopes_web_only_to_pitrac_lm_service(self) -> None:
        rule = _strip_comments(POLKIT_RULES.read_text(encoding="utf-8"), "//")
        self.assertIn('subject.user === "pitrac-web"', rule)
        self.assertIn('action.lookup("unit") === "pitrac-lm.service"', rule)
        self.assertNotIn("reboot", rule.lower())
        self.assertNotIn("poweroff", rule.lower())

    def test_polkit_rule_scopes_board_only_to_orderly_poweroff(self) -> None:
        rule = _strip_comments(POLKIT_BOARD_POWEROFF_RULES.read_text(encoding="utf-8"), "//")
        self.assertIn('subject.user === "pitrac-board"', rule)
        self.assertIn("org.freedesktop.login1.power-off", rule)
        self.assertIn("org.freedesktop.login1.power-off-multiple-sessions", rule)
        self.assertNotIn("reboot", rule.lower())
        self.assertNotIn("manage-units", rule.lower())
        self.assertNotIn("pitrac-web", rule.lower())
        self.assertIn("50-pitrac-board-poweroff.rules", BUILD_SH.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
