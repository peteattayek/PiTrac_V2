# Prototype navigation

Use [AGENTS.md](../../AGENTS.md) first. This is a lookup index, not a snapshot
of live board state. Read relevant sections rather than loading entire histories.

| Area | Entry points | Verification |
| --- | --- | --- |
| RP2354B firmware | [Source](../../Hardware/firmware/src/): `main.c` startup, `cli.c` commands, `detect_shot.c` detection, `shot.c` sequencing, `camera.c` and `strobe.c` timing | [Host tests](../../Hardware/firmware/tests/) and [HANDOFF](../../Hardware/firmware/HANDOFF.md) section 4 for build, CTest and Python commands |
| Pi/firmware interface | `link_proto.c`, `pi_link.c`, [Pi client](../../Hardware/firmware/pi/pitrac_link.py), [board daemon](../../Software/pitrac-rpi5/Software/boardd/) | [Client tests](../../Hardware/firmware/pi/tests/) and [capability matrix](../../Software/pitrac-rpi5/CAPABILITY_MATRIX.md); verify both sides against the supported firmware |
| Pi UI, capture and replay | [Web server](../../Software/pitrac-rpi5/Software/web-server/), [image processing](../../Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/), [packaging](../../Software/pitrac-rpi5/packaging/) | [Integration README](../../Software/pitrac-rpi5/README.md) section 5: Python, Node and C++ replay suites; [upstream constraints](../../Software/pitrac-rpi5/UPSTREAM_SYNC.md) |
| Optics and calibration | [Camera comparison](../../Software/camera-comparison/README.md), [calibration](../../Hardware/Calibration/README.md) | [Calibration tests](../../Hardware/Calibration/tests/), [vision test plan](../../Software/pitrac-rpi5/VISION_IMPROVEMENT_TEST_PLAN.md) |

For hardware connectivity and source precedence see [developer guide](../../DEVELOPER_GUIDE.md)
section 1.4. For board status read [PROGRESS](../../Hardware/firmware/PROGRESS.md)
section 0 and the top of section 10; consult current evidence before relying
on physical state. [BURNDOWN](../../BURNDOWN.md) tracks priorities, not acceptance.
