<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# PiTrac V2 — Hardware

KiCad design and RP2354 firmware for the PiTrac launch monitor controller board:
*"The one board to rule them all"*, Rev V1.

> **New to this repo?** Start with [`../DEVELOPER_GUIDE.md`](../DEVELOPER_GUIDE.md). It covers
> the repo map, the full pinout, how the firmware is built and why, and what is not done yet.

The board detects a golf ball crossing an IR light curtain, measures its speed from
the beam transit time, triggers two Mira220 global-shutter cameras, and fires a
high-power IR strobe in a precisely timed burst so each camera freezes the ball
~10 times in a single exposure. A Raspberry Pi 5 rides on top — powered *by* this
board through the 40-pin header — and handles image pull and analysis.

**The RP2354 owns everything with microsecond timing requirements. The Pi owns
everything with pixels.**

---

## Layout

```
Hardware/
├── The_One_Board_To_Rule_Them_All.md        ← design document: theory of operation,
│                                              subsystem detail, test points, pin map
├── The_One_Board_To_Rule_Them_All/          ← KiCad 10 project, 8 sheets
│   ├── *.kicad_pro, *.kicad_sch, *.kicad_pcb  editable project, schematics and layout
│   ├── exports/                              netlist, schematic PDF, BOM and SVG plots
│   ├── legacy/                               inactive sheets and superseded export
│   └── jlcpcb/production_files/              gerbers + BOM + CPL as sent to fab
├── IR_LED_Strobe/                           ← separate emitter PCB for controller J3
├── Mira220/                                 ← Pi 5 camera, six-layer Rev C
├── Mira220-4L/                              ← Pi 5 camera, four-layer Rev F, 38 mm square, CLA020-PCG clearance
├── Calibration/                             ← camera-distortion procedure and targets
├── Stand/                                   ← the stand: where each part sits relative to
│                                              the ball, why, and the check against the CAD
└── firmware/                                ← RP2354B firmware, C / Pico SDK 2.x
```

[Open the controller KiCad project](The_One_Board_To_Rule_Them_All/The_One_Board_To_Rule_Them_All.kicad_pro)
or [browse the board folder inventory](The_One_Board_To_Rule_Them_All/README.md).
The [IR LED strobe project](IR_LED_Strobe/README.md) has 20 LED positions; the current
assembly uses the middle two rows (10 LEDs).
The Mira220 camera prototypes, [four-layer Rev F](Mira220-4L/README.md) and
[six-layer Rev C](Mira220/README.md), each include KiCad sources, assembly drawings
and a separate JLCPCB package. Both are top-only assembly. Rev F matches the
stand's 30 mm square M3 pattern and the ams camera's sensor center in X and Y,
but needs a 22-pin ribbon, JST SH harness and an optical height check. Neither
prototype is the camera hardware used for the bench results.

`../HARDWARE_REFERENCE.md` (repo root) is **generated** from the netlist by
`firmware/tools/netlist_report.py`. Regenerate it rather than editing it.

### Camera calibration

[Calibration/README.md](Calibration/README.md) contains the camera-distortion
procedure, A4/Letter ChArUco print templates, capture checklist, and session/result
records. Use a separate calibration for each identified physical camera/lens
stack at its final filter, illumination, and locked-focus state. Digital target
checks do not establish physical print quality or calibrated camera coefficients.

### The stand

[Stand/README.md](Stand/README.md) gives the position of each camera, the strobe, the trigger,
the board and its microphone relative to the ball, read from the built stand's CAD. It also
records why the optimizer chose that layout, and how to generate a new one from changed
assumptions.

### Firmware documents, in reading order

