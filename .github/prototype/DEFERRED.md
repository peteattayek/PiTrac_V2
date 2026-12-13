# Deferred engineering findings

Search by subsystem **and** trigger before implementation. Recheck the source
and current evidence; `historical` means previously reported, not verified
against today's tree. Promote only when the experiment now depends on it.
The lead updates matching rows instead of duplicating them. Use stable IDs,
date of entry, affected path or source reference, consequence and a testable
promotion condition. Mark `resolved` only with dated evidence; retain the ID.

| ID | Entered | State | Area / evidence | Finding | Recheck as blocker when |
| --- | --- | --- | --- | --- | --- |
| D001 | 2026-12-13 | historical | Vision / [phase 2 r3, section 4](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_phase2_r3.md) | A synthetic bounce with two missing observations reversed the sign of the reported angle. | The experiment relies on sparse stereo trajectories or bounce rejection. |
| D002 | 2026-12-13 | historical | Archive / [phase 2 r3, section 4](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_phase2_r3.md) | `v4_dataset_archive.cpp` reported archive-write UTC rather than shot UTC. | Joining external measurements on `captured_utc` or measuring wall-clock latency. |
| D003 | 2026-12-13 | historical | Simulator / [board and web review, N3](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_boardd_web.md) | Delayed OGS results may be ambiguous without a confirmed simulator echo. | Live simulator results must be attributed to individual shots. |

This is a selective index. Check relevant earlier sources too:
[firmware deferrals and open items](../../Hardware/firmware/PROGRESS.md) sections 9 and 10,
[Pi packaging](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_pkg_tools.md),
[vision/calibration](../../Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_vision_cal.md)
and [project priorities](../../BURNDOWN.md). Link to evidence; don't copy full review reports.
