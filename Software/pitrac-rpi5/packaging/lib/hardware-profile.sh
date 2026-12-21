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

# Inspect an existing SQLite DB (if present) and strictly return its single
# declared board version ("1", "2", "3", or "4").
# Return codes:
#   0 = valid single version echoed on stdout
#   2 = DB missing or no board version setting recorded
#   3 = DB unreadable/corrupt or contains invalid/contradictory board version aliases
db_board_version_strict() {
    local db_path="${1:-$PITRAC_DB_PATH_DEFAULT}"
    [[ -f "$db_path" ]] || return 2
    if command -v python3 >/dev/null 2>&1; then
        local out="" rc=0
        out=$(python3 - "$db_path" <<'PY'
import json, sqlite3, sys
from urllib.parse import quote

db_path = sys.argv[1]
uri = "file:" + quote(db_path, safe="/:") + "?mode=ro"
try:
    conn = sqlite3.connect(uri, uri=True)
except sqlite3.Error as exc:
    sys.stderr.write(f"[ERROR] Failed to open SQLite DB {db_path}: {exc}\n")
    sys.exit(3)

try:
    try:
        cur = conn.execute(
            "SELECT key, value FROM settings WHERE key IN ("
            "'gs_config.strobing.kConnectionBoardVersion', "
            "'gs_config.modes.kConnectionBoardVersion', "
            "'gs_config.board_v4.board_version', "
            "'kConnectionBoardVersion')"
        )
        rows = cur.fetchall()
    except sqlite3.OperationalError as exc:
        if "no such table" in str(exc).lower():
            sys.exit(2)
        sys.stderr.write(f"[ERROR] Failed querying settings in {db_path}: {exc}\n")
        sys.exit(3)
    except sqlite3.Error as exc:
        sys.stderr.write(f"[ERROR] Corrupt SQLite DB {db_path}: {exc}\n")
        sys.exit(3)

    observed = {}
    for key, raw in rows:
        try:
            val = json.loads(raw)
        except Exception:
            val = raw
        if val is None or str(val).strip() == "":
            continue
        if isinstance(val, bool):
            sys.stderr.write(f"[ERROR] Invalid boolean {key}={val!r} in {db_path}\n")
            sys.exit(3)
        s = str(val).strip()
        if s not in ("1", "2", "3", "4"):
            sys.stderr.write(f"[ERROR] Unsupported board version {key}={s!r} in {db_path}\n")
            sys.exit(3)
        observed[key] = s

    if not observed:
        sys.exit(2)
    unique = set(observed.values())
    if len(unique) > 1:
        sys.stderr.write(f"[ERROR] Contradictory board versions in {db_path}: {observed}\n")
        sys.exit(3)
    print(next(iter(unique)))
    sys.exit(0)
finally:
    conn.close()
PY
        ) || rc=$?
        out="${out%$'\r'}"
        if [[ $rc -eq 0 ]]; then
            printf '%s\n' "$out"
        fi
        return $rc
    fi
    _hp_log_error "FAIL-CLOSED: ${db_path} exists but python3 is unavailable to verify board version."
    return 3
}

# Inspect an existing SQLite DB (if present and python3 available) to see
# if kConnectionBoardVersion == 4 was previously recorded.
db_records_board_v4() {
    local db_path="${1:-$PITRAC_DB_PATH_DEFAULT}"
    local ver=""
    ver=$(db_board_version_strict "$db_path" 2>/dev/null) || return 1
    [[ "$ver" == "4" ]]
}

