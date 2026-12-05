#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
#
# hardware-profile.sh -- Authoritative M0 hardware profile resolver, legacy-to-v4
# migration helpers, and boot-state verification for PiTrac installers.
#
# CRITICAL INVARIANT (Rev 3.1 §2.1):
# This library MUST be sourced and resolve_hardware_profile() MUST succeed BEFORE
# any installer side effect runs (pin_libcamera_workaround, apt installs,
# configure_libcamera, GPIO25 unexport, usermod/sudoers, service restarts, or
# configure-cameras.sh).

set -euo pipefail

PITRAC_PROFILE_PATH="${PITRAC_PROFILE_PATH:-/etc/pitrac/hardware-profile.conf}"
PITRAC_V4_MARKER_PATH="${PITRAC_V4_MARKER_PATH:-/etc/pitrac/v4-provisioned}"
PITRAC_REBOOT_FLAG_PATH="${PITRAC_REBOOT_FLAG_PATH:-/run/pitrac-reboot-required}"
PITRAC_DB_PATH_DEFAULT="${PITRAC_DB_PATH_DEFAULT:-/var/lib/pitrac/pitrac.db}"

_hp_log_info()  { echo "[INFO] $*"; }
_hp_log_warn()  { echo "[WARN] $*" >&2; }
_hp_log_error() { echo "[ERROR] $*" >&2; }

# Inspect an existing SQLite DB (if present and sqlite3/python3 available) to see
# if kConnectionBoardVersion == 4 was previously recorded.
db_records_board_v4() {
    local db_path="${1:-$PITRAC_DB_PATH_DEFAULT}"
    [[ -f "$db_path" ]] || return 1
    if command -v python3 >/dev/null 2>&1; then
        python3 - "$db_path" <<'PY' >/dev/null 2>&1
import json, sqlite3, sys
conn = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
try:
    cur = conn.execute(
        "SELECT value FROM settings WHERE key IN ('gs_config.strobing.kConnectionBoardVersion', 'gs_config.modes.kConnectionBoardVersion', 'kConnectionBoardVersion')"
    )
    for (raw,) in cur.fetchall():
        try:
            val = json.loads(raw)
        except Exception:
            val = raw
        if str(val).strip() == "4":
            sys.exit(0)
finally:
    conn.close()
sys.exit(1)
PY
        return $?
    fi
    return 1
}

# Parse /etc/pitrac/hardware-profile.conf strictly without executing shell code.
# Echoes "legacy" or "board_v4" on stdout, or returns 2 if missing, 3 if corrupt.
read_profile_file_strict() {
    local profile_path="${1:-$PITRAC_PROFILE_PATH}"
    [[ -f "$profile_path" ]] || return 2

    local profile="" board_ver="" line key val
    while IFS= read -r line || [[ -n "$line" ]]; do
        line="${line%$'\r'}"
        [[ -z "$line" || "$line" =~ ^[[:space:]]*# ]] && continue
        if [[ ! "$line" =~ ^([A-Z0-9_]+)=(.*)$ ]]; then
            _hp_log_error "Malformed line in ${profile_path}: ${line}"
            return 3
        fi
        key="${BASH_REMATCH[1]}"
        val="${BASH_REMATCH[2]}"
        val="${val%\"}"
        val="${val#\"}"
        case "$key" in
            HARDWARE_PROFILE) profile="$val" ;;
            BOARD_VERSION)    board_ver="$val" ;;
            PROVISIONED_AT|PROVISIONED_BY|V2_POWER_CONTRACT) ;;
            *)
                _hp_log_error "Unknown key '${key}' in ${profile_path}"
                return 3
                ;;
        esac
    done < "$profile_path"

    if [[ "$profile" == "board_v4" && ( -z "$board_ver" || "$board_ver" == "4" ) ]]; then
        echo "board_v4"
        return 0
    elif [[ "$profile" == "legacy" && ( -z "$board_ver" || "$board_ver" =~ ^[123]$ ) ]]; then
        echo "legacy"
        return 0
    fi

    _hp_log_error "Invalid or inconsistent profile in ${profile_path}: HARDWARE_PROFILE='${profile}' BOARD_VERSION='${board_ver}'"
    return 3
}