| File | What it is |
|---|---|
| **`firmware/START_HERE.md`** | **Start here if you have never built Pico firmware.** Toolchain install, build, flash, first CLI commands. Assumes no C or embedded experience. |
| `firmware/HANDOFF.md` | Working conventions, safety rules, tooling traps and hard-won measurement lessons, for anyone taking over the bench work. |
| `firmware/PROGRESS.md` | **The living record.** What is done, open questions with where each gets resolved, recent bench measurements, the decisions behind the design, and the code-audit backlog. §0 and §10 hold the live status. Read before changing anything. |
| `firmware/PROGRESS_ARCHIVE.md` | Closed history moved verbatim out of PROGRESS.md (older measurement log, superseded resume blocks, dated Phase 3 results). Nothing in it is current status. |
| `firmware/ARCHITECTURE.md` | Hardware-offload audit — what runs on PIO/PWM/DMA versus the CPU, and why. |
| `firmware/BRINGUP_NEW_BOARD.md` | **The driver for a newly assembled board.** Only the per-board steps, in order, with a sign-off table. |
| `firmware/BENCH.md` | Bring-up procedures, phases 0 → 1c. |
| `firmware/BENCH_P2_BEAM.md` | Phase 2 — beam carrier and phase-locked demodulator. |
| `firmware/BENCH_P3_DETECT.md` | Phases 3 & 4 — photodiode chain and trigger selection. |
| `firmware/BENCH_P5_P7_MIC_CAMERA.md` | Phases 5 & 7 — microphone and cameras. |
| `firmware/BENCH_P6_STROBE.md` | Phase 6 — ⚠ 9 A pulses, linear-mode FET. Read fully before powering. |
| `firmware/BENCH_P8_PI.md` | Phase 8 — real Pi 5 integration and clean-shutdown acceptance; the serial link and firmware updates from the Pi (§8.7–8.9). |
| `firmware/SHOT_PATH_PLAN.md` | The detected-shot path: what the stand's optimizer assumes, what the firmware must add, and in what order. A plan; nothing built yet. |
| `firmware/pi/README.md` | The Pi's side: the RPI5_ON unit, the shutdown hook, and `pitrac-link` (the serial link and the firmware updater). |
| `firmware/NEXT_BOARD_REV.md` | Hardware change requests (CR-xx) for the next board spin. |
| `firmware/SETUP.md` | Toolchain detail and the manual (non-VS-Code) install path. |

---

## Status

Bring-up is staged, and each phase is independently provable on the bench before
the next begins. **The live status is always [`firmware/PROGRESS.md`](firmware/PROGRESS.md) §0 and the top
block of §10, together with [`../Software/pitrac-rpi5/CAPABILITY_MATRIX.md`](../Software/pitrac-rpi5/CAPABILITY_MATRIX.md)** —
this table is a summary as of **2026-12-16**.

| Phase | |
|---|---|
| 0 · toolchain, CLI, ADC/DMA capture | ✅ |
| 0.5 · rails, boost, virtual ground | ✅ |
| 1 · power button, latch, supply guards | ✅ (Test 6, stale power requests: ✅ owner-reported 2026-09-28) |
| 1b · Pi soft-shutdown vs. a simulated Pi | ✅ |
| 1c · panel indicators | ✅ |
| 2 · beam carrier + demod phase lock | ✅ |
| 3 · photodiode chain and calibration | 🟡 §3.1–3.6 done on Board 3 (and Board 5 brought up through §12); Option B ADC-only software Schmitt trigger (`1.67`+), `HPF_TRACK` (`1.68`+), and `38.00 mm` optical path live-proven on Board 5 (`1.69`–`1.77`); comparator §3.7 20-pass remains bench-only (see [`firmware/PROGRESS.md`](firmware/PROGRESS.md) §0 & [`../Software/pitrac-rpi5/CAPABILITY_MATRIX.md`](../Software/pitrac-rpi5/CAPABILITY_MATRIX.md)) |
| 4 · trigger-source experiment | 🟡 comparator-vs-ADC firmware written (`detect log/stats/cond`); superseded on the live shot path by Option B (`detect_shot.c`) |
| 5 · microphone | 🟡 front end validated; `U16`/`ch7` onset scoring (`1.68`), `mic_backup` up to `99.8 mph` (`1.72`), `SHOT_MIC_ONLY` + `T1-A` (`1.74 r2` `PASS`), and `max_dev` (`1.77`) implemented; beam-off `2b` live shots pending (see [`../Software/pitrac-rpi5/CAPABILITY_MATRIX.md`](../Software/pitrac-rpi5/CAPABILITY_MATRIX.md)) |
| 6 · strobe | ✅ **Complete on Board 1 (2026-11-10)** (`6a/6b`, TP3 stability, CR-23 rework, `6d` clamp, `6c` to 9 A + session cap) and **live-proven in integrated shots on Board 5 (`1.63`–`1.77`)**: `WP5` two-phase `28 ms` ADC0 watch + `strobe_tail.pio` up to `150 ms` (`1.76` `pre_wait:` + `6 ms` tail slack + `tail_cut`). Another board needs its own `6a`–`6d` |
| 7 · cameras | ✅ **7a/7b (2026-11-13) and 7c.0/7c.1 (2026-11-18) PASS on Board 1; 7c.2 formal LA PASS on Board 5 (2026-12-09, `1.68`, `4–16 ns` skew, `12/12` pairs, `CAM_TIMEOUT` PASS); 7c.3 desk geometry PASS (2026-11-20)** (two Mira220 cameras via `TXS0108E`, `CR-09`; see [`firmware/PROGRESS.md`](firmware/PROGRESS.md) §0 & [`../Software/pitrac-rpi5/CAPABILITY_MATRIX.md`](../Software/pitrac-rpi5/CAPABILITY_MATRIX.md)) |
| 8 · Pi integration | 🟡 **Board 1 `8.0b–8.10` PASS (2026-11-02..12); Board 5 live `1.12 → 1.77` zero-unplug Pi OTA, Protocol 5 (`0x01–0x06`, `0x10–0x15`, `0x20–0x23`) + `1.74+` supervised opcodes (`0x07–0x0A`), and Pi 5 `6307b22` (`RAW12` + `ready_gate`) stack live on `pitrac2`.** FW `1.79` silicon-verified on Board 1 (2026-12-16, bought Partition B); Board 5 `1.78` OTA in Partition A (`1.77` in B) awaits PSU power-cycle before OTA to `1.79` (see [`firmware/PROGRESS.md`](firmware/PROGRESS.md) §0/§10 & [`../Software/pitrac-rpi5/CAPABILITY_MATRIX.md`](../Software/pitrac-rpi5/CAPABILITY_MATRIX.md)) |