# Parse /etc/pitrac/hardware-profile.conf strictly without executing shell code.
# Echoes "<profile> <board_ver>" on stdout (board_ver may be empty for legacy).
# With second argument "roi", emit only validated, normalized ROI assignments.
# Returns 2 if missing, 3 if corrupt/contradictory.
_read_profile_file_details() {
    local profile_path="${1:-$PITRAC_PROFILE_PATH}"
    [[ -f "$profile_path" ]] || return 2

    # Line-oriented Bash read silently drops NULs (e.g. 9<NUL>00 becomes 900).
    # Read one snapshot up to NUL; only EOF is expected in this text file.
    local contents="" roi_lines=""
    if IFS= read -r -d '' contents < "$profile_path"; then
        _hp_log_error "Unexpected NUL in ${profile_path}"
        return 3
    fi
    local profile="" board_ver="" line key val raw_val
    local has_roi=0 roi_h="" cam0_roi_y="" cam1_roi_y=""
    declare -A seen=()
    while IFS= read -r line || [[ -n "$line" ]]; do
        line="${line%$'\r'}"
        [[ -z "$line" || "$line" =~ ^[[:space:]]*# ]] && continue
        if [[ ! "$line" =~ ^([A-Z0-9_]+)=(.*)$ ]]; then
            _hp_log_error "Malformed line in ${profile_path}: ${line}"
            return 3
        fi
        key="${BASH_REMATCH[1]}"
        raw_val="${BASH_REMATCH[2]}"
        case "$key" in
            PITRAC_V4_ROI_HEIGHT|PITRAC_V4_CAM0_ROI_Y|PITRAC_V4_CAM1_ROI_Y)
                if [[ -n "${seen[$key]+x}" ]]; then
                    _hp_log_error "Duplicate key '${key}' in ${profile_path}"
                    return 3
                fi
                val="$raw_val"
                val="${val#"${val%%[![:space:]]*}"}"
                val="${val%"${val##*[![:space:]]}"}"
                if [[ ${#val} -ge 2 && "${val:0:1}" == '"' && "${val: -1}" == '"' ]]; then
                    val="${val:1:${#val}-2}"
                    val="${val#"${val%%[![:space:]]*}"}"
                    val="${val%"${val##*[![:space:]]}"}"
                fi
                if [[ ! "$val" =~ ^[0123456789]+$ ]]; then
                    _hp_log_error "Invalid ${key}='${raw_val}' in ${profile_path}"
                    return 3
                fi
                val="${val#"${val%%[!0]*}"}"
                val="${val:-0}"
                if [[ ${#val} -gt 4 ]]; then
                    _hp_log_error "Out-of-range ${key}='${raw_val}' in ${profile_path}"
                    return 3
                fi
                seen[$key]="$val"
                roi_lines+="${key}=${val}"$'\n'
                has_roi=1
                case "$key" in
                    PITRAC_V4_ROI_HEIGHT) roi_h="$val" ;;
                    PITRAC_V4_CAM0_ROI_Y) cam0_roi_y="$val" ;;
                    PITRAC_V4_CAM1_ROI_Y) cam1_roi_y="$val" ;;
                esac
                continue
                ;;
            HARDWARE_PROFILE|BOARD_VERSION|PROVISIONED_AT|PROVISIONED_BY|V2_POWER_CONTRACT)
                val="${raw_val%\"}"
                val="${val#\"}"
                ;;
            *)
                _hp_log_error "Unknown key '${key}' in ${profile_path}"
                return 3
                ;;
        esac
        if [[ -n "${seen[$key]+x}" && "${seen[$key]}" != "$val" ]]; then
            _hp_log_error "Conflicting duplicate key '${key}' in ${profile_path}"
            return 3
        fi
        seen[$key]="$val"
        case "$key" in
            HARDWARE_PROFILE) profile="$val" ;;
            BOARD_VERSION)    board_ver="$val" ;;
        esac
    done <<< "$contents"

    if [[ $has_roi -eq 1 ]]; then
        if [[ "$profile" != "board_v4" ]]; then
            _hp_log_error "Board v4 ROI keys are invalid in profile '${profile}' (${profile_path})"
            return 3
        fi
        local h_num=$(( 10#${roi_h:-1400} ))
        local y0_num=$(( 10#${cam0_roi_y:-0} ))
        local y1_num=$(( 10#${cam1_roi_y:-0} ))
        if (( h_num < 64 || h_num > 1400 || (h_num % 4) != 0 )); then
            _hp_log_error "Invalid PITRAC_V4_ROI_HEIGHT=${h_num} in ${profile_path}"
            return 3
        fi
        if (( (y0_num % 2) != 0 || (y0_num + h_num) > 1400 )); then
            _hp_log_error "Invalid PITRAC_V4_CAM0_ROI_Y=${y0_num} for height ${h_num} in ${profile_path}"
            return 3
        fi
        if (( (y1_num % 2) != 0 || (y1_num + h_num) > 1400 )); then
            _hp_log_error "Invalid PITRAC_V4_CAM1_ROI_Y=${y1_num} for height ${h_num} in ${profile_path}"
            return 3
        fi
    fi

    if [[ "$profile" == "board_v4" && ( -z "$board_ver" || "$board_ver" == "4" ) ]]; then
        board_ver=4
    elif [[ "$profile" == "legacy" && ( -z "$board_ver" || "$board_ver" =~ ^[123]$ ) ]]; then
        : # Legacy profiles can omit the board version.
    else
        _hp_log_error "Invalid or inconsistent profile in ${profile_path}: HARDWARE_PROFILE='${profile}' BOARD_VERSION='${board_ver}'"
        return 3
    fi

    if [[ "${2:-}" == "roi" ]]; then
        printf '%s' "$roi_lines"
    else
        printf '%s %s\n' "$profile" "$board_ver"
    fi
}

# Parse /etc/pitrac/hardware-profile.conf strictly without executing shell code.
# Echoes "legacy" or "board_v4" on stdout, or returns 2 if missing, 3 if corrupt.
read_profile_file_strict() {
    local details="" rc=0
    if details=$(_read_profile_file_details "${1:-$PITRAC_PROFILE_PATH}"); then
        printf '%s\n' "${details%% *}"
        return 0
    else
        rc=$?
        return $rc
    fi
}

# Return the configured User= of pitrac-web.service if installed, else empty.
_web_service_user() {
    local service_user=""
    if command -v systemctl >/dev/null 2>&1; then
        service_user=$(systemctl show --property=User --value pitrac-web.service 2>/dev/null) || service_user=""
        service_user="${service_user%$'\r'}"
    fi
    printf '%s\n' "$service_user"
}

# The installed legacy unit may belong to a different user than an upgrading sudoer.
_legacy_user_home() {
    local account="${SUDO_USER:-}" service_user=""
    service_user=$(_web_service_user)
    [[ -z "$service_user" || "$service_user" == pitrac-web ]] || account="$service_user"
    if [[ -n "$account" ]]; then
        getent passwd "$account" | cut -d: -f6
    else
        printf '%s\n' "${HOME:?No legacy user home available}"
    fi
}

# Resolve PITRAC_HARDWARE_PROFILE with fail-closed semantics.
# Sets and exports PITRAC_HARDWARE_PROFILE ("board_v4" or "legacy") and
# PITRAC_BOARD_VERSION ("4" or declared/preserved legacy version "1"/"2"/"3").
resolve_hardware_profile() {
    local requested_raw="${1:-${PITRAC_HARDWARE_PROFILE:-}}"
    local requested="" requested_ver=""
    local profile_path="${PITRAC_PROFILE_PATH}"
    local db_path="${PITRAC_DB_PATH:-$PITRAC_DB_PATH_DEFAULT}"
    local existing_details="" existing="" existing_ver="" rc=0
    local db_ver="" db_rc=0

    if [[ -n "$requested_raw" ]]; then
        case "$requested_raw" in
            board_v4|v4|4) requested="board_v4"; requested_ver="4" ;;
            legacy)        requested="legacy";   requested_ver="" ;;
            v1|1)          requested="legacy";   requested_ver="1" ;;
            v2|2)          requested="legacy";   requested_ver="2" ;;
            v3|3)          requested="legacy";   requested_ver="3" ;;
            *)
                _hp_log_error "Unknown requested hardware profile: '${requested_raw}' (expected 'board_v4' or 'legacy')"
                return 1
                ;;
        esac
    fi

    if existing_details=$(_read_profile_file_details "$profile_path"); then
        rc=0
        existing="${existing_details%% *}"
        existing_ver="${existing_details#* }"
        [[ "$existing_ver" == "$existing" ]] && existing_ver=""
    else
        rc=$?
    fi

    if [[ $rc -eq 3 ]]; then
        _hp_log_error "FAIL-CLOSED: ${profile_path} is corrupt. Fix or reprovision off-board before continuing."
        return 1
    fi

    local marker_exists=0
    if [[ -f "$PITRAC_V4_MARKER_PATH" ]]; then
        marker_exists=1
    fi

    if [[ -n "${PITRAC_DB_PATH:-}" ]]; then
        if db_ver=$(db_board_version_strict "$db_path"); then
            db_rc=0
        else
            db_rc=$?
            db_ver=""
        fi
        if [[ $db_rc -ne 0 && $db_rc -ne 2 ]]; then
            _hp_log_error "FAIL-CLOSED: ${db_path} has corrupt or contradictory kConnectionBoardVersion evidence."
            return 1
        fi
    else
        local central_db="$PITRAC_DB_PATH_DEFAULT"
        local central_ver="" central_rc=0
        if central_ver=$(db_board_version_strict "$central_db"); then
            central_rc=0
        else
            central_rc=$?
            central_ver=""
        fi
        if [[ $central_rc -ne 0 && $central_rc -ne 2 ]]; then
            _hp_log_error "FAIL-CLOSED: ${central_db} has corrupt or contradictory kConnectionBoardVersion evidence."
            return 1
        fi

        local web_user="" web_mode="unknown"
        web_user=$(_web_service_user)
        if [[ "$web_user" == "pitrac-web" ]]; then
            web_mode="v4"
        elif [[ -n "$web_user" ]]; then
            web_mode="legacy"
        fi

        # After a completed v4 migration, the user's ~/.pitrac/pitrac.db is
        # deliberately retained as an inactive historical copy. In all other cases
        # (including when an unrelated/empty central DB exists alongside an active
        # legacy install), inspect the legacy user DB as live evidence.
        local legacy_db_inactive=0
        if [[ "$central_ver" == "4" && "$web_mode" != "legacy" && "$existing" != "legacy" \
              && ( "$existing" == "board_v4" || $marker_exists -eq 1 || "$web_mode" == "v4" ) ]]; then
            legacy_db_inactive=1
        fi

        local legacy_ver="" legacy_rc=2 legacy_db=""
        if [[ $legacy_db_inactive -eq 0 ]]; then
            local legacy_home
            legacy_home=$(_legacy_user_home) || return 1
            if [[ -n "$legacy_home" && -f "$legacy_home/.pitrac/pitrac.db" ]]; then
                legacy_db="$legacy_home/.pitrac/pitrac.db"
                local real_central real_legacy
                real_central=$(readlink -f "$central_db" 2>/dev/null || echo "$central_db")
                real_legacy=$(readlink -f "$legacy_db" 2>/dev/null || echo "$legacy_db")
                if [[ "$real_legacy" != "$real_central" ]]; then
                    if legacy_ver=$(db_board_version_strict "$legacy_db"); then
                        legacy_rc=0
                    else
                        legacy_rc=$?
                        legacy_ver=""
                    fi
                    if [[ $legacy_rc -ne 0 && $legacy_rc -ne 2 ]]; then
                        _hp_log_error "FAIL-CLOSED: ${legacy_db} has corrupt or contradictory kConnectionBoardVersion evidence."
                        return 1
                    fi
                fi
            fi
        fi

        if [[ -n "$central_ver" && -n "$legacy_ver" && "$central_ver" != "$legacy_ver" ]]; then
            _hp_log_error "FAIL-CLOSED: Contradictory board versions across central DB (${central_db}=${central_ver}) and active legacy DB (${legacy_db}=${legacy_ver})."
            return 1
        fi

        if [[ -n "$central_ver" ]]; then
            db_ver="$central_ver"
            db_path="$central_db"
        elif [[ -n "$legacy_ver" ]]; then
            db_ver="$legacy_ver"
            db_path="$legacy_db"
        else
            db_ver=""
        fi
    fi

    local has_v4_evidence=0
    if [[ "$existing" == "board_v4" || $marker_exists -eq 1 || "$db_ver" == "4" ]]; then
        has_v4_evidence=1
    fi

    # Reject contradictory v4-marker / profile-file / DB evidence instead of falling back to legacy.
    if [[ "$existing" == "legacy" && ( $marker_exists -eq 1 || "$db_ver" == "4" ) ]]; then
        _hp_log_error "FAIL-CLOSED: Contradictory hardware profile evidence: ${profile_path} declares legacy, while v4 marker (${marker_exists}) or SQLite DB (${db_ver:-none}) indicates Board v4."
        return 1
    fi

    if [[ "$existing" == "board_v4" && "$db_ver" =~ ^[123]$ ]]; then
        _hp_log_error "FAIL-CLOSED: Contradictory hardware profile evidence: ${profile_path} declares board_v4, while SQLite DB (${db_path}) records legacy board version ${db_ver}."
        return 1
    fi

    if [[ $marker_exists -eq 1 && "$db_ver" =~ ^[123]$ ]]; then
        _hp_log_error "FAIL-CLOSED: Contradictory hardware profile evidence: ${PITRAC_V4_MARKER_PATH} marks Board v4, while SQLite DB (${db_path}) records legacy board version ${db_ver}."
        return 1
    fi

    if [[ "$existing" == "legacy" && -n "$existing_ver" && "$db_ver" =~ ^[123]$ && "$existing_ver" != "$db_ver" ]]; then
        _hp_log_error "FAIL-CLOSED: Contradictory legacy board version: ${profile_path} declares BOARD_VERSION=${existing_ver}, while SQLite DB (${db_path}) records ${db_ver}."
        return 1
    fi

    if [[ "$requested" == "legacy" && -n "$requested_ver" && "$db_ver" =~ ^[123]$ && "$requested_ver" != "$db_ver" ]]; then
        _hp_log_error "FAIL-CLOSED: requested legacy version ${requested_ver} disagrees with the active database (${db_ver})."
        return 1
    fi

    if [[ "$requested" == "legacy" && $has_v4_evidence -eq 1 ]]; then
        if [[ "${PITRAC_ALLOW_OFFBOARD_REPROVISION:-0}" != "1" ]]; then
            _hp_log_error "FAIL-CLOSED: Refusing to revert a host with Board v4 evidence to legacy."
            _hp_log_error "Board v4 -> legacy reversion is only permitted off-board with PITRAC_ALLOW_OFFBOARD_REPROVISION=1."
            return 1
        fi
        PITRAC_HARDWARE_PROFILE="legacy"
        if [[ -n "$requested_ver" ]]; then
            PITRAC_BOARD_VERSION="$requested_ver"
        elif [[ -n "${PITRAC_BOARD_VERSION:-}" ]]; then
            if [[ ! "$PITRAC_BOARD_VERSION" =~ ^[123]$ ]]; then
                _hp_log_error "FAIL-CLOSED: Invalid legacy PITRAC_BOARD_VERSION='${PITRAC_BOARD_VERSION}' (expected 1, 2, or 3)."
                return 1
            fi
        else
            PITRAC_BOARD_VERSION="3"
        fi
        export PITRAC_HARDWARE_PROFILE PITRAC_BOARD_VERSION
        _hp_log_info "Resolved hardware profile: ${PITRAC_HARDWARE_PROFILE} (board version ${PITRAC_BOARD_VERSION}, off-board reprovision)"
        return 0
    fi

    if [[ $rc -eq 2 && $has_v4_evidence -eq 1 && "$requested" != "board_v4" ]]; then
        _hp_log_error "FAIL-CLOSED: ${profile_path} is missing on a host with Board v4 marker or SQLite kConnectionBoardVersion=4."
        _hp_log_error "Refusing silent fallback to legacy. Pass --profile=board_v4 (or PITRAC_HARDWARE_PROFILE=board_v4) to repair."
        return 1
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
        if [[ -n "$requested_ver" ]]; then
            PITRAC_BOARD_VERSION="$requested_ver"
        elif [[ -n "$existing_ver" ]]; then
            PITRAC_BOARD_VERSION="$existing_ver"
        elif [[ "$db_ver" =~ ^[123]$ ]]; then
            PITRAC_BOARD_VERSION="$db_ver"
        elif [[ -n "${PITRAC_BOARD_VERSION:-}" ]]; then
            if [[ ! "$PITRAC_BOARD_VERSION" =~ ^[123]$ ]]; then
                _hp_log_error "FAIL-CLOSED: Invalid legacy PITRAC_BOARD_VERSION='${PITRAC_BOARD_VERSION}' (expected 1, 2, or 3)."
                return 1
            fi
        else
            PITRAC_BOARD_VERSION="3"
        fi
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
    local preserved_roi=""
    if [[ "$profile" == "board_v4" && -f "$profile_path" ]]; then
        if ! preserved_roi=$(_read_profile_file_details "$profile_path" roi); then
            _hp_log_error "FAIL-CLOSED: refusing to overwrite invalid ${profile_path}"
            return 1
        fi
    fi
    local tmp
    tmp=$(mktemp "${dir}/.hardware-profile.XXXXXX")
    cat > "$tmp" <<EOF
# Managed by PiTrac installer — root-owned, do not hand-edit on a seated Board v4 Pi
HARDWARE_PROFILE=${profile}
BOARD_VERSION=${board_ver}
PROVISIONED_AT=$(date -Iseconds 2>/dev/null || date -u +%Y-%m-%dT%H:%M:%SZ)
V2_POWER_CONTRACT=$( [[ "$profile" == "board_v4" ]] && echo "1" || echo "0" )
EOF
    if [[ -n "$preserved_roi" ]]; then
        printf '%s\n' "$preserved_roi" >> "$tmp"
    fi
    chmod 644 "$tmp"
    chown root:root "$tmp" 2>/dev/null || true
    mv -f "$tmp" "$profile_path"
    if [[ "$profile" == "board_v4" ]]; then
        touch "$PITRAC_V4_MARKER_PATH"
        chmod 644 "$PITRAC_V4_MARKER_PATH"
    elif [[ "$profile" == "legacy" && "${PITRAC_ALLOW_OFFBOARD_REPROVISION:-0}" == "1" ]]; then
        rm -f "$PITRAC_V4_MARKER_PATH"
    fi
}

_mark_reboot_required() {
    # The service inhibition flag is mandatory; the distro-wide advisory flag is not.
    touch "$PITRAC_REBOOT_FLAG_PATH" || return 1
    touch "${PITRAC_SYSTEM_REBOOT_FLAG_PATH:-/run/reboot-required}" 2>/dev/null || true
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
        if grep -Eq '(^|[[:space:]])console=(serial0|ttyAMA0)(,[^[:space:]]*)?($|[[:space:]])' <<<"$orig"; then
            updated=$(sed -E ':a; s/(^|[[:space:]])console=(serial0|ttyAMA0)(,[^[:space:]]*)?([[:space:]]|$)/ /g; ta; s/^[[:space:]]+//; s/[[:space:]]+$//; s/[[:space:]]+/ /g' <<<"$orig")
            if [[ "$orig" != "$updated" ]]; then
                cp "$cmdline_path" "${cmdline_path}.pitrac.bak"
                _mark_reboot_required || return 1
                printf '%s\n' "$updated" > "$cmdline_path"
                _hp_log_info "Stripped serial console arguments from ${cmdline_path} (reboot required)"
            fi
        fi
    fi
    if command -v systemctl >/dev/null 2>&1; then
        systemctl stop serial-getty@ttyAMA0.service 2>/dev/null || true
        systemctl disable serial-getty@ttyAMA0.service 2>/dev/null || true
        systemctl mask serial-getty@ttyAMA0.service 2>/dev/null || true
    fi
}

# Section-aware check: verify every Board v4 directive is active on Pi 5
# (top-of-file, [all], or [pi5] — NOT trapped under [cm4]/[pi4]/etc.),
# including dtoverlay=nospi10, and that zero legacy SPI/IMX296/Arducam overlays
# or comma-separated dtparam spi=on assignments exist.
_config_satisfies_board_v4() {
    local config_path="$1"
    awk '
        {
            sub(/\r$/, "")
            line = $0
            sub(/^[[:space:]]+/, "", line)
            if (line == "" || line ~ /^#/) next
            sub(/[[:space:]]*#.*$/, "", line)
            sub(/[[:space:]]+$/, "", line)
            if (line == "") next
            if (line ~ /^\[.*\]$/) {
                sec = tolower(line)
                next
            }
            if (line ~ /^(dtoverlay=spi1-2cs|dtoverlay=imx296|dtoverlay=arducam-pivariety)([[:space:],]|$)/) {
                bad = 1
            }
            active = (sec == "" || sec == "[all]" || sec == "[pi5]")
            if (line ~ /^dtparam=/) {
                n = split(substr(line, 9), toks, ",")
                for (i = 1; i <= n; ++i) {
                    tok = toks[i]
                    sub(/^[[:space:]]+/, "", tok)
                    sub(/[[:space:]]+$/, "", tok)
                    ltok = tolower(tok)
                    if (ltok ~ /^spi(=(on|1|yes|true))?$/) {
                        bad = 1
                    }
                    if (active) {
                        if (ltok ~ /^uart0(=(on|1|yes|true))?$/) {
                            has_uart0 = 1
                        } else if (ltok ~ /^uart0=/) {
                            has_uart0 = 0
                        }
                    }
                }
                next
            }
            if (!active) next
            if (line ~ /^camera_auto_detect=/) {
                cam_auto = (line == "camera_auto_detect=0")
            }
            if (line ~ /^dtoverlay=gpio-shutdown,/ && line ~ /,gpio_pin=26(,|$)/) {
                # Defaults for gpio-shutdown are active-low and pull-up. Parameter
                # order does not matter; an explicit contrary setting is unsafe.
                count = split(line, params, ",")
                for (i = 2; i <= count; ++i) {
                    if ((params[i] ~ /^active_low=/ && params[i] != "active_low=1") ||
                        (params[i] ~ /^gpio_pull=/ && params[i] != "gpio_pull=up")) bad = 1
                }
                has_shutdown = 1
            }
            if (line == "dtoverlay=mira220-nir") has_mira_cam1 = 1
            if (line ~ /^dtoverlay=mira220-nir,cam0(,|$)/) has_mira_cam0 = 1
            if (line ~ /^dtoverlay=nospi10(,|$)/) has_nospi10 = 1
        }
        END {
            exit (!bad && cam_auto && has_uart0 && has_shutdown && has_mira_cam1 && has_mira_cam0 && has_nospi10) ? 0 : 1
        }
    ' "$config_path"
}

# Write clean Board v4 config.txt (stripping legacy spi1-2cs, spi=on in standalone or
# compound dtparam lists while preserving unrelated parameters, imx296, arducam-pivariety).
configure_board_v4_boot_config() {
    local config_path="${1:-/boot/firmware/config.txt}"
    local block_start="# PiTrac Camera Configuration"
    local block_end="# End PiTrac Camera Configuration"

    if [[ ! -f "$config_path" ]]; then
        _hp_log_error "config.txt not found at ${config_path}"
        return 1
    fi

    # If config.txt already satisfies every Board v4 invariant (including dtoverlay=nospi10
    # and active-section placement) with zero legacy SPI/IMX296/Arducam lines, preserve untouched.
    if _config_satisfies_board_v4 "$config_path"; then
        _hp_log_info "${config_path} already satisfies Board v4 overlays (including dtoverlay=nospi10) with no legacy SPI/IMX296 lines — preserving untouched"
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
        { sub(/\r$/, "") }
        $0 ~ start { in_block = 1 }
        in_block { if ($0 ~ end) { in_block = 0; drop_blank = 1 } next }
        drop_blank && $0 == "" { drop_blank = 0; next }
        {
            drop_blank = 0
            raw = $0
            indent = ""
            if (match(raw, /^[[:space:]]*/)) {
                indent = substr(raw, 1, RLENGTH)
            }
            body = substr(raw, length(indent) + 1)
            if (body == "" || body ~ /^#/) {
                print raw
                next
            }
            comment = ""
            if (match(body, /[[:space:]]*#.*$/)) {
                comment = substr(body, RSTART)
                body = substr(body, 1, RSTART - 1)
            }
            sub(/[[:space:]]+$/, "", body)
            if (body ~ /^(dtoverlay=spi1-2cs|dtoverlay=imx296|dtoverlay=arducam-pivariety|dtoverlay=mira220-nir|dtoverlay=nospi10)([[:space:],]|$)/) {
                next
            }
            if (body ~ /^dtoverlay=gpio-shutdown,/ && body ~ /,gpio_pin=26(,|$)/) {
                next
            }
            if (body ~ /^camera_auto_detect=/) {
                print indent "camera_auto_detect=0" comment
                next
            }
            if (body ~ /^dtparam=/) {
                n = split(substr(body, 9), toks, ",")
                kept = ""
                removed = 0
                for (i = 1; i <= n; ++i) {
                    tok = toks[i]
                    sub(/^[[:space:]]+/, "", tok)
                    sub(/[[:space:]]+$/, "", tok)
                    ltok = tolower(tok)
                    if (tok == "") continue
                    if (ltok ~ /^spi(=(on|1|yes|true))?$/ || ltok == "uart0" || ltok ~ /^uart0=/) {
                        removed = 1
                        continue
                    }
                    kept = (kept == "" ? tok : kept "," tok)
                }
                if (!removed) {
                    print raw
                } else if (kept != "") {
                    print indent "dtparam=" kept comment
                } else if (comment != "") {
                    sub(/^[[:space:]]*/, "", comment)
                    print indent comment
                }
                next
            }
            print raw
        }
    ' "$config_path" > "$stripped"

    # [all] MUST be at the top of the managed block so trailing [cm4]/[pi4] sections
    # in stock Raspberry Pi OS config.txt never shadow camera_auto_detect=0, uart0,
    # or gpio-shutdown on Pi 5.
    local v4_block="${block_start} - Board v4 (PiTrac V2)
# DO NOT MODIFY - Managed automatically by PiTrac Board v4 installer
[all]
camera_auto_detect=0
force_turbo=1
arm_boost=1

# RP2354B serial link (Pi BCM14/15 -> /dev/ttyAMA0) and active-low shutdown (Pi BCM26)
dtparam=uart0=on
dtoverlay=gpio-shutdown,gpio_pin=26,active_low=1,gpio_pull=up

# Dual ams OSRAM Mira220 NIR sensors (V4L2/CFE direct path; NO spi1-2cs, NO imx296)
# Note: mira220-nir defaults to CAM/DISP1; ',cam0' adds CAM/DISP0; nospi10 frees SPI10 pins.
dtoverlay=mira220-nir
dtoverlay=mira220-nir,cam0
dtoverlay=nospi10

${block_end}"

    cat "$stripped" > "$merged"
    printf '\n%s\n' "$v4_block" >> "$merged"
    rm -f "$stripped"

    if ! _config_satisfies_board_v4 "$merged"; then
        rm -f "$merged"
        _hp_log_error "Refusing to install a config.txt that still violates the Board v4 boot contract."
        return 1
    fi

    if cmp -s "$merged" "$config_path"; then
        rm -f "$merged"
        _hp_log_info "${config_path} already matches Board v4 profile"
        return 0
    fi

    local backup_dir
    backup_dir="$(dirname "$config_path")/.pitrac_backups"
    mkdir -p "$backup_dir"
    cp "$config_path" "${backup_dir}/config.txt.$(date +%Y%m%d_%H%M%S)"
    _mark_reboot_required || { rm -f "$merged"; return 1; }
    cp "$merged" "$config_path"
    rm -f "$merged"
    _hp_log_info "Updated ${config_path} for Board v4 (reboot required before starting hardware services)"
}

# A missing legacy unit on a fresh install is normal. A failed stop or an
# unavailable system manager is not permission to migrate with a writer active.
stop_installed_services() {
    local unit load_state
    for unit in "$@"; do
        load_state=$(systemctl show --property=LoadState --value "$unit") || [[ "$load_state" == not-found ]] || return 1
        [[ "$load_state" != not-found ]] || continue
        systemctl stop "$unit" || return 1
    done
}

# Safely back up and migrate legacy per-user SQLite DB (~/.pitrac/pitrac.db) and
# images (~/LM_Shares/Images) into the Board v4 data directory (/var/lib/pitrac).
# Non-destructive: original legacy files are kept intact, a timestamped backup is
# created under <v4_data_dir>/backups/legacy-migration-*, symlinks are skipped,
# existing Board v4 DB/files are never overwritten, and SQLite backup uses the
# online backup API so WAL transactions are cleanly merged and integrity-checked.
migrate_legacy_user_data_to_v4() {
    local user_or_home="${1:-}"
    local v4_data_dir="${2:-${PITRAC_V4_DATA_DIR:-/var/lib/pitrac}}"
    local legacy_home=""

    if [[ -z "$user_or_home" ]]; then
        return 0
    elif [[ "$user_or_home" == /* || "$user_or_home" == [A-Za-z]:/* ]]; then
        legacy_home="$user_or_home"
    else
        legacy_home=$(getent passwd "$user_or_home" 2>/dev/null | cut -d: -f6 || true)
    fi

    if [[ -z "$legacy_home" || ! -d "$legacy_home" ]]; then
        _hp_log_info "No legacy user home directory found for '${user_or_home}' — skipping legacy data migration"
        return 0
    fi

    local legacy_db="${legacy_home}/.pitrac/pitrac.db"
    local legacy_images="${legacy_home}/LM_Shares/Images"
    local v4_db="${v4_data_dir}/pitrac.db"
    local v4_images="${v4_data_dir}/images"

    local need_db=0 need_images=0
    if [[ -f "$legacy_db" && ! -L "$legacy_db" && ! -f "$v4_db" ]]; then
        need_db=1
    elif [[ -f "$legacy_db" && -f "$v4_db" ]]; then
        _hp_log_info "Board v4 database already exists at ${v4_db} — preserving existing DB"
        # A pre-existing v4 DB does not eliminate the need for a first legacy backup.
        if [[ ! -L "$legacy_db" ]] && ! compgen -G "$v4_data_dir/backups/legacy-migration-*/db-snapshot-complete" >/dev/null; then
            need_db=1
        fi
    fi

    if [[ -d "$legacy_images" && ! -L "$legacy_images" ]]; then
        local real_src real_dst
        real_src=$(readlink -f "$legacy_images" 2>/dev/null || echo "$legacy_images")
        real_dst=$(readlink -f "$v4_images" 2>/dev/null || echo "$v4_images")
        if [[ "$real_src" != "$real_dst" ]]; then
            need_images=1
        fi
    fi

    if [[ $need_db -eq 0 && $need_images -eq 0 ]]; then
        return 0
    fi

    if [[ -L "$v4_images" || -L "$v4_data_dir/backups" || -L "$v4_data_dir/backups/legacy-images" ]]; then
        _hp_log_error "Refusing migration through a linked image or backup directory."
        return 1
    fi
    mkdir -p "$v4_data_dir" "$v4_images" "$v4_data_dir/backups"
    local backup_dir=""

    if [[ $need_db -eq 1 || $need_images -eq 1 ]]; then
        if ! command -v python3 >/dev/null 2>&1; then
            _hp_log_error "python3 is required to safely back up and migrate legacy data"
            return 1
        fi
    fi

    if [[ $need_db -eq 1 ]]; then
        backup_dir=$(mktemp -d "$v4_data_dir/backups/legacy-migration-XXXXXXXX")
        _hp_log_info "Backing up and migrating legacy SQLite DB ${legacy_db} -> ${v4_db} (backup in ${backup_dir})"
    elif [[ $need_images -eq 1 ]]; then
        _hp_log_info "Migrating legacy images from ${legacy_images} -> ${v4_images} (non-destructive, preserving existing v4 files)"
    fi

    # Perform DB backup, shot_images collision preflight, image backup/copy,
    # post-copy hash verification, and atomic DB publication in strict order so
    # a migrated history row can NEVER silently resolve to unrelated v4 bytes.
    local copied_count=""
    copied_count=$(python3 - \
        "$need_db" "$need_images" \
        "$legacy_db" "$backup_dir" "$v4_db" \
        "$legacy_images" "$v4_images" "$v4_data_dir/backups/legacy-images" <<'PY'
import hashlib, os, pathlib, shutil, sqlite3, sys, tempfile

need_db = sys.argv[1] == "1"
need_images = sys.argv[2] == "1"
src_db = pathlib.Path(sys.argv[3])
backup_dir = pathlib.Path(sys.argv[4]) if sys.argv[4] else None
dst_db = pathlib.Path(sys.argv[5])
src_images = pathlib.Path(sys.argv[6])
dst_images = pathlib.Path(sys.argv[7])
backup_images = pathlib.Path(sys.argv[8])

def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

def backup_sqlite(src: pathlib.Path, out: pathlib.Path) -> None:
    src_conn = sqlite3.connect(src.resolve().as_uri() + "?mode=ro", uri=True)
    dst_conn = sqlite3.connect(str(out))
    try:
        src_conn.backup(dst_conn)
        dst_conn.commit()
    finally:
        dst_conn.close()
        src_conn.close()

def safe_rel_parts(raw_path: str) -> pathlib.PurePosixPath:
    if not raw_path or "\x00" in raw_path or "\\" in raw_path:
        raise ValueError(f"Unsafe shot_images.file_path in legacy DB: {raw_path!r}")
    stripped = raw_path.lstrip("/")
    if not stripped:
        raise ValueError(f"Empty shot_images.file_path in legacy DB: {raw_path!r}")
    rel = pathlib.PurePosixPath(stripped)
    if any(part in ("", ".", "..") for part in rel.parts):
        raise ValueError(f"Traversal in shot_images.file_path: {raw_path!r}")
    return rel

def check_no_symlink_components(root: pathlib.Path, rel: pathlib.PurePosixPath) -> pathlib.Path:
    cur = root
    for part in rel.parts:
        cur = cur / part
        if cur.is_symlink():
            raise ValueError(f"Refusing symlink along shot image path: {cur}")
    return cur

def copy_new(src: pathlib.Path, dst: pathlib.Path, mode: int) -> bool:
    if dst.is_symlink():
        raise ValueError(f"Refusing linked migration target: {dst}")
    if dst.is_file():
        return False
    fd, tmp = tempfile.mkstemp(dir=dst.parent)
    try:
        with os.fdopen(fd, "wb") as target, src.open("rb") as source:
            shutil.copyfileobj(source, target)
        shutil.copystat(src, tmp)
        os.chmod(tmp, mode)
        try:
            os.link(tmp, dst)  # atomic publication; never overwrite an existing image
        except FileExistsError:
            if not dst.is_file() or dst.is_symlink():
                raise
            return False
        return True
    finally:
        os.unlink(tmp)

tmp_db: pathlib.Path | None = None
activating_db = False
expected_image_hashes: dict[pathlib.PurePosixPath, str] = {}
copied = 0

try:
    if need_db:
        assert backup_dir is not None
        bak_db = backup_dir / "pitrac.db"
        backup_sqlite(src_db, bak_db)
        os.chmod(bak_db, 0o640)
        if dst_db.is_file():
            chk = sqlite3.connect(str(bak_db))
            try:
                if chk.execute("PRAGMA integrity_check").fetchone() != ("ok",):
                    raise RuntimeError("Legacy backup integrity check failed")
            finally:
                chk.close()
        else:
            activating_db = True
            fd, name = tempfile.mkstemp(dir=dst_db.parent, prefix=".pitrac.migrating.")
            os.close(fd)
            tmp_db = pathlib.Path(name)
            backup_sqlite(bak_db, tmp_db)
            chk = sqlite3.connect(str(tmp_db))
            try:
                row = chk.execute("PRAGMA integrity_check").fetchone()
                if not row or str(row[0]).lower() != "ok":
                    raise RuntimeError(f"integrity_check failed: {row!r}")
                if chk.execute(
                    "SELECT 1 FROM sqlite_master WHERE type='table' AND name='settings'"
                ).fetchone():
                    chk.execute(
                        "UPDATE settings SET value = '\"4\"' WHERE key IN ("
                        "'gs_config.strobing.kConnectionBoardVersion', "
                        "'gs_config.modes.kConnectionBoardVersion', "
                        "'gs_config.board_v4.board_version', "
                        "'kConnectionBoardVersion')"
                    )
                    chk.commit()
                if chk.execute(
                    "SELECT 1 FROM sqlite_master WHERE type='table' AND name='shot_images'"
                ).fetchone():
                    refs = chk.execute("SELECT id, file_path FROM shot_images").fetchall()
                    for row_id, raw_path in refs:
                        if not isinstance(raw_path, str):
                            raise ValueError(f"Non-string shot_images.file_path in row {row_id}: {raw_path!r}")
                        rel = safe_rel_parts(raw_path)
                        dst_file = check_no_symlink_components(dst_images, rel)
                        src_file = (
                            check_no_symlink_components(src_images, rel)
                            if src_images.is_dir() and not src_images.is_symlink()
                            else None
                        )
                        if src_file is None or not src_file.is_file():
                            raise RuntimeError(
                                f"Refusing to activate migrated DB: shot_images row {row_id} ({raw_path}) "
                                "has no original legacy image to verify"
                            )
                        src_hash = sha256_file(src_file)
                        if dst_file.exists():
                            if not dst_file.is_file():
                                raise RuntimeError(
                                    f"Refusing to activate migrated DB: shot_images row {row_id} ({raw_path}) "
                                    f"collides with non-file destination {dst_file}"
                                )
                            dst_hash = sha256_file(dst_file)
                            if dst_hash != src_hash:
                                raise RuntimeError(
                                    f"Refusing to activate migrated DB: shot_images row {row_id} ({raw_path}) "
                                    f"collides with existing differing v4 image {dst_file} "
                                    f"(legacy={src_hash}, existing={dst_hash}); "
                                    f"existing v4 image left untouched"
                                )
                        expected_image_hashes[rel] = src_hash
            finally:
                chk.close()

    if need_images and dst_db.is_file():
        # This is a backup-only/merge-images run: never fill a missing file in
        # existing v4 history from an unrelated legacy shot with the same ID.
        current = sqlite3.connect(dst_db.resolve().as_uri() + "?mode=ro", uri=True)
        try:
            if current.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='shot_images'").fetchone():
                for (raw_path,) in current.execute("SELECT DISTINCT file_path FROM shot_images"):
                    rel = safe_rel_parts(raw_path)
                    if (not check_no_symlink_components(dst_images, rel).exists()
                            and check_no_symlink_components(src_images, rel).is_file()):
                        raise RuntimeError(f"Refusing to fill missing v4 shot image {rel} from unverified legacy data")
        finally:
            current.close()

    if need_images:
        backup_images.mkdir(mode=0o700, parents=True, exist_ok=True)
        def walk_error(exc: OSError) -> None:
            raise exc
        for dirpath, dirnames, filenames in os.walk(src_images, followlinks=False, onerror=walk_error):
            cur_src = pathlib.Path(dirpath)
            rel = cur_src.relative_to(src_images)
            dirs = [base / rel for base in (backup_images, dst_images)]
            for folder in dirs:
                if folder.is_symlink():
                    raise ValueError(f"Refusing linked migration directory: {folder}")
                folder.mkdir(exist_ok=True)
            dirnames[:] = [d for d in dirnames if not (cur_src / d).is_symlink()]
            for fname in filenames:
                src_file = cur_src / fname
                if src_file.is_symlink() or not src_file.is_file():
                    continue
                copy_new(src_file, dirs[0] / fname, 0o600)
                if copy_new(src_file, dirs[1] / fname, 0o664):
                    copied += 1

    if activating_db:
        assert tmp_db is not None
        # Post-copy verify every referenced shot image resolves to its exact original bytes.
        for rel, src_hash in expected_image_hashes.items():
            dst_file = check_no_symlink_components(dst_images, rel)
            if not dst_file.is_file() or sha256_file(dst_file) != src_hash:
                raise RuntimeError(
                    f"Refusing to activate migrated DB: shot_images reference {rel} "
                    f"does not match original legacy bytes in {dst_images}"
                )
        os.chmod(tmp_db, 0o640)
        os.link(tmp_db, dst_db)  # refuse to clobber an existing v4 DB
        tmp_db.unlink()
        tmp_db = None
except Exception as exc:
    if tmp_db is not None and tmp_db.exists():
        try:
            tmp_db.unlink()
        except OSError:
            pass
    sys.stderr.write(f"[ERROR] {exc}\n")
    sys.exit(1)

print(copied)
PY
    ) || {
        [[ -z "$backup_dir" || -f "$backup_dir/db-snapshot-complete" ]] || rm -rf "$backup_dir"
        return 1
    }
    copied_count="${copied_count%$'\r'}"

    if [[ $need_db -eq 1 ]]; then
        # Also snapshot legacy JSON config files if present (read-only backup)
        for cfg_name in user_settings.json calibration_data.json; do
            local cfg_src="${legacy_home}/.pitrac/config/${cfg_name}"
            if [[ -f "$cfg_src" && ! -L "$cfg_src" ]]; then
                cp -p "$cfg_src" "${backup_dir}/${cfg_name}"
            fi
        done
        touch "$backup_dir/db-snapshot-complete"
        chown pitrac-web:pitrac-web "$v4_db" 2>/dev/null || true
        chown -R root:pitrac-web "$backup_dir" 2>/dev/null || true
    fi

    if [[ $need_images -eq 1 ]]; then
        if [[ "${copied_count:-0}" -gt 0 ]]; then
            [[ -n "$backup_dir" ]] || backup_dir=$(mktemp -d "$v4_data_dir/backups/legacy-migration-XXXXXXXX")
            printf 'legacy_images_source=%s\nmigrated_files=%s\n' "$legacy_images" "$copied_count" > "${backup_dir}/images-migration.manifest"
            _hp_log_info "Migrated ${copied_count} legacy image file(s) into ${v4_images}"
        fi
        find "$v4_images" -type d -exec chmod 2775 {} + 2>/dev/null || true
        chown -R pitrac-cam:pitrac-web "$v4_images" 2>/dev/null || true
    fi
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
    install -d -m 2775 -o pitrac-cam   -g pitrac-web       /var/lib/pitrac/shots /var/lib/pitrac/images
    chown pitrac-cam:pitrac-web /var/lib/pitrac/shots /var/lib/pitrac/images
    chmod 2775 /var/lib/pitrac/shots /var/lib/pitrac/images
}

# Ensure /etc/pitrac/operator.token exists (mode 0640, root:<web_group>) without
# overwriting an existing operator-configured token.
ensure_operator_token() {
    local web_group="${1:-pitrac-web}"
    local token_path="${2:-${PITRAC_OPERATOR_TOKEN_FILE:-/etc/pitrac/operator.token}}"
    local dir
    dir="$(dirname "$token_path")"
    mkdir -p "$dir"
    if [[ -L "$token_path" ]]; then
        _hp_log_error "FAIL-CLOSED: ${token_path} is a symlink; refusing to write operator token."
        return 1
    fi
    if [[ -s "$token_path" ]]; then
        chown "root:${web_group}" "$token_path" 2>/dev/null || true
        chmod 0640 "$token_path" 2>/dev/null || true
        _hp_log_info "Preserving existing operator token at ${token_path}"
        return 0
    fi
    local tok=""
    if command -v python3 >/dev/null 2>&1; then
        tok=$(python3 -c 'import secrets; print(secrets.token_urlsafe(24))')
    elif command -v openssl >/dev/null 2>&1; then
        tok=$(openssl rand -hex 24)
    else
        _hp_log_error "Cannot generate operator token: neither python3 nor openssl available"
        return 1
    fi
    tok="${tok%$'\r'}"
    if [[ -z "$tok" ]]; then
        _hp_log_error "Failed to generate non-empty operator token"
        return 1
    fi
    local tmp
    tmp=$(mktemp "${dir}/.operator.token.XXXXXX")
    chmod 0640 "$tmp" 2>/dev/null || true
    printf '%s\n' "$tok" > "$tmp"
    chown "root:${web_group}" "$tmp" 2>/dev/null || true
    chmod 0640 "$tmp" 2>/dev/null || true
    mv -f "$tmp" "$token_path"
    _hp_log_info "Generated initial operator token at ${token_path} (group=${web_group}, mode=0640). Read via: sudo cat ${token_path}"
}