# Resolve PITRAC_HARDWARE_PROFILE with fail-closed semantics.
# Sets and exports PITRAC_HARDWARE_PROFILE ("board_v4" or "legacy") and
# PITRAC_BOARD_VERSION ("4" or existing legacy default).
resolve_hardware_profile() {
    local requested="${1:-${PITRAC_HARDWARE_PROFILE:-}}"
    local profile_path="${PITRAC_PROFILE_PATH}"
    local db_path="${PITRAC_DB_PATH:-$PITRAC_DB_PATH_DEFAULT}"
    local existing="" rc=0

    if existing=$(read_profile_file_strict "$profile_path"); then
        rc=0
    else
        rc=$?
    fi

    if [[ $rc -eq 3 ]]; then
        _hp_log_error "FAIL-CLOSED: ${profile_path} is corrupt. Fix or reprovision off-board before continuing."
        return 1
    fi

    local has_v4_evidence=0
    if [[ -f "$PITRAC_V4_MARKER_PATH" ]] || db_records_board_v4 "$db_path"; then
        has_v4_evidence=1
    fi

    if [[ $rc -eq 2 && $has_v4_evidence -eq 1 && "$requested" != "board_v4" ]]; then
        _hp_log_error "FAIL-CLOSED: ${profile_path} is missing on a host with Board v4 marker or SQLite kConnectionBoardVersion=4."
        _hp_log_error "Refusing silent fallback to legacy. Pass --profile=board_v4 (or PITRAC_HARDWARE_PROFILE=board_v4) to repair."
        return 1
    fi

    if [[ -n "$requested" ]]; then
        case "$requested" in
            board_v4|v4|4) requested="board_v4" ;;
            legacy|v1|v2|v3) requested="legacy" ;;
            *)
                _hp_log_error "Unknown requested hardware profile: '${requested}' (expected 'board_v4' or 'legacy')"
                return 1
                ;;
        esac
    fi

    if [[ "$existing" == "board_v4" && "$requested" == "legacy" ]]; then
        if [[ "${PITRAC_ALLOW_OFFBOARD_REPROVISION:-0}" != "1" ]]; then
            _hp_log_error "FAIL-CLOSED: Refusing to revert a provisioned board_v4 host to legacy."
            _hp_log_error "Board v4 -> legacy reversion is only permitted off-board with PITRAC_ALLOW_OFFBOARD_REPROVISION=1."
            return 1
        fi
    fi

    if [[ -n "$requested" ]]; then
        PITRAC_HARDWARE_PROFILE="$requested"
    elif [[ -n "$existing" ]]; then
        PITRAC_HARDWARE_PROFILE="$existing"
    else
        PITRAC_HARDWARE_PROFILE="legacy"
    fi

    if [[ "$PITRAC_HARDWARE_PROFILE" == "board_v4" ]]; then
        PITRAC_BOARD_VERSION="4"
    else
        PITRAC_BOARD_VERSION="${PITRAC_BOARD_VERSION:-3}"
    fi

    export PITRAC_HARDWARE_PROFILE PITRAC_BOARD_VERSION
    _hp_log_info "Resolved hardware profile: ${PITRAC_HARDWARE_PROFILE} (board version ${PITRAC_BOARD_VERSION})"
    return 0
}

write_hardware_profile() {
    local profile="${1:-$PITRAC_HARDWARE_PROFILE}"
    local board_ver="${2:-$PITRAC_BOARD_VERSION}"
    local profile_path="${PITRAC_PROFILE_PATH}"
    local dir
    dir="$(dirname "$profile_path")"
    mkdir -p "$dir"
    local tmp
    tmp=$(mktemp "${dir}/.hardware-profile.XXXXXX")
    cat > "$tmp" <<EOF
# Managed by PiTrac installer — root-owned, do not hand-edit on a seated Board v4 Pi
HARDWARE_PROFILE=${profile}
BOARD_VERSION=${board_ver}
PROVISIONED_AT=$(date -Iseconds 2>/dev/null || date -u +%Y-%m-%dT%H:%M:%SZ)
V2_POWER_CONTRACT=$( [[ "$profile" == "board_v4" ]] && echo "1" || echo "0" )
EOF
    chmod 644 "$tmp"
    chown root:root "$tmp" 2>/dev/null || true
    mv -f "$tmp" "$profile_path"
    if [[ "$profile" == "board_v4" ]]; then
        touch "$PITRAC_V4_MARKER_PATH"
        chmod 644 "$PITRAC_V4_MARKER_PATH"
    fi
}

