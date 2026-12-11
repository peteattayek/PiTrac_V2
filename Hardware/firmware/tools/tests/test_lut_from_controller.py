#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Unit tests for tools/lut_from_controller.py (both schemas & fail-closed guards)."""

from __future__ import annotations

import copy
import hashlib
import json
import math
import pathlib
import sys
import tempfile
import unittest

TOOLS_DIR = pathlib.Path(__file__).resolve().parents[1]
SRC_DIR = TOOLS_DIR.parent / "src"
sys.path.insert(0, str(TOOLS_DIR))

import lut_from_controller as lfc  # noqa: E402


def _make_v169_payload() -> dict:
    rh = {str(b): [10, 10, 20, 30, 40, 0, 0, 0, 0, 0] for b in range(4, 96)}
    return {
        "schema": lfc.FW169_APERIODIC_SCHEMA,
        "scene_name": "unit_test_12deg",
        "scene_revision": "0" * 64,
        "theta_deg": 12.0,
        "strobe_pitch_deg": -16.0,
        "focus_mm": {"CAM0": 385.4, "CAM1": 399.7},
        "readiness_us": 250.0,
        "slot_positions_um": list(lfc.SLOT_POS_UM),
        "nonuniform_gaps_um": list(lfc.NONUNIFORM_GAPS_UM),
        "hands": {"RH": rh, "LH": copy.deepcopy(rh)},
    }


def _make_legacy_payload() -> dict:
    items = [[25, {"pulse_width_us": [7.4, 8.6, 20.1, 26.2, 36.0, 0, 0, 0, 0, 0]}]]
    return {
        "settings": {
            "spacing_mm": 47.331,
            "readiness_us": 25.0,
            "delay_us": 0.0,
        },
        "hands": {
            "RH": {"lut_items": items},
            "LH": {"lut_items": copy.deepcopy(items)},
        },
    }