---

## Safety rules that outrank convenience

1. **A Pi 5 on J8 only for Phase 8 and 7c** (owner, 2026-11-09 and 2026-11-13), with SW2
   taped over and the Pi's own USB-C unplugged. The +5 V latch *is* the Pi's power switch, and any
   RP2354 reset — SW2, `reset`, `bootsel`, the watchdog, a brownout — opens it: a hard power
   cut, not a reboot.
2. **`PULSE_LIMIT_DISABLE` (GPIO27) stays 0.** It defeats the strobe hardware
   watchdog. It is written in exactly one place in the firmware and there is
   deliberately no CLI path to it.
3. **Never run the +5 V rail from USB power.** Two independent guards enforce this;
   both exist because the failure mode is a Pi 5 fed through a 1 A diode.
4. **A camera on J4 only for 7c, and only through a TXS0108E module.** The Mira220 I/O is
   1.8 V with no 3.3 V tolerance (answered 2026-08-14), and J4 is 3.3 V: the board needs a
   level translator (`firmware/NEXT_BOARD_REV.md` CR-09).
5. **Nothing conductive near the photodiode D12.** Its cathode sits at 36 V; foil across it
   destroyed an op-amp on board 1.

---

## Building the firmware

```
cd firmware
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Needs Pico SDK **2.1+** (the project pins 2.3.0) and an ARM toolchain — `firmware/SETUP.md`
covers both, and the VS Code Pico extension installs everything itself if you would rather
not. The extension keeps its tools in `~/.pico-sdk` and does **not** put them on `PATH`;
see `firmware/HANDOFF.md` §4 for the command-line build.

The board is an **RP2354B**: RP2350B core, 48 GPIO, 2 MB stacked internal flash,
**ARM** (not RISC-V). `CMakeLists.txt` forces the correct board and there is a
compile-time assert that fails loudly if anything overrides it.

---

## Design corrections

The design document predates bring-up, and several of its numbers were superseded by
measurement. The evidence is in `firmware/PROGRESS.md`; the full list is in
[`../DEVELOPER_GUIDE.md`](../DEVELOPER_GUIDE.md) §4. The ones most worth knowing:

- **The virtual ground is not 2.50 V.** R75/R76 = 10K/10K makes it literally
  +5VA ÷ 2 — measured **2.59 V** on the 5.2 V rail. It also moves with the rail (CR-02).
- **The one-shot clamp is 122.68 µs** (U9, measured in Phase 2c), not the .md's 113 µs
  and not the 86 µs the datasheet's K ≈ 0.7 predicted. U5, the strobe one-shot, is still
  unmeasured.
- **`cal_demod_phase()` in §13.8 cannot work as written** — it samples after a
  0.66 s high-pass with a *static* reflector, so it reads noise at every phase. The
  firmware's chopped-beam `cal demod` replaces it.
- **RPI5_SHUTDOWN is active-low**, matching the default `gpio-shutdown` overlay —
  confirmed on hardware as a 200 ms low pulse. The .md pseudocode is backwards.
- **The PWM slice numbers in the .md are RP2040 numbering.** On the RP2350B the beam
  carrier is slice 7B, the demod clock 11B and the gate DAC 6A — which collides with the
  ready LED (CR-01).
- **`HPF_Toggle` low is TRACK**, not HOLD.

---

## License

See [`../LICENSING.md`](../LICENSING.md). Board design files are **CERN-OHL-S v2**
(`../LICENSES/CERN-OHL-S-2.0.txt`); firmware and host tools are **GPL-3.0-or-later**
(`../LICENSE`).
