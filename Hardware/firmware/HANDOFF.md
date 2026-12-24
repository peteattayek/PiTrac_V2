# Handoff — PiTrac V2 firmware bring-up

**For a person or model taking over this work with no prior context.** Written 2026-09-17.
At writing, the last bench session was 2026-08-31. For subsequent bench work, use
`PROGRESS.md` §10, not this historical date.

**Since this was written** (conventions only; status is in §10): the strobe interlock lesson
(§8 "Interlocks"), the Release-vs-Debug check and Serial Monitor file logging into `captures/`
(§4), the `EEXIST` CMake Tools trap (§7), the doc-discipline rules for `PROGRESS_ARCHIVE.md` and
for keeping dated results out of the `BENCH_*.md` procedures (§6), and the 2026-10-05 rule that
**every numeric CLI argument goes through `parse_u32` / `parse_float`** in `cli.c` — never a
bare `strtoul`/`strtof`. **2026-10-05 → 10-09:** probe-point safety (§3 rule 8), live strobe
current (§3 rule 9), probe grounding and scope bandwidth (§8 "Probing"), the host-test,
build-stamp and doc-link-check commands (§4), an independent review before any safety-relevant
firmware is handed over (§5 rule 8), and the PowerShell / MSVC / KiCad traps (§7). Updated for
a change of model/harness on 2026-10-09: nothing here depends on the previous harness.
**2026-10-20:** the image version, try-before-you-buy reflashing, the A/B partition table and
what may never be loaded onto a board that has it (§4).

This file holds what the other docs do *not*: how the work is done, the traps on this machine,
and the lessons that cost real bench time. **It deliberately does not hold live status** — that
lives in `PROGRESS.md` §10 and changes every session. If this file and §10 ever disagree about
the state of the board, **§10 wins**.

---

## 1. What this is

Firmware for the **RP2354B** on the PiTrac V2 launch-monitor board, in `Hardware/firmware/`.
C, Pico SDK 2.3.0, ARM. The board detects a golf ball optically (a 104.17 kHz modulated IR beam,
lock-in detection, a comparator), will fire a high-current IR strobe, and powers and talks to a
Raspberry Pi 5.

Work proceeds as **phased bench bring-up**: each phase has a `BENCH_*.md` procedure, and results
go into `PROGRESS.md`. The owner runs the bench; the model reads captures, analyses them,
writes firmware, and keeps the docs true.

---

## 2. Read in this order

`AGENTS.md` and `CLAUDE.md` at the repo root (identical, added 2026-10-09) are short pointers
that harnesses read automatically; they send the reader here. Keep them in sync and short.

| # | File | Why |
|---|---|---|
| 1 | **this file** | conventions and traps |
| 2 | `PROGRESS.md` **§0** | one-table status: boards, firmware, what is done |
| 3 | `PROGRESS.md` **§10** (top block) | **the live resume point** and the open-items table |
| 4 | `PROGRESS.md` **§0.5** | what is SETTLED (never re-derive) vs what REPEATS per board |
| 5 | `PROGRESS.md` **§1** | hard safety rules |
| 6 | the `BENCH_*.md` for the phase in hand | the step-by-step procedure |
| 7 | `BRINGUP_NEW_BOARD.md` | only if a **new board** is being brought up — it is the driver for that |

Reference, as needed: `PROGRESS.md` §2 (verified hardware facts), §6 (measurement log — entries
before 2026-09-18 are in `PROGRESS_ARCHIVE.md` §6), §8
(decisions — **do not re-litigate these**), `NEXT_BOARD_REV.md` (hardware change requests),
`ARCHITECTURE.md` (what runs on PIO/PWM/DMA vs the CPU), and `HARDWARE_REFERENCE.md` **at the repo
root** (generated from the KiCad netlist by `tools/netlist_report.py`).

The netlist is `Hardware/The_One_Board_To_Rule_Them_All/exports/The_One_Board_To_Rule_Them_All.net`.
**When a doc and the netlist disagree, the netlist is right** — several real bugs came from
hand-written hardware summaries that had drifted. The netlist is the design, though, not the
copper: whether two pads actually connect on the board is a DRC question (§7).

---

## 3. Safety — non-negotiable

From `PROGRESS.md` §1, plus rules learned the hard way. None of these is relaxed without an
explicit decision from the owner.

1. 🔴 **Nothing conductive near D12.** Its cathode sits at **36 V** (VIR through R77); its anode is
   the TIA summing node. Foil laid across it destroyed **U11B on board 1** (2026-08-17, §11).
   Board 1 is out of service **for optics**; since 2026-10-06 it is the **strobe** board.
   When suggesting an optical block or baffle, say this explicitly.
2. 🔴 **`PULSE_LIMIT_DISABLE` (GPIO27) stays 0.** Written in exactly one place, `safe_state()`. No
   CLI path, no config flag. It defeats the strobe's hardware pulse-width watchdog.
3. 🔴 **A Pi 5 on J8 only for Phase 8 and Phase 7c** (`BENCH_P8_PI.md` 8.0–8.5, 8.8, 8.9; 8.10,
   live strobe current with a Pi, approved 2026-11-12 and passed on board 1 the same day;
   and `BENCH_P5_P7_MIC_CAMERA.md` 7c, approved by the owner 2026-11-13, `PROGRESS.md` §8 —
   see `PROGRESS.md` §0 and §10 for current board roles and firmware). The owner relaxed
   "not before Phase 7c" on 2026-11-09 (`PROGRESS.md` §8). An RP2354 reset is a hard power cut
   to the Pi: SW2 taped over, no `reset force` or `bootsel force`, no SWD reset, and the Pi's
   own USB-C unplugged. Every other phase runs with the Pi off the board unless its procedure
   says otherwise; remove it with PSU and USB off.
4. 🔴 **Never run the +5 V rail from USB.** Firmware enforces it twice; don't design around it.
5. ⚠ **Beam duty: 25 % operating, 35 % is a destruction ceiling, not a setting** (CR-12 thermal:
   junction 123–133 °C at 30 % against 145 °C max). The beam powers up at 2 % by design.
6. ⚠ **Never connect J4 to a camera directly.** The camera's trigger input and strobe output
   are 1.8 V, with no 3.3 V tolerance (CR-09; confirmed by the owner, 2026-11-11). Only through
   a TXS0108E level-shifter module, wired as `BRINGUP_NEW_BOARD.md` Step 13.4: its 1.8 V side
   on the camera, its 3.3 V side on the board. A camera goes on J4 only for
   `BENCH_P5_P7_MIC_CAMERA.md` 7c (owner, 2026-11-13); every other bench phase runs with J4
   empty.
7. **Power-command acknowledgements are not rail-state evidence.** Always check `stat`
   for **STANDBY / latch 0** after shutdown before adjusting the exposed fixture.
   A stale `on` request caused an unexpected restart on 2026-09-18; the active workaround
   and fix status belong in `PROGRESS.md` §10.
8. 🔴 **No hand-held probe tips on a powered board where pads are under ~1.5 mm apart.** A probe
   on R61 sparked on **board 2 (2026-10-05)**: R61's pads sit 0.58–1.15 mm from +12 V (C54) and
   GND pads. Attach clips or soldered wires with the board **unpowered** (PSU *and* USB off — USB
   alone keeps +3V3 live), then power up. When a bench step names a probe point, the
   instruction must say what that point sits next to — the same omission as the foil on D12.
   **Check the PCB, not memory:** pad positions and the nearest other-net copper come from
   `The_One_Board_To_Rule_Them_All.kicad_pcb` (parse it; §7), and `PROGRESS.md` already
   records several (R61, R64, R65, TP2, TP3, TP4). The 2026-10-07 R65 ground advice ignored a
   gap that was already written down (§6 2026-10-08). **The test points are fine from the
   back** (2026-11-23):
   - TP1–TP10 are through-hole, and on the back no other-net pad lies within 6 mm;
   - every via is tented. The nearest are mask-covered GND vias: TP8 0.45 mm, TP3 0.62 mm,
     TP10 1.24 mm;
   - so read them from the back with a hand-held tip (`BRINGUP_NEW_BOARD.md` §2.1). The current lead plan, with a
   do-not-solder list, is in `BENCH_P6_STROBE.md` 6c, "Leads to solder for 6c/6d".
