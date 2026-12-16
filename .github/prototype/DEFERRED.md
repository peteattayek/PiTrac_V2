# Deferred engineering findings

Search by subsystem **and** trigger before implementation. Recheck the source
and current evidence; `historical` means previously reported, not verified
against today's tree. Promote only when the experiment now depends on it.
The lead updates matching rows instead of duplicating them. Use stable IDs,
date of entry, affected path or source reference, consequence and a testable
promotion condition. Mark `resolved` only with dated evidence; retain the ID.

| ID | Entered | State | Area / evidence | Finding | Recheck as blocker when |
| --- | --- | --- | --- | --- | --- |
| D001 | 2026-12-13 | verified (2026-12-14) | Vision / [phase 2 r3, section 4](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_phase2_r3.md), `v2_pulse_matcher.cpp` | Synthetic early bounce at 4.25 m/s reversed true initial VLA −12.60° to +8.945° on default gaps `(0,2,4)` and to +9.078° (3 obs) / +9.285° (5 obs) on wide `[64, 72, 108, 68] mm` gaps in unchanged `MatchPulsesPhysical3D` (2-ball recovery withholds VLA and `publish_eligible`). | Relying on bounce-contaminated VLA, sparse stereo trajectories, or enabling live simulator delivery (`P10`). |
| D002 | 2026-12-13 | verified (2026-12-14) | Archive / [phase 2 r3, section 4](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_phase2_r3.md), `lm_main.cpp:1454`, `v4_dataset_archive.cpp:1090` | `lm_main.cpp` does not forward shot UTC into archive metadata; `v4_dataset_archive.cpp` records archive-write UTC rather than shot UTC. | Joining external measurements on `captured_utc` or measuring wall-clock latency. |
| D003 | 2026-12-13 | historical | Simulator / [board and web review, N3](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_boardd_web.md) | Delayed OGS results may be ambiguous without a confirmed simulator echo. | Live simulator results must be attributed to individual shots. |
| D004 | 2026-12-15 | verified (2026-12-15) | Firmware CLI / [cli.c](../../Hardware/firmware/src/cli.c) (`cmd_id` QMI XIP readout) | `xip qmi` SCK frequency readout computes `clk_sys / clkdiv` (SDR); `boot2_w25q080` sets `QMI_M0_RFMT.DTR = 0` so SDR is exact today, but DTR halves SCK to `clk_sys / (2 * clkdiv)`. | Introducing a DTR QMI XIP read format (`QMI_M0_RFMT_DTR_BITS = 1`). |

This is a selective index. Check relevant earlier sources too:
[firmware deferrals and open items](../../Hardware/firmware/PROGRESS.md) sections 9 and 10,
[Pi packaging](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_pkg_tools.md),
[vision/calibration](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_vision_cal.md)
and [project priorities](../../BURNDOWN.md). Link to evidence; don't copy full review reports.
