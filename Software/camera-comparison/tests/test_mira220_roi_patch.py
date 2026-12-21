# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Offline sanity checks for the Mira220 vertical ROI driver patch & installer hook."""

from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
PATCH_PATH = ROOT / "patches" / "mira220-vertical-roi.patch"
INSTALLER_PATH = ROOT / "scripts" / "install-mira220.sh"


class TestMira220VerticalRoiPatch(unittest.TestCase):
    def test_patch_is_clean_lf_unified_diff_with_valid_hunk_counts(self) -> None:
        raw = PATCH_PATH.read_bytes()
        self.assertGreater(len(raw), 500)
        self.assertNotIn(b"\r\n", raw, "Driver patch must use LF line endings")
        text = raw.decode("utf-8")
        self.assertIn("diff --git a/mira220.c b/mira220.c\n", text)
        self.assertIn("--- a/mira220.c\n+++ b/mira220.c\n", text)

        lines = text.splitlines()
        hunk_re = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
        hunk_count = 0
        i = 0
        while i < len(lines):
            m = hunk_re.match(lines[i])
            if not m:
                i += 1
                continue
            hunk_count += 1
            old_expected = int(m.group(2)) if m.group(2) is not None else 1
            new_expected = int(m.group(4)) if m.group(4) is not None else 1
            i += 1
            old_seen = 0
            new_seen = 0
            while i < len(lines) and not lines[i].startswith(("@@ ", "diff --git ")):
                line = lines[i]
                if line.startswith("+"):
                    new_seen += 1
                elif line.startswith("-"):
                    old_seen += 1
                elif line.startswith(" "):
                    old_seen += 1
                    new_seen += 1
                elif line == r"\ No newline at end of file":
                    pass
                else:
                    self.fail(f"Unexpected diff line inside hunk {hunk_count}: {line!r}")
                i += 1
            self.assertEqual(old_seen, old_expected, f"Hunk {hunk_count} old line count mismatch")
            self.assertEqual(new_seen, new_expected, f"Hunk {hunk_count} new line count mismatch")
        self.assertGreaterEqual(hunk_count, 5)

    def test_patch_enforces_active_array_vstart_offset_and_selection_ops(self) -> None:
        text = PATCH_PATH.read_text(encoding="utf-8")
        self.assertIn("+.set_selection = mira220_set_selection,".replace("+.", "+\t."), text)
        self.assertIn("static int mira220_set_selection(", text)
        self.assertIn("crop->top - (s32)MIRA220_PIXEL_ARRAY_TOP", text)
        self.assertIn("MIRA220_MIN_ROI_HEIGHT", text)
        self.assertIn("mira220_update_ctrls_for_height(", text)
        self.assertIn("mira220_clamp_roi_top(crop->top, crop->height)", text)
        self.assertIn("-\t * TODO: Use the crop rectangle sizes", text)

    def test_installer_applies_patch_and_records_patch_sha(self) -> None:
        raw = INSTALLER_PATH.read_bytes()
        self.assertNotIn(b"\r\n", raw, "install-mira220.sh must use LF line endings")
        text = raw.decode("utf-8")
        self.assertIn("mira220-vertical-roi.patch", text)
        idx_checkout = text.index('checkout --detach "$COMMIT"')
        idx_apply = text.index('apply --check "$PATCH_FILE"')
        idx_build = text.index('build_module "$src" "$build" "$kernel"')
        self.assertLess(idx_checkout, idx_apply)
        self.assertLess(idx_apply, idx_build)
        self.assertIn("patch_sha=%s", text)
        self.assertIn("ownership[patch_sha]", text)

        git_bash = pathlib.Path(r"C:\Program Files\Git\bin\bash.exe")
        bash = str(git_bash) if git_bash.exists() else shutil.which("bash")
        if bash:
            res = subprocess.run([bash, "-n", str(INSTALLER_PATH)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)


if __name__ == "__main__":
    unittest.main()
