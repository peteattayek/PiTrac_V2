#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""
lut_from_controller.py -- Generate src/strobe_lut.h and src/strobe_lut.c from
a Faceplate workbench CONTROLLER.json (SHOT_PATH_PLAN.md WP1.3).

Every bin is validated against the firmware's electrical and timing rules BEFORE
rounding widths to integer microseconds:
  - active pulse count >= 1
  - each active pulse width in [5.0, 100.0] us
  - inter-pulse gap >= 150 us at the bin ceiling (v = bin + 1 m/s)
  - burst charge at 9.0 A (clamp-limited to 137 us) <= 6.0 mC
  - total burst duration <= 150 ms at the bin floor (v = bin m/s)
  - slot 0 active flag recorded (required for two-stage fast-start per D5/D8)

Any bin breaking a rule is flagged with explicit reason bits in the generated
table so firmware rejects it to the D4 upstream-driver fallback and reports why.

Usage:
  python tools/lut_from_controller.py <CONTROLLER.json> [--out-dir src] [--check]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import pathlib
import sys
from typing import Any, Dict, List, Tuple

LUT_BIN_MAX = 100
LUT_SLOTS = 10

MIN_WIDTH_US = 5.0
ACTIVE_MIN_WIDTH_US = 10
MAX_WIDTH_US = 100.0
HW_CLAMP_US = 137.0
MIN_GAP_US = 150
MAX_CHARGE_MC = 6.0
TARGET_CURRENT_A = 9.0
MAX_SPAN_US = 150000
WATCH_MAX_US = 30000
LIVE_POST_US = 200
TAIL_MIN_SLACK_US = 2000
PIO_STARTUP_US = 3
PIO_IRQ_AFTER_LAST_US = 8

# Aperiodic non-overlapping physical gap table (micrometers) for slots 0..9.
# Verified in Pi V2PulseMatcher (72/72 subsets kMatchedExact, 0 shift ties).
NONUNIFORM_GAPS_UM = (54000, 60000, 96000, 58000, 82000, 64000, 90000, 56000, 76000)
SLOT_POS_UM = (0, 54000, 114000, 210000, 268000, 350000, 414000, 504000, 560000, 636000)
BASE_SPACING_UM = NONUNIFORM_GAPS_UM[0]

# Reason bitmask values (must match strobe_lut.h)
LUT_BIN_OK = 0x00
LUT_BIN_MISSING = 0x01
LUT_BIN_EMPTY = 0x02
LUT_BIN_WIDTH = 0x04
LUT_BIN_GAP = 0x08
LUT_BIN_CHARGE = 0x10
LUT_BIN_SPAN = 0x20
LUT_BIN_NO_SLOT0 = 0x40

REASON_NAMES = (
    (LUT_BIN_MISSING, "MISSING"),
    (LUT_BIN_EMPTY, "EMPTY"),
    (LUT_BIN_WIDTH, "WIDTH"),
    (LUT_BIN_GAP, "GAP"),
    (LUT_BIN_CHARGE, "CHARGE"),
    (LUT_BIN_SPAN, "SPAN"),
    (LUT_BIN_NO_SLOT0, "NO_SLOT0"),
)


def fmt_reasons(flags: int) -> str:
    if flags == 0:
        return "OK"
    return "|".join(name for bit, name in REASON_NAMES if flags & bit)


