#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
# Flash the RP2354 over SWD from a Raspberry Pi 5 using flying leads.
# Run this ON the Pi. See openocd_pi5.cfg for the wiring and the Pi 5 gotchas.
#
#   ./flash_swd.sh --flat-board-no-tbyb [path/to/pitrac.elf]
#
# SINCE 2026-10-20 (image 1.1) THIS IS NOT THE WAY TO FLASH, and it refuses
# unless told otherwise:
#   - SWD writes the ELF at flash offset 0. On a board with the A/B partition
#     table (BENCH_P8_PI.md 8.7) that overwrites the table and partition A's
#     start, and the board then boots nothing until it is reloaded over USB.
#   - The default build is flagged try-before-you-buy (CMakeLists.txt,
#     PITRAC_TBYB). The boot ROM launches such an image only on a FLASH_UPDATE
#     boot; after this script's plain reset it launches nothing, and the board
#     sits in BOOTSEL.
# So SWD is only for an image built with -DPITRAC_TBYB=OFF, on a board WITHOUT
# the partition table. Flash over USB (BOOTSEL, drag the UF2) or from the Pi
# (pitrac-link update) instead.

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ "${1:-}" != "--flat-board-no-tbyb" ]]; then
    echo "REFUSED: read the header of $0 first." >&2
    echo "  SWD destroys the A/B partition table, and a try-before-you-buy image" >&2
    echo "  (the default build) never starts after an SWD reset." >&2
    echo "  Only for a -DPITRAC_TBYB=OFF build on a board without the table:" >&2
    echo "      $0 --flat-board-no-tbyb [path/to/pitrac.elf]" >&2
    exit 1
fi
shift
ELF="${1:-$HERE/../build/pitrac.elf}"

if [[ ! -f "$ELF" ]]; then
    echo "no ELF at: $ELF" >&2
    echo "build first:  cmake -B build -G Ninja && cmake --build build" >&2
    exit 1
fi

# W1-16: Verify the ELF is an ARM32 little-endian RP2350 executable whose
# PICOBIN IMAGE_DEF is NOT flagged try-before-you-buy (TBYB), before touching
# OpenOCD. Flashing a TBYB image via SWD leaves the board dead in BOOTSEL.
if ! command -v python3 >/dev/null 2>&1; then
    echo "REFUSED: python3 is required to verify ELF image type and TBYB flag before SWD flashing." >&2
    exit 1
fi
python3 - "$ELF" <<'PY'
import struct, sys

path = sys.argv[1]
with open(path, "rb") as f:
    data = f.read()

if len(data) < 52 or data[:4] != b"\x7fELF":
    sys.exit(f"REFUSED: {path} is not an ELF file")
ei_class, ei_data = data[4], data[5]
if ei_class != 1 or ei_data != 1:
    sys.exit(f"REFUSED: {path} is not a 32-bit little-endian ELF (class={ei_class}, data={ei_data})")
e_type, e_machine = struct.unpack_from("<HH", data, 16)
e_phoff = struct.unpack_from("<I", data, 28)[0]
e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
if e_type != 2 or e_machine != 40:
    sys.exit(f"REFUSED: {path} is not an ARM executable ELF (type={e_type}, machine={e_machine})")

# Extract the first 4 KB mapped at XIP flash start (0x10000000).
flash_head = bytearray(b"\xff" * 4096)
found_flash = False
for i in range(e_phnum):
    off = e_phoff + i * e_phentsize
    if off + 32 > len(data):
        break
    p_type, p_offset, p_vaddr, p_paddr, p_filesz, _memsz, _flags, _align = struct.unpack_from("<8I", data, off)
    if p_type != 1 or p_filesz == 0:
        continue
    base = p_paddr if 0x10000000 <= p_paddr < 0x10001000 else p_vaddr
    if 0x10000000 <= base < 0x10001000:
        dst = base - 0x10000000
        take = min(p_filesz, 4096 - dst)
        if p_offset + take <= len(data):
            flash_head[dst:dst + take] = data[p_offset:p_offset + take]
            found_flash = True

if not found_flash:
    sys.exit(f"REFUSED: {path} has no PT_LOAD segment in XIP flash base 0x10000000..0x10001000")

MARKER_START, MARKER_END = 0xFFFFDED3, 0xAB123579
img_type = None
for at in range(0, len(flash_head) - 15, 4):
    if struct.unpack_from("<I", flash_head, at)[0] != MARKER_START:
        continue
    i, words, candidate = at + 4, 0, None
    while i + 4 <= len(flash_head):
        w = struct.unpack_from("<I", flash_head, i)[0]
        kind = w & 0x7F
        sz = ((w >> 8) & 0xFFFF) if (w & 0x80) else ((w >> 8) & 0xFF)
        if kind == 0x7F:
            if sz == words and i + 12 <= len(flash_head) and struct.unpack_from("<I", flash_head, i + 8)[0] == MARKER_END:
                if candidate is not None:
                    img_type = candidate
            break
        if sz == 0 or i + sz * 4 > len(flash_head):
            break
        if kind == 0x42:
            candidate = (w >> 16) & 0xFFFF
        words += sz
        i += sz * 4
    if img_type is not None:
        break

if img_type is None or (img_type & 0x773F) != 0x1021:
    sys.exit(f"REFUSED: {path} does not carry a valid RP2350 Arm Secure executable IMAGE_DEF")
if img_type & 0x8000:
    sys.exit(f"REFUSED: {path} is flagged try-before-you-buy (TBYB, type=0x{img_type:04x}); rebuild with -DPITRAC_TBYB=OFF for SWD")
print(f"verified ELF: RP2350 Arm Secure executable, non-TBYB (type=0x{img_type:04x})")
PY

# The gpiochip number moved between Pi kernels; help the user find it early
# rather than failing inside OpenOCD with something cryptic.
if command -v gpioinfo >/dev/null 2>&1; then
    CHIP=$(gpioinfo 2>/dev/null | awk '/^gpiochip/{c=$1} /GPIO24/{print c; exit}' | tr -d ':')
    if [[ -n "${CHIP:-}" ]]; then
        NUM="${CHIP#gpiochip}"
        echo "GPIO24 lives on $CHIP -- openocd_pi5.cfg must say: adapter gpio chip $NUM"
    fi
fi

echo "flashing $ELF ..."
openocd -f "$HERE/openocd_pi5.cfg" \
        -c "program \"$ELF\" verify reset exit"

echo "done. The CLI should enumerate over USB-C in a second or two."
