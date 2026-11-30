#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
#
# verify-v4-boot.sh -- Boot-verified ExecStartPre gate for Board v4 hardware services
# (pitrac-boardd and pitrac-lm). Inhibits hardware access until the active running
# kernel/pinmux reflects the provisioned Board v4 config.txt and cmdline.txt.

set -euo pipefail

MODE="${1:---all}"
PROFILE_PATH="${PITRAC_PROFILE_PATH:-/etc/pitrac/hardware-profile.conf}"
REBOOT_FLAG="${PITRAC_REBOOT_FLAG_PATH:-/run/pitrac-reboot-required}"
CMDLINE_PATH="${PITRAC_PROC_CMDLINE:-/proc/cmdline}"

if [[ -f "$REBOOT_FLAG" ]]; then
    echo "[ERROR] Board v4 boot verification FAILED: ${REBOOT_FLAG} is present. Reboot required to activate overlays/pinmux." >&2
    exit 1
fi

if [[ ! -f "$PROFILE_PATH" ]]; then
    echo "[ERROR] Board v4 boot verification FAILED: ${PROFILE_PATH} missing." >&2
    exit 1
fi

if ! grep -qx 'HARDWARE_PROFILE=board_v4' "$PROFILE_PATH"; then
    echo "[ERROR] Board v4 boot verification FAILED: ${PROFILE_PATH} does not specify HARDWARE_PROFILE=board_v4." >&2
    exit 1
fi

if [[ "$MODE" == "--boardd" || "$MODE" == "--all" ]]; then
    if [[ -r "$CMDLINE_PATH" ]] && grep -Eq '(^|[[:space:]])console=(serial0|ttyAMA0),' "$CMDLINE_PATH"; then
        echo "[ERROR] Board v4 boot verification FAILED: serial console active on UART0 in ${CMDLINE_PATH}." >&2
        exit 1
    fi
    if [[ ! -c "${PITRAC_UART_DEV:-/dev/ttyAMA0}" ]]; then
        echo "[ERROR] Board v4 boot verification FAILED: ${PITRAC_UART_DEV:-/dev/ttyAMA0} not present (dtparam=uart0=on active?)." >&2
        exit 1
    fi
    if command -v gpioinfo >/dev/null 2>&1; then
        gpio_dump=$(gpioinfo 2>/dev/null || true)
        if ! grep -qiE '(gpio26|line[[:space:]]+26:).*shutdown' <<<"$gpio_dump"; then
            echo "[ERROR] Board v4 boot verification FAILED: BCM26 is not owned by gpio-shutdown overlay." >&2
            exit 1
        fi
        # BCM24/25 are direct RP2354 SWDIO/SWCLK — must remain unclaimed on seated Pi.
        if grep -E '"GPIO(24|25)"|line[[:space:]]+(24|25):.*"GPIO(24|25)"' <<<"$gpio_dump" | grep -qiE 'used|consumer='; then
            echo "[ERROR] Board v4 boot verification FAILED: BCM24/25 (MCU SWD) is claimed by a consumer." >&2
            exit 1
        fi
    fi
fi

if [[ "$MODE" == "--lm" || "$MODE" == "--all" ]]; then
    if [[ ! -S "${PITRAC_BOARDD_SOCK:-/run/pitrac-boardd/board.sock}" ]]; then
        echo "[ERROR] Board v4 boot verification FAILED: pitrac-boardd socket missing." >&2
        exit 1
    fi
    if command -v media-ctl >/dev/null 2>&1; then
        found=0
        for m in /dev/media*; do
            [[ -e "$m" ]] || continue
            if media-ctl -d "$m" -p 2>/dev/null | grep -qi 'mira220'; then
                found=$((found + 1))
            fi
        done
        if [[ "$found" -lt 1 ]]; then
            echo "[ERROR] Board v4 boot verification FAILED: no active mira220 media entities found." >&2
            exit 1
        fi
    fi
fi

exit 0