def evaluate_bin(
    bin_mps: int,
    raw_widths: List[float],
    slot_pos_um: Tuple[int, ...],
) -> Tuple[List[int], int]:
    """Validate one speed bin against firmware limits and return (widths_u8, flags)."""
    widths_u8 = [0] * LUT_SLOTS
    flags = LUT_BIN_OK

    if len(raw_widths) != LUT_SLOTS:
        return widths_u8, LUT_BIN_EMPTY

    active: List[Tuple[int, float, int]] = []
    for k, w in enumerate(raw_widths):
        wf = float(w)
        if wf <= 0.0:
            widths_u8[k] = 0
            continue
        if wf < MIN_WIDTH_US or wf > MAX_WIDTH_US:
            flags |= LUT_BIN_WIDTH
        wi = int(round(wf))
        if wf >= MIN_WIDTH_US and wi < ACTIVE_MIN_WIDTH_US:
            wi = ACTIVE_MIN_WIDTH_US
        wi = max(0, min(255, wi))
        widths_u8[k] = wi
        active.append((k, wf, wi))

    if not active:
        return widths_u8, LUT_BIN_EMPTY

    if active[0][0] != 0:
        flags |= LUT_BIN_NO_SLOT0

    # Charge check on rounded/floored integer widths (worst-case clamped at HW_CLAMP_US)
    charge_mc = sum(min(float(wi), HW_CLAMP_US) * TARGET_CURRENT_A / 1000.0 for _, _, wi in active)
    if charge_mc > MAX_CHARGE_MC + 1e-6:
        flags |= LUT_BIN_CHARGE

    # Check inter-pulse gaps at bin ceiling (fastest speed in bin -> tightest gap)
    v_fast = float(bin_mps + 1)
    t_fast = [int(round(slot_pos_um[k] / v_fast)) for k, _, _ in active]
    for i in range(len(active) - 1):
        w_i = active[i][2]
        gap = t_fast[i + 1] - t_fast[i] - w_i
        if gap < MIN_GAP_US:
            flags |= LUT_BIN_GAP
            break

    # Check total PIO duration at bin floor (slowest speed in bin -> longest span),
    # including any Phase B tail-slack shift applied at runtime.
    v_slow = float(max(bin_mps, 1))
    t_slow_abs = [int(round(slot_pos_um[k] / v_slow)) for k, _, _ in active]
    t_slow = [t - t_slow_abs[0] for t in t_slow_abs]
    n_watched = 0
    for t in t_slow:
        if t < WATCH_MAX_US:
            n_watched += 1
        else:
            break
    if 0 < n_watched < len(t_slow):
        last_end = t_slow[n_watched - 1] + 4 + active[n_watched - 1][2]
        freeze_rel = max(WATCH_MAX_US, last_end + LIVE_POST_US)
        min_next_t_rise = freeze_rel + TAIL_MIN_SLACK_US - 4
        if t_slow[n_watched] < min_next_t_rise:
            delta = min_next_t_rise - t_slow[n_watched]
            t_slow = [t + (delta if idx >= n_watched else 0) for idx, t in enumerate(t_slow)]
    span_us = t_slow[-1] + active[-1][2]
    dur_us = PIO_STARTUP_US + span_us + PIO_IRQ_AFTER_LAST_US
    if dur_us > MAX_SPAN_US:
        flags |= LUT_BIN_SPAN

    return widths_u8, flags


