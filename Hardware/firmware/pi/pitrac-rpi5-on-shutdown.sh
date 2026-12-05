#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
#
# Installed as /usr/lib/systemd/system-shutdown/pitrac-rpi5-on.shutdown by
# install.sh. systemd-shutdown runs every executable there at the very end of a
# halt, poweroff or reboot ($1).
#
# Dropping RPI5_ON (GPIO22 -> J8.15) tells the RP2354 "the Pi is down". After a
# shutdown the board asked for, it opens the +5 V latch as soon as it sees that
# (once its holdoff, 10 s from firmware 1.3, has passed). So the low is an ACKNOWLEDGEMENT that the
# storage is safe to lose power, and it is given only once that has been CHECKED:
#
#   - Reaching this hook proves nothing. systemd-shutdown runs these hooks even
#     when it gave up unmounting or remounting a filesystem read-only, and it
#     syncs once more after them (systemd src/shutdown/shutdown.c; independent
#     review 2026-10-19, F1).
#   - So every writable filesystem is classified from /proc/self/mountinfo's
#     major:minor device number and filesystem type (W1-9), NOT source-path
#     spelling alone:
#       * any superblock mounted read-only (`,ro,`) is safe;
#       * zram identified by its kernel device number is safe;
#       * any real block device (major != 0) still writable is UNSAFE regardless
#         of whether its source is spelled /dev/*, UUID=..., etc.;
#       * any anonymous device (major == 0) still writable is safe ONLY if its
#         source is not /dev/* and its fstype is in the explicit volatile
#         pseudo-fs allowlist (or an overlay whose upper and work directories
#         can both be resolved to volatile storage). Any other writable
#         mount (btrfs, fuseblk, nfs, cifs, unknown) fails closed.
#   - Anything else leaves the line HIGH: a writable data mount, a failed
#     remount, a mountinfo that cannot be read or does not parse. The board then
#     waits for its 60 s timeout, and counts a PI_SHUTDOWN_TIMEOUT, not a clean
#     shutdown -- or for the Pi's 3V3 to fall.
#
# `sh pitrac-rpi5-on.shutdown check` prints the verdict and never touches GPIO22.
# The PITRAC_TEST_* variables exist for pi/tests/test_shutdown_hook.sh only.

MOUNTINFO=${PITRAC_TEST_MOUNTINFO:-/proc/self/mountinfo}
PINCTRL=${PITRAC_TEST_PINCTRL:-/usr/bin/pinctrl}
KMSG=${PITRAC_TEST_KMSG:-/dev/kmsg}

SYS_DEV_BLOCK=${PITRAC_TEST_SYS_DEV_BLOCK:-/sys/dev/block}
STAT=${PITRAC_TEST_STAT:-stat}

# Overlayfs has an anonymous major even for a disk upper. The backing mount
# may be hidden after pivot_root. No affirmative evidence => no power-cut ACK.
overlay_in_ram() (
    set -f; IFS=,; set -- $1; unset IFS
    upper= work=
    for opt do
        case $opt in
            upperdir=*) [ -z "$upper" ] || return 1; upper=${opt#upperdir=} ;;
            workdir=*)  [ -z "$work" ] || return 1; work=${opt#workdir=} ;;
        esac
    done
    for path in "$upper" "$work"; do
        case $path in *\\*|*'/../'*|*/..|*'/./'*|*/.) return 1 ;; /*) ;; *) return 1 ;; esac
        fs=$("$STAT" -f -c %T -- "$path" 2>/dev/null) || return 1
        case $fs in tmpfs|ramfs) ;; *) return 1 ;; esac
    done
)

# Succeeds when the storage is safe to lose power. Otherwise prints the first
# reason it is not, and fails.
storage_safe() {
    if [ ! -r "$MOUNTINFO" ]; then
        echo "cannot read $MOUNTINFO"
        return 1
    fi
    root_seen=0
    while IFS= read -r line; do
        # ID PARENT MAJ:MIN ROOT MOUNTPOINT OPTIONS [OPTIONAL...] - FSTYPE SOURCE SUPER_OPTIONS
        set -f
        # shellcheck disable=SC2086
        set -- $line
        set +f
        if [ $# -lt 10 ]; then
            echo "malformed mountinfo line: $line"
            return 1
        fi
        majmin=$3
        mountpoint=$5
        case $majmin in
            *:*)
                major=${majmin%%:*}
                minor=${majmin#*:}
                ;;
            *)
                echo "malformed major:minor '$majmin' in mountinfo line: $line"
                return 1
                ;;
        esac
        if [ -z "$major" ] || [ -z "$minor" ]; then
            echo "malformed major:minor '$majmin' in mountinfo line: $line"
            return 1
        fi
        case $major$minor in
            *[!0-9]*)
                echo "malformed major:minor '$majmin' in mountinfo line: $line"
                return 1
                ;;
        esac
        shift 6
        while [ $# -gt 0 ] && [ "$1" != "-" ]; do shift; done
        if [ $# -ne 4 ]; then
            echo "malformed mountinfo line: $line"
            return 1
        fi
        fstype=$2
        source=$3
        superopts=$4
        if [ "$mountpoint" = "/" ]; then root_seen=1; fi
        # Any superblock already read-only is safe to lose power.
        case ",$superopts," in
            *,ro,*) continue ;;
        esac
        # A device node may have aliases. Only the kernel identity for this
        # major:minor can grant the zram exception, never the source spelling.
        if [ "$major" -ne 0 ]; then
            if grep -Eq '^DEVNAME=zram[0-9]+$' "$SYS_DEV_BLOCK/$majmin/uevent" 2>/dev/null; then
                continue
            fi
            echo "$mountpoint ($fstype, $source, $majmin) is still writable"
            return 1
        fi
        # major == 0: fail closed if source still names /dev/* (e.g. btrfs/fuseblk).
        case $source in
            /dev/*)
                echo "$mountpoint ($fstype, $source, $majmin) is still writable"
                return 1
                ;;
        esac
        # Explicit volatile pseudo-fs allowlist; overlay itself is not volatile.
        case $fstype in
            proc|sysfs|devtmpfs|tmpfs|devpts|cgroup|cgroup2|securityfs|debugfs|\
            tracefs|configfs|fusectl|mqueue|hugetlbfs|ramfs|autofs|binfmt_misc|\
            bpf|nsfs|rpc_pipefs|selinuxfs)
                continue
                ;;
            overlay)
                overlay_in_ram "$superopts" && continue
                echo "$mountpoint: writable overlay backing is not verified RAM"
                return 1
                ;;
            *)
                echo "$mountpoint ($fstype, $source, $majmin) is an unresolved writable mount"
                return 1
                ;;
        esac
    done < "$MOUNTINFO"
    if [ "$root_seen" -ne 1 ]; then
        echo "no root filesystem in $MOUNTINFO"
        return 1
    fi
    return 0
}

if [ "${1:-}" = check ]; then
    if why=$(storage_safe); then
        echo "pitrac: every disk filesystem is read-only: would drop RPI5_ON (GPIO22)"
    else
        echo "pitrac: NOT safe -- $why: would leave RPI5_ON (GPIO22) high"
    fi
    exit 0
fi

if why=$(storage_safe); then
    "$PINCTRL" set 22 op dl
else
    # The journal is gone by now; the kernel log still reaches a serial console.
    { echo "pitrac: $why: RPI5_ON (GPIO22) left high" > "$KMSG"; } 2>/dev/null || true
fi