# Remove Arducam/legacy libcamera apt holds when migrating legacy -> board_v4.
unpin_arducam_libcamera() {
    command -v apt-mark >/dev/null 2>&1 || return 0
    local held
    held=$(apt-mark showhold 2>/dev/null || true)
    local pkgs=(libcamera0.7 libcamera-dev libcamera-ipa libcamera-tools libcamera-v4l2
                librpicam-app1 rpicam-apps-core rpicam-apps-encoder rpicam-apps-opencv-postprocess
                rpicam-apps-preview rpicam-apps rpicam-apps-lite)
    local to_unhold=() pkg
    for pkg in "${pkgs[@]}"; do
        if grep -qx "$pkg" <<<"$held"; then
            to_unhold+=("$pkg")
        fi
    done
    if [[ ${#to_unhold[@]} -gt 0 ]]; then
        _hp_log_info "Removing legacy libcamera/rpicam apt holds for board_v4 migration: ${to_unhold[*]}"
        apt-mark unhold "${to_unhold[@]}" >/dev/null || true
    fi
}

# Strip console=serial0,* and console=ttyAMA0,* from cmdline.txt and disable serial-getty.
strip_serial_console_cmdline() {
    local cmdline_path="${1:-/boot/firmware/cmdline.txt}"
    if [[ -f "$cmdline_path" ]]; then
        local orig updated
        orig=$(cat "$cmdline_path")
        updated=$(sed -E 's/(^|[[:space:]])console=(serial0|ttyAMA0),[^[:space:]]+//g; s/^[[:space:]]+//; s/[[:space:]]+$//; s/[[:space:]]+/ /g' <<<"$orig")
        if [[ "$orig" != "$updated" ]]; then
            cp "$cmdline_path" "${cmdline_path}.pitrac.bak"
            printf '%s\n' "$updated" > "$cmdline_path"
            touch "$PITRAC_REBOOT_FLAG_PATH" /run/reboot-required 2>/dev/null || true
            _hp_log_info "Stripped serial console arguments from ${cmdline_path} (reboot required)"
        fi
    fi
    if command -v systemctl >/dev/null 2>&1; then
        systemctl stop serial-getty@ttyAMA0.service 2>/dev/null || true
        systemctl disable serial-getty@ttyAMA0.service 2>/dev/null || true
        systemctl mask serial-getty@ttyAMA0.service 2>/dev/null || true
    fi
}

# Write clean Board v4 config.txt (stripping legacy spi1-2cs, dtparam=spi=on, imx296, arducam-pivariety).
configure_board_v4_boot_config() {
    local config_path="${1:-/boot/firmware/config.txt}"
    local block_start="# PiTrac Camera Configuration"
    local block_end="# End PiTrac Camera Configuration"

    if [[ ! -f "$config_path" ]]; then
        _hp_log_error "config.txt not found at ${config_path}"
        return 1
    fi

    # If config.txt already satisfies every Board v4 invariant with zero legacy
    # SPI/IMX296/Arducam overlays, preserve it untouched (avoiding spurious reboot!).
    if grep -q '^camera_auto_detect=0' "$config_path" \
        && grep -q '^dtparam=uart0=on' "$config_path" \
        && grep -q '^dtoverlay=gpio-shutdown,gpio_pin=26' "$config_path" \
        && grep -q '^dtoverlay=mira220-nir$' "$config_path" \
        && grep -q '^dtoverlay=mira220-nir,cam0' "$config_path" \
        && ! grep -Eq '^(dtoverlay=spi1-2cs|dtparam=spi=on|dtoverlay=imx296|dtoverlay=arducam-pivariety)' "$config_path"; then
        _hp_log_info "${config_path} already satisfies Board v4 overlays with no legacy SPI/IMX296 lines — preserving untouched"
        return 0
    fi

    if grep -q "^${block_start}" "$config_path" && ! grep -q "^${block_end}" "$config_path"; then
        _hp_log_error "${config_path} has start marker without end marker — refusing to edit"
        return 1
    fi

    local stripped merged
    stripped=$(mktemp)
    merged=$(mktemp)
    awk -v start="^${block_start}" -v end="^${block_end}" '
        $0 ~ start { in_block = 1 }
        in_block { if ($0 ~ end) { in_block = 0; drop_blank = 1 } next }
        drop_blank && $0 == "" { drop_blank = 0; next }
        { drop_blank = 0; print }
    ' "$config_path" | sed -E \
        -e '/# Added by PiTrac installer/d' \
        -e '/^dtoverlay=spi1-2cs/d' \
        -e '/^dtparam=spi=on/d' \
        -e '/^dtoverlay=imx296/d' \
        -e '/^dtoverlay=arducam-pivariety/d' \
        -e '/^dtoverlay=mira220-nir/d' \
        -e '/^dtoverlay=nospi10/d' \
        -e '/^dtoverlay=gpio-shutdown,gpio_pin=26/d' \
        -e '/^dtparam=uart0=on/d' \
        -e 's/^camera_auto_detect=.*/camera_auto_detect=0/' > "$stripped"

    local v4_block="${block_start} - Board v4 (PiTrac V2)
# DO NOT MODIFY - Managed automatically by PiTrac Board v4 installer
camera_auto_detect=0
force_turbo=1
arm_boost=1

# RP2354B serial link (Pi BCM14/15 -> /dev/ttyAMA0) and active-low shutdown (Pi BCM26)
dtparam=uart0=on
dtoverlay=gpio-shutdown,gpio_pin=26,active_low=1,gpio_pull=up

# Dual ams OSRAM Mira220 NIR sensors (V4L2/CFE direct path; NO spi1-2cs, NO imx296)
# Note: mira220-nir defaults to CAM/DISP1; `,cam0` adds CAM/DISP0; nospi10 frees SPI10 pins.
[all]
dtoverlay=mira220-nir
dtoverlay=mira220-nir,cam0
dtoverlay=nospi10

${block_end}"

    cat "$stripped" > "$merged"
    printf '\n%s\n' "$v4_block" >> "$merged"
    rm -f "$stripped"

    if cmp -s "$merged" "$config_path"; then
        rm -f "$merged"
        _hp_log_info "${config_path} already matches Board v4 profile"
        return 0
    fi

    local backup_dir
    backup_dir="$(dirname "$config_path")/.pitrac_backups"
    mkdir -p "$backup_dir"
    cp "$config_path" "${backup_dir}/config.txt.$(date +%Y%m%d_%H%M%S)"
    cp "$merged" "$config_path"
    rm -f "$merged"
    touch "$PITRAC_REBOOT_FLAG_PATH" /run/reboot-required 2>/dev/null || true
    _hp_log_info "Updated ${config_path} for Board v4 (reboot required before starting hardware services)"
}

# Create least-privilege Board v4 Linux service identities (Rev 3.1 §3).
provision_board_v4_identities() {
    getent group pitrac-board-ipc >/dev/null 2>&1 || groupadd --system pitrac-board-ipc
    getent group pitrac-cam-lock >/dev/null 2>&1  || groupadd --system pitrac-cam-lock
    getent group pitrac-board >/dev/null 2>&1     || groupadd --system pitrac-board
    getent group pitrac-cam >/dev/null 2>&1       || groupadd --system pitrac-cam
    getent group pitrac-web >/dev/null 2>&1       || groupadd --system pitrac-web

    id -u pitrac-board >/dev/null 2>&1 || useradd --system --no-create-home --shell /usr/sbin/nologin --gid pitrac-board pitrac-board
    id -u pitrac-cam >/dev/null 2>&1   || useradd --system --no-create-home --shell /usr/sbin/nologin --gid pitrac-cam pitrac-cam
    id -u pitrac-web >/dev/null 2>&1   || useradd --system --no-create-home --shell /usr/sbin/nologin --gid pitrac-web pitrac-web

    # Exact group assignments (NO cross-privilege bleed, NO spi, NO sudo):
    # pitrac-cam-lock grants pitrac-board ONLY read/traverse access to /run/pitrac-camera
    # for read-only flock camera-release verification during OTA handoff.
    usermod -G dialout,gpio,pitrac-board-ipc,pitrac-cam-lock pitrac-board
    usermod -G video,i2c,pitrac-board-ipc,pitrac-web,pitrac-cam-lock pitrac-cam
    usermod -G pitrac-board-ipc pitrac-web

    install -d -m 0750 -o pitrac-board -g pitrac-board-ipc /run/pitrac-boardd /var/lib/pitrac-boardd
    install -d -m 2750 -o pitrac-cam   -g pitrac-cam-lock  /run/pitrac-camera
    chown pitrac-cam:pitrac-cam-lock /run/pitrac-camera
    chmod 2750 /run/pitrac-camera
    # tmpfiles creates/normalizes the lock inode; never replace an active flock.
    install -d -m 0750 -o pitrac-cam   -g pitrac-web       /run/pitrac-camd
    install -d -m 0755 -o pitrac-web   -g pitrac-web       /var/lib/pitrac /var/log/pitrac
    install -d -m 0750 -o pitrac-cam   -g pitrac-cam       /var/log/pitrac/lm
    install -d -m 0775 -o pitrac-cam   -g pitrac-web       /var/lib/pitrac/shots /var/lib/pitrac/images
}
