<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# PiTrac V2 — Project Burndown List

Living priority tracker for bringing PiTrac V2 (Board v4 RP2354B + Raspberry Pi 5) to **PiTrac V1 parity** first, then building **V2 improvements** (faster trigger, stereoscopic vision, easier calibration, and next-gen capture).

> **Branch note:** Active firmware work is on `feature/fw-shot-path`; Pi 5 software integration (`Software/pitrac-rpi5/`) is on `feature/pitrac-rpi5-integration`.

---

## Stage 1 — PiTrac V1 Parity (Daily Garage Play into Simulators)

Goal: turn the unit on in the garage, hit 50 shots across clubs (putter through driver), and get accurate, reliable Ball Speed / VLA / HLA / Spin into the Web UI and GSPro / OGS / E6.

| ID | Item | Status | Notes / Pointers |
|---|---|---|---|
| **P1** | **Firmware shot path (`WP0`–`WP6`)** | 🟡 **`1.64` LIVE on Board 5 (Pi OTA + dry checks PASS); live ball-pass bench checks next** | [`Hardware/firmware/SHOT_PATH_PLAN.md`](Hardware/firmware/SHOT_PATH_PLAN.md): **Checkpoint 1 (`1.29`)** `WP0`–`WP2`, **Checkpoint 2 (`1.46`)** `WP3` dry + `WP4` + `WP6`-dry, **Checkpoint 3 (`1.63`, Round 17)** `WP5` live detected shot, and **OTA release `1.64`** (`283,420 B` BIN, `FWU_STAGE_BYTES = 312 KiB`, `V163-N1` Tarjan-SCC audit closed) all **PASSED** independent offline review (`0` blocking, `V164-N2` alignment-row count only; `536/536` x64 & Win32, `306/306` mutations, `2,772 B / 4,096 B` stack). **2026-12-03:** Installed `1.64` on Board 5 over zero-unplug Pi OTA (`1.23 -> 1.64`, Partition A bought, `1.23` in B fallback, `TRIAL_BOUGHT_OK`, `power_cuts 0`); Protocol 5 `pitrac-boardd` live; post-OTA dry `adc ringtest 100` (`200/200`, widest bracket `17/40`), `strobe prof`, fail-closed `shot arm live` refusal, and dry `beam on -> shot arm` (`adc mode 2`, `5V_IN` fresh) all **PASS**. Next: physical ball-pass dry-then-live bench checks on Board 5 (`1.64`). |
| **P2** | **Hardware & timing bring-up gates** (7c.2 skew, Board 5 §8.11 / 6.3b, 30-min garage soak) | ⬜ **Open** | Complete 7c.2 logic-analyser CAM0/CAM1 exposure-overlap skew check ([`Hardware/firmware/BENCH_P5_P7_MIC_CAMERA.md`](Hardware/firmware/BENCH_P5_P7_MIC_CAMERA.md)), Board 5 §8.11 Pi-link check ([`Hardware/firmware/BENCH_P8_PI.md`](Hardware/firmware/BENCH_P8_PI.md)) and Step 6.3b drive-stretch check ([`Hardware/firmware/BRINGUP_NEW_BOARD.md`](Hardware/firmware/BRINGUP_NEW_BOARD.md)), plus a 30-minute enclosure thermal & ambient NIR glare check. |
| **P3** | **Camera focus setup** — place 2 targets at near and far DOF limits and focus both cameras for best focus across the volume | ⬜ **Open** (can run now) | Use `/board-v4` live dual-Mira220 preview + guarded flash (`pitrac-camd`) or [`Hardware/firmware/tools/strobe_focus.ps1`](Hardware/firmware/tools/strobe_focus.ps1) + [`Hardware/firmware/tools/focus_meter.py`](Hardware/firmware/tools/focus_meter.py) / [`Software/camera-comparison/FOCUS.md`](Software/camera-comparison/FOCUS.md). Lock focus rings before P4. |
| **P4** | **Camera calibration (including lens distortion)** — start with current workflow, then evaluate improvements | 🟡 **Tooling live-verified; physical capture open** | Print [`Hardware/Calibration/targets/charuco-letter.pdf`](Hardware/Calibration/targets/charuco-letter.pdf) (or `charuco-a4.pdf`), capture ~40 RAW12 poses (`30` fit + `10` holdout) via `/board-v4` → **RAW12 ChArUco Calibration**, solve and import (`rms_px <= 0.50` native px). Procedure: [`Hardware/Calibration/DISTORTION_PROCEDURE.md`](Hardware/Calibration/DISTORTION_PROCEDURE.md). |
| **P5** | **Strobe current calibration in Web UI + fast boot re-solve + open-load firmware guard** | 🟡 **Backend live; interactive UI & persistence open** | Build guided 3%-staircase + `strobe cal 9` + live ADC0 curve panel in `/board-v4` (`pitrac-boardd` `SUPERVISED_CAL` lease). Add a safe session-start quick-verify/persistence flow (9 A level is currently RAM-only on MCU) and close the `HANDOFF.md` §3 rule 9 open-load gap in firmware (stop staircase on consecutive zero-current steps). |
| **P6** | **Implement "Ready for hit" state** — ball in FOV of either camera AND positioned behind (farther from screen than) the light-sheet trigger | ⬜ **Open** | Requires calibrated camera-to-sheet geometry (P3–P4), warm `YOLO26` tee-ball check (`pitrac-camd` / `pitrac_lm`), and arming gate before issuing `SHOT_ARM` via `pitrac-boardd`. |
| **P7** | **Trigger / ball-hit algorithm (baseline parity)** — distinguish real ball hit vs. practice swing and estimate ball speed | ⬜ **Open** | Spans `WP0.3` (real ball passes & comparator chatter on Board 5), `WP2` (`detect_shot` fast trailing edge + `ch5`/`ch7` snapshot), `WP4` (physical `l_eff_fwhm` & `x_ref` calibration), and tee-ball/optical-shape/mic gating against practice swings (`D6`, `CR-18`). |
| **P8** | **Spin measurement validation on Mira220 NIR frames** | ⬜ **Open** | Validate `spin-predictor` / BallImageProc on 1600×1400 global-shutter NIR frames (dimple/logo contrast at 9–15 µs pulses, spin-pair selection on CAM0/CAM1, marked vs. unmarked balls). |
| **P9** | **RH / LH handedness & club-mode (including putter) parity** | ⬜ **Open** | Wire RH/LH selection through MCU LUT (`STROBE_HAND_RH` vs. `LH`), ready-zone side (P6), and world axes. Verify slow **putting (1.5–6 m/s, 145 ms D3 span, near-silent impact)** alongside irons and driver. |
| **P10** | **End-to-end shot loop, 50-shot auto-rearm & simulator verification (GSPro / OGS / E6)** | ⬜ **Open** | Verify continuous `READY → ARMED → HIT → DISPLAY/SIM → READY` loop through `pitrac-boardd` + `V4L2Mira220Backend` + `ShotJoiner` + `pitrac-web` with zero stuck states, zero cross-shot stale frames, and at-most-once simulator delivery. |
| **P11** | **Ground-truth accuracy benchmark + offline shot replay corpus** | ⬜ **Open** | Run 30–50 side-by-side shots (putter, wedge, mid-iron, driver) vs. PiTrac V1 or a reference LM for Ball Speed, VLA, HLA, Backspin, and Sidespin. Archive raw dual-camera frames + MCU shot reports as a desk-replay dataset for P7, I1–I5. |
| **P12** | **Enclosure LED UX & untethered operation (power button + Web OTA)** | ⬜ **Open** | Mirror `waiting / ready-for-hit / armed / hit / fault` on Board v4's J7 panel LEDs (`panel.c`) so players don't need to watch a screen at address; verify one-button clean Pi shutdown and A/B TBYB firmware OTA from `/board-v4`. |