class LutFromControllerTests(unittest.TestCase):
    def test_v169_schema_render_and_check_roundtrip(self) -> None:
        payload = _make_v169_payload()
        raw = json.dumps(payload).encode("utf-8")
        sha = hashlib.sha256(raw).hexdigest()
        h_text, c_text, summary = lfc.render_files(payload, sha)

        self.assertEqual(summary["schema"], lfc.FW169_APERIODIC_SCHEMA)
        self.assertEqual(summary["spacing_um"], 54000)
        self.assertEqual(summary["source_spacing_um"], 54000)
        self.assertEqual(summary["readiness_us"], 250)
        self.assertEqual(summary["delay_us"], 0)
        for hand in ("RH", "LH"):
            self.assertEqual(summary["hands"][hand]["present"], 92)
            self.assertEqual(summary["hands"][hand]["valid_strict"], 92)
            self.assertEqual(summary["hands"][hand]["flagged_present"], [])
        self.assertIn("#define STROBE_LUT_READINESS_US 250u", h_text)
        self.assertIn(f'#define STROBE_LUT_SOURCE_SHA256 "{sha}"', h_text)
        self.assertNotIn("\r", h_text)
        self.assertNotIn("\r", c_text)

        with tempfile.TemporaryDirectory(prefix="pitrac_lut_test_") as td:
            tdp = pathlib.Path(td)
            jpath = tdp / "CONTROLLER_FW169.json"
            jpath.write_bytes(raw)
            out_dir = tdp / "out"
            self.assertEqual(lfc.main([str(jpath), "--out-dir", str(out_dir)]), 0)
            self.assertEqual(lfc.main([str(jpath), "--out-dir", str(out_dir), "--check"]), 0)
            # CRLF checkout normalization (.gitattributes *.c/*.h text + core.autocrlf=true):
            # --check must still pass when git checks out generated C/H files with CRLF.
            h_file = out_dir / "strobe_lut.h"
            c_file = out_dir / "strobe_lut.c"
            h_file.write_bytes(h_file.read_bytes().replace(b"\n", b"\r\n"))
            c_file.write_bytes(c_file.read_bytes().replace(b"\n", b"\r\n"))
            self.assertEqual(lfc.main([str(jpath), "--out-dir", str(out_dir), "--check"]), 0)
            # Mutate one byte -> --check MUST fail (rc == 1).
            h_file.write_bytes(h_file.read_bytes().replace(b"250u", b"251u", 1))
            self.assertEqual(lfc.main([str(jpath), "--out-dir", str(out_dir), "--check"]), 1)

    def test_legacy_schema_backwards_compat(self) -> None:
        payload = _make_legacy_payload()
        raw = json.dumps(payload).encode("utf-8")
        sha = hashlib.sha256(raw).hexdigest()
        h_text, c_text, summary = lfc.render_files(payload, sha)
        self.assertEqual(summary["schema"], "legacy-controller-v1")
        self.assertEqual(summary["spacing_um"], 54000)
        self.assertEqual(summary["source_spacing_um"], 47331)
        self.assertEqual(summary["readiness_us"], 25)
        self.assertEqual(summary["hands"]["RH"]["valid_strict"], 1)
        # 7.4 and 8.6 >= 5.0 us must floor to 10 us active width.
        self.assertIn("10u,  10u,  20u,  26u,  36u", c_text)
        self.assertIn("#define STROBE_LUT_READINESS_US 25u", h_text)

    def test_fail_closed_on_bad_schema_positions_gaps_and_bins(self) -> None:
        base = _make_v169_payload()

        bad_schema = copy.deepcopy(base)
        bad_schema["schema"] = "pitrac-fw999-unknown"
        with self.assertRaises(ValueError):
            lfc.render_files(bad_schema, "0" * 64)

        bad_pos = copy.deepcopy(base)
        bad_pos["slot_positions_um"][1] = 55000
        with self.assertRaises(ValueError):
            lfc.render_files(bad_pos, "0" * 64)

        bad_gaps = copy.deepcopy(base)
        bad_gaps["nonuniform_gaps_um"][0] = 53000
        with self.assertRaises(ValueError):
            lfc.render_files(bad_gaps, "0" * 64)

        bad_bool_pos = copy.deepcopy(base)
        bad_bool_pos["slot_positions_um"][0] = False
        with self.assertRaises(ValueError):
            lfc.render_files(bad_bool_pos, "0" * 64)

        bad_bin_oob = copy.deepcopy(base)
        bad_bin_oob["hands"]["RH"]["101"] = [10, 10, 20, 30, 40, 0, 0, 0, 0, 0]
        with self.assertRaises(ValueError):
            lfc.render_files(bad_bin_oob, "0" * 64)

        bad_bin_dup = copy.deepcopy(base)
        bad_bin_dup["hands"]["RH"]["04"] = [10, 10, 20, 30, 40, 0, 0, 0, 0, 0]
        with self.assertRaises(ValueError):
            lfc.render_files(bad_bin_dup, "0" * 64)

        bad_neg_w = copy.deepcopy(base)
        bad_neg_w["hands"]["RH"]["25"][0] = -1
        with self.assertRaises(ValueError):
            lfc.render_files(bad_neg_w, "0" * 64)

        bad_nan_w = copy.deepcopy(base)
        bad_nan_w["hands"]["RH"]["25"][0] = float("nan")
        with self.assertRaises(ValueError):
            lfc.render_files(bad_nan_w, "0" * 64)

        bad_bool_w = copy.deepcopy(base)
        bad_bool_w["hands"]["RH"]["25"][0] = True
        with self.assertRaises(ValueError):
            lfc.render_files(bad_bool_w, "0" * 64)

        # CLI main() must return rc == 2 on invalid JSON schema.
        with tempfile.TemporaryDirectory(prefix="pitrac_lut_bad_") as td:
            jpath = pathlib.Path(td) / "bad.json"
            jpath.write_text(json.dumps(bad_pos), encoding="utf-8")
            self.assertEqual(
                lfc.main([str(jpath), "--out-dir", td, "--check"]),
                2,
            )

    def test_evaluate_bin_rules_and_c_llround_parity(self) -> None:
        # C llround half-away-from-zero: 54000 / 96 = 562.5 -> 563 (not Python banker's 562).
        self.assertEqual(lfc._llround_nonneg(54000.0 / 96.0), 563)
        self.assertEqual(lfc._llround_nonneg(9.5), 10)
        self.assertEqual(lfc._llround_nonneg(10.5), 11)
        self.assertEqual(lfc._llround_nonneg(math.nextafter(0.5, 0.0)), 0)

        # Width below 5 us -> WIDTH; in [5, 10) -> floored to 10 us & OK; > 100 -> WIDTH.
        w_low, fl_low = lfc.evaluate_bin(25, [4.9, 10, 20, 30, 40, 0, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertEqual(fl_low, lfc.LUT_BIN_WIDTH)
        self.assertEqual(w_low[0], 5)

        w_flr, fl_flr = lfc.evaluate_bin(25, [5.0, 9.4, 20, 30, 40, 0, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertEqual(fl_flr, lfc.LUT_BIN_OK)
        self.assertEqual(w_flr[:5], [10, 10, 20, 30, 40])

        _, fl_hi = lfc.evaluate_bin(25, [10, 10, 20, 30, 100.1, 0, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertEqual(fl_hi, lfc.LUT_BIN_WIDTH)

        # Charge > 6.0 mC (7 x 100 us = 6.3 mC @ 9 A) -> CHARGE.
        _, fl_ch = lfc.evaluate_bin(25, [100, 100, 100, 100, 100, 100, 100, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertTrue(bool(fl_ch & lfc.LUT_BIN_CHARGE))

        # Span > 150 ms (bin 2, slot 4 = 268 mm / 2 m/s = 134 ms -> OK; slot 5 = 350 mm / 2 = 175 ms -> SPAN).
        _, fl_sp_ok = lfc.evaluate_bin(2, [10, 10, 20, 30, 40, 0, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertEqual(fl_sp_ok, lfc.LUT_BIN_OK)
        _, fl_sp_bad = lfc.evaluate_bin(2, [10, 10, 20, 30, 40, 40, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertTrue(bool(fl_sp_bad & lfc.LUT_BIN_SPAN))

        # Empty and NO_SLOT0.
        _, fl_emp = lfc.evaluate_bin(25, [0] * 10, lfc.SLOT_POS_UM)
        self.assertEqual(fl_emp, lfc.LUT_BIN_EMPTY)
        _, fl_ns0 = lfc.evaluate_bin(25, [0, 0, 20, 30, 40, 0, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertEqual(fl_ns0, lfc.LUT_BIN_NO_SLOT0)

        # Negative / NaN / bool widths rejected cleanly via WIDTH flag.
        _, fl_nan = lfc.evaluate_bin(25, [float("nan"), 10, 20, 30, 40, 0, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertTrue(bool(fl_nan & lfc.LUT_BIN_WIDTH))
        _, fl_neg = lfc.evaluate_bin(25, [-5.0, 10, 20, 30, 40, 0, 0, 0, 0, 0], lfc.SLOT_POS_UM)
        self.assertTrue(bool(fl_neg & lfc.LUT_BIN_WIDTH))

    def test_cli_rejects_ambiguous_or_unrepresentable_input_without_writing(self) -> None:
        p = _make_v169_payload()
        text = json.dumps(p)
        legacy = _make_legacy_payload()
        legacy["hands"]["RH"]["lut_items"] = [None]
        with tempfile.TemporaryDirectory() as td:
            src = pathlib.Path(td) / "in.json"
            out = pathlib.Path(td) / "out"
            for label, raw in (
                ("duplicate bin", text.replace('"4":', '"4": [], "4":', 1)),
                ("duplicate readiness", text.replace('"readiness_us":', '"readiness_us": 0, "readiness_us":')),
                ("missing readiness", json.dumps({k: v for k, v in p.items() if k != "readiness_us"})),
                ("readiness overflow", json.dumps(dict(p, readiness_us=2**32))),
                ("delay overflow", json.dumps(dict(p, delay_us=2**32))),
                ("oversized integer width", text.replace("[10, 10, 20", "[" + "9"*400 + ", 10, 20", 1)),
                ("invalid legacy pair", json.dumps(legacy)),
            ):
                with self.subTest(label=label):
                    src.write_text(raw, encoding="utf-8")
                    self.assertEqual(lfc.main([str(src), "--out-dir", str(out)]), 2)
                    self.assertFalse(out.exists())

    def test_shipping_strobe_lut_header_sanity(self) -> None:
        h_text = (SRC_DIR / "strobe_lut.h").read_text(encoding="utf-8")
        self.assertIn("#define STROBE_LUT_SPACING_UM   54000u", h_text)
        self.assertIn("#define STROBE_LUT_MIN_WIDTH_US 10u", h_text)
        self.assertIn("#define STROBE_LUT_READINESS_US 250u", h_text)
        self.assertIn(
            '#define STROBE_LUT_SOURCE_SHA256 "4af46c8b576b6fdc90b3ed18178713067c0d04e52249beb89bddc76c7de248c1"',
            h_text,
        )


if __name__ == "__main__":
    unittest.main()
