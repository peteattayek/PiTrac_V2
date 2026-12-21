# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""M0 installer & hardware-profile regression tests (runnable on any host)."""

from __future__ import annotations

import os
import pathlib
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import unittest

PACKAGING_DIR = pathlib.Path(__file__).resolve().parents[1]
BUILD_SH = PACKAGING_DIR / "build.sh"
COMMON_FUNCS_SH = PACKAGING_DIR / "lib" / "pitrac-common-functions.sh"
WEB_SERVICE_INSTALL_SH = PACKAGING_DIR / "lib" / "web-service-install.sh"
CONFIGURE_CAMERAS_SH = PACKAGING_DIR / "scripts" / "configure-cameras.sh"
HARDWARE_PROFILE_SH = PACKAGING_DIR / "lib" / "hardware-profile.sh"
VERIFY_BOOT_SH = PACKAGING_DIR / "scripts" / "verify-v4-boot.sh"
BOARDD_UNIT = PACKAGING_DIR / "templates" / "pitrac-boardd.service.template"
CAMD_UNIT = PACKAGING_DIR / "templates" / "pitrac-camd.service.template"
LM_UNIT = PACKAGING_DIR / "templates" / "pitrac-lm.service.template"
WEB_V4_UNIT = PACKAGING_DIR / "templates" / "pitrac-web-v4.service.template"
POLKIT_RULES = PACKAGING_DIR / "polkit" / "50-pitrac-web.rules"
POLKIT_BOARD_POWEROFF_RULES = PACKAGING_DIR / "polkit" / "50-pitrac-board-poweroff.rules"
POLKIT_BOARD_LM_STOP_RULES = PACKAGING_DIR / "polkit" / "50-pitrac-board-lm-stop.rules"
TMPFILES_V4 = PACKAGING_DIR / "tmpfiles" / "pitrac-v4.conf"
UDEV_MIRA220_PM_RULES = PACKAGING_DIR / "udev" / "99-pitrac-mira220-pm.rules"
BOARDD_DAEMON_PY = PACKAGING_DIR.parent / "Software" / "boardd" / "pitrac_boardd" / "daemon.py"


def _detect_bash_runner() -> tuple[str, list[str]]:
    """Return ('native'|'wsl'|'git-bash', argv_prefix) for executing real Bash tests."""
    if os.name == "posix":
        bash = shutil.which("bash")
        if bash:
            return ("native", [bash])
    else:
        # Prefer WSL when operational on Windows; fall back to Git Bash.
        wsl = shutil.which("wsl")
        if wsl:
            try:
                probe = subprocess.run(
                    [wsl, "bash", "-c", "echo ok"],
                    capture_output=True,
                    text=True,
                    timeout=5,
                )
                if probe.returncode == 0 and "ok" in probe.stdout:
                    return ("wsl", [wsl, "bash"])
            except Exception:
                pass
        for candidate in (
            r"C:\Program Files\Git\bin\bash.exe",
            r"C:\Program Files\Git\usr\bin\bash.exe",
            shutil.which("bash"),
        ):
            if candidate and pathlib.Path(candidate).is_file():
                try:
                    probe = subprocess.run(
                        [candidate, "-c", "echo ok"],
                        capture_output=True,
                        text=True,
                        timeout=5,
                    )
                    if probe.returncode == 0 and "ok" in probe.stdout:
                        return ("git-bash", [candidate])
                except Exception:
                    pass
    return ("none", [])


_BASH_KIND, _BASH_PREFIX = _detect_bash_runner()


def _to_shell_path(path: pathlib.Path) -> str:
    resolved = path.resolve()
    if _BASH_KIND == "wsl":
        drive = resolved.drive.rstrip(":").lower()
        rest = resolved.as_posix()[len(resolved.drive):]
        return f"/mnt/{drive}{rest}"
    return resolved.as_posix()


def _to_path_entry(path: pathlib.Path) -> str:
    """Convert a directory path for colon-delimited POSIX PATH (no drive-letter colon)."""
    resolved = path.resolve()
    if _BASH_KIND == "wsl":
        drive = resolved.drive.rstrip(":").lower()
        rest = resolved.as_posix()[len(resolved.drive):]
        return f"/mnt/{drive}{rest}"
    if _BASH_KIND == "git-bash" and resolved.drive:
        drive = resolved.drive.rstrip(":").lower()
        rest = resolved.as_posix()[len(resolved.drive):]
        return f"/{drive}{rest}"
    return resolved.as_posix()