9. 🔴 **Live strobe current (6c onward) is the most dangerous thing on this board** — up to ~9 A
   from 36 V through Q9 in linear mode. It happens only in firmware LIVE mode
   (`strobe live on confirm`); the dry default cannot command current whatever is on J3. Run it
   only by `BENCH_P6_STROBE.md` 6c, from its board-state table: FLIR on Q9/HS1, J3 connected or
   disconnected only with PSU **and** USB off, scope on TP4 and TP3. **Never raise a live limit
   to make a test pass** (`STROBE_LIVE_*`, `STROBE_CAL_*`, `BURST_CHARGE_MAX_MC`, the ceiling,
   the staircase, the session cap's `STROBE_SESSION_CAP_A_PER_LEVEL`): a limit that blocks a
   test is a finding to report. **Open-load staircase guard (firmware-enforced from 1.65,
   `STROBE_LIVE_OPEN_LOAD_GATE_MAX = 307` = ~30 %; schedule-matched from 1.66 `W1-3`):** without
   detected (from 1.66, schedule-matched) LED current the staircase cannot step past level `307`,
   `strobe cal` lands its final blind step on `307`, and firing at `>= 307` (or before an
   unwatched Phase B tail on 1.66) without load proof drops the gate to 0, vetoes any Phase B
   tail, and exits live mode with `STROBE_LIVE_EXIT_OPEN_LOAD` (`STROBE_RUN_OPEN_LOAD` on a
   completed burst; unmatched dark-gap transients veto as `STROBE_VERDICT_NOISY` /
   `STROBE_LIVE_EXIT_SHAPE`). Keep
   the 6c Step 3 "nothing by 30 %" physical stop rule as defense in depth and on images before 1.65.
10. 🔴 **Image 1.23 lets the Pi run every CLI command** over the link (`pitrac-link cli`,
    the owner's decision of 2026-11-24, `PROGRESS.md` §8). 1.21 failed independent
    confirm review (V121-F1–F4, 2026-11-27); 1.22 also failed (V122-F1). 1.23 and its
    matching Pi client passed software review; §8.11 is the separate owner-run hardware check. 1.20 (V120-F1–F4) and 1.19
    (V119-F1–F3), both 2026-11-27, 1.18
    (V118-F1, F2), 1.17 (V117-F1–F3), 1.16 (V116-F1–F4) and 1.15 (V115-F1–F7), all 2026-11-26,
    1.14 (V114-F1–F8, 2026-11-25) and 1.13 (V113-F1–F6) failed theirs and never left this PC.
    - **The firmware's own guards apply to it unchanged.**
    - **Keep beam duty at or below 25 %.** The owner requires firmware enforcement on USB and
      the Pi. From 1.16 it is on the PWM pin's high time, and from 1.17 the carrier stays within
      1–200 kHz and no change made while the beam runs stretches a pulse on the pin. **It binds
      the pin, not the LED** (the owner, 2026-11-26): the LED adds the drive chain's stretch,
      which `BRINGUP_NEW_BOARD.md` Step 6.3b measures per board on the MSO54B, at the carrier,
      150 and 200 kHz, with its uncertainty (V117-F1, V118-F2, V119-F3). 1.14 and 1.15 bounded the LED
      with an assumed U9 width (V114-F3, V115-F2), and 1.16 claimed the pin's bound for the LED
      at any frequency (V116-F1). Keep the procedural limit on released firmware.
    - **The rules above that are procedure, not firmware, bind Pi software too:**
      - the 30 % open-load stop on a staircase (defense in depth alongside 1.65's firmware guard, and mandatory on pre-1.65 firmware);
      - eyes away from the LED bank;
      - the Phase 6c board state for live current.

      A Pi tool that drives the strobe carries them in its own code, as
      `tools/strobe_focus.ps1` does on the PC.
    - **From the Pi, what would cut the Pi's power needs a trailing `confirm`:** `forceoff`,
      `reset force`, `bootsel force`, `adc5vcal <volts>`, and `fault clear` while a fault holds
      the rail up. Plain `off` runs only in RUNNING, as the orderly shutdown.
    - **Every Pi command shows on the USB console** as `[pi] <command>`.
    - **`pitrac-link`'s exit codes say how a command ended** (`pi/README.md`): it ran; nothing
      ran (cancelled before it ran, or stopped before the line went out); it stopped early; it
      ran to its end despite a stop; output was lost; or the outcome is unknown, with the
      ticket to ask about. Protocol 4 (1.16 on) names the session in every answer. Candidate 1.15
      could report the wrong outcome (V115-F4, F6, F7), and 1.16's `cli-cancel` could on a port
      it could not open (V116-F4), and 1.17's on a Ctrl-C while opening or a failing close
      (V117-F3). A restart loses the board's record of a ticket: then only a log of the USB
      console tells.

---

## 4. Build, flash, talk to the board

**The toolchain is private to the VS Code Pico extension and is NOT on PATH.** A bare
`cmake --build` fails with "command not found".

```bash
cd Hardware/firmware
export PATH="$USERPROFILE/.pico-sdk/cmake/v4.3.4/bin:$USERPROFILE/.pico-sdk/ninja/v1.13.2:$USERPROFILE/.pico-sdk/toolchain/15_2_Rel1/bin:$PATH"
cmake --build build
arm-none-eabi-size build/pitrac.elf
```

`build/` is already configured. A fresh configure needs
`-DPICO_BOARD=pitrac_ltb_v1 -DPICO_PLATFORM=rp2350`.

The same in **PowerShell 5.1** (the primary shell; no `&&`):

```powershell
cd Hardware\firmware
$env:PATH = "$env:USERPROFILE\.pico-sdk\ninja\v1.13.2;$env:USERPROFILE\.pico-sdk\toolchain\15_2_Rel1\bin;$env:PATH"
& "$env:USERPROFILE\.pico-sdk\cmake\v4.3.4\bin\cmake.exe" --build build
arm-none-eabi-size build\pitrac.elf
```

**Host tests** (native, MSVC, separate `tests/build`; 704 cases as of 2026-12-23, FW 1.86). Run
them after any change to `power_fsm.c`, `strobe_plan.c`, `strobe_profile.c`, `strobe_lut.c`,
`strobe_live.c`, `service.c`, `detect_shot.c`,
`telemetry.c`, `config_store.c`, `cal_math.c`, `adc_ring_math.h`, `fw_update.c`, `link_frame.c`,
`link_proto.c`, `link_cli.c`, `pi_link.c`, `sha256.c`, `cam_plan.c`, `strobe.c`, `camera.c`,
`shot.c`, `beam.c`, `cal.c`'s `cal_demod_model()` and `cal_scan_carrier()`, `cli.c`'s line
editor (`cli_service()`), `gpio`, `reset`, `bootsel`, `off`, `fault`, `panel`, `capture`,
`capture trig` and `strobe wave` commands, the Pi power rule or `beam sweep`'s steps,
`tools/scope.py`, or any `.pio` file. `stop_test` (image 1.14, extended in 1.15–1.18) runs
the real `beam.c` and `service.c` with `cli.c`'s line editor, `panel`, the sweep, the captures
and `strobe wave` and their print-out, and `cal.c`'s model fit and carrier scan, copied out by
`tests/extract_functions.py` (functions, and `#NAME` defines, `$NAME` statics and `@NAME`
typedefs). From 1.17 its beam slices run in time and the carrier pin is traced; from 1.18
it also runs `config_store.c`'s `cfg_apply_beam()`. Its
`stop_test console` mode is the board's console end to end, for `tools/tests/` (`52/52` as of
FW 1.79: `46` `test_scope.py` + `6` `test_lut_from_controller.py`; `scope.py`'s own reader runs
as CTest `scope.reader`, which needs Python; two pyserial cases skip without it). `pi_link_test`
(1.15) compiles the unchanged `pi_link.c` against `tests/link_standin/`, a clock, UART and DMA
ring in which a byte lands after the write index passes it. The camera tests run the PIO
programs themselves: the test build calls the SDK's `pioasm` (`%USERPROFILE%\.pico-sdk\tools\2.3.0\pioasm`)
on the same `.pio` sources and runs the words in `tests/pio_sim.c`. Without pioasm the configure
step warns and those tests are not built. `engine_test` also runs the unchanged `strobe.c`,
`camera.c` and `shot.c` against a register model (`tests/sdk_standin/`), with the `gpio` command
copied out of `cli.c` by a Python script at build time: no Python, no `engine_test`. The Pi's link tool has a Python suite, standard library only, any
machine: `python -m unittest discover -s pi/tests -p test_pitrac_link.py` (153 tests from 1.74+ —
147 passed / 6 POSIX skips on Windows, 0 warnings, about 2 min; the port-lock test, `cli-cancel` run as a process against a held port, a port
that is no tty, a process with no stdout or no stdin, and a write to a real tty that takes
nothing need POSIX, so they run on the Pi and are skipped on Windows). Its `AsAProcess` tests
run the tool as its own process, through `pi/tests/fake_board_process.py`, with OS pipes for
stdout and stderr that are closed or already full, and with thread starts refused, on both;
its `Sweep` tests put a real SIGINT at every line each command runs. Its fake board keeps the
firmware's update state (UPD_STATUS, BEGIN refused while armed), and its port runs the tool's
own bounded write, with a transport that can stall and resume (1.21).
The suite puts a stand-in in for `systemctl poweroff` at import: it never shuts the machine
down. The Pi's
shutdown hook has its own POSIX-shell test (`32` cases as of 1.74+), which runs under WSL here (on the Pi: `sh
pi/tests/test_shutdown_hook.sh`):
`MSYS_NO_PATHCONV=1 wsl.exe -e sh /mnt/c/<repo>/Hardware/firmware/pi/tests/test_shutdown_hook.sh`.
Git Bash rewrites the `/mnt/c/...` path without `MSYS_NO_PATHCONV=1`. Also run `python tools/elf_audit.py build/pitrac.elf --map build/pitrac.elf.map` and `--self-test` (`11/11` PASS) on ELF changes, plus `Software/pitrac-rpi5/Software/boardd/tests/test_pitrac_boardd.py` (`85/85`). A newly added test file or case needs a reconfigure
(`cmake tests -B tests\build`) before the build:

```powershell
cd Hardware\firmware
& "$env:USERPROFILE\.pico-sdk\cmake\v4.3.4\bin\cmake.exe" --build tests\build --config Release
cd tests\build; & "$env:USERPROFILE\.pico-sdk\cmake\v4.3.4\bin\ctest.exe" -C Release
```

**The build stamp is the image's identity.** `id` prints `built : <__DATE__ __TIME__>` of the
last `cli.c` compile, so **any rebuild that recompiles `cli.c` changes it**, and the docs then
name the wrong image. The converse bites too (2026-11-10): a rebuild that does **not** recompile
`cli.c` keeps the old stamp on a changed image, so touch `cli.c` before the build you hand over.
After a firmware change: build, read the stamp from the binary (regex
`[A-Z][a-z]{2} [ 0-9]\d \d{4} \d\d:\d\d:\d\d` over `build/pitrac.bin`), confirm **Release** with
`%USERPROFILE%\.pico-sdk\picotool\2.3.0\picotool\picotool.exe info -a build\pitrac.uf2`, take
the UF2's SHA256, and write all three into `PROGRESS.md` §0/§6/§10 and the bench doc's status
box. Don't rebuild a handed-over image just to check it: a doc-only change needs no rebuild.

**The image also has a version** (major.minor, from 1.1 on): `PITRAC_FW_VERSION_*` in
`CMakeLists.txt`, written into the image's IMAGE_DEF. `id`, `upd` and `picotool info` show it;
the boot ROM compares it between the two A/B partitions. **Bump the minor for every image that
leaves this PC.** An image no newer than the running one still installs, but buying it erases
the other partition's image whenever the old one would otherwise win the next normal boot: always for an older version, and for an equal one when the old image is in A (equal versions boot A). Then there is no fallback.
**FW 1.86 (`2026-12-23`, `Release`, `PITRAC_XIP_QSPI_EB=ON`, `PITRAC_TBYB=ON`, built `Dec 23 2026 05:59:15`) — LIVE & BOUGHT ON BOARD 5 (`pitrac2`) IN PARTITION A (`0x002000`, `1,016 KiB` slot, `boot_session_id = 1523910319`, `caps = 0x0000007f`, cleanly `IDLE`, `fault_code = 0`, `safe_off_proven = true`, `mode = short` auto-synced by `boardd`, `pitrac-lm` stopped; `1.85` fallback intact in Partition B `0x100000`):**
Note: `1.74 r2` (`INDEPENDENT_REVIEW_v1.74_r2.md`) was the last formal independent review `PASS` (`2026-12-13`, superseded); `1.75`–`1.86` are prototyping builds. Deployed to Board 5 via streaming UART OTA on `2026-12-23` (`325,308 B` in `8.4 s`, `0` retries, TBYB bought itself); Pi 5 now runs **SW `v1.87` Unified Zero-ML Vision Pipeline** (deployed `2026-12-24`, backup `/var/backups/pitrac-pre-187-20261224T113357Z`, active dataset `/var/lib/pitrac/shots/dataset_midb200_187_roi1000_v1`, superseding `v1.86.2`).
- **1.86 changes (on top of `1.85`):** Adds Outdoor Shutter Mode (`CAPS_OUTDOOR_SHUTTER` bit 6 `0x40`, `shot cfg env indoor|outdoor`, `outdoor_hold_us = 120`, `outdoor_max_hold0_us = 1500`, `cam_handshake.pio` narrow outdoor exposure windows with strict zero-relaxation Phase A→B dead-zone safety) + `GPIO11` ring-LED trigger polish (`500 ms` OFF `0%` flash on `SHOT_TRIGGERED` → `4,000 ms` phase-aligned `1.25 Hz` slow blink bridging `SHOT_IDLE→SHOT_SETTLING→SHOT_ARMED`, excluded on `shot_probe`/`shot_test`, `GPIO12` kept strictly SIO OFF `A7`).
- **1.86 artifacts & headroom (`2026-12-23`):** BIN `325,308 B` (**`~698 KiB` free** in `1,016 KiB` = `1,040,384 B` streaming-OTA A/B slot), SHA-256 `AF1986459BFCA34887A7A5204183499A0520351E436316010EC45585D8177D39`; UF2 `650,752 B`, SHA-256 `788479F134F721CE8A611086B168AD7C28C3ED844F1E2288119BC5F67F3A3163`; ELF `text 331,448 / data 0 / bss 166,064`, `free_above_heap = 323,944 B` (`316.35 KiB`); `elf_audit.py` PASS; host CTests **`704/704`** PASS.
- **1.85 (`Dec 22 2026 15:44:58`, intact Partition B `0x100000` fallback on Board 5):** First real-silicon streaming OTA `> 319,488 B` (`322,684 B`, `8.2 s`, `0` retries); adds `FW-1` live `STA/LTA` + beam-off `putt_12f`, `FW-2` `(0.7, 3.0) ms` dual-pair flash spacing (`20–55 mph`), `FW-3` fast current-verified strobe-cal hint, and `FW-LED` unified `GPIO11` ring LED. SHA-256 `193AA227193FB0F071AE98752752DB0C11FBCBA935E09B4D3F960A1A3450C521`; `free_above_heap = 323,960 B` (`316.37 KiB`); `690/690` CTests.
- **1.84 (`Dec 22 2026 12:09:01`):** Replaces the `319,488 B` static RAM staging buffer with `2 × 4 KiB` deferred-Sector-0 streaming flash-sector OTA (`1,016 KiB` A/B slots, freeing `~308 KiB` SRAM) + `CLIPPED` near-rail `<=16 / >=4079` fix. BIN `318,324 B`, SHA-256 `9C2E8EBAFAEAFFBF97B66FD0E88019A92CA4BB5092EEB6405D2A5F3CBEA039FD`; `free_above_heap = 324,016 B` (`316.42 KiB`).
- **1.83 (`Dec 21 2026 15:37:30`):** Adds `short_cmp_piv`, `refine_reject_mask` + `reject_peak_dev`, passive `~224 ms` mic streaming latch, and causal `STA/LTA` telemetry (`SHOT_FRAMES[35..47]`); live-validated on `q1–q25` (`19/19` pub, `17/19 = 89.5%` spin, `18/19 = 94.7%` mic HIT). BIN `319,180 B`, SHA-256 `6B51F75613B3B2CE198D913022D35781E1E23BAF51D3ADE4E5FCF3EE9727DBC5`; `free_above_heap = 12,736 B`.
- **1.82 (`Dec 20 2026 15:29:15`, historical — superseded by `1.83`–`1.86`):** Adds pre-edge rolling quiet `adc_baseline` latch (`<= thr_low` double-buffered `256`-sample blocks), fixing slow-transit (`> 25 ms`) baseline corruption while preserving `DQ_WINDOW_CLIP | DQ_NO_CROSSING` (`SHOT_FB_WINDOW_CLIP_PUTTER`) on `> 30.72 ms` transits; adds ROI-ready `STROBE_PIV_PERIOD_MIN_US = 4500u` (`piv_period_us ∈ [4500, 25000]`, default `11500`) + shared `strobe_multiframe_crossovers()` scaling `12/18 m/s` dynamically in both `strobe_plan_multiframe()` and `plan_interval_consistent_piv()`. BIN `318,300 B`, SHA-256 `573C882B09B26EE7F337D47C4F758ED0645A05C6B1BC55B940DC51052899C12C`; UF2 `636,928 B`, SHA-256 `38A6B7E95E64F758E86DC72AFE3884CE389790B2DC4A3E7DA28BB809D3A071C5`; `free_above_heap = 12,836 B` (`12.54 KiB`); `665/665` CTests.
- **1.81 (previously bought in Partition B `0x100000` on Board 5, `Dec 18 2026 22:08:32`):** Routes non-clipped slow `SHORT` fallbacks (`v_cmp ∈ [0.4*putter_vmin, putter_vmax)`) to `UPSTREAM_PUTTER` (keeping `SHOT_FB_SPEED_INVALID` distinct from `WINDOW_CLIP_PUTTER`) and trims `< 4.0 m/s` multi-frame putter pulse width `25 µs → 15 µs` (`1.485 mC @ 11 frames`). BIN `317,708 B` (`+1,780 B` headroom), SHA-256 `19CED734B66DC74F169032267FFA7ADD90BD80F5A9221D875A492335BB954484`; UF2 `635,904 B`, SHA-256 `5237DBE043BD2A0282FBDF78BF27AB5AA6CF3CF44D1FBE5DC7C75423F89589C9`; `free_above_heap = 12,844 B` (`12.54 KiB`); `658/658` CTests.
- **1.80 (`0d72948`):** Unified Multi-Frame `87 fps` PIV scheduler (`2` strobe frames + `1` BG frame, `11.50 ms` period) and `LINK_SHOT_FRAMES (0x0B)` (`LINK_CAPS_V180_ALL = 0x7F`). Live-verified on Board 5 `MidB200` rig (`dataset_midb200_180_mf_v1`, `26` shots, `17/18 = 94.4%` published spin).
- **1.79 (`9e8778a`, silicon-verified on Board 1 `COM5` in Partition B `0x100000`, `1.78` fallback in A):** Task 1 (`fw_layout.c`) runs `flash_safe_execute(explicit_buy_cb)` strictly from SRAM (fixing the `1.78` TBYB hang under `0xEB` continuous-read XIP); Task 2 (`dma_safe.[ch]`, `adc_engine.c`) captures `dma_stop_t.remaining` before `CHAN_ABORT` zeroes it and stops `adc_run(false)` before `dma_stop_safely()` (fixing `1.78`'s `0/8` `capture trig` `ADC_OVERRUN`). BIN `315,508 B` (`+3,980 B` headroom), SHA-256 `1F7852766C7A6EF9538E454066A4E283B1AFA9758B5BCDE5878EF518F5A305D8`; UF2 `631,296 B`, SHA-256 `7540249A27CAD4753C2464C43EEB92A31447E6DB0CA697250B4EFCBD476B15E9`; `free_above_heap = 13,120 B`; Option A stack `3,160 / 4,096 B` (`936 B` margin); `646/646` CTests + Board 1 Tests A–D (`100%` PASS).
- **1.78 (`9e8778a`):** VFP `float` parity in `detect_shot.c` + `shot.c`, `SHOT_LIVE_BURST_OVERLAP_MAX_CMP_US` `1500 -> 2500 us`, `cmd_id()` `xip qmi` readout (`D004`), `shot_stage_timing_t` (`shot stage` / `shot stat`), `PITRAC_XIP_QSPI_EB=ON` (`boot2_w25q080` `75.0 MHz` 4-bit `0xEB` continuous-read XIP).
- **1.75–1.77 (`cc5f844`, prototyping builds):** `1.75` (`STROBE_LIVE_WATCH_MAX_US` `30,000 -> 28,000 us`, slow-putt/slow-chip `SHORT` routing); `1.76` (`strobe_tail.pio` `pre_wait:` filling `32/32` PIO0 slots, `6 ms` tail slack, `tail_cut`); `1.77` (`capture trig` `15,360` max samples / `1,024`-slot DMA stop headroom + `shot mic` `max_dev`).

**1.74 r2 — Scopes A + B + C: Review 06/07 Saturation & Strict Optical CUSTOM, Firmware-Owned Supervised One-Shot Lifecycle (`0x07..0x0A`), and Genuine Beam-Off `SHOT_MIC_ONLY` + T1-A Fixture (2026-12-12/13, committed `5959907` — PASSED INDEPENDENT REVIEW [`INDEPENDENT_REVIEW_v1.74_r2.md`](captures/review_2026-12-12_v1.74/INDEPENDENT_REVIEW_v1.74_r2.md) `VERDICT: PASS` AND PREVIOUSLY BOUGHT ON BOARD 5; SUPERSEDED BY `1.75`–`1.86`):**
Reclaims `-980 B` gross zero-loss static `.bss` scratch in `shot.c` (`-784 B` net `.bss` -> `13,188 B` free main RAM above `.heap`, `+900 B` over `12 KiB`), implements Review 06 event/generation-bound tri-state rail saturation history (`UNKNOWN`/`KNOWN_CLEAN`/`OBSERVED_CLIPPED`, `0xFFFF` unknown count) surviving `30.72 ms` ring wrap/loss (conservative 8-pulse driver fallback on `UNKNOWN` or unusable aged-out clipped peaks; retained-flank `OBSERVED_CLIPPED` obeys configured `clip_mode` `FALLBACK`/`HYBRID`/`ESTIMATE` eligibility rules while keeping `interval_rejected=1` — consumers inspect `profile_executed`, `fallback_reason`, shot outcome, and the pulse list), Review 07 strict optical `CUSTOM` validation across selection/clear/replace/reboot-restore (`shot_restore_cfg`)/API/arm/final-use with distinct `profile_requested`/`profile_executed`/`fallback_reason`, Scope B firmware-owned supervised single-detected-shot lifecycle via additive `LINK_CAPS (0x07)`, `LINK_SUP_STATUS (0x08)`, `LINK_SUP_CTL (0x09)`, `LINK_SHOT_EXT (0x0A)` (keeping `LINK_PING.proto = 5` and Protocol 1..5 unchanged, single-use `auth_nonce`, cooperative `link_sup_during_cli()` during cal, owner lease/TX-mux disconnect/TTL/cancel/fault autonomous teardown with distinct timing origins, controller postcondition `SAFE_OFF_PROVEN` after the `20 ms` `DAC_SETTLE_MS` RC settling allowance — not an analog voltage measurement), and Scope C genuine opt-in beam-off `SHOT_MIC_ONLY` (`ch5_dst == NULL`, bounded `2.0 s` railed-bias warmup + LIVE `100 ms` pacing hold + pre-READY edge discard, A9 `1,024`-group `ch7` snapshot pre-BURST, T1-A 13-pulse 10 µs CUSTOM last rise `34,860 µs`, observables, and `pi/pitrac_link.py` `0x07..0x0A` + `'custom'` closing `1.73` `N1` with self-contained `pi/tests/fixtures/golden_fixtures_v1.74.json`). Zero flash-schema, Protocol 1..5 wire, or locked-file changes. Candidate `build_v1.74/` r2 `Dec 13 2026 01:00:00` (`SOURCE_DATE_EPOCH=1797123600`), BIN `317,364 B` `61E31A88…FFD3921CDD` (`2,124 B` raw / `2,048 B` UF2-decoded headroom under `319,488 B` cap), UF2 `634,880 B` `1F26137D…60DBD424`, ELF `2,148,268 B` `764E3AB7…AFE76711` (`text 323,504 / data 0 / bss 476,820`; `13,188 B` free main RAM above `.heap`; Option A stack bound `3,380 B / 4,096 B`, `716 B` margin across `1,018` operational funcs, `cmd_strobe` `344 B` / `sub sp, #288 = True`; `633/633` x64 & Win32 `/W4 /WX` `0` warnings; `570/570` mutations `clean_ok=True`). After independent review `VERDICT: PASS` and owner approval (NOT flash approval), **reflash first** only after verifying live preflight (`version`, `stamp`, `bought`, `run_start`, `other_start`); `fw_update` installs strictly into inactive partner `L->other_start` preserving `L->run_start` as fallback.
[review brief](captures/review_2026-12-12_v1.74/REVIEW_BRIEF_v1.74.md), [acceptance contract](captures/review_2026-12-12_v1.74/ACCEPTANCE.md), [interface contract](captures/review_2026-12-12_v1.74/INTERFACE_CONTRACT_v1.74.md).

**1.73 r3 Candidate (Doc-Only Refresh; Binaries & Source Byte-Identical to r2) — Runtime-Only Prototyping CLI, Pulse-Duration-Qualified Slow-Putter & Geometry Fixes, and Flash Headroom Recovery (2026-12-12, branch `feature/pitrac-rpi5-integration`, uncommitted under `Hardware/firmware/` off committed `1.71` `d7cec9e8` on top of reviewed `1.72` r2 — AWAITING MANDATORY FINAL INDEPENDENT REVIEW r3; prior r1 & r2 FAIL reports preserved verbatim; NOT YET FLASHED — zero hardware contact/acceptance on `1.73`; last evidenced Board 5 state is `1.72` r2 bought in Partition A per `2026-12-12 10:14:43.915 UTC` reconciliation receipt, live state to be verified via preflight `version`/`stamp`/`bought`/`run_start`/`other_start` before OTA, stopping on any mismatch):**
Updates `1.73` mic/tap/blocked defaults (`min_dev 350->120` / min `12` / snr min `3`, `rise_max 800->1500` / max `20000`, club grace `4500/6500/8500 us`, `tap_min_dev 250->80`, `blocked_max_us 28000->80000` us — default ceiling on sampled Schmitt pulse span, tunable `2000..100000` us), adds `shot pat custom [clear|add <g> <w>..|<w0> [g0 w1..]]` (validated through `strobe_validate_live_profile()` and `strobe_live_watch_plan()`) + `SHOT_MIC_PAT_CUSTOM` (`shot mic backup <grace_us> custom`) with empty-custom refusal at CLI/C API/arm/fire, exposes `36` table-driven runtime-only parameters (`shot_proto_t` `s_proto` `100 B` in BSS, `.data = 0`; `k_param_descs` `576 B` in flash `.rodata`) via `shot param` and `shot pat` (plus runtime `shot pat gaps` 4..9 gaps `30..200 mm`, `force_uniform` for explicit `54 mm` uniform, `tap_reset`, `detect_shot_refine_mic_ex`, `strobe prof` reading configured knobs, paired invariants, `parse_float()` `ERANGE` rejection, and legacy 8-word CLI cap preserved outside pattern data), routes unsaturated slow putts whose sampled Schmitt pulse span stays `<= blocked_max_us` past the `30.72 ms` ring via `cmp_transit_us` fallback (retaining 8-pulse driver fallback on saturated slow passes; paired 4-row `1.0 m/s` envelope regression in `shot_live_test.c`) + runtime `x_exit_mm`/`lut_delay_us` live flow, and trims `k_help` while keeping all `34/34` commands and restoring the safety warnings identified in r1 `F2` (`bench_evidence_test.ps1`; enforced guard cutoffs such as the 0.5 s watchdog capture cutoff remain in `cli.c`). Zero flash-schema, Protocol 5 wire, or locked-file changes. Candidate `build_v1.73/` `Dec 12 2026 16:00:00` (`SOURCE_DATE_EPOCH=1797091200`), BIN `306,676 B` `B27D5ADA…4475A987` (`12,812 B` raw / `12,800 B` UF2-decoded headroom under `319,488 B` 312 KiB `FWU_STAGE_BYTES` cap; `-16,656 B` `.rodata`, `-12,080 B` net BIN vs `1.72`), UF2 `613,376 B` `07B6E1C3…E850A39`, ELF `2,066,096 B` `DD232A72…1F03D30C` (`text 312,816 / data 0 / bss 477,604`; `12,404 B` free main RAM above `.heap`; Option A stack bound `3,364 B / 4,096 B`, `732 B` margin across `965` operational functions; `623/623` x64 & Win32 `/W4 /WX` `0` warnings; `540/540` mutations `clean_ok=True`; `N1`: custom acoustic backup emits pattern ID `6` in unchanged 19-byte `LINK_SHOT_MIC`, displayed as `?` by the locked `1.72` Pi client). Before OTA, confirm preflight (`version`, `stamp`, `bought`, `run_start`, `other_start`); `fw_update` installs into inactive partner `L->other_start` and preserves the verified running slot `L->run_start` as fallback (if `1.72` in Partition A still holds, `1.73` installs into inactive Partition B and preserves `1.72` in Partition A).
[review brief](captures/review_2026-12-12_v1.73/REVIEW_BRIEF_v1.73.md), [acceptance contract](captures/review_2026-12-12_v1.73/ACCEPTANCE.md).

**1.71 Candidate — 12° Rigid-Pod Rebuilt Aperiodic Strobe LUT + Fail-Closed Converter (2026-12-10, branch `feature/pitrac-rpi5-integration`, uncommitted under `Hardware/firmware/` off `33d2a21` — AWAITING MANDATORY FINAL INDEPENDENT REVIEW; NOT YET FLASHED — Board 5 remains on `1.70`; offline-prepared for zero-unplug Pi OTA after independent review PASS and 12° physical rigid-pod bring-up):**
Regenerates `src/strobe_lut.[ch]` verbatim from `Faceplate_Design\designs\rigid_pod_yaw_20261209\winner\CONTROLLER_FW169_LUT_250US.json` (SHA-256 `4af46c8b…7de248c1`, contiguous `4..95 m/s`, `92 RH + 92 LH = 184` strict `STROBE_LUT_F_OK` bins, exact RH == LH mirror symmetry, `5` active pulses in slots `0..4`, `[10, 100] us` widths, `<= 2.880 mC` @ `9 A`, `>= 553 us` gap @ `bin + 1`, `<= 67,111 us` PIO duration @ `bin 4`, `54,000 um` base aperiodic spacing, `STROBE_LUT_READINESS_US = 250u`) and extends `tools/lut_from_controller.py` to support schema `"pitrac-fw169-aperiodic-lut-v1"` fail-closed (rejecting duplicate JSON keys, missing `readiness_us`, `> uint32_t` timing, mismatched slot/gap tables, bool/NaN/negative/oversized-int widths, and malformed legacy pairs, with C `llround()` parity and full legacy `CONTROLLER.json` compatibility). Zero other `src/` changes and zero flash-schema / Protocol 5 / locked-file changes. Candidate `build_v1.71/` `Dec 10 2026 21:00:00` (`SOURCE_DATE_EPOCH=1796936400`), BIN `309,780 B` `DD412858…9D2858BF` (`9,708 B` raw / `9,472 B` UF2-decoded headroom under `319,488 B` 312 KiB `FWU_STAGE_BYTES` cap), UF2 `620,032 B` `86D7DD57…F4898426`, ELF `2,006,860 B` `F4A618FF…FA3E9C0` (`text 315,920 / data 0 / bss 476,684`; `13,324 B` free main RAM above `.heap`; Option A stack bound `3,300 B / 4,096 B`, `796 B` margin across `917` operational functions; `606/606` x64 & Win32 `/W4 /WX` `0` warnings; `483/483` mutations `clean_ok=True`; `N1`: refined `8.934954 m/s` fails closed unbooked with `SHOT_END_REFUSED` / `STROBE_REFUSE_ADC` since `193 us < 200 us` baseline remains after watch + `1,000 us` margin).
[review brief](captures/review_2026-12-10_v1.71/REVIEW_BRIEF_v1.71.md), [acceptance contract](captures/review_2026-12-10_v1.71/ACCEPTANCE.md).

**1.70 `HPF_HOLD`-Only Drift Fault, `10.0 s` Settle Timeout, `shot cfg tmo` Range Fix (2026-12-10, branch `feature/pitrac-rpi5-integration`, committed `25bc549` + Pi daemon `LIVE_SETTLE_GRACE_MS = 10500` in `33d2a21` — PASSED INDEPENDENT FINAL REVIEW [`INDEPENDENT_REVIEW_v1.70.md`](captures/review_2026-12-10_v1.70/INDEPENDENT_REVIEW_v1.70.md) `VERDICT: PASS`, 0 blocking, 2 non-blocking `N1`–`N2`, AND LIVE ON BOARD 5):**
Gates `DSHOT_ADC_DRIFT_FAULT` strictly to `HPF_HOLD` (`detect_adc_cfg_t.check_drift`), raises `SHOT_LIVE_SETTLE_MAX_US` `5.0 s -> 10.0 s`, and prints exact `board.h` `10..50000 us` on rejected `shot cfg tmo` (`1.69` r3 `N2`). Shipping `build_v1.70/` `Dec 10 2026 15:00:00` (`SOURCE_DATE_EPOCH=1796914800`), BIN `309,780 B` `6798DA15…280878E9B`, UF2 `620,032 B` `05857222…20BED30A`, ELF `2,006,852 B` `AC6156DC…86607CF` (`604/604` x64 & Win32 `/W4 /WX`, `477/477` mutations `clean_ok=True`).
[PASS report](captures/review_2026-12-10_v1.70/INDEPENDENT_REVIEW_v1.70.md), [review brief](captures/review_2026-12-10_v1.70/REVIEW_BRIEF_v1.70.md), [acceptance contract](captures/review_2026-12-10_v1.70/ACCEPTANCE.md).

**1.69 r3 Board 5 Live-Session Fixes 1–4 + Non-Overlapping Aperiodic Pulse Schedule (2026-12-09, branch `feature/pitrac-rpi5-integration`, committed `e3b9292` — PASSED INDEPENDENT FINAL REVIEW `INDEPENDENT_REVIEW_v1.69_r3.md` (`VERDICT: PASS`, 0 blocking, 2 non-blocking `N1`–`N2`; prior r1/r2 FAIL reports preserved untouched) AND LIVE ON BOARD 5 in Partition B (`0x100000`, bought via zero-unplug Pi OTA `1.68 -> 1.69`, `power_cuts +0`, `1.68` r2 intact in Partition A `0x002000` fallback; on-board live hit acceptance pending)):**
Fixes the four real-silicon findings observed during Board 5's first 6 live 9 A stereo club hits on `1.68` and upgrades the pulse schedule for unambiguous stereo + spin matching with zero flash schema or Protocol 5 wire changes:
(1) tightened `SHOT_SETTLING` (`250 ms` min dwell, `100 ms` probe spacing, `<= 6 codes/100 ms`, `3` consecutive flat intervals, `300 ms` total span `<= 12 codes`, `64`-code p2p, `5.0 s` hard cap) plus `shot_disarm_reason_t` / `shot_last_disarm()` diagnostics (double-buffered ARMED batch preservation across failed/empty reads) printed in `shot`;
(2) lowered `SHOT_CAM_TIMEOUT_DEFAULT` `20,000 -> 4,000 us`, widened `max_cam` launch margin `200 -> 1,000 us` (matching exact post-reserve dwell `pre_fire_us = min(800, 31,500 - freeze_rel_us - 1,000)` so tight `(200, 300]` us restart windows such as stock `short` `21.20..21.23 m/s` stay open), added bounded non-blocking pre-launch dwell (dry & live, dwell-phase + transition-tick non-blocking `adc_5vin_reentry_poll()` supply re-certification before re-entering BURST, `DWELL_FOR_CAMERA` wait for F6-staged captures with short `200..225 us` camera windows while preserving first-ready `s_live_ring_ready_us`, and zero-booking pre-arm refusal), preserved IRQ-masked `shot_live_pre_enable_ok`, and anchored post-launch validation at `t_trig_launch` via `strobe_gated_budget_ok_after_launch()`;
(3) completed non-blocking `ARMED -> BURST` stop and first ADC0 sample (`adc_ring_written() > 0`) before synchronous `refine + mic + plan` on fast shots (`cmp_transit_us <= 1,500 us`), restoring `D2(A)` hardware baseline overlap while preserving `F6` slow-ball dwell (`cmp_transit_us > 1,500 us`) in `ADC_MODE_ARMED`;
(4) raised `STROBE_FREEZE_SPACING_UM` `42,670 -> 54,000 um` and `STROBE_D8_PULSE0_US` `9 -> 10 us` (keeping `STROBE_MIN_WIDTH_US = 5`), applied verified aperiodic gaps `{54, 60, 96, 58, 82, 64, 90, 56, 76} mm` to `mixed`, default `short`, and regenerated `lut` (`>= 10 us` active pulse floor, `strobe_lut_slot_pos_um()`), updated default `mixed` to `2x10 + 3x35 us` (`5` pulses, `1.125 mC`, `268 mm` nominal with owner-approved `profile_enforce_live_tail_slack()` Phase B safety retiming across `2.0..100.0 m/s`), and updated `plan_interval_consistent()` to use `strobe_lut_slot_pos_um(first_slot_idx)`.
Candidate `build_v1.69/` `Dec  9 2026 18:20:00` (`SOURCE_DATE_EPOCH=1796840400`), BIN `309,668 B` `A88A4730…B4785A32` (`9,820 B` raw / `9,728 B` UF2-decoded headroom under `1.64+` `319,488 B` 312 KiB `FWU_STAGE_BYTES` cap; requires `1.64+` staging bootloader),
UF2 `619,520 B` `6634F5AD…8B181F5D`, ELF `2,006,428 B` `348269AD…B87F2C64` (all 3 byte-exact across `73` vs `101` char paths; `text 315,808 / data 0 / bss 476,676 / dec 792,484`; `13,332 B` free main RAM above `.heap`; Option A stack bound `3,300 B / 4,096 B`, `796 B` margin across `917` operational functions; locked `.pio`, `safe_state.c`, `power_fsm.c`, `strobe_live.c`, `link_proto.[ch]`, `pi/pitrac_link.py`, `config_store.[ch]`, retained RAM, and all prior reviews untouched). Host x64 `602/602` (`0` warnings), Win32 `602/602` (`0` warnings), `scope.py` `45/45`, `pitrac-link` `149` discovered / `143` passed / `6` POSIX skips (`0` warnings), `test_shutdown_hook.sh` `32/32`, `468/468` unique consecutive mutations (`clean_ok=True`).
[review brief](captures/review_2026-12-09_v1.69/REVIEW_BRIEF_v1.69.md), [acceptance contract](captures/review_2026-12-09_v1.69/ACCEPTANCE.md).

**1.68 r2 Three Bench-Validated Upgrades — Default `HPF_TRACK` Armed Mode, Selectable/Hybrid Clipped-Flank Strobe Planning, and Diagnostic-Only Mic Onset Scoring (2026-12-08/09, branch `feature/pitrac-rpi5-integration` — PASSED INDEPENDENT FINAL REVIEW `INDEPENDENT_REVIEW_v1.68_r2.md` (`VERDICT: PASS`, 0 blocking, 1 carried non-blocking comment note `N1` in `src/shot.h:126`; r1 `INDEPENDENT_REVIEW_v1.68.md` FAIL on doc-only `F1` preserved untouched) AND LIVE ON BOARD 5 in Partition A (`0x002000`, bought via zero-unplug Pi OTA `1.67 -> 1.68`, `power_cuts +0`, `1.67` r2 intact in Partition B fallback; Upgrade A `HPF_TRACK` 40.1 s continuous dry armed hold PASS with `0` drift disarms)):**
Adds three runtime-only upgrades on top of reviewed `1.67` r2 (`d1cf98f`) with zero flash schema or Protocol 5 wire changes:
(A) `shot cfg hpf track|hold` (default `HPF_TRACK`, mutable only in `SHOT_IDLE`), eliminating the ~15–17 s `HPF_HOLD` leakage drift disarm while retaining `HPF_TRACK` baseline settling in `SHOT_SETTLING`, bound armed HPF integrity checking against `s_armed_hpf`, and active `DSHOT_ADC_DRIFT_FAULT` fault detection;
(B) `adc_clip_frac_q8` (`round(sat_span / fwhm * 256)`, keeping all four certified interval endpoints strictly zero on clipped peaks) plus `shot cfg clip fallback|hybrid|estimate` (default `fallback`), `clip_max <0..200>` (default `100` %), and `clip_derate <0..30>` (default `8` %), preserving `DQ_SATURATED`, `LINK_SHOT_F_UNCERTAIN = 1`, conservative `first_delay_us = 0`, speed-independent exclusion for `custom`/`upstream`, and all live-strobe/charge/open-load/camera safety guards;
(C) `shot cfg mic off|log` (default `log`) diagnostic-only O(N)/O(1)-stack (`72 B` frame, verified work bound `<= 64 + 2*N` mic sample reads for `N <= 3,840`) integer mic onset scoring (`detect_shot_refine_mic()`) on reused `s_snap_ch7[4096]` printed on one `mic    :` line in `shot last` (fast-shot processing `cmp_transit_us <= 1,500 us` starts while the 200 µs `ADC_MODE_BURST` baseline fills; slow-shot scoring precedes `ADC_MODE_BURST`; target RP2354B WCET remains unmeasured; 2 µs `ch7` slot offset, signed `ref_age_us`, single-rounded Q4 RMS, lapped/oversized rejection, pre-existing excursion suppression, bit-15 skip + `ADC conv_err` distinction, zero Protocol 5 layout change, and zero optical trigger veto).
Shipping `build_v1.68/` `Dec  8 2026 16:15:00` (`SOURCE_DATE_EPOCH=1796746500`), BIN `306,868 B` `5E43E322…1817F85E1` (`12,620 B` raw / `12,544 B` UF2-decoded headroom under `1.64+`/`1.65`/`1.66`/`1.67`'s `319,488 B` 312 KiB `FWU_STAGE_BYTES` cap; requires `1.64+` staging bootloader),
UF2 `613,888 B` `9DD719CB…B02F4F9A4E`, ELF `1,986,908 B` `22C9774C…2665E822CD` (all 3 byte-exact across `73` vs `101` char paths; `text 313,008 / data 0 / bss 476,592 / dec 789,600`; `13,416 B` free main RAM above `.heap`; Option A stack bound `3,284 B / 4,096 B`, `812 B` margin across `905` operational functions; locked `.pio`, `safe_state.c`, `power_fsm.c`, `strobe_live.c`, `link_proto.[ch]`, `pi/pitrac_link.py`, `config_store.[ch]`, retained RAM, and all prior reviews untouched). Host x64 `591/591` (`0` warnings), Win32 `591/591` (`0` warnings), `scope.py` `45/45`, `pitrac-link` `149` discovered / `143` passed / `6` POSIX skips (`0` warnings), `test_shutdown_hook.sh` `32/32`, `440/440` unique consecutive mutations (`clean_ok=True`).
[r2 PASS report](captures/review_2026-12-08_v1.68/INDEPENDENT_REVIEW_v1.68_r2.md), [review brief](captures/review_2026-12-08_v1.68/REVIEW_BRIEF_v1.68.md), [acceptance contract](captures/review_2026-12-08_v1.68/ACCEPTANCE.md), [r1 FAIL report](captures/review_2026-12-08_v1.68/INDEPENDENT_REVIEW_v1.68.md).

**1.67 r2 Option B — ADC-Only Software Schmitt Trigger & Diagnostic 4:1 Clipped-Flank FWHM with Unconditional Safe Fallback (2026-12-08, branch `feature/pitrac-rpi5-integration`, committed `d1cf98f` off `02cca05` — PASSED INDEPENDENT FINAL REVIEW `INDEPENDENT_REVIEW_v1.67_r2.md` (`VERDICT: PASS`, 0 blocking, 2 non-blocking doc/comment notes `R2-N1`–`R2-N2`; r1 `INDEPENDENT_REVIEW_v1.67.md` FAIL preserved untouched) AND LIVE ON BOARD 5 in Partition B (`0x100000`, bought via zero-unplug Pi OTA `1.66 -> 1.67`, `power_cuts +0`, `1.66` r3 intact in Partition A fallback; Step 1 `WP0.3` PASS: `3 min 14 s` quiet soak = `0` false triggers, `10/10` = `100 %` real golf balls captured with dual-Mira220 handshakes, `0` `CAM_TIMEOUT`, `0` faults)):**
Retires `U15` (LM393) / `PIO2 SM0` from `shot arm` / `shot arm live`, triggering directly from the running 4-ch `ADC_MODE_ARMED` DMA ring (`{5V_IN, TIA, DETECT, MIC}` @ `125 ksps/ch`) via a lightweight non-blocking read-only `ch5` cursor (`adc_idle_ch5_baseline`, `adc_armed_cursor_sync`, `adc_armed_read_ch5_since`, reusing `s_settle_ch5[256]`) and pure-C11 software Schmitt-trigger FSM (`detect_adc_fsm_t`: runtime-only `shot cfg thr_high|thr_low` with `thr_high <= 3900`, pre-arm quiet sync, post-sync monotonicity latch, ns-grid pulse duration, sub-sample interpolated fall estimate rounded to whole microseconds + closed physical fall bracket, `> 28 ms` blocked-beam discard staying armed, sustained `HPF_HOLD` baseline-drift disarm to `SHOT_IDLE`); adds diagnostic-only 4:1 clipped-flank Gaussian FWHM recovery (`FWHM = sqrt((w1^2 - w2^2) / 2)`, zero planning endpoints) in `detect_shot_refine()` with empirical baseline-scaled limb monotonicity, flat-shelf veto (`clip_shelf_ok`), 2:1 midpoint check, slow-shot snapshot copy cap (`3840` groups), and unconditional safe fixed fallback (`STROBE_UPSTREAM_DRIVER`, `interval_rejected = true`, no speed-based deadline) in `shot.c` whenever `DQ_SATURATED` is set (owner-approved Option B closing r1 F1); preserves Protocol 5 `LINK_SHOT_REPORT`, `pitrac_link.py`, `config_store`, all `.pio` programs, `safe_state.c`, `power_fsm.c`, `strobe_live.c`, and retained RAM.
Shipping `build_v1.67/` `Dec  8 2026 15:15:00` (`SOURCE_DATE_EPOCH=1796742900`), BIN `303,636 B` `4EC9D984…124B084A` (`15,852 B` raw / `15,616 B` UF2-decoded headroom under `1.64+`/`1.65`/`1.66`'s `319,488 B` 312 KiB `FWU_STAGE_BYTES` cap; requires `1.64+` staging bootloader),
UF2 `607,744 B` `6CA9F54A…558F8DA9`, ELF `1,973,496 B` `B7029336…9621B93A` (all 3 byte-exact across `73` vs `101` char paths; `text 309,776 / data 0 / bss 476,504 / dec 786,280`; `13,504 B` free main RAM above `.heap`; Option A stack bound `3,276 B / 4,096 B`, `820 B` margin across `900` operational functions; locked `.pio`, `safe_state.c`, `power_fsm.c`, `strobe_live.c`, `link_proto.h`, `pi/pitrac_link.py`, `config_store.[ch]`, and `INDEPENDENT_REVIEW_v1.67.md` untouched). Host x64 `583/583` (`0` warnings), Win32 `583/583` (`0` warnings), `scope.py` `45/45`, `pitrac-link` `149` discovered / `143` passed / `6` POSIX skips (`0` warnings), `test_shutdown_hook.sh` `32/32`, `416/416` unique consecutive mutations (`clean_ok=True`).
[r2 PASS report](captures/review_2026-12-08_v1.67/INDEPENDENT_REVIEW_v1.67_r2.md), [review brief](captures/review_2026-12-08_v1.67/REVIEW_BRIEF_v1.67.md), [acceptance contract](captures/review_2026-12-08_v1.67/ACCEPTANCE.md), [r1 FAIL report](captures/review_2026-12-08_v1.67/INDEPENDENT_REVIEW_v1.67.md).

**1.66 r3 Wave 1 Hardening (`W1-1`–`W1-16` + r1 `F1`–`F6` / `N1`–`N2` + r2 doc-only `R2-F1`–`R2-F3` / `N1` closure, 2026-12-04/05, commit `462c59c` on `feature/pitrac-rpi5-integration` — PASSED INDEPENDENT FINAL REVIEW `INDEPENDENT_REVIEW_v1.66_r3.md` (`VERDICT: PASS`, 0 blocking, 2 non-blocking doc notes `N1`–`N2`) AND LIVE ON BOARD 5 in Partition A via zero-unplug Pi OTA `1.65 -> 1.66`, `TRIAL_BOUGHT_OK`, `power_cuts 0`, `1.65` r4 intact in Partition B fallback; r1 & r2 FAIL reports preserved untouched):**
Implements Wave 1 (`W1-1`–`W1-16`) firmware, Pi link/shutdown-hook, and offline bench-tool hardening plus all r1 `F1`–`F6` / `N1`–`N2` and r2 doc-only `R2-F1`–`R2-F3` / `N1` closures (debounced `RPI5_ON` down detection in `PS_SHUTTING_DOWN`; deferred late-Pi shutdown in `PS_BENCH_RUNNING`; tightened `[0.95, 1.085]` `adc5vcal` scale envelope validated in `cfg_init`/`adc5vcal` + joint voltage & trim-independent raw-code USB veto `> 2875` healthy / `> 2891` recovery & blind capture — effective Board 5 `1.0688` thresholds `4.954 V` healthy / `4.982 V` recovery & capture alongside unchanged `5.05 / 4.60 / 4.90 V` constants; exact unpadded half-open on-window sample-backed load proof `run_has_sample_in_window` for 30 % open-load & Phase B tail release, with scoped certified Phase-A launch bounds and safe late-tail veto outside the envelope; rail-aware GPIO33 HPF writes; manual `run_live` burst-end charge booking; distinct `STROBE_RUN_READBACK_LOST`; exact-argc busy-shot stop parser + `LINK_E_BUSY` `0xF8`; non-blocking acquisition USB deferral across `SHOT_ARMED`/`SHOT_SETTLING`/`shot_busy` in both `pi_link.c` with `stdio_usb` mute & `pi_link_arm_ack` and `cli.c` + non-IDLE refusal of multi-KB dumps + `strobe wave` generation guard; per-group `s_cfg_default_mask` so accepted post-default edits survive `cfg save` while `phase_carrier_ready` blocks mismatched-carrier phase edits + telemetry CRC validation; active-only `beam_duty_stable_ms` + `beam_plan` 1 kHz `cal.c` fix; strict `adc_capture` / `adc_capture_triggered` integrity & partial Phase B tail marking; `fw_layout` `boot_info_valid` fail-closed reboot, UART1 RX DMA overrun detection, and Pi/bench tooling hardening).
Shipping binaries byte-identical to r2: `Dec  4 2026 20:00:00` (`SOURCE_DATE_EPOCH=1796414400`), BIN `294,396 B` `2ECA8F95…A5B4E12B7` (`516 B` raw / `512 B` UF2-payload margin under `1.23`'s `294,912 B` 288 KiB cap; `25,092 B` under `1.64+`/`1.65`'s `319,488 B` 312 KiB cap),
UF2 `588,800 B` `C35589AB…24CED590`, ELF `1,907,360 B` `CB12CB24…8DD367E0` (all 3 byte-exact across `73` vs `101` char paths; `text 300,536 / data 0 / bss 476,396 / dec 776,932`; `13,612 B` free main RAM above `.heap`; stack bound `2,780 B / 4,096 B`, `1,316 B` margin across `896` operational functions; locked `.pio`, `safe_state.c`, prior `v1.65` reviews, and r1/r2 `INDEPENDENT_REVIEW_v1.66*.md` untouched). Host x64 `574/574` (`0` warnings), Win32 `574/574` (`0` warnings), `scope.py` `45/45`, `pitrac-link` `149` discovered / `143` passed / `6` POSIX skips (`0` warnings), `pitrac-boardd` `32/32`, `test_shutdown_hook.sh` `32/32`, `394/394` unique consecutive mutations (`clean_ok=True`).
[r3 PASS report](captures/review_2026-12-04_v1.66/INDEPENDENT_REVIEW_v1.66_r3.md), [review brief](captures/review_2026-12-04_v1.66/REVIEW_BRIEF_v1.66.md), [acceptance contract](captures/review_2026-12-04_v1.66/ACCEPTANCE.md), [r1 FAIL report](captures/review_2026-12-04_v1.66/INDEPENDENT_REVIEW_v1.66.md), [r2 FAIL report](captures/review_2026-12-04_v1.66/INDEPENDENT_REVIEW_v1.66_r2.md).

**1.64 OTA-sized Release & `V163-N1` Closure (2026-12-03, branch `feature/fw-shot-path`, uncommitted off `1.63` PASS `466d115` — AWAITING FINAL INDEPENDENT REVIEW; NOT FLASHED, zero hardware acceptance yet):**
Compiles Release at `-Os` globally while pinning hot TUs (`src/strobe_live.c`, `src/dma_safe.c` at `-O3`; `src/adc_engine.c`, `src/detect_shot.c`, `src/strobe.c` at `-O2`) and adds an explicit 4-sample (2×32-bit word) fast copy loop in `adc_ring_nb_copy()`, reducing `pitrac.bin` from `345,460 B` (`1.63`) to **`283,420 B`** (`11,492 B` below `1.23`'s `294,912 B` / 288 KiB OTA staging limit, zero CLI/help edits) while preserving `1.63`'s `<= 3,464.1 us` unconditional bin-4 timing bound; raises `FWU_STAGE_BYTES` to **`312 KiB` (`319,488 B`)** leaving `14,144 B` (`13.81 KiB`) free main RAM above `.heap`; adds canonical Tarjan-SCC ELF audit `tools/elf_audit.py` closing `V163-N1` (`15` cyclic regions in `emit_run`).
Candidate `Dec  3 2026 12:40:30` (`SOURCE_DATE_EPOCH=1796301630`), BIN `283,420 B` `6811C97A…989461CC`,
UF2 `567,296 B` `FB3C301C…223727FB`, ELF `1,856,716 B` `AD9F4452…CBC9800E` (all 3 byte-exact; `text 289,560 / data 0 / bss 475,864 / dec 765,424`; stack bound `2,772 B / 4,096 B`, `1,324 B` margin across `870` operational functions; `detect.pio`/`power_fsm.c`/`beam.c`/`strobe_tail.pio` unchanged). Host x64 536/536, Win32 536/536, `scope.py` 45/45, `pitrac-link` 139/139 on Windows (6 POSIX skips, 0 warnings), 306/306 unique consecutive mutations.
[Review brief](captures/review_2026-12-03_v1.64/REVIEW_BRIEF_v1.64.md), [acceptance contract](captures/review_2026-12-03_v1.64/ACCEPTANCE.md).

**1.63 Checkpoint 3 (`WP5` live detected shot; Round 17, 2026-12-03, branch `feature/fw-shot-path`, uncommitted off `1.46` PASS `0e39ec0` — PASSED independent offline confirm review; 0 blocking, 1 minor reporting-label note `V163-N1`; NOT FLASHED, zero hardware acceptance yet):**
Closes both blocking findings (`V162-F1`, `V162-F2`) and both non-blocking notes (`V162-N1`, `V162-N2`) from **NOT PASSED `1.62`** (and prior **NOT PASSED `1.47`–`1.61`**): in `adc_5vin_read()` (`src/adc_engine.c`, `src/power_fsm.c` 100% UNCHANGED), whenever `shot_busy()` is true and `!shot_fast_eligible` (`r.total_w < 524`, `r.gap_unconfirmed`, or stale `last_us`), NEVER falls through to the `1,048 us` blocking wait regardless of `(now - r.start_us)` — instead verifies DMA `EN|BUSY`, zero `FCS`/DMA errors, newest retired `ch1` validity via `active_ring_newest_of()` (guarded by `r.total_w > ADC_RING_INFLIGHT_WORDS + slot`), and `>= 1` live DMA write-index advance within `<= 16 us`, returning `ADC_5VIN_NOT_SAMPLED` if advancing or failing closed as `ADC_5VIN_STALLED`/`ADC_5VIN_INVALID` on stall/error while preserving the full `524`-word post-request read for ALL `!shot_busy()` calls including `PS_STANDBY` 5.05 V latch admission (`F1`); `wp5_v160_f2_supply_check_across_tail_launch_window` records exact `adc_5vin_read` entry/return timestamps and asserts strict interval intersection (`read_start_us <= ap_end && read_end_us >= ap_start`) with the exact `[rise - 3, rise + 27]` aperture for BOTH bin 4 RH and canonical 9 µs putter plus the `63,050 us` unprimed-handoff, `61,000 us` wrapped-ring, stalled-unprimed, and `w = 9` retired-slot-0 vs stale-slot-1020 controls (`F2`); `src/adc_engine.h` documents the `!shot_busy()` vs `shot_busy()` contracts explicitly with the nominal `1.024 ms` 128-sample window (`N1`); and `REVIEW_BRIEF_v1.63.md` / `elf_checks_v163.log` report the exact split-body clean shape-loop PCs (`0x10017972..0x1001799e` + `0x100179e4..0x100179e8`) (`N2`).
Release `Dec  3 2026 03:31:55` (`SOURCE_DATE_EPOCH=1796268715`), BIN `345,460 B` `3E09794E…6855D50A`,
UF2 `691,200 B` `6CDE8FEC…CA6D72F4`, ELF `2,626,272 B` `4133697E…336A9A97` (all 3 byte-exact; `text 351,600 / data 0 / bss 451,324 / dec 802,924`; stack bound independently cross-checked at `2,644 B / 4,096 B`, `1,452 B` margin; `detect.pio`/`power_fsm.c`/`beam.c` unchanged). Host x64 536/536, Win32 536/536, `scope.py` 45/45 (0 skips), `pitrac-link` 139/139 on Windows (6 POSIX skips, 0 warnings/unraisables), 303/303 unique consecutive mutations.
[PASS report](captures/review_2026-12-02_v1.63/INDEPENDENT_REVIEW_v1.63.md), [review brief](captures/review_2026-12-02_v1.63/REVIEW_BRIEF_v1.63.md), [acceptance contract](captures/review_2026-12-02_v1.63/ACCEPTANCE.md). **Offline gate cleared for controlled Board 5 prototype bring-up (DRY first, then 6c-disciplined LIVE); never load rejected `1.24`–`1.28`, `1.30`–`1.45`, or `1.47`–`1.62`.**

**1.62 Checkpoint 3 Round 16 (NOT PASSED: `V162-F1`, `V162-F2`, `V162-N1`–`N2`; NOT FLASHED):**
Superseded by `1.63`. [1.62 report](captures/review_2026-12-02_v1.62/INDEPENDENT_REVIEW_v1.62.md).

**1.61 Checkpoint 3 Round 15 (NOT PASSED: `V161-F1`, `V161-F2`, `V161-N1`; NOT FLASHED):**
Superseded by `1.62`. [1.61 report](captures/review_2026-12-02_v1.61/INDEPENDENT_REVIEW_v1.61.md).

**1.60 Checkpoint 3 Round 14 (NOT PASSED: `V160-F1`, `V160-F2`, `V160-N1`–`N2`; NOT FLASHED):**
Superseded by `1.61`. [1.60 report](captures/review_2026-12-02_v1.60/INDEPENDENT_REVIEW_v1.60.md).

**1.59 Checkpoint 3 Round 13 (NOT PASSED: `V159-F1`, `V159-N1`; NOT FLASHED):**
Superseded by `1.60`. [1.59 report](captures/review_2026-12-02_v1.59/INDEPENDENT_REVIEW_v1.59.md).

**1.58 Checkpoint 3 Round 12 (NOT PASSED: `V158-F1`–`F3`, `V158-N1`; NOT FLASHED):**
Superseded by `1.59`. [1.58 report](captures/review_2026-12-02_v1.58/INDEPENDENT_REVIEW_v1.58.md).

**1.57 Checkpoint 3 Round 11 (NOT PASSED: `V157-F1`, `V157-F2` external KiCad locks, `V157-N1`–`N2`; NOT FLASHED):**
Superseded by `1.58`. [1.57 report](captures/review_2026-12-02_v1.57/INDEPENDENT_REVIEW_v1.57.md).

**1.56 Checkpoint 3 Round 10 (NOT PASSED: `V156-F1`–`F2`, 0 non-blocking; NOT FLASHED):**
Superseded by `1.57`. [1.56 report](captures/review_2026-12-02_v1.56/INDEPENDENT_REVIEW_v1.56.md).

**1.55 Checkpoint 3 Round 9 (NOT PASSED: `V155-F1`–`F4`, `N1`; NOT FLASHED):**
Superseded by `1.56`. [1.55 report](captures/review_2026-12-02_v1.55/INDEPENDENT_REVIEW_v1.55.md).

**1.54 Checkpoint 3 Round 8 (NOT PASSED: `V154-F1`–`F5`, `N1`; NOT FLASHED):**
Superseded by `1.55`. [1.54 report](captures/review_2026-12-02_v1.54/INDEPENDENT_REVIEW_v1.54.md).

**1.53 Checkpoint 3 Round 7 (NOT PASSED: `V153-F1`–`F6`, `N1`–`N3`; NOT FLASHED):**
Superseded by `1.54`. [1.53 report](captures/review_2026-12-02_v1.53/INDEPENDENT_REVIEW_v1.53.md).

**1.52 Checkpoint 3 Round 6 (NOT PASSED: `V152-F1`–`F5`, `N1`–`N2`; NOT FLASHED):**
Superseded by `1.53`. [1.52 report](captures/review_2026-12-02_v1.52/INDEPENDENT_REVIEW_v1.52.md).
**1.51 Checkpoint 3 Round 5 (NOT PASSED: `V151-F1`–`F4`, `N1`; NOT FLASHED):**
Superseded by `1.52`. [1.51 report](captures/review_2026-12-02_v1.51/INDEPENDENT_REVIEW_v1.51.md).
**1.50 Checkpoint 3 Round 4 (NOT PASSED: `V150-F1`–`F8`, 0 non-blocking; NOT FLASHED):**
Superseded by `1.51`. [1.50 report](captures/review_2026-12-01_v1.50/INDEPENDENT_REVIEW_v1.50.md).
**1.49 Checkpoint 3 Round 3 (NOT PASSED: `V149-F1`–`F7`, `N1`; NOT FLASHED):**
Superseded by `1.50`. [1.49 report](captures/review_2026-12-01_v1.49/INDEPENDENT_REVIEW_v1.49.md).
**1.48 Checkpoint 3 Round 2 (NOT PASSED: `V148-F1`–`F8`, `N1`; NOT FLASHED):**
Superseded by `1.49`. [1.48 report](captures/review_2026-12-01_v1.48/INDEPENDENT_REVIEW_v1.48.md).
**1.47 Checkpoint 3 Round 1 (NOT PASSED: `V147-F1`–`F8`, `N1`–`N2`; NOT FLASHED):**
Superseded by `1.48`. [1.47 report](captures/review_2026-12-01_v1.47/INDEPENDENT_REVIEW_v1.47.md).
**1.46 Checkpoint 2 (WP3 dry + WP4 + WP6-dry Protocol 5; Round 17, 2026-12-01, branch `feature/fw-shot-path`, DRY ONLY — PASSED independent offline confirm review; 0 blocking, 0 non-blocking; NOT FLASHED, zero hardware acceptance):**
Closes all Round 16 findings (`V145-F1`–`F3`, 0 non-blocking) from **NOT PASSED `1.45`** (no firmware C defect identified in `1.43`–`1.45` reviews; no firmware C changes in `1.44`–`1.46`; prior **NOT PASSED `1.30`–`1.45`**; live `WP5` is NOT assigned to `1.30`–`1.46` — next minor `1.47+` in Checkpoint 3): address-keyed executable bodies & `SymbolTable` disambiguating colliding file-local C names in both TU orders (`V145-F1`), iterative multi-hop veneer chain resolution with cycle detection (`V145-F2`), and strict allowlist-based `_prove_stack_slot0_store()` rejecting `stl`/`stlex`/`strex`/partial-width/SP-alias writes (`V145-F3`) in `stack_bound_v146.py` (`ANALYZER_VERSION = "v1.46"`, independently cross-checked on the shipping ELF: `682` operational nodes; `2,220 B` FG + `400 B` ordinary `0x80` IRQ = `2,620 B / 4,096 B`, `1,476 B` margin).
Release `Dec  2 2026 00:00:00` (`SOURCE_DATE_EPOCH=1796169600`), BIN `301,508 B` `8B5F5F3E…E449E2B`,
UF2 `603,136 B` `27275C38…6401D0F`, ELF `2,373,500 B` `9F678951…8736718` (all 3 byte-exact). Host x64
454/454, Win32 454/454, `scope.py` 45/45 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX
skips, 0 warnings/unraisables), 173/173 mutations.
[PASS report](captures/review_2026-11-30_v1.46/INDEPENDENT_REVIEW_v1.46.md), [review brief](captures/review_2026-11-30_v1.46/REVIEW_BRIEF_v1.46.md).
**Software & artifact gate cleared (DRY ONLY); never load rejected 1.24–1.28 or 1.30–1.45.**
**1.45 Checkpoint 2 Round 16 (NOT PASSED: `V145-F1`–`F3`, 0 non-blocking; no firmware C defect identified; DRY ONLY; NOT FLASHED):**
Superseded by `1.46`. [1.45 report](captures/review_2026-11-30_v1.45/INDEPENDENT_REVIEW_v1.45.md).
**1.44 Checkpoint 2 Round 15 (NOT PASSED: `V144-F1`–`F2`, `N1`–`N2`; no firmware C defect identified; DRY ONLY; NOT FLASHED):**
Superseded by `1.45`/`1.46`. [1.44 report](captures/review_2026-11-30_v1.44/INDEPENDENT_REVIEW_v1.44.md).
**1.43 Checkpoint 2 Round 14 (NOT PASSED: `V143-F1`–`F2`, `N1`–`N3`; no firmware C defect identified; DRY ONLY; NOT FLASHED):**
Superseded by `1.44`/`1.45`. [1.43 report](captures/review_2026-11-30_v1.43/INDEPENDENT_REVIEW_v1.43.md).
**1.42 Checkpoint 2 Round 13 (NOT PASSED: `V142-F1`–`F3`, `N1`; DRY ONLY; NOT FLASHED):**
Superseded by `1.43`/`1.44`. [1.42 report](captures/review_2026-11-30_v1.42/INDEPENDENT_REVIEW_v1.42.md).
**1.41 Checkpoint 2 Round 12 (NOT PASSED: `V141-F1`–`F5`, `N1`–`N2`; DRY ONLY; NOT FLASHED):**
Superseded by `1.42`/`1.43`. [1.41 report](captures/review_2026-11-30_v1.41/INDEPENDENT_REVIEW_v1.41.md).
**1.40 Checkpoint 2 Round 11 (NOT PASSED: `V140-F1`–`F4`, `N1`–`N2`; DRY ONLY; NOT FLASHED):**
Superseded by `1.41`/`1.42`. [1.40 report](captures/review_2026-11-30_v1.40/INDEPENDENT_REVIEW_v1.40.md).
**1.39 Checkpoint 2 Round 10 (NOT PASSED: `V139-F1`–`F3`, `N1`; DRY ONLY; NOT FLASHED):**
Superseded by `1.40`/`1.41`. [1.39 report](captures/review_2026-11-30_v1.39/INDEPENDENT_REVIEW_v1.39.md).
**1.38 Checkpoint 2 Round 9 (NOT PASSED: `V138-F1`–`F3`, 0 non-blocking; DRY ONLY; NOT FLASHED):**
Superseded by `1.39`/`1.40`. [1.38 report](captures/review_2026-11-30_v1.38/INDEPENDENT_REVIEW_v1.38.md).
**1.37 Checkpoint 2 Round 8 (NOT PASSED: `V137-F1`–`F4`, `N1`; DRY ONLY; NOT FLASHED):**
Superseded by `1.38`/`1.39`. [1.37 report](captures/review_2026-11-30_v1.37/INDEPENDENT_REVIEW_v1.37.md).
**1.36 Checkpoint 2 Round 7 (NOT PASSED: `V136-F1`–`F4`, `N1`–`N2`; DRY ONLY; NOT FLASHED):**
Superseded by `1.37`/`1.38`. [1.36 report](captures/review_2026-11-30_v1.36/INDEPENDENT_REVIEW_v1.36.md).
**1.35 Checkpoint 2 Round 6 (NOT PASSED: `V135-F1`–`F4`, `N1`–`N2`; DRY ONLY; NOT FLASHED):**
Superseded by `1.36`/`1.37`. [1.35 report](captures/review_2026-11-30_v1.35/INDEPENDENT_REVIEW_v1.35.md).
**1.34 Checkpoint 2 Round 5 (NOT PASSED: `V134-F1`–`F5`, `N1`–`N3`; DRY ONLY; NOT FLASHED):**
Superseded by `1.35`/`1.36`. [1.34 report](captures/review_2026-11-30_v1.34/INDEPENDENT_REVIEW_v1.34.md).
**1.33 Checkpoint 2 Round 4 (NOT PASSED: `V133-F1`–`F6`, `N1`–`N4`; DRY ONLY; NOT FLASHED):**
Superseded by `1.34`/`1.35`. [1.33 report](captures/review_2026-11-30_v1.33/INDEPENDENT_REVIEW_v1.33.md).
**1.32 Checkpoint 2 Round 3 (NOT PASSED: `V132-F1`–`F7`, `N1`–`N4`; DRY ONLY; NOT FLASHED):**
Superseded by `1.33`/`1.34`. [1.32 report](captures/review_2026-11-30_v1.32/INDEPENDENT_REVIEW_v1.32.md).
**1.31 Checkpoint 2 Round 2 (NOT PASSED: `V131-F1`–`F9`, `N1`–`N5`; DRY ONLY; NOT FLASHED):**
Superseded by `1.32`/`1.33`. [1.31 report](captures/review_2026-11-30_v1.31/INDEPENDENT_REVIEW_v1.31.md).
**1.30 Checkpoint 2 Round 1 (NOT PASSED: `V130-F1`–`F6`, `N1`–`N3`; DRY ONLY; NOT FLASHED):**
Superseded by `1.31`/`1.32`/`1.33`. [1.30 brief](captures/review_2026-11-30_v1.30/REVIEW_BRIEF_v1.30.md).
**1.29 independent offline closure review PASS (2026-11-30, branch `feature/fw-shot-path`,
software & artifact gate only — NOT flashed):**
[PASS report](captures/review_2026-11-30_v1.29/INDEPENDENT_REVIEW_v1.29.md) (0 blocking
`V129-F`; 3 non-blocking notes `V129-N1`–`N3` for Checkpoint 2). Closes `V128-F1`–`F2` and `N1`
from rejected `1.28` ([1.28 report](captures/review_2026-11-30_v1.28/INDEPENDENT_REVIEW_v1.28.md)):
`detect_shot_poll()` uses PIO-domain continuous idle confirmation via `detect.pio`'s
`wait 1 pin 0` PC (`DETECT_PIO_IDLE_PC_OFFSET = 1u`, `DETECT_PIO_QUIET_MARGIN_US = 2u`,
`detect_shot_pio_is_active()`, `src/detect.pio` unchanged) rather than raw GPIO46 samples so
CPU-visible `0.2 us` LOW notches while the SM is counting HIGH never split one sampled pass into
two events (F1); `adc_5vin_read()` checks `s_ring_dma_unsafe || s_mode_busy` BEFORE
`s_bench_capture` and both `adc_capture()` and `adc_capture_triggered()` refuse entry or abort
before arming capture DMA when `s_ring_dma_unsafe` is set, keeping `ADC_5VIN_STALLED` visible so
real `power_fsm.c` refuses `STANDBY` immediately and drops a `BENCH_RUNNING` latch after the
existing 500 ms debounce (6th 100 ms monitor step), while healthy capture keeps `NOT_SAMPLED`
(F2, N1). Release `Dec  1 2026 01:20:08` (`SOURCE_DATE_EPOCH=1796088008`), BIN 271468 B
`7A35EEFC…A8F70E57`, UF2 543232 B `E523062E…C025F4F`. Host x64 388/388, full Win32 32-bit
388/388, `scope.py` 44/44, `pitrac-link` 135/135 on Windows (6 POSIX skips), 77/77 mutations
caught in disposable `%TEMP%` copy (`tree_hash.py` `differ: none`).
[Closure brief](captures/review_2026-11-30_v1.29/REVIEW_BRIEF_v1.29.md). **Software/artifact gate
cleared (zero hardware/flash acceptance yet); never load rejected 1.24–1.28.**
**1.28 NOT PASSED (`V128-F1`–`F2`, `N1`; all 1.27 cases confirmed closed; never flashed):** [1.28 report](captures/review_2026-11-30_v1.28/INDEPENDENT_REVIEW_v1.28.md).
**1.27 NOT PASSED (`V127-F1`–`F3`, `N1`; all 1.26 vectors confirmed closed; never flashed):** [1.27 report](captures/review_2026-11-30_v1.27/INDEPENDENT_REVIEW_v1.27.md).
**1.26 NOT PASSED (`V126-F1`–`F4`, `N1`–`N2`; never flashed):** [1.26 report](captures/review_2026-11-30_v1.26/INDEPENDENT_REVIEW_v1.26.md).
**1.25 NOT PASSED (`V125-F1`–`F3`, `N1`–`N2`; all 1.24 counterexamples confirmed closed; never flashed):** [1.25 report](captures/review_2026-11-30_v1.25/INDEPENDENT_REVIEW_v1.25.md).
**1.24 NOT PASSED (`V124-F1`–`F6`, `N1`–`N4`; never flashed):** [1.24 report](captures/review_2026-11-30_v1.24/INDEPENDENT_REVIEW_v1.24.md).
**1.23 independent confirm review PASS**, protocol 4, with its matching Pi client.
[Independent verdict](captures/review_2026-11-27_v1.23/INDEPENDENT_REVIEW_v1.23.md): V122-F1 closed. A stop counted during a zero-byte
failed retry is checked before returning; the client attempts the original ticket's
abort. No delivery guarantee. Release `Nov 27 2026 22:52:29`, BIN 256484 B
`20C16DD5…2570A641`, UF2 513024 B `6F5606E7…6A210028`. Not flashed.
[Review brief](captures/review_2026-11-27_v1.23/REVIEW_BRIEF_v1.23.md).
**1.22 independent confirm review NOT PASSED (V122-F1).** [1.22 report](captures/review_2026-11-27_v1.22/INDEPENDENT_REVIEW_v1.22.md).
Release `Nov 27 2026 21:43:38`, BIN 256484 B `AE54FB09…0E77945C`, UF2 513024 B
`AFE6D160…D5B21C16`. No MCU change from 1.21 except stamp and version. The Pi client
distinguishes a stopped retry from a stopped first send, keeps accepted-prefix evidence
through I/O errors, checks the frame deadline before each write attempt, and distinguishes
APPLY accepted from unknown. One actual producer required. **Not flashed.**
1.21 failed independent confirm review ([report](captures/review_2026-11-27_v1.21/INDEPENDENT_REVIEW_v1.21.md)).
The minor is a number: 1.10 to 1.22 are above 1.9.
- **As submitted (claims superseded by V121-F1–F4): 1.21 was 1.20's machine code with only the version changed; the prior review's findings were all
  in `pi/pitrac_link.py`** (`PROGRESS.md` §6, 2026-11-27). The `.bin` differs from 1.20's in 11
  bytes: the minor in the same seven places, and four digits of the build time. An update asks
  the board's update state first and drops only what its own BEGIN started (V120-F1); two
  Ctrl-Cs still send the stop before the tool stops waiting (V120-F2); every frame is written
  in bounded time, a stop seen until the port takes its first byte (V120-F3); a writer thread
  that cannot start leaves its stream unavailable, and the exit stands (V120-F4); output
  progress counts per 4 KB (V120-N1); a Ctrl-C just before a prompt waits ends it (V120-N2).
  Step 6.3b checks that the scope counts every edge (V120-N3). 349/349 host tests; 44/44
  `scope.py`; the Pi tool's 131 (all on the Pi; 125 on the PC, where six need POSIX); 197
  mutations, all caught (192 on the PC, the five POSIX ones on the Pi). Release
  `Nov 27 2026 12:42:37`, `.bin` SHA256 `17F5694B…3621635C`. **Not flashed: awaiting its
  confirm review at submission; subsequently rejected (V121-F1–F4).**
- **1.20 independent confirm review NOT PASSED (V120-F1–F4, N1–N3).** Both artifacts
  reproduced; 349/349 host tests; all 15 differing bytes explained. [Independent review](captures/review_2026-11-27_v1.20/INDEPENDENT_REVIEW_v1.20.md)
- **1.20 was 1.19's machine code with only the version changed; its review's findings were all
  off the board again** (`PROGRESS.md` §6, 2026-11-27). The `.bin` differs from 1.19's in 15
  bytes: the minor in the same seven places, and the build stamp (the day as well as the time,
  in two date strings). `pitrac_link.py` counts Ctrl-C from `main()` on and acts on it only
  while an outcome is pending, with one decision point per exit (V119-F1); a stdout or stderr
  that blocks is given up after 2 s, a command's output never holds up its stop, and after an
  accepted apply the poweroff request comes before any line (V119-F2); no stdin is no answer
  (V119-N1). `BRINGUP_NEW_BOARD.md` Step 6.3b's records (200 µs at 6.25 GS/s, on the MSO54B)
  hold the periods they measure (V119-F3). 349/349 host tests; 44/44 `scope.py`; the Pi tool's
  110 (all on the Pi; 105 on the PC, where five need POSIX); 173 mutations, all caught (168 on
  the PC, the five POSIX ones on the Pi). Release `Nov 27 2026 10:59:33`,
  `.bin` SHA256 `2D0F191A…E9A491B9`. Never flashed.
- **1.19 independent confirm review NOT PASSED (V119-F1–F3, N1).** Both artifacts reproduced;
  349/349 host tests; all 13 differing bytes explained. [Independent review](captures/review_2026-11-26_v1.19/INDEPENDENT_REVIEW_v1.19.md)
- **1.19 was 1.18's machine code with only the version changed; its review's findings were all
  off the board** (`PROGRESS.md` §6, 2026-11-26). The `.bin` differs from 1.18's in 13 bytes:
  the minor in seven places and the build stamp. `pitrac_link.py` keeps an outcome once had,
  whatever stdout, stderr, a Ctrl-C or the close then do (V118-F1). `BRINGUP_NEW_BOARD.md`
  Step 6.3b takes the pin's high time from the period on the same trace, and claims nothing
  between its three settings (V118-F2). `scope.py` words its id's limit (V118-N1). 349/349 host
  tests; the Pi tool's 87/87 on the Pi (83 on the PC, where four need POSIX); mutations:
  all 153 caught, 149 on the PC and the four POSIX-only ones (P7, P8, P31, P36) among the Pi tool's 58 on the Pi. Release `Nov 26 2026 22:28:40`, `.bin` SHA256 `1A18BDEC…03409826`. Never
  flashed.
- **1.18 independent confirm review NOT PASSED (V118-F1, F2).** Both artifacts reproduced;
  349/349 host tests. [Independent review](captures/review_2026-11-26_v1.18/INDEPENDENT_REVIEW_v1.18.md)
- **1.18 was 1.17 with V117-F2/F3 and N1–N3 fixed, and V117-F1 answered in the procedure**
  (`PROGRESS.md` §6, 2026-11-26). `BRINGUP_NEW_BOARD.md` Step 6.3b measures at the carrier
  itself, with its uncertainty. `scope.py` takes a record only after its command's own echo.
  `cli-cancel` is UNKNOWN with the ticket through its whole run. The beam's pin rejoins after
  its dark with no counter wait; a saved carrier comes back as saved. 349/349 host tests; the Pi
  tool's 73/73 on the Pi (70 on the PC, where three need POSIX); mutations: all 130 caught, 126 on
  the PC and the Pi tool's 36 on the Pi. Release
  `Nov 26 2026 18:30:12`, `.bin` SHA256 `B8A5EA64…2A6B059C`. Never flashed.
- **1.17 independent confirm review NOT PASSED (V117-F1–F3).** Both artifacts reproduced;
  348/348 host tests. [Independent review](captures/review_2026-11-26_v1.17/INDEPENDENT_REVIEW_v1.17.md)
- **1.17 is 1.16 with V116-F1–F4 fixed and N1/N2 addressed** (`PROGRESS.md` §6, 2026-11-26):
  the carrier held to 1–200 kHz on every path; the beam's pin held low through any change made
  while it runs, so no pulse is stretched; `capture ... id=<n>`. On the PC and Pi side,
  `scope.py` joins a line a read timeout cut and takes only its own record, and `pitrac-link
  cli-cancel` that cannot open the port is UNKNOWN with the ticket. 348/348 host tests; the Pi
  tool's 70 pass on the PC but for the two POSIX ones; 116 of 116 mutations run on the PC
  caught. P7, P8 and P31 need the Pi, which did not answer this round. Release `Nov 26 2026 17:38:39`,
  `.bin` SHA256 `B4DFE0B6…CBE0A108`. **Failed its confirm review (above); never flashed.**
- **1.16 independent confirm review NOT PASSED (V116-F1–F4).** Both artifacts reproduced;
  345/345 host tests. Keep Board 5 on bought 1.12 in A with r5 in B. Hold §8.11.
  [Independent review](captures/review_2026-11-26/INDEPENDENT_REVIEW_v1.16.md)
- **1.16 is 1.15 with V115-F1–F7 and N1/N2 fixed** (`PROGRESS.md` §6, 2026-11-26): CR LF is one
  Enter at the USB console; a stop on a dump's last line is too late to cut it; the beam's 25 %
  is on the PWM's high time; `cal model` and `scan carrier` put the carrier back register for
  register; link protocol 4 names the session in every CLI answer; a long `capture` is refused
  under the watchdog. On the PC and Pi side, `scope.py` and `pitrac-link`. 345/345 host tests;
  the Pi tool's 66 tests pass on the PC but for the POSIX port lock; 88 of 88 mutations run on
  the PC caught. P7 and P8, the port's two locks, need the Pi, which did not answer this round;
  that code is unchanged since 1.15, where both were caught on the Pi. Release
  `Nov 26 2026 12:11:17`, `.bin` SHA256 `EE5338B0…933E18AB`. **Failed its confirm review
  (above); never flashed.**
- **1.15 independent confirm review NOT PASSED (V115-F1–F7).** Both artifacts reproduced.
  Firmware tests passed 336/336. Keep Board 5 on bought 1.12 in A with r5 in B. Hold §8.11. [Independent review](captures/review_2026-11-25/INDEPENDENT_REVIEW_v1.15.md)
- 1.14 introduced tickets and Pi power-command guards. **Independent review NOT PASSED (V114-F1–F8).** Keep Board 5 on bought 1.12 in A with r5 in B. The submitted binary reproduced and all 323 host tests passed. [Independent review](captures/review_2026-11-24/INDEPENDENT_REVIEW_v1.14.md)
- 1.13 was protocol 2. **Independent review NOT PASSED (V113-F1 through F6); never left this
  PC.**
- 1.12 is 1.11 with text only:
  - the `J4: NO CAMERA (CR-09)` printouts and comments retired after 7c;
  - 7c.1's measured `t_cam` in comments;
  - V111-N1/N2's wording.
  300/300 host tests and 2/2 mutations. Its machine code is identical to 1.11 apart from the
  version constant. **Independent software review PASS with wording notes**
  (`PROGRESS.md` §6, "Image 1.12"). On Board 5 since 2026-11-23 (partition A; r5 in B).
- 1.11 is 1.10 with V110-F1 fixed. `reset` and `bootsel` check again after their 50 ms
  output wait, immediately before the reboot, and disarm the watchdog only then. They
  refuse while the board is POWERING_ON. 299/299 host tests, 30/30 mutations.
  **Independent confirm review PASS** for the sampled guard rules and prescribed workflow
  (`PROGRESS.md` §10); V110-F1 closed, V111-N1/N2 nonblocking wording notes. Physical
  reset/BOOTSEL and Pi/strobe acceptance still run by §8.10, with its Pi-off reset state.
- 1.10 is 1.9 with V19-F1 fixed. Plain `reset`, `bootsel` and `cfg save` count a Pi's 3V3
  sensed now as a Pi, through `power_pi_maybe_present()`; so do the telemetry save and an
  update's install, which sit behind `cfg save`'s guard. The FSM itself is unchanged.
  298/298 host tests, 25/25 mutations. **Confirm review NOT PASSED (V110-F1):** a Pi
  can raise 3V3 during the reset commands' 50 ms wait after that check. Keep 1.10 off
  every board; full V19-F1 closure remains incomplete (`PROGRESS.md` §10).
- 1.9 is 1.8 with the strobe's Pi observed fresh (V18-F1): the 3V3 sensed now and the
  power FSM's classification together, UNSETTLED when they disagree, which neither arms
  live mode nor lets a session run on. Its new `strobe_fsm_test` links the real
  `power_fsm.c`, `service.c` and `strobe.c`. **V18-F1/N1 confirmed closed, but overall
  review NOT PASSED (V19-F1):** pre-existing plain reset/bootsel and config-save guards
  still trust cached Pi presence. Keep 1.9 off every board (`PROGRESS.md` §10).
- 1.8 is 1.7 with the strobe allowed to fire with a Pi powered. Live mode then arms no
  watchdog (owner, 2026-11-12), and a live session ends if a Pi appears or goes away. It
  also words `level` as an aiming aid (V17-N1). **Independent review NOT PASSED (V18-F1):**
  cached Pi presence defeats the intended session/watchdog rule. Keep it off every board
  (`PROGRESS.md` §10). §8.10 is owner-approved but blocked until a corrected candidate
  passes independent review.
- 1.7 is 1.6 without 1.6's all-phase `level`, back to 1.5's current-phase reading, and with
  1.6 review's comment note.
- It keeps the `cal demod` floor, the saved threshold restored at boot, and `cfg save` naming
  its fix.
- It is Board 4's next image; Board 4 shipped on 1.5.
- **Its independent review passed** (2026-11-12; `PROGRESS.md` §10), with nonblocking
  wording note V17-N1: use `level` relatively and the sweep for final acceptance.
  This software review does not record a completed flash or hardware acceptance.
- 1.6 failed its review (V16-F1) and never left this PC. 1.5 (2026-11-10) is Phase 7 after its
  review's fixes; 1.2, 1.3 and the rejected 1.4 came the same day.
- `build/` and `build_hang/` still hold r5 (1.1) for the other boards' §8.0b and §8.7: do not
  rebuild them.
- Later images are built apart, in `build_v<version>/`: `build_v1.2/`, `build_hang_v1.2/`,
  `build_v1.3/`, `build_v1.5/`, `build_v1.6/` (rejected), `build_v1.7/`, `build_v1.8/` (rejected),
  `build_v1.9/` (rejected), `build_v1.10/` (rejected), `build_v1.11/` and `build_v1.12/` (review passed),
  `build_v1.13/` (the Pi's CLI over the link; independent review NOT PASSED, 2026-11-24),
  `build_v1.14/` (protocol 3, independent review NOT PASSED, 2026-11-25), `build_v1.15/`
  (independent confirm review NOT PASSED, 2026-11-26), `build_v1.16/` (protocol 4, independent
  confirm review NOT PASSED, 2026-11-26), `build_v1.17/` (independent confirm review NOT
  PASSED, 2026-11-26), `build_v1.18/` (independent confirm review NOT PASSED, 2026-11-26),
  `build_v1.19/` (independent confirm review NOT PASSED, 2026-11-27), `build_v1.20/`
  (independent confirm review NOT PASSED, 2026-11-27), `build_v1.21/` (submitted for
  independent confirm review and rejected, 2026-11-27), `build_v1.22/` (rejected, V122-F1),
  `build_v1.23/` (software review passed; hardware acceptance pending).
  They are
  gitignored (`PROGRESS.md` §6).
A build folder reused for unreviewed work no longer holds what was reviewed: give the next image
a new version and folder rather than rebuilding a reviewed one (`build_v1.4/` was removed for
this, 2026-11-10). Configure one with
`cmake -B build_v<x.y> -G Ninja -DPICO_BOARD=pitrac_ltb_v1 -DPICO_PLATFORM=rp2350-arm-s -DCMAKE_BUILD_TYPE=Release`.

**Doc links:** `python tools/check_doc_links.py` checks every relative link and `#anchor` in the
firmware docs (exit 1 on a break). Run it after moving or renaming sections.

**CMake Tools:** use the private CMake/Ninja/ARM tools, the existing `build/` directory,
and the **Release** variant for the established bench build. `[Unspecified]` lets the
Pico SDK select its ARM toolchain; do not choose a desktop Visual Studio kit. Verify
`CMAKE_BUILD_TYPE` in `build/CMakeCache.txt`: the extension can default to **Debug**.
Selecting Release may only reconfigure; **CMake: Build** must then finish. Check the UF2
timestamp and `picotool info -a` build attributes as well as the cache before approving flash.

**Flash:** type `bootsel` at the board's CLI (it disarms the watchdog itself), or hold SW1 and tap
SW2. Drag `build/pitrac.uf2` onto the `RP2350` drive (the datasheet's name for it, §5.5; these
docs said `RPI-RP2`, the RP2040's, until 2026-10-20). From the 2026-10-19 image on, **no USB
path can reset the board**: `picotool … -f` and a 1200-baud open do nothing to a running board,
and `picotool info`/`load` need it in BOOTSEL first.

**If the PC blocks writes to the `RP2350` drive** (a policy restriction on the owner's PC, found
2026-11-11), load with picotool instead. It uses the PICOBOOT interface, not the drive:
- `picotool load -p <n> -v -x <file.uf2>`, where `<n>` is the partition that is **not**
  running, from `upd`'s `layout` line: A = 0, B = 1. The first image after the table goes
  into 1.
- `-x` makes the reboot a flash-update boot, which is what lets a try-before-you-buy image run
  on trial.
- On Board 4, `picotool load` followed by `reboot -u` left the image `tbyb: not bought`, and
  it never ran.
- Confirmed on Board 4, 2026-11-11: r5 into B with `-p 1 -v -x` → `ON TRIAL: bought itself`.

**From image 1.1 (2026-10-20) the image is try-before-you-buy and the flash can be split A/B:**
- **Every reflash is a trial.** The boot ROM runs a just-loaded image on a flash-update boot;
  the image buys itself at the end of its init (`upd` shows `ON TRIAL: bought itself`). One that
  never gets there is not run again: the previous image comes back by itself within ~17 s.
- **Once per board, the partition table** (`build/pitrac_pt.uf2`, from
  `partition_table.json`), by `BENCH_P8_PI.md` §8.7. After it, each drag goes into the
  partition that is not running, so reflashes alternate A and B. The first one after the table
  goes into B: with nothing in B the boot ROM would boot A. The config sectors sit outside
  both and are never touched.
- 🔴 **Never load an image older than 1.1 onto a board with the table.** It does not know about
  the partitions, bus-faults at its first config read, and its boot erases the good image.
  Recovery: BOOTSEL and any 1.1+ UF2.
- **SWD (`tools/flash_swd.sh`) refuses by default:** it writes at flash offset 0, over the
  table, and a try-before-you-buy image never starts after an SWD reset.
- **From a Pi on the board:** `pitrac-link update` (`pi/README.md`; `BENCH_P8_PI.md` §8.9). The
  board's one reset comes after it has shut the Pi down.
- **The update note and the telemetry mirror are a contract between images.** They sit in
  no-init RAM: the image that installs an update writes them, and the image it installs reads
  them at *its* addresses. Moved silently, an update into the new image is not reported and the
  Pi is not powered back on. So the build stops if either moves or changes size
  (`tools/check_retained.cmake`, `PITRAC_RETAINED` in `CMakeLists.txt`); the script says what to
  do when a move is deliberate.

**Serial:** USB CDC on J6. The port depends on the board and the PC: board 3 has been
**COM11**; board 1 has been **COM5** (2026-10-06 onward). Logs in `captures/` are named
`COM<n>_<date>...txt`, so the COM number also tells you which board a log came from. `help` lists every command, and also
flags any command in the dispatch table that its own text fails to document.

**Save serial data to a file, not by copying scrollback.** Microsoft Serial Monitor 0.13.1
defaults to **9000 lines**, less than a normal ADC capture. With monitoring stopped, set
**Log File Directory** to `captures/`, enable **Toggle File Logging**, then start monitoring.
After the capture ends, stop and use **Open the last used log file**. Verify with a short
`id` log first. Logging only saves subsequent output; increasing scrollback cannot recover
discarded lines. **Logging Verbosity** controls extension diagnostics, not serial capture.
🔴 **The file log can reorder output** (2026-10-12): whole chunks of a `strobe` status landed
after the prompt, with nothing lost, while the on-screen scrollback had the true order. A USB
CDC stream cannot reorder, so this is the logger. Where order is the evidence (a per-firing
readback, a `strobe wave` CSV), the **scrollback** is the record: raise its line limit above the
output's length, then copy it into `captures/`. Keep the file log as a backup.
Stop monitoring before giving COM11 to the host scope tool.

**Host tool:** `tools/scope.py` (needs `pyserial`, `matplotlib`). Block capture, `--roll` live
view, and `--trig` hardware-triggered single shot. Auto-named output goes to `captures/`
(gitignored). `plt.show()` blocks until the plot window is closed — that is not a hang.

### Preparing an image for its independent review (how 1.14–1.23 were done)

The owner pastes the reviewer's verdict; the full report is
`captures/review_<date>_v<X>/INDEPENDENT_REVIEW_v<X>.md`. **`captures/` is gitignored:** the
review folders (briefs, patches, mutation runners and their logs, `old_tool_check.py`) and
`captures/review_tooling/` exist only on this PC. Never delete them; the next round starts
from the last one. Nothing is flashed or committed in a round. A round, for image 1.N after
1.X failed:
1. **Record the verdict:** a `PROGRESS.md` §6 "NOT PASSED" entry (each finding and how it was
   reproduced), §0's row, a §10 top block; `HANDOFF.md`'s version status.
2. **Before any edit, snapshot the code paths:** `python captures/review_tooling/snapshot_round.py
   captures/<1.X's folder>/v1.12_to_v1.X.patch <scratch>/v1X`.
3. **Read every line each finding names**, and the firmware it reaches. Fix the cause, not a
   guard after it, and word each claim at the layer it is tested (§5 rule 10).
4. **Test at the layer the finding was reproduced:** through `main()`, as a process
   (`pi/tests/fake_board_process.py`), at every line (`Sweep`), against a fake board that keeps
   the state the claim touches. Then show the new checks fail on 1.X's tool: the latest
   `old_tool_check.py` is the pattern (1.X's tool is `1522bd7`'s blob + 1.X's full patch).
5. **The image:** `PITRAC_FW_VERSION_MINOR` + 1, with a history line in `CMakeLists.txt`; the
   "first image" strings (`pi/pitrac_link.py`'s "image 1.N on" and firmware-before wording,
   `tools/scope.py` and `tools/tests/test_scope.py`). Build into `build_v1.N/` with
   `$env:SOURCE_DATE_EPOCH` set and the configure line `-G Ninja -DPICO_BOARD=pitrac_ltb_v1
   -DPICO_PLATFORM=rp2350-arm-s -DCMAKE_BUILD_TYPE=Release`. Check the stamp's date is today's
   (the epoch is read as UTC). Rebuild in a clean folder (`%TEMP%`) and compare both files byte
   for byte; `captures/<last>/bindiff.py` against 1.X's `.bin` must show only the minor (seven
   places) and stamp digits. Host tests, `scope.py` tests, the Pi suite with
   `-W error::ResourceWarning`.
6. **Mutations:** copy the last `mutate_v1X.py`; run `captures/review_tooling/check_mutations.py`
   on it first; retarget what no longer applies, retire what the round removed, add one per new
   safeguard, each naming what removing the code actually does. Hash the tree
   (`review_tooling/tree_hash.py`) before and after; run all on the PC (`python -B mutate_v1N.py
   .`, the pyserial wheel on `PYTHONPATH`, in the background: ~5 min). Anything but "caught" is
   a defect in the test or the mutation. Never edit `src/`, `tests/`, `pi/` or `tools/` while
   it runs.
7. **The Pi:** `review_tooling/stage_pi.py`, `scp`, `unpack.sh`, then the review folder's
   `run_on_pi.sh` (the suite, then every P mutation, as the ordinary user `pitrac2`, no sudo).
   Copy `pi_run.txt` and `pi_tests.txt` back, then remove the folder on the Pi.
8. **The patches:** `review_tooling/make_patches.py --prev <1.X's full patch> --snapshot
   <step 2's copy> --out <new review folder> --old 1.X --new 1.N` → `PROBLEMS: none`.
9. **The brief and the docs:** `REVIEW_BRIEF_v1.N.md` (the last brief is the template: findings
   table, identity, patches, evidence, what to check, a hash table of every file). `PROGRESS.md`
   §0/§6 (with an "I was wrong" list)/§10, this file's version status, §3 rule 10 and §5 rule 10,
   `CHANGELOG.md`, `DEVELOPER_GUIDE.md`, `pi/README.md`, `BENCH_P8_PI.md` 8.11's identity and
   `scp` names. `tools/check_doc_links.py`, `review_tooling/eols.py` on every touched file,
   `AGENTS.md` == `CLAUDE.md`.
10. **Report to the owner:** what changed, the evidence, what I got wrong, the owner's open
    decisions, and a paste-ready message for the reviewer (the last one is in `PROGRESS.md` §6's
    submission entry and the brief's header).

---

## 5. How the owner works — follow these

These came from direct feedback. They are not style preferences; each one exists because the
alternative cost time.

1. 🔴 **Say "reflash first" at the TOP of any instructions that follow a firmware change**, and say
   what is in the pending build. Running a 6-minute procedure on stale firmware and discovering it
   afterwards is the failure this prevents.
2. **Bench procedures are step-by-step, and every step states the board state**: rail up/down, beam
   on/off, carrier, duty, HPF TRACK/HOLD, `adcmode`, target geometry. Then the exact serial
   commands, then what the output should look like, then the pass criterion.
3. **Quantitative, in physical units.** Microseconds, millivolts, picoamps — not "looks fine". The
   owner sends logic-analyser CSVs and plot screenshots and expects real analysis of them.
4. **When a claim turns out wrong, retract it plainly and record the error in `PROGRESS.md`.** The
   error and why it happened is often the most reusable line in the log. The owner will catch
   mistakes (a wrong probe pad, an instrument-bandwidth comparison) — check the objection
   properly rather than defending the original.
5. **After any change, audit both the docs AND the firmware's printed output and comments for
   staleness.** A CLI message that asserts an old number, or a doc step superseded by a warning box
   above it, has caused real bench errors here more than once.
6. **The owner commits.** Do not commit unless asked. Leave the tree ready and say so.
7. **One carrier frequency for every board and user**: 104166.67 Hz. `scan carrier` is a
   *verification* that nothing folds in, never a way to pick a frequency.
8. **Safety-relevant firmware gets an independent review before it is handed over** — a second,
   fresh read of the change (another model, or a reviewer with no stake in it) aimed at real
   defects, plus host tests for every fix it finds, and a deliberate mutation per fix to prove
   the test catches it. Both 6c defects (a double conduction raising the staircase; an
   interrupt-dependent baseline split) were found this way on 2026-10-07, not by the author.
9. **Read the owner's serial logs before assuming board state.** `captures/COM<n>_*.txt` are
   the Serial Monitor file logs. They have answered "which image is flashed?" when no `id` was
   sent: printed wording differs between builds.
10. **Word each claim at the layer it was tested, and test at the layer the claim names.**
    Images 1.14 to 1.18 failed five independent reviews in a row (`PROGRESS.md` §6), mostly on
    claims one layer above their tests:
    - a compare register for the LED;
    - one frequency for a range, and a nominal time for a measured one;
    - an id for a transaction;
    - a zero-time model for a real delay;
    - a printing callback for the process's real stdout.

    Before writing "X holds", list every entry point and every layer between the test and X.
    Then test each one: the process entry point with real pipes, every command and not only the
    one reported, the physical quantity where the claim puts it, with its uncertainty. Or word
    the claim at the layer tested, and say what it does not cover. A safeguard no test can
    reach is either given a test or removed.

    Image 1.19 failed a sixth time the same way (V119-F1–F3): a guard applied after the hazard
    leaves a window before it, however small. Two habits from it:
    - **Remove the hazard, then sweep it.** If something asynchronous (a signal, a stall) can
      land between two lines, design so it cannot act there, and test with it at *every* line
      the run executes, not at the lines you thought of (`pi/tests/test_pitrac_link.py`
      `Sweep`: a real SIGINT at each line event).
    - **Read every number in a procedure as the instrument will.** A timebase is also a record
      length: check that what the step asks for fits in what it sets (V119-F3), and nothing
      that must happen waits behind something that can stall (V119-F2).

    Image 1.20 failed a seventh time (V120-F1–F4). Three habits from it:
    - **Make the fake as stateful as the claim.** The tests' board answered UPD_STATUS as
      always idle and took a BEGIN while armed, so no test could see an abort drop an update
      the run had not begun. Model the state the claim touches as the firmware keeps it.
    - **List every call on the path that can block or fail, and bound or handle each one.**
      The serial write had no deadline, so "an apply is waited for, 8 × 0.3 s at most" was not
      true; a thread start could raise after the exit was decided.
    - **A sweep must assert the property, not only an allowed exit.** "Exit 5 is allowed for
      two Ctrl-Cs" passed runs that sent no stop at all. Check what must have happened: the
      stop frame, the board's state.

    **1.21 failed on neighboring paths (V121-F1–F4).** Before coding, fix the
    acceptance contract: distinguish this write attempt from the operation across
    retries, and known zero from missing evidence. Cross accepted prefixes with timeout,
    write error and wait error. Advance the clock during positive progress as well as a
    stall. On old and new clients record ordered frames, final board-model state, OS
    exit and the **whole** operator diagnostic together. A stop check is not atomic
    with a syscall; a deadline check is not an OS scheduling bound.

    **1.22:** test the signal and the transport fault *together*. Put the signal
    inside the wait that raises, with the original command already running. A
    ticket and UNKNOWN exit do not prove an abort was attempted; record its exact
    frame even when the port accepts zero bytes of the abort.

---

## 6. Doc discipline — what goes where

| Doc | Holds | Rule |
|---|---|---|
| `PROGRESS.md` | live status (§0, §10 top block), settled facts, rules, decisions, recent log, backlog | **the record, with `PROGRESS_ARCHIVE.md`.** Append; mark superseded entries rather than deleting them. When it grows unwieldy, **move** closed history to the archive **verbatim**, under the same § number, and leave a pointer — never rewrite it (first done 2026-10-05) |
| `PROGRESS_ARCHIVE.md` | closed history moved out of PROGRESS.md | verbatim only; nothing in it is current status |
| `BRINGUP_NEW_BOARD.md` | the ordered per-board procedure and the 3-board sign-off table | **the driver** for a new board; links to the `BENCH_*.md` procedure rather than copying it |
| `BENCH_*.md` | how to run each phase once | procedures carry a board-state table and pass criteria. **Dated results go in PROGRESS**, not here — a bench doc keeps only a short status box linking to them |
| `NEXT_BOARD_REV.md` | hardware change requests (CR-xx) | a CR raised on data states what would close it |
| `START_HERE.md` | first-time toolchain and flash walkthrough | not a status doc beyond one line |

**Keep one-off design validation separate from per-board steps** (`PROGRESS.md` §0.5). Before
calling a step per-board, ask: *what would have to change for this answer to change?* If only a
design respin would change it, it is done once.

---

## 7. Tooling traps on this machine

| Trap | What to do |
|---|---|
| **Shell heredocs and `-c` strings eat backticks and backslashes.** Markdown and C string patches arrive corrupted. | Write the patch as a Python script with the file-writing tool, and build `` ` `` and `\` with `chr(96)` / `chr(92)`. |
| **Files mix CRLF and LF.** An exact-match replace silently finds nothing. | Detect the file's EOL, convert the search string to it, and **assert exactly one match** before replacing. |
| **Encoding damage recurs.** Double-encoded em-dashes (`â€"`) and BOMs appeared in 13 source files and printed garbage to the serial console. A BOM before a shebang breaks the script. | Sweep `src/` and `tools/` for non-ASCII after edits. Source should be ASCII apart from deliberate emoji in comments. |
| **The shell's working directory can reset between tool calls.** | Use absolute paths, or `cd` in the same command. |
| **CMake Tools can retain an `EEXIST` failure creating `build/.cmake/api`, even when it is a normal directory.** | Inspect the path first. On 2026-09-18, selecting a kit and temporarily moving the generated metadata did not recover it; **Developer: Reload Window** did. No build-directory deletion was needed. Recheck the **Release** variant afterwards. |
| **Logic-analyser CSVs are 0.6–1.5 GB.** | Stream line-by-line and block-reduce; never load whole. Only numpy is installed — **no pandas**. |
| **Python 3.14 / numpy 2.x**: `ndarray.ptp()` is gone. | Use `np.ptp(arr)`. |
| **Primary shell is PowerShell 5.1**; bash (Git Bash) is also available. | Don't mix their syntax in one command. No `&&`/`||` in PowerShell 5.1: use `;` and `if ($?) { ... }`. |
| **Piping a Python script into `python -` from PowerShell mangles non-ASCII** (emoji, `—`, `µ`, `§`): the match string no longer matches, or the file gets `?` written into it. | Keep piped scripts' search strings ASCII-only, or write the script to a file first; for edits around emoji, use a plain editor/edit tool. Assert one match before replacing. |
| **PowerShell 5.1 to `ssh` (the Pi, host `pitrac2` in `~/.ssh/config`)**: double quotes inside the remote command are stripped, so `$(...)`, `|` and quoted words break; and text piped into `ssh` arrives with a UTF-8 BOM in front and a CR at the end (a sudo password piped that way is rejected, 2026-11-18). | Write each remote step as a bash script with the file-writing tool, `scp` it, and run `ssh -o BatchMode=yes pitrac2 bash <script>`. Strip `\xEF\xBB\xBF` and `\r` from anything a remote script reads from stdin. When `pitrac2.local` does not resolve (it has not since 2026-11-25), the Pi answers over Tailscale: add `-o HostName=100.108.88.114 -o HostKeyAlias=pitrac2.local` to `ssh` and `scp` (owner, 2026-11-26). Give a remote script `< /dev/null`, so nothing in it can wait on the terminal. |
| **.NET file calls in PowerShell (`[IO.File]::ReadAllText("rel\path")`) resolve relative paths against the process directory, not the PowerShell location.** | Always pass absolute paths to `[IO.File]` methods. |
| **Host tests build with MSVC `/W4 /WX`**: a runtime check on a compile-time constant (`CHECK(CONST_A <= CONST_B)`) is warning C4127 → error. | Use file-scope `_Static_assert` for relations between `board.h` constants; keep `CHECK` for computed values. |
| **KiCad 10 `.kicad_pcb` syntax**: a pad's net is `(net "GND")` with no net number (older parsers expect `(net 12 "GND")`); pad `(at x y rot)` is relative to the footprint and must be rotated by the footprint's angle (positive = counter-clockwise on screen, y down). The JLC CPL CSV has **no test points** (TP1–TP6). | Parse footprints between `\n\t(footprint "` markers; read positions from the `.kicad_pcb`, not the CPL. Verify a pad position against one known part before trusting the rest. |
| **The netlist says what should connect, not what the copper does.** J8.17 is on +3V3_Pi5 in the netlist but has no copper; a bench step built on the netlist failed (2026-10-30, `NEXT_BOARD_REV.md` CR-27). | Before telling the owner two pads connect, run `& "C:/Program Files/KiCad/10.0/bin/kicad-cli.exe" pcb drc --format json --severity-all -o <scratchpad>/drc.json <the .kicad_pcb>` (read-only) and check `unconnected_items`; on these boards J8.17 is the only one. The fab gerbers name each copper object's net (`%TO.N,<net>*%`). |
| **The view tool / an editor can show stale content right after a write.** | Verify an edit with a search, not by re-reading the view. |
| **This PC's Python has no `pyserial`; WSL is blocked by policy.** | Put the wheel on `PYTHONPATH` for a run (`%TEMP%\pyserial_probe\*.whl`; if gone, `python -m pip download pyserial==3.5 --no-deps -d %TEMP%\pyserial_probe`); never install into the owner's Python. POSIX-only tests and mutations run on the Pi. |
| **`git apply` in a plain folder writes CRLF here** (`core.autocrlf=true`). | In scratch folders run git with `-c core.autocrlf=false`, and compare files in git's stored form (CRLF folded to LF; check first that no `1522bd7` blob holds a CR). `captures/review_tooling/make_patches.py` does this. |
| **Mutation runs lie in quiet ways.** | Run Python with `-B` and clear `__pycache__` (a reused `.pyc` ran the wrong mutation once); touch every test that `#include`s a `.c` (MSBuild skips files under `%TEMP%`); skip lists by exact name, never `startswith`; bound every wait in the tests themselves, so a mutation fails rather than hangs (the runner's HUNG is a failure); keep any real side effect out of reach (the suite replaces `systemctl poweroff` at import); a new safeguard can make an old one unreachable: remove it and retire its mutation. Verify the tree's hashes after every run. |
| **The Pi 5's kernel uses 16 KB pages.** A pipe holds 256 KB and frees room a page at a time. | Pipe-timing tests move ≥ 64 KB per step, and their reader threads are non-blocking and joined before the test ends (one that outlived its test read the next test's pipe by its reused descriptor). |
| **sudo on the Pi.** | The tests and mutations need none. If a step does, ask the owner; never put a password into a file, a command line, a doc or a message. |
| **`picotool reboot -u` returns before the board has re-enumerated.** The next command fails: `...returned an error: rebooting`, or `Communication with RP2350 device failed` (Board 5, 2026-11-23). | `Start-Sleep -Seconds 5` after every `reboot -u`, before the next picotool command. A failed command wrote nothing; repeat it. |

---

## 8. Measurement lessons that were expensive

Every one of these produced a confident wrong answer at least once.

**Settling**
- 🔴 **The gated HPF has τ ≈ 0.66 s (measured ~0.75 s).** Any measurement taken shortly after a
  beam step or an HPF mode change measures the HPF recovering, not the thing you wanted. This bug
  shipped **twice** — `hpf test` with 200 ms, `scan carrier` with 50 ms. Settle **≥ 5 s (7.6 τ)**.
- **Signature of a settling artifact: a "noise" figure that tracks the signal at a fixed ratio.**
  Real additive noise does not know how big the signal is.
- **First-row bias:** if one row of a sweep differs wildly, check whether it alone was preceded by
  a settled state.
- **A monotonic trend across the rows of a sweep is usually time, not the swept parameter.**
  `scan carrier` chops the beam, the LED cools, and its output climbs row by row.

**Instruments and saturation**
- 🔴 **A saturated stage reports a SMALL number, which reads as a pass.** U12B is single-supply with
  its gain taken to ground, so its quiescent output is the bottom of its range (~20 mV headroom).
  **Step a stimulus in both directions.**
- **Unity-gain, frequency-flat correlation between two different nets is a shared-ground artifact**,
  not circuit coupling. The logic analyser's common mode has done this repeatedly.
- **Never compare ringing amplitude across instruments of different bandwidth.**
- **Check an instrument's own noise floor versus frequency before believing a null result.**
- **A number the circuit forbids is an analysis bug.** An "875 Hz ring" behind a 2.41 kHz high-pass
  was an FFT measuring the decay envelope. Use zero-crossing rate for ring frequency.

**Probing (the strobe-area lessons, 2026-10-07/08)**
- 🔴 **Where the probe ground goes decides what you see.** Ground on TP1 — 72 mm from TP3 with the
  36 V boost (U1/L1/D2) between them — put ±70–85 mV boost bursts on a node whose real ripple is
  < 7 mV p-p. Ground on a local GND pad (R66's, the low side of the sense resistors) with soldered
  leads. TP1 and TP5 are not probe grounds in the strobe area.
- **At full bandwidth the probe's ground lead rings at ~450 MHz** (lead inductance against the
  probe's 3.9 pF) on every boost edge: ±15–40 mV on TP3, ±0.1–0.3 A apparent on TP4. Read DC
  levels and current plateaus with the **20 MHz bandwidth limit**; use full bandwidth only to look
  for fast edges, and compare against a no-signal capture.
- **Decide stability with long-window AC RMS against a reference state, not Pk-Pk.** Pk-Pk on a
  2 ms record is set by whichever rare spike landed in it (108–201 mV for the same node); AC RMS
  was 3.6–3.8 mV at every gate setting. The reference is the state where the suspect cannot be
  active (gate 0: follower idle).
- **A narrow line near 850 MHz on an FFT is probably the phone taking the photo** (cellular
  uplink). Nothing on this board oscillates there.
- **An FFT's span is set by the timebase.** At 1 GS/s the whole sub-MHz loop band is in the first
  bin; to see a loop, take the FFT at a slow timebase (e.g. 25 µs/div: 0–5 MHz, ~5 kHz bins).

**The detection chain**
- **The demodulated response is a trapezoid, not a cosine** (a duty-D pulse against a 50 % square).
  Odd harmonics only; at 25 % duty h3 = 1/9 and the 4th harmonic is a structural null.
- **Compare the chain DELAY between boards, never `phase_ticks`** — ticks carry a duty/period term.

**Interlocks**
- 🔴 **A register at zero is not a node at zero.** The first strobe interlock (2026-10-02) called
  the gate "provably zero" from the PWM compare and pin function alone, while Q9's gate was still
  decaying through a 2.62 ms RC ladder. An independent review caught it before it ran. Any
  interlock on an analog output must account for that output's settling time.
- 🔴 **An interlock that learns from measurements must treat "no signal" as unknown, not as
  safe.** The live staircase raises its limit after any firing judged within limits — including
  one that measured zero current, which is what an open load looks like (found 2026-10-07).
- 🔴 **A detection threshold set from the record's own peak lets a spike hide the signal.**
  - The live readback counts samples above half the window's peak.
  - At gate 24 % (2026-10-13), a 3.3 A turn-on spike put that line at ~1.5 A. The 0.72 A,
    20 µs pulse under it was printed as "no current", and the staircase raised its limit.
  - Detect against an absolute floor, and treat a peak far above the settled level as a
    finding of its own.
- 🔴 **Measure the rate you think you configured.** Every ADC ring mode ran at *half* its stated
  rate from the day the ring was written until 2026-10-12. DIV = 95 for "500 ksps" lands each
  trigger as the previous 96-cycle conversion ends, and the ADC ignores it (datasheet 12.4.3.2:
  n ≥ 96, or DIV = 0 for back to back).
  - Nothing checked the real rate. Every ring timestamp used the configured one.
  - It surfaced as an unexplained "late ring start" and cost a day of review rounds aimed at the
    wrong mechanism, until `adc ringtest` printed samples against time.
  - When a measured count disagrees with time × rate, suspect the rate first.
- 🔴 **A tolerance in a safety check must be derived or measured, never guessed.**
  - The 2026-10-12 ADC0 coverage check failed independent review three times:
    - a ±4-sample allowance hid a 6 µs gap;
    - an "exact" ±60-cycle check assumed its own snapshot latency;
    - and that check ran from flash, where a cache-miss stall could cancel one missing sample.
  - Each fix only narrowed the assumption. What closed it (round 6) was resting the proof on
    a hardware guarantee instead of timing: the datasheet says a lost ADC conversion sets the
    sticky FCS.OVER, so "no sample missing" is read from flags. The SRAM-bracketed timing
    check stays as a cross-check that can only reject.
  - Ask what the check would accept in the worst case, and make the code prove that rather
    than assume it.
- **Time the measurement window from the instant the data stopped, not from a clock read
  before it.** An interrupt between the two shifts every derived boundary (the 6c baseline split,
  found by review 2026-10-07): read the clock and stop the ADC with interrupts disabled.
- **A beam-step droop is not switch leakage.** Measure leakage with `hpf test`.
- **`+2V5` is literally `+5VA/2`**, so in HOLD a rail step reaches the comparator at **×7.43**
  (Q8 / CR-02). Keep the rail stiff while armed.

**Assembly**
- 🔴 **A rail can be right at its capacitor and absent at the connector.** On board 1
  (2026-10-13) both J3 pins were cold joints.
  - C26 read 36 V; the J3 screw read 7 V.
  - Two full 6c staircases fired into an open LED bank, and every firing read "no current".
  - This board's pours connect to pads solid (no thermal relief), so treat every hand-soldered
    joint on one as suspect.
  - Measure a supply where the load connects (the screw, not the pad), and inspect pour joints
    before power (`BRINGUP_NEW_BOARD.md` §1).
  - Zero current from a stage that should conduct is an open circuit until proven otherwise.

**XIP, DMA & capture (1.77–1.79 silicon lessons)**
- 🔴 **`0xEB` continuous-read XIP (`PITRAC_XIP_QSPI_EB=ON`) breaks in-place Boot ROM `'E','B'` (`explicit_buy`).**
  With `boot2_w25q080` (`75.0 MHz`, `PREFIX_LEN=0`), calling Boot ROM `explicit_buy` directly
  from Flash leaves W25Q16JV out of continuous-read while QMI M0 still omits the `0xEB` opcode
  prefix, hanging Core 0 on the very first XIP fetch upon return (hit on Board 5 at `~550 ms`
  on `1.78`, after Boot ROM `'E','B'` had already bought `1.78` and before `fwu_service()`'s
  `1,000 ms` Pi repower). In `1.79`, `fw_layout.c` executes `explicit_buy_cb()` strictly from
  SRAM via `flash_safe_execute()`: clean XIP cache, save `pads_qspi_hw->io[0..5]` and
  `qmi_hw->m[1]`, copy `BOOTRAM_BASE` (`256 B`) to stack, call `connect_internal_flash()` +
  `flash_exit_xip()` before `'E','B'`, flush cache, restore XIP via `boot2_buf`, and restore
  pads/M1. Works identically with `PITRAC_XIP_QSPI_EB` ON or OFF.
- 🔴 **RP2354B `CHAN_ABORT` zeroes `CHx_TRANS_COUNT`.** Reading `hw->transfer_count` after
  asserting `dma_hw->abort` reads `0`, causing false `ADC_OVERRUN` (`overran=1`) on `capture trig`
  (observed `0/8` on `1.78`). In `1.79`, `dma_stop_safely()` (`dma_safe.[ch]`) clears `CTRL.EN=0`,
  waits `__dsb(); busy_wait_us_32(1u);`, and captures `dma_stop_t.remaining` *before* asserting
  `CHAN_ABORT`; `adc_capture()` and `adc_capture_triggered()` (`adc_engine.c`) stop `adc_run(false)`
  strictly before `dma_stop_safely()` and check `st.remaining` (`8/8 ch7` + `1/1 ch5` PASS).
- **1.77 `capture trig` `15,360`-sample cap (`1,024`-slot DMA stop headroom):** `capture trig` caps
  returned samples at `15,360` (`16,384 - 1,024`) so the ring cannot lap while stopping DMA.
- **`xip qmi` SCK readout (`D004`):** `cmd_id()` computes `clk_sys / clkdiv` (SDR). This is exact
  for `boot2_w25q080` (`QMI_M0_RFMT.DTR = 0`), but enabling a DTR read format halves SCK to
  `clk_sys / (2 * clkdiv)`.

---

## 9. Where the bench data is

| What | Where |
|---|---|
| Logic-analyser captures | `C:\Users\ATTAYEKP\Downloads\BeamTiming\<name>\analog.csv` (owner supplies the path) |
| Mic / ADC captures from `scope.py`, and **Serial Monitor logs** (`COM<n>_<date>.txt`) | `Hardware/firmware/captures/` — gitignored |
| Screenshots and scope photos | owner's `Downloads` folder, usually `Photos-1-001 (<n>)\`, supplied per question; they stay there (§6 entries record the folder) |
| Instruments | listed in `PROGRESS.md` §0 "Bench equipment" (MSO54B 500 MHz, TDS 1002, Saleae Logic Pro 8, DMM, PSU, FLIR) |
| Host analysis tools | `tools/scope.py` (captures), `tools/la_phase.py` (LA phase CSVs), `tools/pilot_analysis.py` (one triggered ADC5 pass: peak, FWHM, clipping — §3.7), `tools/netlist_report.py`, `tools/check_doc_links.py`, `tools/p8_cycles.ps1` (BENCH_P8_PI.md 8.5: the 20 Pi boot/shutdown cycles over the CLI), `tools/strobe_focus.ps1` (live: paced LED flashes for focusing the lenses, with `focus-preview.sh --hold-flash`), `tools/focus_meter.py` (the sharpness score for it) |

---

## 10. Keeping this file honest

Update it when a **convention**, a **trap**, or a **hard-won lesson** changes. Do not put board
status, next steps or measured values here — they go stale within a session and already have a
home in `PROGRESS.md`.
