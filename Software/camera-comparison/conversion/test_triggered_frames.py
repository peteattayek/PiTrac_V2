# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
from pathlib import Path
import tempfile
import unittest

from .convert import ConversionError
from .triggered_frames import free_running_after_ready, main, parse_log, report, stats

W, H, STRIDE = 8, 4, 16
SIZE = STRIDE * H


def line(seq: int, ts: str, used: int = SIZE) -> str:
    return (f"cap dqbuf: 0 seq: {seq:6d} bytesused: {used} ts: {ts} delta: 11.226 ms "
            "fps: 89.08 (ts-monotonic, ts-src-eof)")


def frame_bytes(value: int) -> bytes:
    # Each row: W pixels of value, then padding the converter must drop.
    return (bytes([value]) * W + b"\xee" * (STRIDE - W)) * H


class Capture:
    """Three free-running frames 11.2 ms apart, READY, then two triggers seconds apart."""

    times = ("100.000000", "100.011200", "100.022400", "103.500000", "107.250000")
    ready = "100.300000"

    def __init__(self, root: Path, frames: int = 5, extra: bytes = b"") -> None:
        self.root = root
        self.log = root / "capture.log"
        self.raw = root / "mira220.raw"
        self.log.write_text("VIDIOC_STREAMON returned 0 (Success)\n" +
                            "\n".join(line(i, t) for i, t in enumerate(self.times)) + "\n")
        self.raw.write_bytes(b"".join(frame_bytes(10 * (i + 1)) for i in range(frames)) + extra)

    def run(self, **overrides) -> list[str]:
        args = dict(log=self.log, raw=self.raw, out=self.root, ready=self.ready,
                    width=W, height=H, stride=STRIDE, sizeimage=SIZE, fourcc="GREY")
        args.update(overrides)
        return report(**args)

    def tsv(self, name: str) -> list[list[str]]:
        return [row.split("\t") for row in (self.root / name).read_text().splitlines()]


class ParseTests(unittest.TestCase):
    def test_classifies_by_ready_time_and_keeps_order(self) -> None:
        text = "\n".join(line(i, t) for i, t in enumerate(Capture.times))
        frames = parse_log(text, 100_300_000)
        self.assertEqual([f.triggered for f in frames], [False, False, False, True, True])
        self.assertEqual([f.index for f in frames], list(range(5)))
        self.assertIsNone(frames[0].gap_us)
        self.assertEqual(frames[1].gap_us, 11_200)
        self.assertEqual(frames[4].gap_us, 3_750_000)

    def test_rejects_partial_writes_and_backwards_time(self) -> None:
        with self.assertRaises(ConversionError):
            parse_log(line(0, "1.000000") + "\n2240000 != 1000\n", 0)
        with self.assertRaises(ConversionError):
            parse_log(line(0, "2.000000") + "\n" + line(1, "1.000000"), 0)

    def test_free_running_after_ready_needs_five_fast_frames(self) -> None:
        def frames(gaps_ms: list[float]) -> list:
            t, text = 10.0, [line(0, "10.000000")]
            for i, gap in enumerate(gaps_ms, 1):
                t += gap / 1000
                text.append(line(i, f"{t:.6f}"))
            return parse_log("\n".join(text), 9_000_000)
        self.assertTrue(free_running_after_ready(frames([11.2] * 4)))
        self.assertFalse(free_running_after_ready(frames([11.2] * 3)))
        self.assertFalse(free_running_after_ready(frames([11.2, 11.2, 900, 11.2, 11.2])))


class ReportTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_triggered_frames_become_pgms_without_row_padding(self) -> None:
        cap = Capture(self.root)
        lines = cap.run()
        first = (self.root / "trigger-01.pgm").read_bytes()
        self.assertEqual(first, f"P5\n{W} {H}\n255\n".encode() + bytes([40]) * (W * H))
        self.assertEqual((self.root / "trigger-02.pgm").read_bytes()[-1], 50)
        self.assertFalse((self.root / "trigger-03.pgm").exists())
        rows = cap.tsv("frames.tsv")
        self.assertEqual([r[4] for r in rows[1:]], ["free-running"] * 3 + ["triggered"] * 2)
        self.assertEqual(rows[4][5:8], ["trigger-01.pgm", "40.00", "40"])
        summary = dict(cap.tsv("summary.tsv"))
        self.assertEqual(summary["triggered_frames"], "2")
        self.assertEqual(summary["triggered_frames_converted"], "2")
        self.assertEqual(summary["short_frames"], "0")
        self.assertEqual(summary["missing_frames"], "0")
        self.assertEqual(summary["trailing_bytes"], "0")
        self.assertEqual(summary["raw_complete"], "yes")
        self.assertEqual(summary["free_running_frames"], "3")
        self.assertEqual(summary["free_running_median_interval_ms"], "11.200")
        self.assertEqual(summary["first_triggered_after_ready_s"], "3.200")
        self.assertEqual(summary["free_running_after_ready"], "no")
        self.assertIn("triggered frame: seq 4, device time 107.250000 s, 3.750 s after the previous frame",
                      lines)

    def test_short_raw_file_reports_frames_it_cannot_convert(self) -> None:
        cap = Capture(self.root, frames=4, extra=b"\x01" * 7)
        cap.run()
        self.assertTrue((self.root / "trigger-01.pgm").exists())
        self.assertFalse((self.root / "trigger-02.pgm").exists())
        rows = cap.tsv("summary.tsv")
        summary = dict(r for r in rows if r[0] != "note")
        self.assertEqual(summary["raw_complete"], "no")
        self.assertEqual(summary["missing_frames"], "1")
        self.assertEqual(summary["trailing_bytes"], "7")
        self.assertEqual(summary["triggered_frames_converted"], "1")
        notes = [v for k, v in rows if k == "note"]
        self.assertIn("the raw file holds 4 whole frames of 5 logged; "
                      "the missing ones are reported but not converted", notes)
        self.assertIn("7 trailing bytes of a partial frame are ignored", notes)

    def test_short_frame_tracks_real_byte_offsets_and_marks_incomplete(self) -> None:
        # Frame 1 (free-running) is short (16 bytes instead of SIZE=64), followed by full frames.
        # Subsequent triggered frames MUST be read from their real cumulative byte offsets, not shifted.
        log = self.root / "capture.log"
        raw = self.root / "mira220.raw"
        sizes = [SIZE, 16, SIZE, SIZE, SIZE]
        log.write_text(
            "\n".join(line(i, t, used=u) for i, (t, u) in enumerate(zip(Capture.times, sizes))) + "\n",
            encoding="utf-8",
        )
        raw.write_bytes(
            frame_bytes(10) + b"\xaa" * 16 + frame_bytes(30) + frame_bytes(40) + frame_bytes(50)
        )
        report(log, raw, self.root, Capture.ready, W, H, STRIDE, SIZE, "GREY")
        self.assertEqual((self.root / "trigger-01.pgm").read_bytes(),
                         f"P5\n{W} {H}\n255\n".encode() + bytes([40]) * (W * H))
        self.assertEqual((self.root / "trigger-02.pgm").read_bytes(),
                         f"P5\n{W} {H}\n255\n".encode() + bytes([50]) * (W * H))
        summary = dict(r for r in [l.split("\t") for l in (self.root / "summary.tsv").read_text().splitlines()] if r[0] != "note")
        self.assertEqual(summary["short_frames"], "1")
        self.assertEqual(summary["frames_in_raw"], "4")
        self.assertEqual(summary["raw_complete"], "no")

    def test_short_triggered_frame_is_rejected_and_does_not_shift_next_trigger(self) -> None:
        log = self.root / "capture.log"
        raw = self.root / "mira220.raw"
        sizes = [SIZE, SIZE, SIZE, 20, SIZE]
        log.write_text(
            "\n".join(line(i, t, used=u) for i, (t, u) in enumerate(zip(Capture.times, sizes))) + "\n",
            encoding="utf-8",
        )
        raw.write_bytes(
            frame_bytes(10) + frame_bytes(20) + frame_bytes(30) + b"\xbb" * 20 + frame_bytes(50)
        )
        report(log, raw, self.root, Capture.ready, W, H, STRIDE, SIZE, "GREY")
        # Triggered frame index 3 (short) is rejected (no PGM); index 4 becomes trigger-01.pgm unshifted.
        self.assertEqual((self.root / "trigger-01.pgm").read_bytes(),
                         f"P5\n{W} {H}\n255\n".encode() + bytes([50]) * (W * H))
        self.assertFalse((self.root / "trigger-02.pgm").exists())
        frame_rows = [l.split("\t") for l in (self.root / "frames.tsv").read_text().splitlines()]
        self.assertEqual(frame_rows[4][5], "")
        self.assertEqual(frame_rows[5][5], "trigger-01.pgm")
        summary = dict(r for r in [l.split("\t") for l in (self.root / "summary.tsv").read_text().splitlines()] if r[0] != "note")
        self.assertEqual(summary["triggered_frames"], "2")
        self.assertEqual(summary["triggered_frames_converted"], "1")
        self.assertEqual(summary["short_frames"], "1")
        self.assertEqual(summary["raw_complete"], "no")

    def test_missing_sequence_or_empty_inputs_never_report_complete(self) -> None:
        cap = Capture(self.root)
        cap.log.write_text("\n".join(line(i if i < 3 else i + 1, t) for i, t in enumerate(cap.times)))
        cap.run()
        self.assertEqual(dict(cap.tsv("summary.tsv"))["raw_complete"], "no")
        cap.log.write_text("")
        cap.raw.unlink()
        cap.run()
        self.assertEqual(dict(cap.tsv("summary.tsv"))["raw_complete"], "no")

    def test_rejects_corrupt_or_unparseable_dequeues_before_exporting_pixels(self) -> None:
        cap = Capture(self.root)
        for broken in (line(3, cap.times[3]) + " ERROR", "cap dqbuf: invalid metadata"):
            with self.subTest(broken=broken):
                cap.log.write_text("\n".join(broken if i == 3 else line(i, t) for i, t in enumerate(cap.times)))
                with self.assertRaisesRegex(ConversionError, "Invalid dequeued frame"):
                    cap.run()
                self.assertFalse((self.root / "trigger-01.pgm").exists())

    def test_refuses_other_formats_and_layouts(self) -> None:
        cap = Capture(self.root)
        with self.assertRaises(ConversionError):
            cap.run(fourcc="Y12P")
        with self.assertRaises(ConversionError):
            cap.run(sizeimage=SIZE + 1)

    def test_cli_reports_errors_without_a_traceback(self) -> None:
        cap = Capture(self.root)
        common = ["--log", str(cap.log), "--raw", str(cap.raw), "--out", str(self.root),
                  "--ready-ts", cap.ready, "--width", str(W), "--height", str(H),
                  "--stride", str(STRIDE), "--sizeimage", str(SIZE)]
        self.assertEqual(main(common + ["--fourcc", "Y12P"]), 1)
        self.assertEqual(main(common + ["--fourcc", "GREY"]), 0)


class StatsTests(unittest.TestCase):
    def test_percentiles_and_saturation(self) -> None:
        pixels = bytes(range(100)) + bytes([255]) * 100
        s = stats(pixels)
        self.assertEqual((s["min"], s["max"]), (0, 255))
        self.assertEqual(s["p01"], 1)
        self.assertEqual(s["p99"], 255)
        self.assertAlmostEqual(s["mean"], (sum(range(100)) + 25500) / 200)
        self.assertAlmostEqual(s["saturated_fraction"], 0.5)


if __name__ == "__main__":
    unittest.main()