def render_files(data: Dict[str, Any], sha256_hex: str) -> Tuple[str, str, Dict[str, Any]]:
    settings = data["settings"]
    source_spacing_um = int(round(float(settings["spacing_mm"]) * 1000.0))
    spacing_um = BASE_SPACING_UM
    readiness_us = int(round(float(settings.get("readiness_us", 0.0))))
    delay_us = int(round(float(settings.get("delay_us", 0.0))))

    hands_in = data["hands"]
    tables: Dict[str, List[Tuple[List[int], int]]] = {}
    summary: Dict[str, Any] = {
        "sha256": sha256_hex,
        "source_spacing_um": source_spacing_um,
        "spacing_um": spacing_um,
        "readiness_us": readiness_us,
        "delay_us": delay_us,
        "hands": {},
    }

    for hand in ("RH", "LH"):
        by_bin: Dict[int, List[float]] = {}
        for bin_idx, entry in hands_in[hand]["lut_items"]:
            by_bin[int(bin_idx)] = list(entry["pulse_width_us"])

        rows: List[Tuple[List[int], int]] = []
        valid_strict = 0
        valid_any_slot = 0
        rejected: List[Tuple[int, str]] = []
        for b in range(LUT_BIN_MAX + 1):
            if b not in by_bin:
                rows.append(([0] * LUT_SLOTS, LUT_BIN_MISSING))
                continue
            w_u8, fl = evaluate_bin(b, by_bin[b], SLOT_POS_UM)
            rows.append((w_u8, fl))
            if fl == 0:
                valid_strict += 1
                valid_any_slot += 1
            elif (fl & ~LUT_BIN_NO_SLOT0) == 0:
                valid_any_slot += 1
                rejected.append((b, fmt_reasons(fl)))
            else:
                rejected.append((b, fmt_reasons(fl)))
        tables[hand] = rows
        summary["hands"][hand] = {
            "present": len(by_bin),
            "valid_strict": valid_strict,
            "valid_excluding_slot0": valid_any_slot,
            "flagged_present": rejected,
        }

    h_text = f"""// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// strobe_lut.h -- Compiled strobe LUT generated by tools/lut_from_controller.py.
// Do not hand-edit; regenerate from CONTROLLER.json (SHOT_PATH_PLAN.md WP1.3).

#ifndef PITRAC_STROBE_LUT_H
#define PITRAC_STROBE_LUT_H

#include <stddef.h>
#include <stdint.h>

#define STROBE_LUT_BIN_MAX      {LUT_BIN_MAX}u
#define STROBE_LUT_SLOTS        {LUT_SLOTS}u
#define STROBE_LUT_SPACING_UM   {spacing_um}u   // aperiodic base min gap (source CONTROLLER.json: {source_spacing_um} um)
#define STROBE_LUT_MIN_WIDTH_US {ACTIVE_MIN_WIDTH_US}u      // minimum active LUT pulse width floor (us)
#define STROBE_LUT_READINESS_US {readiness_us}u
#define STROBE_LUT_DELAY_US     {delay_us}u
#define STROBE_LUT_SOURCE_SHA256 "{sha256_hex}"

typedef enum {{
    STROBE_HAND_RH = 0,
    STROBE_HAND_LH = 1,
    STROBE_HAND__COUNT = 2,
}} strobe_hand_t;

// Per-bin validation reason bits (0 = passes every firmware rule including slot 0).
#define STROBE_LUT_F_OK       0x00u
#define STROBE_LUT_F_MISSING  0x01u   // bin absent from CONTROLLER.json
#define STROBE_LUT_F_EMPTY    0x02u   // zero active pulses in bin
#define STROBE_LUT_F_WIDTH    0x04u   // raw pulse width outside [5, 100] us
#define STROBE_LUT_F_GAP      0x08u   // inter-pulse gap < 150 us at bin ceiling
#define STROBE_LUT_F_CHARGE   0x10u   // burst charge > 6.0 mC at 9 A
#define STROBE_LUT_F_SPAN     0x20u   // burst duration > 150 ms at bin floor
#define STROBE_LUT_F_NO_SLOT0 0x40u   // slot 0 disabled (breaks fast-start D5/D8)

// All hard electrical/timing violations (excludes NO_SLOT0).
#define STROBE_LUT_F_HARD_MASK \\
    (STROBE_LUT_F_MISSING | STROBE_LUT_F_EMPTY | STROBE_LUT_F_WIDTH | \\
     STROBE_LUT_F_GAP | STROBE_LUT_F_CHARGE | STROBE_LUT_F_SPAN)

typedef struct {{
    uint8_t width_us[STROBE_LUT_SLOTS];  // 0 = disabled slot
    uint8_t flags;                       // STROBE_LUT_F_* bitmask
}} strobe_lut_bin_t;

const strobe_lut_bin_t *strobe_lut_get(strobe_hand_t hand, uint32_t bin_mps);
uint32_t strobe_lut_slot_pos_um(size_t slot_idx);
const char *strobe_lut_source_sha256(void);

#endif // PITRAC_STROBE_LUT_H
"""

    pos_str = ", ".join(f"{p}u" for p in SLOT_POS_UM)
    c_lines: List[str] = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "// Copyright (C) 2026 PiTrac contributors",
        "// strobe_lut.c -- Generated by tools/lut_from_controller.py. Do not hand-edit.",
        f"// Source CONTROLLER.json SHA-256: {sha256_hex}",
        "",
        '#include "strobe_lut.h"',
        "#include <stddef.h>",
        "",
        "static const uint32_t k_slot_pos_um[STROBE_LUT_SLOTS] = {",
        f"    {pos_str}",
        "};",
        "",
        "static const strobe_lut_bin_t k_lut[STROBE_HAND__COUNT][STROBE_LUT_BIN_MAX + 1u] = {",
    ]
    for hand_idx, hand in enumerate(("RH", "LH")):
        c_lines.append(f"    [{hand_idx}] = {{ // {hand}")
        for b, (w_u8, fl) in enumerate(tables[hand]):
            w_str = ", ".join(f"{w:3d}u" for w in w_u8)
            c_lines.append(f"        [{b:3d}] = {{ {{ {w_str} }}, 0x{fl:02X}u }}, // {fmt_reasons(fl)}")
        c_lines.append("    },")
    c_lines.extend([
        "};",
        "",
        "const strobe_lut_bin_t *strobe_lut_get(strobe_hand_t hand, uint32_t bin_mps) {",
        "    if ((unsigned)hand >= STROBE_HAND__COUNT || bin_mps > STROBE_LUT_BIN_MAX) return NULL;",
        "    return &k_lut[hand][bin_mps];",
        "}",
        "",
        "uint32_t strobe_lut_slot_pos_um(size_t slot_idx) {",
        "    return (slot_idx < STROBE_LUT_SLOTS) ? k_slot_pos_um[slot_idx] : 0u;",
        "}",
        "",
        "const char *strobe_lut_source_sha256(void) {",
        "    return STROBE_LUT_SOURCE_SHA256;",
        "}",
        "",
    ])
    return h_text, "\n".join(c_lines), summary