---

## Stage 2 — PiTrac V2 Improvements (Beyond V1 Parity)

Goal: leverage V2's dedicated RP2354B controller, fast light sheet, dual global-shutter Mira220s, and flexible strobe engine to surpass V1 in speed, accuracy, and setup simplicity.

| ID | Item | Status | Notes / Pointers |
|---|---|---|---|
| **I1** | **Test & optimize strobe patterns** — all short/sharp, mixed short + long, overlapping strobes, etc. | 🟡 **Engine built in `1.24` WP1; bench A/B open** | `strobe_profile_t` supports 5 modes (`lut`, `short`, `mixed`, `upstream`, `custom`) under the same safety validator so patterns can be A/B tested from CLI/Pi without reflashing; compare spin sharpness vs. trajectory SNR across speeds. |
| **I2** | **Implement live stereoscopic 3D imaging** | 🟡 **Offline C++ pipeline built (`7/7` replay tests on `feature/pitrac-rpi5-integration`); live stereo open** | `StereoReconstructor` and `V2ShotPipeline` are unit-tested; needs calibrated intrinsics (P4), joint stereo extrinsics + stand-to-world registration, verified camera sync (P2), and live `WP6` shot pairs. |
| **I3** | **Unified, self-calibrating Setup Wizard (Cameras + Light Sheet + Strobe)** | ⬜ **Open** | Combine focus meter (P3), intrinsics + stereo extrinsics + **mat/target-line world leveling** (P4/I2), **stereo-assisted auto-calibration of light-sheet `l_eff_fwhm` & `x_ref` (`WP4`)** from 5–10 real hits, and strobe cal (P5) into one guided `/board-v4` wizard with health badges. |
| **I4** | **Dual-view spin fusion** | ⬜ **Open** | Once stereo (I2) is live, combine CAM0 + CAM1 views of every flash (or select the sharper view per shot) to cut spin dropouts and improve spin-axis / sidespin accuracy on minimally marked balls. |
| **I5** | **Advanced optical + acoustic hit classifier & club-head metrics** | ⬜ **Open** | Extend P7 using ch5 optical pulse shape (`adc_asym_q8`, width, chatter) + ch7 / I²S mic impact + tee-ball state for ultra-fast hit confirmation, near-zero false triggers, and future club-speed / path estimation. |
| **I6** | **Ambient NIR health monitoring & adaptive dark-frame contrast** | ⬜ **Open** | Auto-warn in UI when garage sunlight / NIR ambient floor is too high, and support optional gain/exposure-matched dark subtraction to sharpen ball-limb and dimple contrast. |
| **I7** | **Release `.deb` packaging & upstream `PiTracLM/PiTrac` sync** | ⬜ **Open** | Produce reproducible release `.deb` packages for `Software/pitrac-rpi5/` (distinct from `build.sh dev`) and maintain `UPSTREAM_SYNC.md` for clean upstream merge / maintenance. |

---

## Parallel R&D Track

| ID | Item | Status | Notes / Pointers |
|---|---|---|---|
| **R1** | **IMX462 rolling-shutter continuous-capture frame combining** — image continuously and composite frames so each frame has only a few dark rows | ⬜ **Open (parallel track)** | Independent camera R&D track; evaluate continuous V4L2/CFE streaming, rolling-shutter readout timing vs. strobe burst span, and multi-frame composition without blocking the Mira220 global-shutter production path. |
| **R2** | **940 nm vs. 850 nm strobe & matched bandpass filter sunlight comparison** — build/test a 940 nm strobe emitter and compare 850 nm vs. 940 nm performance in sunlight with wavelength-matched bandpass filters on each camera | ⬜ **Open (parallel track)** | Exploit the ~940 nm atmospheric H₂O solar absorption band (and zero visible red glow) against lower silicon QE on Mira220 and LED efficiency/Vf differences (`Hardware/IR_LED_Strobe/` on 36 V `VIR` / 9 A driver). Measure ambient solar floor, ball-to-sunlight SBR, dimple/logo spin contrast, narrowband filter FWHM / off-axis AOI blue-shift across the FOV, and optical isolation from the 850 nm light-sheet trigger without blocking the 850 nm production path. |
