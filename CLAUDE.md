# Agent instructions — PiTrac V2

This repo holds the PiTrac V2 golf launch monitor: hardware (KiCad), RP2354B firmware
(C, Pico SDK 2.3.0), Pi 5 camera evaluation (`Software/camera-comparison/`), and the
Board v4 PiTrac RPi 5 integration (`Software/pitrac-rpi5/`). Active work spans **firmware
bench bring-up** in `Hardware/firmware/` and **Pi 5 integration** in `Software/pitrac-rpi5/`.
The owner runs the bench; the model analyses captures, writes firmware/software and keeps
the docs true.

## Read first, in this order

1. **`Hardware/firmware/HANDOFF.md`** — binding: conventions, safety rules, build/flash/test
   commands, tooling traps on this machine, expensive measurement lessons.
2. **`Hardware/firmware/PROGRESS.md` §0** (status table) and **the top block of §10** (the live
   resume point). §10 wins over any other doc about board state.
3. The `Hardware/firmware/BENCH_*.md` procedure for the phase in hand (`BENCH_P5_P7_MIC_CAMERA.md`
   7c: 7c.0 and 7c.1 passed 2026-11-18 on Board 1; **7c.2 PASSED 2026-12-09 on Board 5** (`1.68`,
   `4–16 ns` inter-camera skew, `12/12` pairs, `CAM_TIMEOUT` PASS); 7c.3 passed 2026-11-20;
   `BENCH_P8_PI.md` §8.10 passed 2026-11-12; live stereo/spin and optical-pilot shots passed on
   Board 5 (`1.69`–`1.82`); FW `1.79` passed TBYB + `capture trig` silicon checks on Board 1
   on 2026-12-16; and **FW `1.86` (Outdoor `120 µs` shutter + `GPIO11` ring-LED trigger polish;
   Partition A, `1.85` fallback in B, `mode=short`, `119.8 fps`) + `SW v1.87` Unified Zero-ML
   Vision Pipeline (`ZERO_ML_RELIEF_STEREO` default, opt-in `--spin-backend spincnn`,
   `dataset_midb200_187_roi1000_v1`) are LIVE on Board 5 / `pitrac2` (`MidB200` rig + `1.5 mm` slit
   + `28.1°` light sheet, 2026-12-24)**). Live board/SW status lives in
   `Hardware/firmware/PROGRESS.md` §0/§10 and `Software/pitrac-rpi5/CAPABILITY_MATRIX.md`.
4. For Pi 5 Board v4 integration work: **`Software/pitrac-rpi5/README.md`**,
   **`Software/pitrac-rpi5/CAPABILITY_MATRIX.md`** (binding firmware/evidence gate), and
   **`Software/pitrac-rpi5/UPSTREAM_SYNC.md`** (upstream mirror, Option A licensing, zero-weights
   policy). Keep `Hardware/firmware/` untouched on Pi-software branches unless explicitly asked.

`DEVELOPER_GUIDE.md` (repo root) is the whole-repo map. `HARDWARE_REFERENCE.md` is generated from
the netlist. When a doc and the netlist disagree, the netlist is right.

## Rules that matter most (details in HANDOFF.md)

- **Do not commit** unless the owner asks. Leave the tree ready and say so.
- After any firmware change, put **"reflash first"** at the top of the next instructions and say
  what is in the build (stamp, size, SHA256).
- Bench steps state the board state, exact commands, expected output and pass criterion, in
  physical units. If something you said was wrong, say so plainly and log it in `PROGRESS.md`.
- After any change, audit the docs **and** the firmware's printed output and comments for
  anything stale; run `python Hardware/firmware/tools/check_doc_links.py`.
- Safety: nothing conductive near **D12 (36 V)**; **GPIO27 `PULSE_LIMIT_DISABLE` stays 0**; a camera
  on J4 **only for 7c, and only through a TXS0108E module, one per camera**; a Pi on J8 **only for Phase 8 and
  7c** (owner, 2026-11-09 and 2026-11-13), with SW2 taped over and the Pi's own USB-C unplugged; beam duty ≤ 25 %; never run +5 V from USB; attach probes only with
  the board unpowered (PSU and USB off); **never raise a live-strobe limit to make a test pass**.

The two files `AGENTS.md` and `CLAUDE.md` at the repo root are identical pointers for different
harnesses — keep them in sync, and keep them short: conventions live in `HANDOFF.md`, status in
`PROGRESS.md`.