def main(argv: List[str]) -> int:
    ap = argparse.ArgumentParser(description="Generate compiled C strobe LUT from CONTROLLER.json")
    ap.add_argument("controller_json", type=pathlib.Path, help="Path to CONTROLLER.json")
    ap.add_argument("--out-dir", type=pathlib.Path, default=pathlib.Path("src"), help="Output directory")
    ap.add_argument("--check", action="store_true", help="Verify generated files match on disk without writing")
    args = ap.parse_args(argv)

    raw_bytes = args.controller_json.read_bytes()
    sha256_hex = hashlib.sha256(raw_bytes).hexdigest()
    data = json.loads(raw_bytes.decode("utf-8"))
    h_text, c_text, summary = render_files(data, sha256_hex)

    h_path = args.out_dir / "strobe_lut.h"
    c_path = args.out_dir / "strobe_lut.c"

    print(f"CONTROLLER.json SHA-256 : {summary['sha256']}")
    print(
        f"settings                : spacing={summary['spacing_um']} um, "
        f"readiness={summary['readiness_us']} us, delay={summary['delay_us']} us"
    )
    for hand in ("RH", "LH"):
        hs = summary["hands"][hand]
        print(
            f"hand {hand}: present={hs['present']}, valid_strict={hs['valid_strict']}, "
            f"valid_excl_slot0={hs['valid_excluding_slot0']}, flagged={len(hs['flagged_present'])}"
        )
        for b, why in hs["flagged_present"]:
            print(f"  bin {b:3d} m/s: {why}")

    if args.check:
        ok = True
        for path, expected in ((h_path, h_text), (c_path, c_text)):
            if not path.exists() or path.read_text(encoding="utf-8") != expected:
                print(f"OUT OF DATE: {path}", file=sys.stderr)
                ok = False
        return 0 if ok else 1

    args.out_dir.mkdir(parents=True, exist_ok=True)
    h_path.write_text(h_text, encoding="utf-8", newline="\n")
    c_path.write_text(c_text, encoding="utf-8", newline="\n")
    print(f"Wrote {h_path} and {c_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