def _run_bash(script: str, *, env: dict[str, str] | None = None, timeout: int = 20) -> subprocess.CompletedProcess[str]:
    if _BASH_KIND == "none":
        raise unittest.SkipTest("No working Bash interpreter (native, WSL, or Git Bash) found")
    merged_env = os.environ.copy()
    if env:
        merged_env.update(env)
    if _BASH_KIND == "wsl" and env:
        exports = "\n".join(f"export {k}={_sh_quote(v)}" for k, v in env.items())
        full_script = f"{exports}\n{script}"
        return subprocess.run(
            [*_BASH_PREFIX, "-euo", "pipefail", "-s"],
            input=full_script,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
    return subprocess.run(
        [*_BASH_PREFIX, "-euo", "pipefail", "-s"],
        input=script,
        env=merged_env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def _sh_quote(val: str) -> str:
    return "'" + val.replace("'", "'\"'\"'") + "'"


def _create_settings_db(db_path: pathlib.Path, settings: dict[str, str], *, wal: bool = False) -> None:
    conn = sqlite3.connect(str(db_path))
    try:
        if wal:
            conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT)")
        for k, v in settings.items():
            conn.execute("INSERT OR REPLACE INTO settings (key, value) VALUES (?, ?)", (k, v))
        conn.commit()
    finally:
        conn.close()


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
        # Ensure Board v4 boot config strips legacy spi1-2cs, spi=on, and imx296
        hp_text = HARDWARE_PROFILE_SH.read_text(encoding="utf-8")
        self.assertIn("dtoverlay=spi1-2cs", hp_text)
        self.assertIn("spi(=(on|1|yes|true))?", hp_text)
        self.assertIn("dtoverlay=imx296", hp_text)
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
        self.assertIn("gpio26", txt.lower())
        self.assertIn("for pin in 24 25", txt)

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

    def test_lm_supervised_failure_excluded_from_normal_restart_policy(self) -> None:
        lm = _strip_comments(LM_UNIT.read_text(encoding="utf-8"), "#")
        self.assertIn("Restart=on-failure", lm.splitlines())
        self.assertIn("RestartPreventExitStatus=78", lm.splitlines())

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

    def test_f1_boardd_ota_camera_release_least_privilege_contract(self) -> None:
        """F1: Packaged pitrac-board can stop pitrac-lm.service and flock-probe camera.lock read-only."""
        build_sh = BUILD_SH.read_text(encoding="utf-8")
        hp_sh = _strip_comments(HARDWARE_PROFILE_SH.read_text(encoding="utf-8"), "#")
        tmpfiles = _strip_comments(TMPFILES_V4.read_text(encoding="utf-8"), "#")
        boardd = _strip_comments(BOARDD_UNIT.read_text(encoding="utf-8"), "#")
        camd = _strip_comments(CAMD_UNIT.read_text(encoding="utf-8"), "#")
        lm = _strip_comments(LM_UNIT.read_text(encoding="utf-8"), "#")
        web = _strip_comments(WEB_V4_UNIT.read_text(encoding="utf-8"), "#")
        lm_stop_rule = _strip_comments(POLKIT_BOARD_LM_STOP_RULES.read_text(encoding="utf-8"), "//")
        daemon_py = BOARDD_DAEMON_PY.read_text(encoding="utf-8")

        # 1) Dedicated pitrac-cam-lock group provisioned for pitrac-board + pitrac-cam (NOT pitrac-web)
        self.assertIn("groupadd --system pitrac-cam-lock", hp_sh)
        self.assertRegex(hp_sh, r"usermod\s+-G\s+dialout,gpio,pitrac-board-ipc,pitrac-cam-lock\s+pitrac-board")
        self.assertRegex(hp_sh, r"usermod\s+-G\s+video,i2c,pitrac-board-ipc,pitrac-web,pitrac-cam-lock\s+pitrac-cam")
        self.assertNotRegex(hp_sh, r"pitrac-cam-lock\s+pitrac-web")

        # 2) /run/pitrac-camera is setgid 2750 pitrac-cam:pitrac-cam-lock both at install and via tmpfiles.d
        self.assertRegex(hp_sh, r"install\s+-d\s+-m\s+2750\s+-o\s+pitrac-cam\s+-g\s+pitrac-cam-lock\s+/run/pitrac-camera")
        self.assertIn("chown pitrac-cam:pitrac-cam-lock /run/pitrac-camera", hp_sh)
        self.assertIn("chmod 2750 /run/pitrac-camera", hp_sh)
        self.assertIn("d /run/pitrac-camera 2750 pitrac-cam pitrac-cam-lock -", tmpfiles)
        self.assertIn("f /run/pitrac-camera/camera.lock 0640 pitrac-cam pitrac-cam-lock -", tmpfiles.splitlines())
        self.assertIn("z /run/pitrac-camera/camera.lock 0640 pitrac-cam pitrac-cam-lock -", tmpfiles)
        self.assertIn("tmpfiles/pitrac-v4.conf", build_sh)
        self.assertIn("/etc/tmpfiles.d/pitrac-v4.conf", build_sh)
        self.assertIn("systemd-tmpfiles --create /etc/tmpfiles.d/pitrac-v4.conf",
                      [line.strip() for line in build_sh.splitlines()])
        for line in hp_sh.splitlines():
            if line.strip().startswith("usermod -G") and "pitrac-" in line:
                self.assertNotIn("|| true", line, "required service memberships must not fail silently")

        # 3) Systemd units preserve /run/pitrac-camera group/setgid (no RuntimeDirectory=pitrac-camera clobber!)
        self.assertIn("SupplementaryGroups=dialout gpio pitrac-board-ipc pitrac-cam-lock", boardd)
        self.assertIn('Environment="PITRAC_CAMERA_LOCK_PATH=/run/pitrac-camera/camera.lock"', boardd)
        self.assertNotIn("/run/pitrac-camera", re.findall(r"ReadWritePaths=.*", boardd)[0])
        self.assertNotIn("video", boardd)
        self.assertNotIn("i2c", boardd)
        self.assertNotIn("spi", boardd)

        self.assertIn("SupplementaryGroups=video i2c pitrac-board-ipc pitrac-web pitrac-cam-lock", camd)
        self.assertIn("SupplementaryGroups=video i2c pitrac-board-ipc pitrac-web pitrac-cam-lock", lm)
        self.assertNotRegex(camd, r"RuntimeDirectory=.*pitrac-camera")
        self.assertNotRegex(lm, r"RuntimeDirectory=.*pitrac-camera")
        self.assertIn("/run/pitrac-camera", re.findall(r"ReadWritePaths=.*", camd)[0])
        self.assertIn("/run/pitrac-camera", re.findall(r"ReadWritePaths=.*", lm)[0])
        self.assertNotIn("pitrac-cam-lock", web)

        # 4) Narrow polkit rule allows pitrac-board ONLY to stop pitrac-lm.service
        self.assertIn("50-pitrac-board-lm-stop.rules", build_sh)
        self.assertIn('action.id === "org.freedesktop.systemd1.manage-units"', lm_stop_rule)
        self.assertIn('subject.user === "pitrac-board"', lm_stop_rule)
        self.assertIn('action.lookup("unit") === "pitrac-lm.service"', lm_stop_rule)
        self.assertIn('action.lookup("verb") === "stop"', lm_stop_rule)
        for forbidden in ("start", "restart", "reboot", "poweroff", "pitrac-web"):
            self.assertNotIn(forbidden, lm_stop_rule.lower())

        # 5) boardd default lock path matches packaged tmpfiles/unit path
        self.assertIn('DEFAULT_CAMERA_LOCK_PATH = "/run/pitrac-camera/camera.lock"', daemon_py)
        self.assertIn('unit: str = "pitrac-lm.service"', daemon_py)

    def test_w4_1_packaging_hardening_invariants(self) -> None:
        build_sh = BUILD_SH.read_text(encoding="utf-8")
        hp_sh = HARDWARE_PROFILE_SH.read_text(encoding="utf-8")
        common_sh = COMMON_FUNCS_SH.read_text(encoding="utf-8")
        web_install_sh = WEB_SERVICE_INSTALL_SH.read_text(encoding="utf-8")
        boardd = _strip_comments(BOARDD_UNIT.read_text(encoding="utf-8"), "#")
        tmpfiles = _strip_comments(TMPFILES_V4.read_text(encoding="utf-8"), "#")

        # No broken `#` comment lines inside backslash-continued docker run, no log_warning, safe SUDO_USER
        self.assertNotIn("log_warning", build_sh)
        self.assertNotRegex(build_sh, r"\\\r?\n[ \t]*#")
        self.assertNotIn('"${SUDO_USER}"', build_sh)

        # Reboot-required migration path stops legacy pitrac-web.service and calls legacy DB/image migration
        self.assertIn("migrate_legacy_user_data_to_v4", build_sh)
        self.assertIn("stop_installed_services pitrac-web.service pitrac-lm.service pitrac-camd.service pitrac-boardd.service", build_sh)

        # Setgid 2775 on /var/lib/pitrac/{shots,images} (never downgraded to 0775)
        self.assertNotIn("0775", build_sh)
        self.assertNotIn("0775", hp_sh)
        self.assertIn("chmod 2775 /var/lib/pitrac/shots /var/lib/pitrac/images", build_sh)
        self.assertIn("install -d -m 2775 -o pitrac-cam   -g pitrac-web       /var/lib/pitrac/shots /var/lib/pitrac/images", hp_sh)
        self.assertIn("d /var/lib/pitrac/shots 2775 pitrac-cam pitrac-web -", tmpfiles)
        self.assertIn("d /var/lib/pitrac/images 2775 pitrac-cam pitrac-web -", tmpfiles)

        # boardd readiness barrier prevents cold-boot verify-v4-boot.sh --lm race
        self.assertIn("ExecStartPost=/usr/lib/pitrac/verify-v4-boot.sh --wait-boardd", boardd)
        self.assertNotIn("Type=simple", boardd)

        # web-service-install.sh checks FastAPI/Uvicorn in venv instead of stale Flask check
        self.assertNotIn("import flask", web_install_sh.lower())
        self.assertIn("import fastapi, uvicorn", web_install_sh)

        # pitrac-common-functions.sh captures apt-get update exit status directly (no grep -v pipefail bug)
        self.assertNotIn('apt-get update 2>&1 | grep -v', common_sh)

        # [all] appears before camera_auto_detect=0, dtparam=uart0=on, and dtoverlay=gpio-shutdown in v4_block
        block_match = re.search(r'local v4_block="(.+?)"\n', hp_sh, re.S)
        self.assertIsNotNone(block_match)
        block = block_match.group(1)
        idx_all = block.index("[all]")
        for directive in (
            "camera_auto_detect=0",
            "dtparam=uart0=on",
            "dtoverlay=gpio-shutdown,gpio_pin=26",
            "dtoverlay=mira220-nir",
            "dtoverlay=mira220-nir,cam0",
            "dtoverlay=nospi10",
        ):
            self.assertLess(idx_all, block.index(directive), f"[all] must precede {directive}")

        # Pure LF line endings on all packaging shell scripts and udev rules
        for sh_path in (BUILD_SH, HARDWARE_PROFILE_SH, COMMON_FUNCS_SH, WEB_SERVICE_INSTALL_SH, CONFIGURE_CAMERAS_SH, VERIFY_BOOT_SH, UDEV_MIRA220_PM_RULES):
            raw = sh_path.read_bytes()
            self.assertNotIn(b"\r\n", raw, f"CRLF found in {sh_path}")

        # Mira220 runtime-PM udev rule installed for Board v4 (prevents power-cycle I2C NACK / rp1_cfe Oops)
        udev_rule = _strip_comments(UDEV_MIRA220_PM_RULES.read_text(encoding="utf-8"), "#")
        self.assertIn('SUBSYSTEM=="i2c"', udev_rule)
        self.assertIn('DRIVER=="mira220"', udev_rule)
        self.assertIn('ATTR{power/control}="on"', udev_rule)
        self.assertIn('ATTR{power/autosuspend_delay_ms}="10000"', udev_rule)
        self.assertIn("udev/99-pitrac-mira220-pm.rules", build_sh)
        self.assertIn("/etc/udev/rules.d/99-pitrac-mira220-pm.rules", build_sh)


@unittest.skipIf(_BASH_KIND == "none", "requires Bash (native, WSL, or Git Bash)")
class TestW4ShellBehavior(unittest.TestCase):
    def test_hardware_profile_rejects_contradictions_and_preserves_legacy_version(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            profile = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db = root / "pitrac.db"

            def run_resolve(req: str = "", extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
                env = {
                    "PITRAC_PROFILE_PATH": _to_shell_path(profile),
                    "PITRAC_V4_MARKER_PATH": _to_shell_path(marker),
                    "PITRAC_DB_PATH": _to_shell_path(db),
                    "PITRAC_HARDWARE_PROFILE": "",
                    "PITRAC_BOARD_VERSION": "",
                    "PITRAC_ALLOW_OFFBOARD_REPROVISION": "0",
                }
                if extra_env:
                    env.update(extra_env)
                script = (
                    f"source {_sh_quote(hp)}\n"
                    f"resolve_hardware_profile {_sh_quote(req)}\n"
                    'printf "RESULT=%s:%s\\n" "$PITRAC_HARDWARE_PROFILE" "$PITRAC_BOARD_VERSION"\n'
                )
                return _run_bash(script, env=env)

            # 1) Contradictory: profile=legacy + v4-provisioned marker -> FAIL-CLOSED (no fallback!)
            profile.write_text("HARDWARE_PROFILE=legacy\nBOARD_VERSION=3\n", encoding="utf-8")
            marker.write_text("", encoding="utf-8")
            r = run_resolve()
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("FAIL-CLOSED", r.stderr)
            self.assertNotEqual(run_resolve("legacy", {"PITRAC_ALLOW_OFFBOARD_REPROVISION": "1"}).returncode, 0)
            marker.unlink()

            # 2) Contradictory: profile=legacy + DB=4 -> FAIL-CLOSED
            _create_settings_db(db, {"gs_config.strobing.kConnectionBoardVersion": '"4"'})
            r = run_resolve()
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("FAIL-CLOSED", r.stderr)
            db.unlink()

            # 3) Contradictory: profile=board_v4 + DB=2 -> FAIL-CLOSED
            profile.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\n", encoding="utf-8")
            _create_settings_db(db, {"gs_config.strobing.kConnectionBoardVersion": '"2"'})
            r = run_resolve()
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("FAIL-CLOSED", r.stderr)

            # 4) Contradictory: missing profile + v4 marker + DB=2 -> FAIL-CLOSED even with board_v4 arg
            profile.unlink()
            marker.write_text("", encoding="utf-8")
            r = run_resolve("board_v4")
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("FAIL-CLOSED", r.stderr)
            marker.unlink()

            # 5) Contradictory aliases inside DB (strobing=4 vs modes=3) -> FAIL-CLOSED
            _create_settings_db(db, {
                "gs_config.strobing.kConnectionBoardVersion": '"4"',
                "gs_config.modes.kConnectionBoardVersion": '"3"',
            })
            r = run_resolve()
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            db.unlink()

            # 6) Preserve declared legacy versions 1, 2, 3 from profile file (not overwritten with 3)
            for ver in ("1", "2", "3"):
                profile.write_text(f"HARDWARE_PROFILE=legacy\nBOARD_VERSION={ver}\n", encoding="utf-8")
                r = run_resolve()
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn(f"RESULT=legacy:{ver}", r.stdout)

            # 7) Preserve declared legacy version 2 from DB when profile file absent
            profile.unlink()
            _create_settings_db(db, {"gs_config.strobing.kConnectionBoardVersion": '"2"'})
            r = run_resolve()
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("RESULT=legacy:2", r.stdout)

            self.assertNotEqual(run_resolve("v1").returncode, 0, "Must not write a profile that contradicts the active DB")

            # 8) Clean migration legacy (ver 2) -> board_v4 when explicitly requested
            profile.write_text("HARDWARE_PROFILE=legacy\nBOARD_VERSION=2\n", encoding="utf-8")
            r = run_resolve("board_v4")
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("RESULT=board_v4:4", r.stdout)

            # 9) Preserve explicit legacy request v1 / v2
            profile.unlink()
            db.unlink()
            r = run_resolve("v1")
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("RESULT=legacy:1", r.stdout)

            # 10) Missing profile + v4 marker -> fail without arg, repair with --profile=v4
            marker.write_text("", encoding="utf-8")
            self.assertNotEqual(run_resolve().returncode, 0)
            r = run_resolve("v4")
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("RESULT=board_v4:4", r.stdout)

    def test_deployed_legacy_home_db_and_unexpected_reader_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            db = root / ".pitrac" / "pitrac.db"
            db.parent.mkdir()
            _create_settings_db(db, {"kConnectionBoardVersion": '"2"'})
            env = {"HOME": _to_shell_path(root), "SUDO_USER": "", "PITRAC_DB_PATH": "",
                   "PITRAC_PROFILE_PATH": _to_shell_path(root / "profile"),
                   "PITRAC_V4_MARKER_PATH": _to_shell_path(root / "marker"),
                   "PITRAC_DB_PATH_DEFAULT": _to_shell_path(root / "central.db")}
            src = f"source {_sh_quote(_to_shell_path(HARDWARE_PROFILE_SH))}\n"
            result = _run_bash(src + 'resolve_hardware_profile; test "$PITRAC_BOARD_VERSION" = 2', env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            env["SUDO_USER"] = "fixture-user"
            passwd = f'fixture-user:x:1000:1000::{_to_shell_path(root)}:/bin/bash'
            # Git Bash drive-letter colons aren't POSIX passwd field content.
            if _BASH_KIND == "git-bash":
                passwd = f'fixture-user:x:1000:1000::{_to_path_entry(root)}:/bin/bash'
            lookup = f'getent() {{ echo {_sh_quote(passwd)}; }}\n'
            result = _run_bash(src + lookup + 'resolve_hardware_profile; test "$PITRAC_BOARD_VERSION" = 2', env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = _run_bash(src + lookup + 'python3() { return 1; }; resolve_hardware_profile', env=env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("FAIL-CLOSED", result.stderr)
            # Direct root install must use the installed legacy unit's home, not root's.
            env.update(SUDO_USER="", HOME=_to_shell_path(root / "root-home"))
            stubs = 'systemctl() { echo fixture-user; }\n' + lookup
            result = _run_bash(src + stubs + 'resolve_hardware_profile; test "$PITRAC_BOARD_VERSION" = 2', env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_f1_existing_central_db_does_not_hide_active_legacy_db(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            user_home = root / "user_home"
            (user_home / ".pitrac").mkdir(parents=True)
            user_db = user_home / ".pitrac" / "pitrac.db"
            central_db = root / "central.db"
            profile = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"

            base_env = {
                "HOME": _to_shell_path(user_home),
                "SUDO_USER": "",
                "PITRAC_DB_PATH": "",
                "PITRAC_DB_PATH_DEFAULT": _to_shell_path(central_db),
                "PITRAC_PROFILE_PATH": _to_shell_path(profile),
                "PITRAC_V4_MARKER_PATH": _to_shell_path(marker),
                "PITRAC_HARDWARE_PROFILE": "",
                "PITRAC_BOARD_VERSION": "",
                "PITRAC_ALLOW_OFFBOARD_REPROVISION": "0",
            }
            src = f"source {_sh_quote(hp)}\n"

            # 1) User DB=2 + central DB exists with only an ordinary setting -> preserves legacy:2 (not legacy:3!)
            _create_settings_db(user_db, {"gs_config.strobing.kConnectionBoardVersion": '"2"'})
            _create_settings_db(central_db, {"ui.theme": '"dark"'})
            r = _run_bash(src + 'resolve_hardware_profile; printf "RES=%s:%s\\n" "$PITRAC_HARDWARE_PROFILE" "$PITRAC_BOARD_VERSION"', env=base_env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("RES=legacy:2", r.stdout)

            # 2) Legacy-3 profile + active user DB=4 + central DB exists -> FAIL-CLOSED!
            profile.write_text("HARDWARE_PROFILE=legacy\nBOARD_VERSION=3\n", encoding="utf-8")
            _create_settings_db(user_db, {"gs_config.strobing.kConnectionBoardVersion": '"4"'})
            r2 = _run_bash(src + "resolve_hardware_profile", env=base_env)
            self.assertNotEqual(r2.returncode, 0, "Legacy-3 profile + active user DB=4 must fail closed even when central DB exists")
            self.assertIn("FAIL-CLOSED", r2.stderr)

            # 3) Central DB=3 vs active user DB=2 -> FAIL-CLOSED!
            profile.unlink()
            _create_settings_db(user_db, {"gs_config.strobing.kConnectionBoardVersion": '"2"'})
            _create_settings_db(central_db, {"gs_config.strobing.kConnectionBoardVersion": '"3"'})
            r3 = _run_bash(src + "resolve_hardware_profile", env=base_env)
            self.assertNotEqual(r3.returncode, 0, "Disagreeing central DB and active user DB must fail closed")
            self.assertIn("FAIL-CLOSED", r3.stderr)

            # 4) Completed v4 migration (profile=board_v4, marker exists, central DB=4, v4 unit) +
            #    deliberately retained inactive legacy user DB=2 -> resolves cleanly to board_v4:4!
            profile.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\n", encoding="utf-8")
            marker.write_text("", encoding="utf-8")
            _create_settings_db(central_db, {"gs_config.strobing.kConnectionBoardVersion": '"4"'})
            _create_settings_db(user_db, {"gs_config.strobing.kConnectionBoardVersion": '"2"'})
            v4_unit_stub = 'systemctl() { echo pitrac-web; }\n'
            r4 = _run_bash(src + v4_unit_stub + 'resolve_hardware_profile; printf "RES=%s:%s\\n" "$PITRAC_HARDWARE_PROFILE" "$PITRAC_BOARD_VERSION"', env=base_env)
            self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)
            self.assertIn("RES=board_v4:4", r4.stdout)

            # Also succeeds on completed v4 host when profile was deleted and repaired with --profile=board_v4
            profile.unlink()
            self.assertNotEqual(_run_bash(src + v4_unit_stub + "resolve_hardware_profile", env=base_env).returncode, 0)
            r4_repair = _run_bash(src + v4_unit_stub + 'resolve_hardware_profile board_v4; printf "RES=%s:%s\\n" "$PITRAC_HARDWARE_PROFILE" "$PITRAC_BOARD_VERSION"', env=base_env)
            self.assertEqual(r4_repair.returncode, 0, r4_repair.stdout + r4_repair.stderr)
            self.assertIn("RES=board_v4:4", r4_repair.stdout)

            # 5) Stray central DB=4 while legacy web service is STILL active for user DB=2 -> FAIL-CLOSED!
            marker.unlink()
            passwd = f'legacy-user:x:1000:1000::{_to_path_entry(user_home) if _BASH_KIND == "git-bash" else _to_shell_path(user_home)}:/bin/bash'
            legacy_unit_stub = f'systemctl() {{ echo legacy-user; }}\ngetent() {{ echo {_sh_quote(passwd)}; }}\n'
            r5 = _run_bash(src + legacy_unit_stub + "resolve_hardware_profile", env=base_env)
            self.assertNotEqual(r5.returncode, 0, "Stray central v4 DB alongside active legacy service DB=2 must fail closed")
            self.assertIn("FAIL-CLOSED", r5.stderr)

    def test_f3_compound_dtparam_lists_reject_spi_and_preserve_unrelated_params(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            cfg = root / "config.txt"
            reboot_flag = root / "pitrac-reboot-required"
            env = {
                "PITRAC_REBOOT_FLAG_PATH": _to_shell_path(reboot_flag),
                "PITRAC_SYSTEM_REBOOT_FLAG_PATH": _to_shell_path(root / "reboot-required"),
            }
            valid_tail = (
                "\n[all]\n"
                "camera_auto_detect=0\n"
                "dtparam=uart0=on\n"
                "dtoverlay=gpio-shutdown,gpio_pin=26,active_low=1,gpio_pull=up\n"
                "dtoverlay=mira220-nir\n"
                "dtoverlay=mira220-nir,cam0\n"
                "dtoverlay=nospi10\n"
            )

            for label, dtparam_line, expected_kept in (
                ("i2c_then_spi", "dtparam=i2c_arm=on,spi=on", "dtparam=i2c_arm=on"),
                ("spi_then_i2c", "dtparam=spi=on,i2c_arm=on", "dtparam=i2c_arm=on"),
                ("spi_in_middle", "dtparam=i2c_arm=on,spi=on,audio=on", "dtparam=i2c_arm=on,audio=on"),
                ("spi_eq_1", "dtparam=i2c_arm=on,spi=1", "dtparam=i2c_arm=on"),
                ("bare_spi_token", "dtparam=i2c_arm=on,spi", "dtparam=i2c_arm=on"),
            ):
                with self.subTest(case=label):
                    if reboot_flag.exists():
                        reboot_flag.unlink()
                    cfg.write_text(f"[pi5]\n{dtparam_line}\n" + valid_tail, encoding="utf-8")
                    r = _run_bash(
                        f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                        env=env,
                    )
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertTrue(reboot_flag.exists(), f"{label} must trigger rewrite + reboot flag")
                    rewritten = cfg.read_text(encoding="utf-8")
                    self.assertNotIn("spi=on", rewritten)
                    self.assertIn(f"[pi5]\n{expected_kept}\n", rewritten)

                    # Re-running on the rewritten file must be byte-exact idempotent with no reboot flag!
                    reboot_flag.unlink()
                    r_idem = _run_bash(
                        f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                        env=env,
                    )
                    self.assertEqual(r_idem.returncode, 0, r_idem.stderr)
                    self.assertFalse(reboot_flag.exists(), f"{label} rewritten file must be preserved idempotently")
                    self.assertEqual(cfg.read_text(encoding="utf-8"), rewritten)

            # Comments on active settings are not permission to delete the line.
            tagged = "  dtparam=spi=on,i2c_arm=on  # Added by PiTrac installer"
            unrelated = "  dtparam=audio=on, i2c_arm_baudrate=400000 # keep spacing"
            only_spi = "  dtparam=spi  # operator note"
            cfg.write_text(f"[pi5]\n{tagged}\n{unrelated}\n{only_spi}\n" + valid_tail, encoding="utf-8")
            edit = f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n"
            r = _run_bash(edit, env=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("[pi5]\n  dtparam=i2c_arm=on  # Added by PiTrac installer\n"
                          + unrelated + "\n  # operator note\n", cfg.read_text(encoding="utf-8"))
            snapshot = cfg.read_bytes()
            reboot_flag.unlink()
            self.assertEqual(_run_bash(edit, env=env).returncode, 0)
            self.assertFalse(reboot_flag.exists())
            self.assertEqual(cfg.read_bytes(), snapshot)

            # dtparam=spi=off,i2c_arm=on is NOT enabling SPI and must be preserved untouched.
            if reboot_flag.exists():
                reboot_flag.unlink()
            safe_cfg = "[pi5]\ndtparam=spi=off,i2c_arm=on\n" + valid_tail
            cfg.write_text(safe_cfg, encoding="utf-8")
            r_safe = _run_bash(
                f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                env=env,
            )
            self.assertEqual(r_safe.returncode, 0, r_safe.stderr)
            self.assertFalse(reboot_flag.exists(), "dtparam=spi=off,i2c_arm=on must be preserved untouched")
            self.assertEqual(cfg.read_text(encoding="utf-8"), safe_cfg)

    def test_config_txt_trailing_cm4_and_nospi10_preservation(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            cfg = root / "config.txt"
            reboot_flag = root / "pitrac-reboot-required"

            # Stock Raspberry Pi OS config.txt ending in [cm4] + legacy overlays
            cfg.write_text(
                "camera_auto_detect=1\n"
                "  dtparam=spi=on\n"
                "  dtoverlay=spi1-2cs\n"
                "dtoverlay=imx296,always-on,cam0\n"
                "\n"
                "[cm4]\n"
                "otg_mode=1\n",
                encoding="utf-8",
            )
            env = {"PITRAC_REBOOT_FLAG_PATH": _to_shell_path(reboot_flag),
                   "PITRAC_SYSTEM_REBOOT_FLAG_PATH": _to_shell_path(root / "reboot-required")}
            r = _run_bash(
                f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                env=env,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertTrue(reboot_flag.exists(), "First rewrite must flag reboot required")

            written = cfg.read_text(encoding="utf-8")
            self.assertNotIn("dtoverlay=spi1-2cs", written)
            self.assertNotIn("dtparam=spi=on", written)
            self.assertNotIn("dtoverlay=imx296", written)

            # Verify [all] comes AFTER [cm4] and BEFORE every Board v4 directive
            idx_cm4 = written.index("[cm4]")
            idx_all = written.index("[all]", idx_cm4)
            for directive in (
                "camera_auto_detect=0",
                "dtparam=uart0=on",
                "dtoverlay=gpio-shutdown,gpio_pin=26,active_low=1,gpio_pull=up",
                "dtoverlay=mira220-nir",
                "dtoverlay=mira220-nir,cam0",
                "dtoverlay=nospi10",
            ):
                pos = written.index(directive, idx_cm4)
                self.assertGreater(pos, idx_all, f"{directive} was trapped under [cm4] instead of [all]")

            # An unwritable inhibition flag must abort BEFORE modifying boot directives.
            old_cfg = "[cm4]\notg_mode=1\n"
            cfg.write_text(old_cfg, encoding="utf-8")
            flag_error = _run_bash(f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                                   env={**env, "PITRAC_REBOOT_FLAG_PATH": _to_shell_path(root / "absent" / "flag")})
            self.assertNotEqual(flag_error.returncode, 0)
            self.assertEqual(cfg.read_text(encoding="utf-8"), old_cfg)
            cfg.write_text(written, encoding="utf-8")

            # Second run must preserve untouched (no spurious reboot flag!)
            reboot_flag.unlink()
            r2 = _run_bash(
                f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                env=env,
            )
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertFalse(reboot_flag.exists(), "Preserved valid config.txt must not set reboot flag")

            cfg.write_text(written.replace("gpio_pin=26,active_low=1,gpio_pull=up", "active_low=0,gpio_pull=down,gpio_pin=26"), encoding="utf-8")
            r_wrong_polarity = _run_bash(
                f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n", env=env,
            )
            self.assertEqual(r_wrong_polarity.returncode, 0, r_wrong_polarity.stderr)
            self.assertNotIn("active_low=0", cfg.read_text(encoding="utf-8"))
            self.assertTrue(reboot_flag.exists())
            reboot_flag.unlink()

            # Missing dtoverlay=nospi10 MUST NOT be preserved untouched — must rewrite & add nospi10
            cfg.write_text(written.replace("dtoverlay=nospi10\n", ""), encoding="utf-8")
            r3 = _run_bash(
                f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                env=env,
            )
            self.assertEqual(r3.returncode, 0, r3.stderr)
            self.assertTrue(reboot_flag.exists(), "Missing dtoverlay=nospi10 must trigger update + reboot flag")
            self.assertIn("dtoverlay=nospi10", cfg.read_text(encoding="utf-8"))

            # Directives trapped under [cm4] (old buggy layout) MUST NOT be preserved untouched
            reboot_flag.unlink()
            cfg.write_text(
                "[cm4]\n"
                "otg_mode=1\n"
                "camera_auto_detect=0\n"
                "dtparam=uart0=on\n"
                "dtoverlay=gpio-shutdown,gpio_pin=26,active_low=1,gpio_pull=up\n"
                "[all]\n"
                "dtoverlay=mira220-nir\n"
                "dtoverlay=mira220-nir,cam0\n"
                "dtoverlay=nospi10\n",
                encoding="utf-8",
            )
            r4 = _run_bash(
                f"source {_sh_quote(hp)}\nconfigure_board_v4_boot_config {_sh_quote(_to_shell_path(cfg))}\n",
                env=env,
            )
            self.assertEqual(r4.returncode, 0, r4.stderr)
            self.assertTrue(reboot_flag.exists(), "Directives trapped under [cm4] must be repaired")
            repaired = cfg.read_text(encoding="utf-8")
            last_all = repaired.rindex("[all]")
            self.assertGreater(repaired.rindex("dtparam=uart0=on"), last_all)
            self.assertGreater(repaired.rindex("dtoverlay=gpio-shutdown,gpio_pin=26"), last_all)

    def test_verify_v4_boot_libgpiod_v1_and_v2_and_wait_boardd(self) -> None:
        verify_sh = _to_shell_path(VERIFY_BOOT_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            profile = root / "hardware-profile.conf"
            profile.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\n", encoding="utf-8")
            cmdline = root / "cmdline.txt"
            cmdline.write_text("console=tty1 root=/dev/nvme0n1p2 quiet\n", encoding="utf-8")
            fake_bin = root / "bin"
            fake_bin.mkdir()
            fake_gpioinfo = fake_bin / "gpioinfo"

            def run_boardd_check(gpioinfo_output: str) -> subprocess.CompletedProcess[str]:
                fake_gpioinfo.write_text(
                    "#!/usr/bin/env bash\ncat <<'EOF'\n" + gpioinfo_output + "\nEOF\n",
                    encoding="utf-8",
                    newline="\n",
                )
                if os.name == "posix":
                    fake_gpioinfo.chmod(0o755)
                script = (
                    f"chmod +x {_sh_quote(_to_shell_path(fake_gpioinfo))}\n"
                    f"export PATH={_sh_quote(_to_path_entry(fake_bin))}:$PATH\n"
                    f"bash {_sh_quote(verify_sh)} --boardd\n"
                )
                return _run_bash(
                    script,
                    env={
                        "PITRAC_PROFILE_PATH": _to_shell_path(profile),
                        "PITRAC_REBOOT_FLAG_PATH": _to_shell_path(root / "no-reboot-flag"),
                        "PITRAC_PROC_CMDLINE": _to_shell_path(cmdline),
                        "PITRAC_UART_DEV": "/dev/null",
                    },
                )

            # Sanity check: fake gpioinfo IS executed (missing shutdown on BCM26 must fail)
            no_shutdown = (
                "gpiochip0 - 54 lines:\n"
                '\tline  24:     "GPIO24"       unused   input  active-high \n'
                '\tline  25:     "GPIO25"       unused   input  active-high \n'
                '\tline  26:     "GPIO26"       unused   input  active-high'
            )
            r = run_boardd_check(no_shutdown)
            self.assertNotEqual(r.returncode, 0, "Missing gpio-shutdown on BCM26 must fail")
            self.assertIn("BCM26", r.stderr)

            # libgpiod v1: BCM24/25 "unused" MUST PASS (must NOT match "used"!)
            v1_clean = (
                "gpiochip0 - 54 lines:\n"
                '\tline  24:     "GPIO24"       unused   input  active-high \n'
                '\tline  25:     "GPIO25"       unused   input  active-high \n'
                '\tline  26:     "GPIO26"   "shutdown"   input  active-low [used]'
            )
            r = run_boardd_check(v1_clean)
            self.assertEqual(r.returncode, 0, f"libgpiod v1 unused falsely failed: {r.stderr}")

            # libgpiod v1: BCM25 "[used]" MUST FAIL
            v1_claimed = (
                "gpiochip0 - 54 lines:\n"
                '\tline  24:     "GPIO24"       unused   input  active-high \n'
                '\tline  25:     "GPIO25"     "pitrac"  output  active-high [used]\n'
                '\tline  26:     "GPIO26"   "shutdown"   input  active-low [used]'
            )
            r = run_boardd_check(v1_claimed)
            self.assertNotEqual(r.returncode, 0, "libgpiod v1 [used] on GPIO25 must fail")
            self.assertIn("BCM24/25", r.stderr)

            # libgpiod v2: BCM24/25 unclaimed MUST PASS
            v2_clean = (
                "gpiochip0 - 54 lines:\n"
                '\tline  24:\t"GPIO24"\t\tinput\n'
                '\tline  25:\t"GPIO25"\t\tinput bias=pull-down\n'
                '\tline  26:\t"GPIO26"\t\tinput active-low bias=pull-up consumer="shutdown"'
            )
            r = run_boardd_check(v2_clean)
            self.assertEqual(r.returncode, 0, f"libgpiod v2 clean failed: {r.stderr}")

            # Seeing GPIO26 alone is not evidence that either SWD pin is free.
            r = run_boardd_check(v2_clean.replace('"GPIO24"', '"unknown"'))
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("BCM24/25", r.stderr)

            # libgpiod v2: BCM24 consumer="swd" MUST FAIL
            v2_consumer = (
                "gpiochip0 - 54 lines:\n"
                '\tline  24:\t"GPIO24"\t\toutput consumer="swd"\n'
                '\tline  25:\t"GPIO25"\t\tinput\n'
                '\tline  26:\t"GPIO26"\t\tinput active-low bias=pull-up consumer="shutdown"'
            )
            r = run_boardd_check(v2_consumer)
            self.assertNotEqual(r.returncode, 0, "libgpiod v2 consumer= on GPIO24 must fail")
            self.assertIn("BCM24/25", r.stderr)

            # libgpiod v2: BCM25 standalone "used" MUST FAIL
            v2_used = (
                "gpiochip0 - 54 lines:\n"
                '\tline  24:\t"GPIO24"\t\tinput\n'
                '\tline  25:\t"GPIO25"\t\tinput used\n'
                '\tline  26:\t"GPIO26"\t\tinput active-low bias=pull-up consumer="shutdown"'
            )
            r = run_boardd_check(v2_used)
            self.assertNotEqual(r.returncode, 0, "libgpiod v2 standalone used on GPIO25 must fail")
            self.assertIn("BCM24/25", r.stderr)

            # --wait-boardd: fails promptly if socket never appears
            r_timeout = _run_bash(
                f"bash {_sh_quote(verify_sh)} --wait-boardd\n",
                env={
                    "PITRAC_BOARDD_SOCK": _to_shell_path(root / "missing.sock"),
                    "PITRAC_BOARDD_READY_TIMEOUT_SEC": "0",
                },
            )
            self.assertNotEqual(r_timeout.returncode, 0)

    @unittest.skipUnless(_BASH_KIND in ("native", "wsl"), "requires a POSIX AF_UNIX listener")
    def test_delayed_boardd_listener_must_actually_accept(self) -> None:
        # Create the socket in the Linux kernel/FS running the verifier, not a
        # Windows Python thread on the mounted NTFS drive in the WSL case.
        verify = _sh_quote(_to_shell_path(VERIFY_BOOT_SH))
        result = _run_bash("""
work=$(mktemp -d /tmp/pitrac-ready-XXXXXXXX)
trap 'rm -rf -- "$work"' EXIT
export PITRAC_BOARDD_SOCK="$work/board.sock" PITRAC_BOARDD_READY_TIMEOUT_SEC=4
python3 - "$PITRAC_BOARDD_SOCK" <<'PY' &
import socket, sys, time
with socket.socket(socket.AF_UNIX) as sock:
    time.sleep(0.2)
    sock.bind(sys.argv[1]); sock.listen(1); sock.settimeout(6)
    conn, _ = sock.accept()
    conn.close()
PY
listener=$!
bash VERIFY --wait-boardd
wait "$listener"
# Closing the listener leaves a stale inode; it must not satisfy readiness.
if PITRAC_BOARDD_READY_TIMEOUT_SEC=0 bash VERIFY --wait-boardd; then exit 1; fi
""".replace("bash VERIFY", f"bash {verify}"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_failed_service_stop_blocks_migration_but_absent_unit_does_not(self) -> None:
        src = f"source {_sh_quote(_to_shell_path(HARDWARE_PROFILE_SH))}\n"
        fake = 'systemctl() { if [[ $1 == show ]]; then echo "$LOAD"; else return 1; fi; }\n'
        for state, expect in (("not-found", 0), ("loaded", 1)):
            result = _run_bash(src + fake + 'stop_installed_services pitrac-web.service', env={"LOAD": state})
            self.assertEqual(result.returncode, expect, result.stderr)

    def test_migrate_legacy_user_data_to_v4_safe_backup_and_idempotency(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            legacy_home = root / "home_pi"
            (legacy_home / ".pitrac" / "config").mkdir(parents=True)
            (legacy_home / "LM_Shares" / "Images" / "sub").mkdir(parents=True)
            v4_dir = root / "var_lib_pitrac"

            legacy_db = legacy_home / ".pitrac" / "pitrac.db"
            _create_settings_db(
                legacy_db,
                {
                    "gs_config.strobing.kConnectionBoardVersion": '"3"',
                    "gs_config.modes.kConnectionBoardVersion": '"3"',
                    "custom.keep_me": '"hello"',
                },
                wal=True,
            )
            (legacy_home / ".pitrac" / "config" / "user_settings.json").write_text('{"a":1}\n', encoding="utf-8")
            (legacy_home / "LM_Shares" / "Images" / "shot1.png").write_bytes(b"PNG-LEGACY-1")
            (legacy_home / "LM_Shares" / "Images" / "sub" / "shot2.png").write_bytes(b"PNG-LEGACY-2")

            # Pre-seed one v4 image to verify migration NEVER overwrites existing v4 files
            (v4_dir / "images").mkdir(parents=True)
            (v4_dir / "images" / "shot1.png").write_bytes(b"PNG-V4-EXISTING")

            r = _run_bash(
                f"source {_sh_quote(hp)}\n"
                f"migrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(legacy_home))} {_sh_quote(_to_shell_path(v4_dir))}\n"
            )
            self.assertEqual(r.returncode, 0, r.stderr)

            # Migrated DB exists, preserves custom settings, and reconciles board version to "4"
            v4_db = v4_dir / "pitrac.db"
            self.assertTrue(v4_db.is_file())
            conn = sqlite3.connect(str(v4_db))
            try:
                rows = dict(conn.execute("SELECT key, value FROM settings").fetchall())
            finally:
                conn.close()
            self.assertEqual(rows["custom.keep_me"], '"hello"')
            self.assertEqual(rows["gs_config.strobing.kConnectionBoardVersion"], '"4"')
            self.assertEqual(rows["gs_config.modes.kConnectionBoardVersion"], '"4"')

            # Timestamped backup exists and retains verbatim legacy DB ("3") + user_settings.json
            backups = list((v4_dir / "backups").glob("legacy-migration-*"))
            self.assertEqual(len(backups), 1)
            bak_conn = sqlite3.connect(str(backups[0] / "pitrac.db"))
            try:
                bak_rows = dict(bak_conn.execute("SELECT key, value FROM settings").fetchall())
            finally:
                bak_conn.close()
            self.assertEqual(bak_rows["gs_config.strobing.kConnectionBoardVersion"], '"3"')
            self.assertTrue((backups[0] / "user_settings.json").is_file())

            # Original legacy DB and images remain untouched; existing v4 image preserved; new image copied
            image_backup = v4_dir / "backups" / "legacy-images"
            self.assertEqual((image_backup / "shot1.png").read_bytes(), b"PNG-LEGACY-1")
            self.assertEqual((image_backup / "sub" / "shot2.png").read_bytes(), b"PNG-LEGACY-2")
            again = _run_bash(f"source {_sh_quote(hp)}\nmigrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(legacy_home))} {_sh_quote(_to_shell_path(v4_dir))}\n")
            self.assertEqual(again.returncode, 0, again.stderr)
            self.assertEqual(list((v4_dir / "backups").glob("legacy-migration-*")), backups)
            self.assertTrue(legacy_db.is_file())
            self.assertEqual((v4_dir / "images" / "shot1.png").read_bytes(), b"PNG-V4-EXISTING")
            self.assertEqual((v4_dir / "images" / "sub" / "shot2.png").read_bytes(), b"PNG-LEGACY-2")

    def test_existing_central_db_does_not_suppress_legacy_backup(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            home, central = root / "user", root / "central"
            (home / ".pitrac").mkdir(parents=True)
            central.mkdir()
            _create_settings_db(home / ".pitrac" / "pitrac.db", {"origin": '"legacy"'})
            _create_settings_db(central / "pitrac.db", {"origin": '"v4"'})
            src = f"source {_sh_quote(_to_shell_path(HARDWARE_PROFILE_SH))}\n"
            cmd = f"migrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(home))} {_sh_quote(_to_shell_path(central))}\n"
            result = _run_bash(src + cmd + cmd)
            self.assertEqual(result.returncode, 0, result.stderr)
            (backup,) = (central / "backups").glob("legacy-migration-*/pitrac.db")
            for path, expected in ((backup, '"legacy"'), (central / "pitrac.db", '"v4"')):
                conn = sqlite3.connect(path)
                try:
                    self.assertEqual(conn.execute("SELECT value FROM settings WHERE key='origin'").fetchone(), (expected,))
                finally:
                    conn.close()

    def test_f2_migrated_shot_images_collision_handling_and_retry(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)

        def create_legacy_db_with_shot_image(db_path: pathlib.Path, rel_image_path: str) -> None:
            conn = sqlite3.connect(str(db_path))
            try:
                conn.execute("CREATE TABLE settings (key TEXT PRIMARY KEY, value TEXT)")
                conn.execute('INSERT INTO settings VALUES ("gs_config.strobing.kConnectionBoardVersion", \'"3"\')')
                conn.execute("CREATE TABLE shot_images (id INTEGER PRIMARY KEY AUTOINCREMENT, shot_id INTEGER NOT NULL, kind TEXT NOT NULL, file_path TEXT NOT NULL)")
                conn.execute("INSERT INTO shot_images (shot_id, kind, file_path) VALUES (123, 'impact', ?)", (rel_image_path,))
                conn.commit()
            finally:
                conn.close()

        # 1) Differing-byte collision: must FAIL BEFORE activating central DB, leaving v4 image untouched;
        #    retry after resolving the collision must succeed and resolve to original legacy bytes.
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            legacy_home = root / "home_pi"
            v4_dir = root / "v4"
            (legacy_home / ".pitrac").mkdir(parents=True)
            (legacy_home / "LM_Shares" / "Images" / "shots" / "123").mkdir(parents=True)
            (v4_dir / "images" / "shots" / "123").mkdir(parents=True)

            legacy_bytes = b"\x89PNG\r\n\x1a\nLEGACY-SHOT-123-BYTES"
            other_v4_bytes = b"\x89PNG\r\n\x1a\nUNRELATED-V4-IMAGE-BYTES"
            create_legacy_db_with_shot_image(legacy_home / ".pitrac" / "pitrac.db", "shots/123/impact.png")
            (legacy_home / "LM_Shares" / "Images" / "shots" / "123" / "impact.png").write_bytes(legacy_bytes)
            (v4_dir / "images" / "shots" / "123" / "impact.png").write_bytes(other_v4_bytes)

            cmd = (
                f"source {_sh_quote(hp)}\n"
                f"migrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(legacy_home))} {_sh_quote(_to_shell_path(v4_dir))}\n"
            )
            r_fail = _run_bash(cmd)
            self.assertNotEqual(r_fail.returncode, 0, "Differing-byte shot_images collision must fail closed")
            self.assertIn("collides with existing differing v4 image", r_fail.stderr)
            self.assertFalse((v4_dir / "pitrac.db").exists(), "Inconsistent DB must NOT be activated on collision")
            self.assertEqual(
                (v4_dir / "images" / "shots" / "123" / "impact.png").read_bytes(),
                other_v4_bytes,
                "Existing v4 image must remain untouched",
            )

            # Retry after operator removes the colliding v4 file -> succeeds cleanly
            (v4_dir / "images" / "shots" / "123" / "impact.png").unlink()
            r_retry = _run_bash(cmd)
            self.assertEqual(r_retry.returncode, 0, r_retry.stdout + r_retry.stderr)
            self.assertTrue((v4_dir / "pitrac.db").is_file())
            conn = sqlite3.connect(str(v4_dir / "pitrac.db"))
            try:
                (ref_path,) = conn.execute("SELECT file_path FROM shot_images WHERE shot_id = 123").fetchone()
            finally:
                conn.close()
            self.assertEqual((v4_dir / "images" / ref_path).read_bytes(), legacy_bytes)

        # 2) Byte-identical collision: must SUCCEED cleanly without overwriting existing v4 file
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            legacy_home = root / "home_pi"
            v4_dir = root / "v4"
            (legacy_home / ".pitrac").mkdir(parents=True)
            (legacy_home / "LM_Shares" / "Images" / "shots" / "123").mkdir(parents=True)
            (v4_dir / "images" / "shots" / "123").mkdir(parents=True)

            same_bytes = b"\x89PNG\r\n\x1a\nIDENTICAL-SHOT-123"
            create_legacy_db_with_shot_image(legacy_home / ".pitrac" / "pitrac.db", "shots/123/impact.png")
            (legacy_home / "LM_Shares" / "Images" / "shots" / "123" / "impact.png").write_bytes(same_bytes)
            existing_v4_img = v4_dir / "images" / "shots" / "123" / "impact.png"
            existing_v4_img.write_bytes(same_bytes)
            orig_ino = existing_v4_img.stat().st_ino

            r_same = _run_bash(
                f"source {_sh_quote(hp)}\n"
                f"migrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(legacy_home))} {_sh_quote(_to_shell_path(v4_dir))}\n"
            )
            self.assertEqual(r_same.returncode, 0, r_same.stdout + r_same.stderr)
            self.assertTrue((v4_dir / "pitrac.db").is_file())
            self.assertEqual(existing_v4_img.stat().st_ino, orig_ino)
            self.assertEqual(existing_v4_img.read_bytes(), same_bytes)

        # 3) Referenced shot image absent in legacy images but present in v4 images -> FAIL CLOSED
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            legacy_home = root / "home_pi"
            v4_dir = root / "v4"
            (legacy_home / ".pitrac").mkdir(parents=True)
            (legacy_home / "LM_Shares" / "Images").mkdir(parents=True)
            (v4_dir / "images" / "shots" / "999").mkdir(parents=True)

            create_legacy_db_with_shot_image(legacy_home / ".pitrac" / "pitrac.db", "shots/999/ghost.png")
            (v4_dir / "images" / "shots" / "999" / "ghost.png").write_bytes(b"UNRELATED-V4")

            r_ghost = _run_bash(
                f"source {_sh_quote(hp)}\n"
                f"migrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(legacy_home))} {_sh_quote(_to_shell_path(v4_dir))}\n"
            )
            self.assertNotEqual(r_ghost.returncode, 0)
            self.assertFalse((v4_dir / "pitrac.db").exists())
            self.assertEqual((v4_dir / "images" / "shots" / "999" / "ghost.png").read_bytes(), b"UNRELATED-V4")

            # Removing the colliding destination is not a repair if the original is still
            # missing. No DB or image may be published until the operator restores it.
            (v4_dir / "images" / "shots" / "999" / "ghost.png").unlink()
            unrelated = legacy_home / "LM_Shares" / "Images" / "other.png"
            unrelated.write_bytes(b"unrelated")
            cmd = (f"source {_sh_quote(hp)}\n"
                   f"migrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(legacy_home))} {_sh_quote(_to_shell_path(v4_dir))}\n")
            r_missing = _run_bash(cmd)
            self.assertNotEqual(r_missing.returncode, 0)
            self.assertIn("no original legacy image", r_missing.stderr)
            self.assertFalse((v4_dir / "pitrac.db").exists())
            self.assertFalse((v4_dir / "images" / "other.png").exists())
            restored = legacy_home / "LM_Shares" / "Images" / "shots" / "999" / "ghost.png"
            restored.parent.mkdir(parents=True)
            restored.write_bytes(b"restored original")
            result = _run_bash(cmd)
            self.assertEqual(result.returncode, 0, result.stderr)
            conn = sqlite3.connect(v4_dir / "pitrac.db")
            try:
                (ref,) = conn.execute("SELECT file_path FROM shot_images WHERE shot_id=123").fetchone()
            finally:
                conn.close()
            self.assertEqual((v4_dir / "images" / ref).read_bytes(), restored.read_bytes())

        # A pre-existing central DB also owns its references. An image-only run must
        # not make a missing v4 capture display legacy pixels with the same filename.
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            legacy_home, v4_dir = root / "legacy", root / "v4"
            rel = "shots/123/impact.png"
            legacy = legacy_home / "LM_Shares" / "Images" / rel
            legacy.parent.mkdir(parents=True)
            legacy.write_bytes(b"legacy shot 123")
            v4_dir.mkdir()
            create_legacy_db_with_shot_image(v4_dir / "pitrac.db", rel)
            _create_settings_db(v4_dir / "pitrac.db", {"gs_config.strobing.kConnectionBoardVersion": '"4"'})
            before_db = (v4_dir / "pitrac.db").read_bytes()
            cmd = (f"source {_sh_quote(hp)}\n"
                   f"migrate_legacy_user_data_to_v4 {_sh_quote(_to_shell_path(legacy_home))} {_sh_quote(_to_shell_path(v4_dir))}\n")
            result = _run_bash(cmd)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("missing v4 shot image", result.stderr)
            self.assertEqual((v4_dir / "pitrac.db").read_bytes(), before_db)
            self.assertFalse((v4_dir / "images" / rel).exists())
            self.assertEqual(legacy.read_bytes(), b"legacy shot 123")

    def test_configure_pitrac_apt_repo_handles_all_filtered_apt_update(self) -> None:
        common = _to_shell_path(COMMON_FUNCS_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            fake_bin = root / "bin"
            fake_bin.mkdir()
            sources = root / "pitrac.list"
            keyring = root / "pitrac.gpg"

            def write_tool(name: str, body: str) -> None:
                p = fake_bin / name
                p.write_text("#!/usr/bin/env bash\n" + body + "\n", encoding="utf-8", newline="\n")

            write_tool("lsb_release", "echo trixie")
            write_tool("curl", "echo 'FAKE-KEY'")
            write_tool("gpg", 'while [[ $# -gt 0 ]]; do if [[ "$1" == "-o" ]]; then shift; cat > "$1"; exit 0; fi; shift; done; cat >/dev/null')
            write_tool(
                "apt-get",
                "echo 'Hit:1 http://deb.debian.org/debian trixie InRelease'\n"
                "echo 'Get:2 https://pitraclm.github.io/packages trixie InRelease'\n"
                "echo 'Ign:3 https://pitraclm.github.io/packages trixie/main Translation-en'\n"
                "exit 0",
            )

            env = {
                "PITRAC_APT_SOURCES_FILE": _to_shell_path(sources),
                "PITRAC_APT_KEYRING_FILE": _to_shell_path(keyring),
            }
            script = (
                f"chmod +x {_sh_quote(_to_shell_path(fake_bin))}/*\n"
                f"export PATH={_sh_quote(_to_path_entry(fake_bin))}:$PATH\n"
                f"source {_sh_quote(common)}\n"
                "configure_pitrac_apt_repo\n"
            )
            r = _run_bash(script, env=env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertTrue(sources.is_file(), "sources file must remain after successful apt-get update")
            self.assertTrue(keyring.is_file(), "keyring file must remain after successful apt-get update")

            # Failing apt-get update MUST fail and clean up sources/keyring
            write_tool("apt-get", "echo 'E: Failed to fetch'\nexit 100")
            r_fail = _run_bash(script, env=env)
            self.assertNotEqual(r_fail.returncode, 0, "Failing apt-get update must return non-zero")
            self.assertFalse(sources.exists(), "sources file must be cleaned up on apt-get failure")
            self.assertFalse(keyring.exists(), "keyring file must be cleaned up on apt-get failure")

    def test_ensure_operator_token_generates_preserves_and_rejects_symlink(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)
        self.assertIn("ensure_operator_token", BUILD_SH.read_text(encoding="utf-8"))
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            tok_path = root / "etc" / "operator.token"
            cmd = (
                f"source {_sh_quote(hp)}\n"
                f"ensure_operator_token pitrac-web {_sh_quote(_to_shell_path(tok_path))}\n"
            )
            r1 = _run_bash(cmd)
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            self.assertTrue(tok_path.is_file())
            first_tok = tok_path.read_text(encoding="utf-8").strip()
            self.assertGreaterEqual(len(first_tok), 24)
            # Token value must NOT be echoed into installer logs
            self.assertNotIn(first_tok, r1.stdout + r1.stderr)

            # Re-running preserves existing token byte-for-byte
            r2 = _run_bash(cmd)
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            self.assertEqual(tok_path.read_text(encoding="utf-8").strip(), first_tok)

    def test_sw4_hardware_profile_sh_roi_allow_list_and_fail_closed(self) -> None:
        hp = _to_shell_path(HARDWARE_PROFILE_SH)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            profile = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db = root / "pitrac.db"
            base = "HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n"
            env = {
                "PITRAC_PROFILE_PATH": _to_shell_path(profile),
                "PITRAC_V4_MARKER_PATH": _to_shell_path(marker),
                "PITRAC_DB_PATH": _to_shell_path(db),
                "PITRAC_HARDWARE_PROFILE": "",
                "PITRAC_BOARD_VERSION": "",
                "PITRAC_ALLOW_OFFBOARD_REPROVISION": "0",
            }
            read_cmd = (
                f"source {_sh_quote(hp)}\n"
                "resolve_hardware_profile\n"
                'printf "RESULT=%s:%s\\n" "$PITRAC_HARDWARE_PROFILE" "$PITRAC_BOARD_VERSION"\n'
            )

            # Valid ROI combinations (including quoted and leading-zero decimal) succeed
            for h, y0, y1 in [
                ('"900"', "260", "240"),
                ("0900", "0260", "0240"),
                ("1000", "0", "400"),
                ("64", "1336", "2"),
                ("1400", "0", "0"),
            ]:
                with self.subTest(valid=(h, y0, y1)):
                    profile.write_text(
                        base + f"PITRAC_V4_ROI_HEIGHT={h}\nPITRAC_V4_CAM0_ROI_Y={y0}\nPITRAC_V4_CAM1_ROI_Y={y1}\n",
                        encoding="utf-8",
                    )
                    r = _run_bash(read_cmd, env=env)
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertIn("RESULT=board_v4:4", r.stdout)

            # write_hardware_profile preserves valid ROI lines on board_v4 reinstall and strips on legacy reprovision
            profile.write_text(
                base + 'PITRAC_V4_ROI_HEIGHT="0900"\nPITRAC_V4_CAM0_ROI_Y=0260\nPITRAC_V4_CAM1_ROI_Y=240',
                encoding="utf-8",
            )
            r_wr = _run_bash(f"source {_sh_quote(hp)}\nwrite_hardware_profile board_v4 4\n", env=env)
            self.assertEqual(r_wr.returncode, 0, r_wr.stderr)
            rewritten = profile.read_text(encoding="utf-8")
            self.assertIn("PITRAC_V4_ROI_HEIGHT=900\n", rewritten)
            self.assertIn("PITRAC_V4_CAM0_ROI_Y=260\n", rewritten)
            self.assertIn("PITRAC_V4_CAM1_ROI_Y=240\n", rewritten)
            r_leg_wr = _run_bash(
                f"source {_sh_quote(hp)}\nwrite_hardware_profile legacy 3\n",
                env={**env, "PITRAC_ALLOW_OFFBOARD_REPROVISION": "1"},
            )
            self.assertEqual(r_leg_wr.returncode, 0, r_leg_wr.stderr)
            self.assertNotIn("PITRAC_V4_", profile.read_text(encoding="utf-8"))

            # Invalid, duplicate, overflow, or legacy ROI entries must fail closed
            if marker.exists():
                marker.unlink()
            for label, bad_text in (
                ("height_not_mod4", base + "PITRAC_V4_ROI_HEIGHT=902\n"),
                ("height_below_min", base + "PITRAC_V4_ROI_HEIGHT=60\n"),
                ("height_above_max", base + "PITRAC_V4_ROI_HEIGHT=1404\n"),
                ("y_plus_h_exceeds_1400", base + "PITRAC_V4_ROI_HEIGHT=900\nPITRAC_V4_CAM1_ROI_Y=502\n"),
                ("y_without_h_exceeds_1400", base + "PITRAC_V4_CAM0_ROI_Y=200\n"),
                ("odd_roi_y", base + "PITRAC_V4_ROI_HEIGHT=900\nPITRAC_V4_CAM0_ROI_Y=1\n"),
                ("float_val", base + "PITRAC_V4_ROI_HEIGHT=900.0\n"),
                ("empty_val", base + "PITRAC_V4_CAM0_ROI_Y=\n"),
                ("negative_val", base + "PITRAC_V4_CAM1_ROI_Y=-2\n"),
                ("duplicate_same_val", base + "PITRAC_V4_CAM1_ROI_Y=0\nPITRAC_V4_CAM1_ROI_Y=0\n"),
                ("unmatched_quote", base + 'PITRAC_V4_ROI_HEIGHT="900\n'),
                ("embedded_nul", base + "PITRAC_V4_ROI_HEIGHT=9\x0000\n"),
                ("non_ascii", base + "PITRAC_V4_ROI_HEIGHT=\u0669\u0660\u0660\n"),
                ("overflow_digits", base + "PITRAC_V4_ROI_HEIGHT=99999\n"),
                ("uint64_wrap", base + "PITRAC_V4_ROI_HEIGHT=18446744073709552516\n"),
                ("legacy_profile_with_roi", "HARDWARE_PROFILE=legacy\nBOARD_VERSION=3\nPITRAC_V4_ROI_HEIGHT=900\n"),
            ):
                with self.subTest(invalid=label):
                    profile.write_text(bad_text, encoding="utf-8")
                    r_bad = _run_bash(read_cmd, env=env)
                    self.assertNotEqual(r_bad.returncode, 0, f"{label} must fail closed")
                    self.assertIn("FAIL-CLOSED", r_bad.stderr)
                    # A profile can change between early resolution and the reinstall write.
                    before = profile.read_bytes()
                    write = _run_bash(f"source {_sh_quote(hp)}\nwrite_hardware_profile board_v4 4\n", env=env)
                    self.assertNotEqual(write.returncode, 0, f"{label} must not be silently reset")
                    self.assertEqual(profile.read_bytes(), before)
                    self.assertFalse(marker.exists())


if __name__ == "__main__":
    unittest.main()
