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
BOARDD_SOCK="${PITRAC_BOARDD_SOCK:-${PITRAC_BOARDD_SOCKET:-/run/pitrac-boardd/board.sock}}"

_boardd_socket_accepting() {
    local sock="$1"
    [[ -S "$sock" ]] || return 1
    if command -v python3 >/dev/null 2>&1; then
        python3 - "$sock" <<'PY' >/dev/null 2>&1
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(0.5)
try:
    s.connect(sys.argv[1])
finally:
    s.close()
PY
        return $?
    fi
    return 1
}

_wait_for_boardd_socket() {
    local sock="$1"
    local timeout_sec="$2"
    local require_connect="${3:-0}"
    local checks=$(( timeout_sec * 10 ))
    local i=0

    while true; do
        if [[ -S "$sock" ]]; then
            if [[ "$require_connect" -eq 0 ]] || _boardd_socket_accepting "$sock"; then
                return 0
            fi
        fi
        if [[ -n "${MAINPID:-}" ]] && ! kill -0 "$MAINPID" 2>/dev/null; then
            echo "[ERROR] Board v4 readiness wait FAILED: pitrac-boardd main process (${MAINPID}) exited before socket became ready." >&2
            return 1
        fi
        if [[ $i -ge $checks ]]; then
            return 1
        fi
        sleep 0.1
        i=$((i + 1))
    done
}

# ExecStartPost readiness barrier for pitrac-boardd.service so units ordered
# After=pitrac-boardd.service (pitrac-camd, pitrac-lm, pitrac-web) never race
# against socket bind/listen on cold boot.
if [[ "$MODE" == "--wait-boardd" ]]; then
    ready_timeout="${PITRAC_BOARDD_READY_TIMEOUT_SEC:-15}"
    if ! _wait_for_boardd_socket "$BOARDD_SOCK" "$ready_timeout" 1; then
        echo "[ERROR] Board v4 boot verification FAILED: pitrac-boardd socket ${BOARDD_SOCK} not ready within ${ready_timeout}s." >&2
        exit 1
    fi
    exit 0
fi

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
    if [[ -r "$CMDLINE_PATH" ]] && grep -Eq '(^|[[:space:]])console=(serial0|ttyAMA0)(,[^[:space:]]*)?($|[[:space:]])' "$CMDLINE_PATH"; then
        echo "[ERROR] Board v4 boot verification FAILED: serial console active on UART0 in ${CMDLINE_PATH}." >&2
        exit 1
    fi
    if [[ ! -c "${PITRAC_UART_DEV:-/dev/ttyAMA0}" ]]; then
        echo "[ERROR] Board v4 boot verification FAILED: ${PITRAC_UART_DEV:-/dev/ttyAMA0} not present (dtparam=uart0=on active?)." >&2
        exit 1
    fi
    if ! gpio_dump=$(gpioinfo); then
        echo "[ERROR] Board v4 boot verification FAILED: cannot read complete GPIO ownership." >&2
        exit 1
    fi
    if ! grep -qiE '"GPIO26".*shutdown' <<<"$gpio_dump"; then
        echo "[ERROR] Board v4 boot verification FAILED: BCM26 is not owned by gpio-shutdown overlay." >&2
        exit 1
    fi
    # BCM24/25 are direct RP2354 SWDIO/SWCLK. Both lines must be visible.
    for pin in 24 25; do
        if ! swd_line=$(grep -E "\"GPIO${pin}\"" <<<"$gpio_dump"); then
            echo "[ERROR] Board v4 boot verification FAILED: BCM24/25 ownership unavailable (GPIO${pin})." >&2
            exit 1
        fi
        if grep -qiE '(^|[^[:alnum:]_])(used([^[:alnum:]_]|$)|consumer=)' <<<"$swd_line"; then
            echo "[ERROR] Board v4 boot verification FAILED: BCM24/25 (MCU SWD) is claimed by a consumer." >&2
            exit 1
        fi
    done
fi

if [[ "$MODE" == "--lm" || "$MODE" == "--all" ]]; then
    lm_wait_sec="${PITRAC_BOARDD_WAIT_SEC:-5}"
    if ! _wait_for_boardd_socket "$BOARDD_SOCK" "$lm_wait_sec" 1; then
        echo "[ERROR] Board v4 boot verification FAILED: pitrac-boardd socket is not accepting connections (${BOARDD_SOCK})." >&2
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
