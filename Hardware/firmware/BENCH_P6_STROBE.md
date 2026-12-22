# Phase 6 — High-power IR strobe

**This is the most dangerous phase on the board.** 9 A pulses from a 36 V rail through a
MOSFET deliberately operated in **linear mode**. Read the whole document before powering
anything.

**Prereq:** Phase 1. A7 is resolved in firmware (2026-10-02) and proven on the bench in 6b
(board 1, 2026-10-06). Otherwise independent of phases 2–5.
**Pi:** not connected. **Gear:** scope, logic analyzer, FLIR, PSU (limit 3 A).

---

> ## FIRMWARE STATUS, updated 2026-12-16 — Phase 6 complete on Board 1 (`2026-11-10`) and Board 5 (`2026-11-23`); for current firmware (`1.79` verified on Board 1 `COM5`, Board 5 on `1.78` A / `1.77` B awaiting PSU power-cycle + OTA to `1.79`) and WP5 live detected-shot updates (`1.63+`), see `PROGRESS.md` §0 and §10
>
> *(Historical Phase 6 bring-up baseline below — Board 1 ran `Oct 15 2026 22:09:11`, then `r5` `Oct 20 2026 14:59:52`, then `1.2` `Nov 10 2026 09:47:13`, when 6c Steps 4/6 completed Phase 6 on Board 1.)*
>
> 🟡 **Image r5, 2026-10-20: r2 plus the Pi serial link and firmware updates from the
> Pi, with the r3 and r4 reviews' update findings fixed; confirm review PASS, flashed on board 1 2026-10-30.**
> Release `Oct 20 2026 14:59:52`, 224720 text / 0 data / 422112 bss, `pitrac.uf2` SHA256
> `AC5F4493…C272ACF7`; 228/228 host tests, 83/83 mutations caught (`PROGRESS.md` §6, "Phase 8 prep firmware written",
> "Review findings fixed", 2026-10-20, "r4" and "r5"). None of it touches the
> strobe. Its first boot is a trial (`upd`), and once a board has the partition table
> (`BENCH_P8_PI.md` §8.7) reflashes alternate partitions.
> - **For 6c it adds the session cap:** once `strobe cal` solves, `strobe gate` above the cap is
>   refused. The cap is `l1 + floor((10.8 A − a1) / 0.075 A per level)`, from the cal's first
>   point at or above its target. Board 1: ~463 (45.2 %).
> - Everything else in it is Phase 8 (J8.37, the USB reboot paths, halt telemetry).
> - After the reflash, 6c changes in one place: Step 4's cap check.
>
> 🔴 **Never fire live on the `Oct  7` image** (any board still on it). Its ADC0 readback can
> return stale IDLE-ring data as the pre-pulse baseline (the copy was sized by elapsed time, not
> by what the DMA wrote). It latched a false `STROBE_CLAMP` at gate 0 on board 1. A stale *low*
> baseline would instead pass unseen. `PROGRESS.md` §6 2026-10-12.
>
> **Fix image (six review rounds by ChatGPT 6.1 Sol, then a bench fix: the ADC ran at half
> rate; on board 1 since 2026-10-12, 6c Steps 1–2 PASS):** Release **`Oct 12 2026 14:43:50`**, **194344 text / 0 data / 122796 bss**,
> `pitrac.uf2` SHA256 `2D3BD0C1…4FB6471D`, **102/102 host tests** (24 new; 25 deliberate
> mutations, each caught). `id` adds the lines `+ ADC0 ring wait + DMA-counted readback,
> bracketed SRAM coverage (2026-10-12)`, `+ E5-safe DMA stops, record proven by ADC/DMA flags,
> fresh + intact 5V_IN` and `+ ADC at true 500 ksps (DIV 0), synchronised snapshots`.
> It is the `Oct  7` image plus:
> - a live firing waits until the BURST ring has **written** 100 ADC0 samples, and otherwise
>   refuses (`NOT FIRED`, live mode ends);
> - the copy is bounded by the DMA's write index;
> - the baseline split is the smaller of clock and DMA count, with ≥ 50 samples needed, and
>   NO DATA unless the record is **proven complete by the ADC/DMA hardware flags**: no FIFO
>   overflow (the datasheet's only way a conversion is lost) or underflow, the ADC still
>   free-running at the stop, the DMA drained and stopped cleanly. Bracketed SysTick snapshots
>   cross-check it and can only reject. A `record:` line names any failure;
> - `adc ringtest` is refused while the detector is armed;
> - overrun is taken from `FCS.OVER`;
> - `adc ringtest`;
> - a background live-mode exit is announced;
> - the checklist's ground is corrected.
>
> **Board 1 ran `Oct  7 2026 08:07:33`** until 2026-10-12, when it was reflashed with the fix
> image above.
>
> 🔴 **Current image, handed over 2026-10-16. REFLASH FIRST on any board not yet on it.** It is
> the live readback fix (`PROGRESS.md`
> §6, "Live readback fix written", and the three review rounds after it).
> - Release `Oct 15 2026 22:09:11`, 198840 text / 0 data / 123220 bss, `pitrac.uf2` SHA256
>   `FCC1AF662923537ECEE27ACB697683E592E8795139277A68E526818518195B57`.
> - 117/117 host tests; 28 deliberate mutations, 27 caught and 1 equivalent by construction.
> - Independent review (Sol): round 1 found four issues, all fixed; rounds 2 and 3 PASS.
> - `id` ends `+ live readback: fixed floor, pulse shape check, two-sample overcurrent` /
>   `(2026-10-15)`.
> - **Board 1: reflashed 2026-10-16. The dry checks PASS** (`adc ringtest 100`: 200/200
>   covered, brackets 14 cycles).
>   - ✅ **The live re-check passed**: 6c Steps 1–2, then Step 3 up to 24 %. 21 % read 0.107 A and
>     24 % read 0.702 A, against the Saleae's 0.114 / 0.704 A (`PROGRESS.md` §6, step 9).
>   - The readback fix is bench-verified, so Step 3 above 24 % may go ahead, with the FLIR.
> - Pulses are found against a fixed ~72 mA floor, no longer half the record's peak.
> - A spike or dip beyond ±25 % (+0.14 A) of a pulse's settled level ends live mode. It prints
>   `NOT CLEAN: pulse N OVERSHOOT|DIP`, and the exit reads "the current was not one clean pulse
>   per pulse fired".
> - **OVERCURRENT** (the firing prints which rule fired):
>   - two of any three samples in a row over 10.8 A, which includes two in a row;
>   - a plateau over 10.8 A;
>   - one sample over 13 A.
> - An unusable record prints `NO MEASUREMENT`, never "no current".
> - `capture` and `capture trig` accept 733–500000 Hz only. The CSV header's `rate=` is the rate
>   the ADC was programmed to; below ~733 Hz it used to wrap silently.
> - **New printed wording:**
>   - `floor N codes`, was `threshold`;
>   - `no current pulse above the ~72 mA floor`, was `no current above the ~72 mA detection
>     floor`.
>
>   The expected outputs below use the new wording.
>
> **The `Oct  7` image:** Release `Oct  7 2026 08:07:33`, 184440 text / 0 data / 122720 bss, SHA256
> `DE0C6676…2DE80BC2`, 78/78 host tests (`tests/`, see `BENCH.md` "Host regression tests"). It is
> the 2026-10-05 image plus the 6c/6d live mode, the "before 6c" backlog items and two fixes from
> an independent review (`PROGRESS.md` §6 2026-10-07).
> **6a and 6b PASS on board 1 (2026-10-06**, LA + DMM + scope, on
> the 2026-10-05 image; see the exit criteria) — the dry path is unchanged in the new build.
> ✅ **TP3 loop stability PASS on board 1 (2026-10-08**, MSO54B: AC RMS 3.6–3.8 mV at gates
> 0/50/90/100, flat with the setpoint — 6b exit criteria). Nothing else gates 6c on board 1.
>
> | This document asks for | Status |
> |---|---|
> | Commanding a pulse width | ✅ `strobe pulse <us>`, 5–100 µs |
> | Measuring the U5 clamp (6a.1) | ✅ `strobe clamptest <us>`, one pulse 101–2000 µs — **135 µs on board 1** |
> | Loading the PIO burst program, DMA-feeding a schedule | ✅ `strobe.c` loads `strobe_burst.pio` into PIO0 SM0; every pulse and burst is DMA-fed and completion is IRQ0 |
> | `compute_schedule()` and its unit test | ✅ `strobe_compute_schedule()` in `strobe_plan.c`; `strobe sched <m/s> [fire]`; host-tested against §15 |
> | `BURST_CHARGE_MAX_MC` interlock | ✅ sheds pulses (spacing kept) in the schedule; refuses over-limit manual bursts |
> | A7 — ready LED off the gate DAC's PWM channel | ✅ ready LED is SIO on/off; `strobe_init()` panics if GPIO12 is ever on PWM |
> | Ramping Gate_PWM | ✅ `strobe gate <pct>` |
> | Firing with current (6c), ADC0 plateau per shot, watchdog arming | ✅ **written 2026-10-07** — live mode, `strobe live on confirm` (6c below) |
> | Current LUT | ✅ `strobe cal [A]` — solves the level for 2–9 A, 3 confirmation pulses; RAM only (`cfg` has no field for it yet). From the 2026-10-19 image, a solved cal also sets the session cap |
> | Clamp verification with current (6d) | ✅ `strobe clamptest <us>` in live mode, only at a level that measured 0.5–2.5 A — **PASS on board 1, 2026-10-15: 135 µs at 0.70 A** |
>
> **Two modes.** LED-bank current needs Q9's gate (setpoint) **and** Q10's gate (pulse).
>
> - **DRY (the default, and every power-up):** a pulse is admitted only while the gate DAC is
>   **provably zero** — commanded level, hardware compare register and pin function all
>   checked, **and at least 20 ms since it was last lowered to zero**, because Q9's gate decays
>   through the RC ladder (dominant pole 2.62 ms) long after the register reads zero — and the
>   gate rises only while **no pulse can start**. So with live mode off, nothing can command
>   strobe current, whatever is on J3. **J3 stays disconnected for 6a and 6b.**
> - **LIVE (`strobe live on confirm`, from gate 0 only):** relaxes exactly that one rule, under
>   the guards tabled at the top of 6c — staircase, 70 % ceiling (and, from the 2026-10-19
>   image, the session cap once `strobe cal` has solved), ADC0 readback and verdict on every
>   firing, overcurrent and stuck-on faults, pacing and charge budget, watchdog, CLI lock, idle
>   timeout.
>
> Every pulse in either mode also requires: rail ready, no latched fault, no Pi, GPIO27 provably
> SIO output driven 0 (read only — it is still written in exactly one place), GPIO12 off PWM.
> Every route to rail-down calls `strobe_safe_off()` before the latch opens: GPIO25 to SIO low,
> engine and DMA stopped, gate DAC to zero, live mode off.
>
> **Measured on board 1 (6a, 2026-10-06), so no longer assumptions:** the PIO overhead (a width
> word *N* gives *N* + 2 µs, a gap word *M* gives *M* + 8 µs) and U5's clamp (135 µs; `board.h`
> carries the worst case, 137 µs). **Not yet measured — 6c measures them:** the gate-to-current
> slope (the guards assume ≤ ~6 A per volt at TP3), ADC0 against TP4, TP3 at 9 A (design
> 4.5–6 V), and the VIR droop across a burst.

---

## How to read the procedures below

Every sub-phase opens with a **board state** table. Set the board to exactly that state before
running the commands, and check it again after any fault or reset.

⚠ **`off` now also turns the beam off** (fixed 2026-08-24). Before that, `s_on` survived a
rail-down and the next `on` relit D11 with no `beam on`. If you are on an older build, type
`beam off` explicitly.

---

## 🔴 Two things measured in Phase 3 that land squarely on this phase

> ### 1. A rail sag BLINDS the detector, and its recovery can fake a ball.
>
> **Measured on board 3, 2026-08-31 (`BENCH_P3_DETECT.md` §3.6b).** `+2V5` is `+5VA/2`, so the
> whole detector chain's reference rides the rail. While the HPF is in **HOLD** — which is what
> *armed* means — a rail step reaches the comparator input amplified **×7.43**:
>
> | | |
> |---|---|
> | measured coupling, HOLD | **×7.43** (+75.0 mV rail → +556.9 mV at the comparator input) |
> | rail step that fires a 300 mV threshold | **39 mV** |
> | U12B's downward headroom before it saturates | **21 mV** |
>
> 🔴 **Bursts sag the rail deliberately, and that is exactly the mechanism.** Two distinct
> effects, and they happen in this order:
>
> 1. **During the sag the detector is BLIND.** U12B is single-supply with its gain taken to
>    ground, so its quiescent output *is* the bottom of its range. A falling rail saturates it
>    after 21 mV and it stops responding — measured through a further 120 mV of droop that
>    ×7.43 says should have moved it 870 mV.
> 2. **The RECOVERY is the false-trigger edge**, because the comparator triggers on a *rising*
>    input. A 200 mV sag recovering swings the comparator input ~1.5 V.
>
> ✅ **Why this is not a Phase 3 blocker:** the strobe fires in `SHOT_FIRING`, long after
> `SHOT_TRIGGERED`, so both effects land outside the armed window. 🔴 **What it constrains
> here:** do not re-arm while the rail is still recovering from a burst. The 500 ms supply-monitor
> debounce was sized for the sag; **nothing yet covers the recovery.** Budget a re-arm delay.
>
> 🔧 The board fix is `NEXT_BOARD_REV.md` **CR-02** (regulate +2V5), now a measured
> requirement rather than a proposal.

> ### 2. This is where the MCU watchdog earns its place — arm it deliberately.
>
> The watchdog **defaults OFF** as of 2026-08-31. On the bench a watchdog reset just drops the
> latch in the middle of a measurement, and a hung firmware is obvious to an operator sitting in
> front of the board. 🔴 **A hang with 9 A running through a linear-mode FET is a different
> risk entirely**, so arm it here — in the strobe code, deliberately — rather than relying on an
> ambient default nobody remembers is on. `wdog on` arms it for a session; `stat` shows the state.
>
> **2026-10-02:** the 6a/6b build did **not** arm it, because it could not command strobe
> current. **2026-10-07:** live mode arms it itself (`strobe live on confirm`) and disarms it
> again when live mode ends — unless it was already armed or you typed `wdog on` while live.
> `wdog off` is refused while live. Every path inside live mode services it (≤ 5 ms gaps).

---

## The one rule

**`PULSE_LIMIT_DISABLE` (GPIO27) stays 0 through 6a–6c.**

It defeats the U5 hardware pulse-width watchdog. It is written 0 in exactly one place in
the entire firmware (`safe_state()`), the CLI actively refuses to touch it, and nothing
in phases 0–6c has any reason to change that. A stuck-high strobe with the watchdog
defeated destroys the LED bank and probably Q9.

---

## The circuit, in the order it fails

```
VIR 36 V → external LED strings (J3) → VIR_RTN → Q9 IRLR2905 (LINEAR) → Q10 AO3400A
                                                      → R65‖R66 = 0.135 Ω → GND
```

**Two separate controls, and confusing them is the classic mistake:**

| | Sets | Path |
|---|---|---|
| **"how much"** | current amplitude | Gate_PWM (GPIO28) → 2-pole RC → U6A LM358 ×3 → U7 buffer → R63 → **Q9 gate (TP3)** |
| **"when"** | pulse timing | Strobe_Pulse (GPIO25) → **U5 one-shot** → U8 MCP1416 → R64 → **Q10 gate** |

Q9 sits at a steady DC gate voltage the whole time; **Q10 does the switching.** So TP3 is
a DC level, not a pulse — if you see pulses at TP3 something is wrong.

**There is no analog current servo.** Absolute current depends on Q9's V_th, which drifts
with temperature. The design intent is a firmware loop: calibrate per session against
`CurrentSense_ADC`, read back per shot, trim between shots. Expect hundreds of mA of
cold-to-warm drift at 9 A, and that is normal.

---

## 6a — Timing chain dry: **J3 DISCONNECTED, no LED bank, Gate_PWM = 0**

With J3 disconnected there is no LED-bank current. **This is not a voltage-free setup:**
the board still contains 36 V and stored charge. Keep conductive objects clear of D12,
connect probes only with the rail down, and use true board GND, not TP5 (`Strobe_GND`,
which is a switched node). Everything proved here is something not debugged at 9 A.

The current build is **`Oct 15 2026 22:09:11`** (2026-10-16: the 6c/6d live mode with the live readback
fix; see the status box at the top). 6a/6b passed on board 1 on the earlier
`Oct  5 2026 11:13:55`, which board 3 still runs. On any board, **reflash first** with the
current build. Everything below needs it.

### Board state

| | |
|---|---|
| Firmware | `id` → `built    : Oct 15 2026 22:09:11` |
| **J3 (LED bank)** | 🔴 **DISCONNECTED.** This is what makes 6a safe. |
| PSU | 5.2 V, **limit 3 A** |
| Rail | **up** for the measurements; **down** while connecting probes |
| **Gate_PWM (GPIO28)** | 🔴 **0** — and the firmware refuses every pulse unless it is |
| **GPIO27 `PULSE_LIMIT_DIS`** | 🔴 **0**, and stays 0. Checked in Step 0. |
| Beam / detector | **`beam off`**, **`detect disarm`** — unrelated, one less variable |
| Pi / camera | **J8 and J4 empty** |
| Logging | Serial Monitor **file logging ON** before Step 0 |

**Probes** — attach with the board **unpowered** (PSU and USB off; "rail down" still leaves
+3V3 live from USB), clips or soldered wires only, all grounds to board GND:

| Signal | Where | Level | Instrument |
|---|---|---|---|
| **Strobe_Pulse (GPIO25)** — what firmware commanded | **R33** (0805, 0 Ω, MCU → R57/U5), soldered wire on the end **farther from R57** — *not* R57 itself (0402: its GND pad is **0.38 mm** from the signal pad and 0.46 mm from U5's pins) | 0–3.3 V | LA digital, or scope CH2 |
| **U5 Q** — after the clamp, 3.3 V logic | **R61 pad 1** (the end farther from U8) — via a **wire soldered on with the board unpowered**, never a hand-held probe | 0–3.3 V | **LA digital** — the clamp measurement when there is no scope |
| **LA / probe ground** | **TP1** (the GND loop test point) — a grabber clip | 0 V | not TP5 (`Strobe_GND`, switched) |
| **Q10 gate** — after U8 | **R64 pad 2** (the Q10 side; 0805) — **soldered wire, board unpowered**. Nearest other nets 1.32 mm (CurrentSense) and 1.33 mm (GND). Not Q10's gate pin: it is 0.53 mm from Q10's drain | 0 → **~12 V** | **Scope CH1, 10× probe** on the wire — not the LA |

After soldering, **still unpowered**, re-measure each lead → GND: it must read the same as
before soldering (≈ 1 kΩ via R57 / R62 — some meters read lower through the unpowered ICs'
protection diodes); **≤ ~20 Ω is a short** — find it before powering up.

🔴 **R61 sits between +12 V and GND pads (2026-10-05, a probe sparked here on board 2).** R61 is
an 0805 (pads 2.0 mm apart) beside U8's decoupling. Edge-to-edge from the KiCad layout: pad 2
(U8 side) is **0.58 mm from GND** (R62.1) and **0.75 mm from +12 V** (C54.1, 4.7 µF); pad 1
(U5 side) is 0.68 mm from GND (R65.1), 0.75 mm from GND (C54.2) and 1.15 mm from +12 V (C54.1).
A probe tip that slips bridges them. **+12 V to GND** dumps ~0.4 mJ from the ~6 µF on +12 V
(a visible spark; the rail itself is only R15 4K7 from VIR, ~8 mA). **+12 V onto R61** forces
12 V into U5's 3.3 V output through its clamp diode, which can kill U5. So: board fully
unpowered (PSU **and** USB off), solder ~30 mm of thin wire (30 AWG) to **R61 pad 1**, clip
the LA to the wire, then power up. No test point exists for this node — see
`NEXT_BOARD_REV.md` CR-21.

⚠ **Do not put the logic analyser's analog input on Q10's gate.** U8 runs from +12 V, which
is a 12 V Zener (±5 %, up to ~12.6 V), and the LA's analog inputs are rated **12 V max**.
⚠ **TP3 is Q9's gate** — a DC level, not the pulse. In 6a it should sit at ~0 V throughout.

> 🔵 **Logic analyser only, no scope (added 2026-10-05)? 6a can still run.** U5's Q output
> (R61) **is** the clamped pulse in 3.3 V logic; U8 only buffers it to ~12 V for Q10, adding
> tens of ns of delay and edge time against a ~122 µs clamp and a 22 µs margin to the 100 µs
> software limit. So every 6a timing number and the 6a.1 go/no-go decision come from two LA
> digital channels: **GPIO25 at R33** and **U5 Q at R61 pad 1 (soldered wires — see the 🔴 note
> above)**, 3.3 V logic threshold, **50 MS/s**
> (20 ns), triggered on GPIO25 rising, capture ≥ 2 ms.
>
> **What waits for the scope:** Q10's gate high level (~12 V), its rise/fall times and ringing,
> and its width after U8 — the "Commanded widths reproduce at Q10's gate" exit item. Those
> describe whether U8 drives Q10 hard enough, which first matters when current flows, so they
> are **required before 6c**, not before 6a.2, 6a.3 or 6b. Do not improvise a divider or clip
> extra leads onto the Q10/R64 node to get them sooner.

### Step −1 — board UNPOWERED: one resistance check (added 2026-10-06)

**State:** PSU **and** USB disconnected. DMM in **Ω** (not the continuity beeper).

| Measure | Expect | If not |
|---|---|---|
| **R61 pad 1 → GND** | **≈ 1 kΩ** (R62, the `GATE-DRV` pull-down; some meters read lower through the unpowered ICs' protection diodes) | **≤ ~20 Ω: `GATE-DRV`/U5 Q shorted to GND** — U5's pulse can never appear (found 2026-10-06; on that board it stayed at **10 Ω with R62 removed**, so R62 was not the cause — see the triage block in 6a.1). **Open / ≫ 1 kΩ:** R62 missing or open — U8's input is not held low if U5 stops driving; fit it before 6c |

**Pass:** ≈ 1 kΩ. This takes seconds and finds an assembly short before any pulse is fired.

### Step 0 — rail DOWN: identity, the limiter, and a refusal

**State:** STANDBY, latch 0, beam off, gate 0, J3 disconnected.

```
id
pins
strobe
strobe pulse 20
```

**Expect:**

- `id`: `built    : Oct 15 2026 22:09:11`.
- `pins`: **`PULSE_LIMIT_DIS(27)  0`** and **`STROBE_PULSE(25)  0`**.
  🔴 **If GPIO27 is 1, stop.** Nothing in phases 0–6c has any reason to set it.
- `strobe` shows:
  ```
  strobe   : DRY. Pulses need the gate at 0 and the gate rises only while no
  ...
  rail     : DOWN (state STANDBY) ...
  GPIO27   : SIO output, driven 0, pad 0  -> U5 pulse limiter armed
  A7       : GPIO12 ready LED on SIO (on/off); slice 6 belongs to the gate DAC
  gate DAC : level 0 of 1024 (0.00 %)   hw compare 0   GPIO28 PWM
  engine   : idle   PIO0 SM0 @ 1 MHz, offset <n>, DMA ch <n>   GPIO25 SIO, pad 0
  ...
  may fire : +5V rail not ready (U8 and the gate amp run from VIR)
  ```
- `strobe pulse 20` →
  ```
  last     : 1 x 20 us -- REFUSED -- nothing fired
             +5V rail not ready (U8 and the gate amp run from VIR)
  ```

**Pass:** all four. A refusal with the rail down is the point of this step.

### Step 1 — rail UP, ready to fire

**State:** board as above. Read `stat` first; send `on` **only from STANDBY**.

```
stat
on
```

Wait **at least 3 s** (no-Pi detection window), then:

```
stat
beam off
detect disarm
strobe
```

**Expect:** `BENCH_RUNNING`, latch 1, railsready 1, fault none; `strobe` shows `rail : up`,
gate level 0, engine idle, GPIO25 SIO pad 0, **`may fire : yes`**.

### 6a.1 Measure the U5 clamp — before anything else

**State:** rail up, gate 0, beam off. Scope single-shot, triggered on GPIO25 rising,
horizontal ~200 µs/div for 1 ms.

```
strobe clamptest 100
strobe clamptest 200
strobe clamptest 1000
```

`clamptest 100` must be **refused** (`ERR: clamptest is for widths over 100 us. Use 'strobe
pulse 100'.`) — it only accepts widths the software limit would otherwise block. Then fire each
of 200 and 1000 **three times**, recording each capture.

**Expect, each fire** (shown for 1000; `<n>` varies run to run):
```
CLAMP TEST: commanding 1000 us. U5 should end Q10's gate pulse at its
  clamp -- board 1 measured 135 us (U9, the same circuit, 122.68 us), so
  expect ~110-137 us. Record GPIO25's width AND Q10's gate width.
last     : 1 x 1000 us -- completed, IRQ0 seen
           3 PIO words; IRQ0 seen; enable->IRQ0 polled at <n> us,
           nominal 1011 us (coarse -- the logic analyser is the timing truth)
           GPIO25 after: low, SIO
```
For `clamptest 200` the same block reads `commanding 200 us`, `last     : 1 x 200 us`, and
`nominal 211 us` (3 µs PIO startup + 200 + 8 µs to IRQ0).

**Record:** GPIO25 high time (should be the commanded 200 / 1000 µs); Q10 gate high time at
50 % of its amplitude (~6 V); Q10 gate high level; rise and fall times. Six numbers → the
spread.

**LA-only (no scope):** record, for each of the six fires, the **GPIO25 high time**, the
**U5 Q (R61) high time** — this is the clamp — and the **GPIO25↑ → U5 Q↑ delay**. The
decision table below uses the U5 Q width. Q10's level, edges and width are the scope item
listed under the probes, due before 6c.

- .md claims **113 µs**
- 0.7 · R56 · C51 = 0.7 · 56 kΩ · 2.2 nF = **~86 µs**
- **Phase 2c measured U9 — the identical circuit — at 122.68 µs (2026-08-13).** Both estimates
  above were low; the real coefficient is K ≈ **1.0**, not 0.7. U5 is the same part
  (74LVC1G123) with the same 56K/2.2nF, BOM-confirmed, so **expect ~122 µs**. With 1 %
  resistors and ±10 % capacitors the band is **109–136 µs**. Measure it; do not assume U9's
  exact value.

**Pass / decision:**

| U5 clamp | Meaning |
|---|---|
| **≥ 118 µs** and both widths agree | ✅ keep `STROBE_SW_MAX_US` 100; check U5 against `STROBE_HW_LIMIT_US` (worst case across boards) |
| 100–118 µs | ⚠ margin tight — report it; the software limit comes down before 6c |
| **< 100 µs** | 🔴 **stop** — the software limit is above the hardware clamp; §15 slow-ball rows need re-deriving |
| ≈ the commanded 200 / 1000 µs | 🔴 **stop** — U5 is not clamping. Check GPIO27 and Q8 before anything else |

**`board.h` since 2026-10-07** (U5 measured on board 1; before that the clamp constant was
`STROBE_HW_LIMIT_US_ASSUMED` = 122, U9's value):
```c
#define STROBE_HW_LIMIT_US         137    // U5 worst case; board 1 measured 135 us (6a.1)
#define STROBE_SW_MAX_US           100    // meets .md S15 at 10 m/s; 35 us under board 1's U5
```
`STROBE_HW_LIMIT_US` is what the charge interlock uses as the longest deliverable pulse.
**A board whose U5 measures above 137 µs raises it** (one constant, one reflash); one below
~110 µs needs a look at the 100 µs software limit.

> ✅ **Measured, board 1, 2026-10-06: U5 clamp = 135 µs** (both widths, 6 fires). That is 10 %
> longer than U9 on the same board (122.68 µs): same part and nominal RC, so it is component
> tolerance (2.2 nF ±10 %), and **the clamp is per-board**. Because the constant is global and
> bounds charge, it holds the **worst case** across boards, not one board's value: the nominal
> 123 µs × 1.11 tolerance gives ≈ 137 µs, which is what `board.h` now carries.

**Why this is first:** if the 100 µs software limit were *above* the hardware limit, every
slow-ball pulse would be silently truncated by hardware rather than controlled by firmware,
and the blur budget you think you have would be fiction.

> ### If GPIO25 pulses at R57 but U5 Q (R61) shows nothing (added 2026-10-05)
>
> **The chain, from the netlist:** `Strobe_Pulse` (R57's top pad) drives U5 **pin 2 (B) and
> pin 3 (CLR)**; pin 1 (A) is GND, so a rising edge triggers. **Pin 5 (Q) → R61 (0 Ω) →
> `GATE-DRV`**, which has **R62 1 kΩ to GND** and U8's input (pin 3). **Pin 7 (RCext)** has R56
> 56K to +3V3, C51 2.2 nF, **and Q8's drain**; Q8 (AO3400A, gate = GPIO27 through R54 1K to GND)
> shorts RCext to GND when GPIO27 = 1, which **defeats** the clamp (Q then follows the input).
> U9 is wired the same way minus Q8, and works — so the trigger arrangement is proven.
>
> Cheapest first; **rail down while moving any lead**:
>
> | # | Check | Expect | If not |
> |---|---|---|---|
> | 1 | Move LA CH1 onto the **R33** lead beside CH0 (board unpowered while moving it), fire `strobe pulse 20` | both channels show the pulse | the LA channel/lead/setting is the problem |
> | 2 | DMM, board **unpowered** (PSU and USB off): across **R61** | ≈ 0 Ω | R61 open or missing — U5 Q never reaches the U8-side pad (the U5-side pad would still show it) |
> | 3 | DMM, board **unpowered**: **each R61 pad → GND** | ≈ 1 kΩ (R62) | **≤ ~20 Ω on both pads = `GATE-DRV`/U5 Q shorted to GND** (found 2026-10-06). Lift **R62** first: if the short stays (it did — **10 Ω**), R62 is not it. Then lift **R61** (0805, 0 Ω) and measure each pad side to GND: pad-1 side low → U5 pin 5 or a bridge there; pad-2 side low → U8 pin 3 or a bridge to R62's GND pad (0.58 mm). ~10 Ω is more like a damaged IC pin than a solder bridge (< 1 Ω) |
> | 4 | DMM: **U5 pin 8** → GND | 3.3 V (always on, rail up or down) | U5 is unpowered |
> | 5 | DMM: **Q8 pin 3 (drain)** → GND — the lone pin on its side of the SOT-23 | ≈ 3.3 V idle (RCext pulled up through R56) | ≈ 0 V: Q8 conducting (check `strobe` → GPIO27 line) or C51 shorted |
> | 6 | DMM, rail **up**: **TP2** → GND | ≈ 12 V | +12 V missing: U8 unpowered, and its input clamp drags R61 to ~0.6 V |
> | 7 | LA **analog** on the **wire soldered to R61 pad 1** **and** on Q8 drain, trigger on GPIO25 rising, `strobe clamptest 200` once | Q8 drain dips and recharges over ~120 µs; R61 is a ~3.3 V pulse of the same length | see below |
>
> Reading check 7: **RCext moves but R61 is flat** → U5's pin 5 joint, R61, or the probe.
> **R61 pulses at only ~0.6–0.8 V** → U8 unpowered (check 6). **RCext never moves** → U5 is not
> triggering: pins 2/3/4/8 joints, orientation, or the part. Remove the analog probe from Q8's
> drain afterwards — its 1 MΩ load pulls RCext down a few percent and would lengthen the clamp
> you are trying to measure. Keep the clip on Q8 pin 3 only: shorting it to pin 2 (source, GND)
> also defeats the clamp, and pin 1 is GPIO27's gate.

> ✅ **Phase 2c resolved this favourably for U9 — and found a second problem.** U9 measured
> **122.68 µs**, well above the software limit. But `STROBE_SW_MAX_US` was **73 µs**, not the
> 100 µs often quoted: *below* the 100 µs that §15 needs at 10 m/s, so slow-ball pulses would
> have been firmware-truncated by 27 %. It has been raised to **100 µs**, which meets §15 and
> sits 18 % under the measured clamp. This still has to be confirmed on **U5**.

### 6a.2 Pulse fidelity and the PIO burst engine

**State:** as 6a.1. LA on GPIO25 (and U5 Q), 50 MS/s if available (20 ns resolution); scope
on Q10's gate for the single pulses if you have one (without a scope, U5 Q stands in — see the
LA-only note under the 6a probes).

**Single pulses:**
```
strobe pulse 5
strobe pulse 10
strobe pulse 20
strobe pulse 50
strobe pulse 100
```

**Expect:** each `completed, IRQ0 seen`, `GPIO25 after: low, SIO`. GPIO25 high for exactly the
commanded width; Q10's gate the same width, delayed by U5 + U8 propagation. On the LA, U5 Q the
same width as GPIO25 (every one of these is under the clamp), delayed by U5's propagation only.

**Bursts** — one at a time, LA single-shot on GPIO25's first rising edge:

| Command | Pulses | Width | Period (rise to rise) | Nominal enable→IRQ0 |
|---|---|---|---|---|
| `strobe burst 5 150 10` | 10 | 5 µs | 155 µs | 1411 µs |
| `strobe burst 20 500 10` | 10 | 20 µs | 520 µs | 4711 µs |
| `strobe burst 50 1000 10` | 10 | 50 µs | 1050 µs | 9511 µs |
| `strobe burst 100 150 6` | 6 | 100 µs | 250 µs | 1361 µs |

The last one is **5.4 mC at the 9 A design current** — just under the 6.0 mC limit — so it is
admitted. These must all be **refused**, and fire nothing:

| Command | Expect |
|---|---|
| `strobe burst 100 4167 10` | `INVALID burst -- nothing fired` / `burst charge over the limit` (9.0 mC) |
| `strobe burst 20 100 10` | `INVALID` / `gap out of range` (minimum 150 µs) |
| `strobe burst 20 500 17` | `INVALID` / `pulse count out of range` (maximum 16) |
| `strobe pulse 101` | `INVALID` / `pulse width out of range` |
| `strobe pulse 2O` (letter O) | `usage: strobe pulse <us>   (NOTHING FIRED)` |

**Pass:**
- Exact pulse count; every width and every period within **±0.1 µs** of the table. The PIO
  counts at exactly 1 MHz from the crystal, so anything else is systematic.
- 🔵 **If every width is off by the same whole microsecond, or every period is, the
  instruction-overhead constants are wrong** (`STROBE_PIO_WIDTH_OVERHEAD_US` = 2,
  `STROBE_PIO_GAP_OVERHEAD_US` = 8, in `strobe_plan.h`). They were counted from the program
  listing, not measured. **Record the offset; it is a one-line fix**, not a failure of the engine.
- `IRQ0 seen` and `GPIO25 after: low, SIO` on every burst. The polled enable→IRQ0 time is
  coarse; it should be at or a little above the nominal, never wildly different.
- Every refusal row fires nothing — the LA shows no edge.
- TP3 stays at ~0 V throughout.

### 6a.3 Schedule math — host-tested, then shown and fired dry on the bench

`strobe_compute_schedule()` implements the design's `compute_schedule()` (.md §13.4): width
= 1 mm blur ÷ v, rounded **down** and clamped to 5–100 µs; period = 42.67 mm spacing ÷ v,
rounded to nearest; gap = period − width, at least 150 µs; 10 pulses, **shed one at a time
with the spacing kept** while the burst charge at 9 A exceeds 6.0 mC, never below 3.
The design's first-pulse delay is **not** computed. From image 1.5 the camera handshake
applies max(first delay, t_cam) in PIO (`BENCH_P5_P7_MIC_CAMERA.md` 7a/7b), but the first delay
itself still needs the ball speed and the beam-to-FOV geometry, which nothing computes yet.

✅ **Already verified on the host** (`tests/strobe_plan_test.c`; 11 tests when 6a ran, 16 since
the 2026-10-06 live-policy tests): every row below, the shedding, bad-speed rejection, the PIO
encoding and all 256 combinations of the dry admission policy.

**On the bench, state as 6a.1:**
```
strobe sched 90
strobe sched 50
strobe sched 20
strobe sched 10
strobe sched 2
strobe sched 1
```

| Speed | Width | Period | Gap | Pulses | Span | Charge @ 9 A | Flags |
|---|---|---|---|---|---|---|---|
| 90 m/s | 11 µs | 474 µs | 463 µs | 10 | 4277 µs | 0.99 mC | — |
| 50 m/s | 20 µs | 853 µs | 833 µs | 10 | 7697 µs | 1.80 mC | — |
| 20 m/s | 50 µs | 2134 µs | 2084 µs | 10 | 19256 µs | 4.50 mC | — |
| 10 m/s | 100 µs | 4267 µs | 4167 µs | **6 of 10** | 21435 µs | 5.40 mC | **SHED** |
| 2 m/s | 100 µs | 21335 µs | 21235 µs | **6 of 10** | 106775 µs | 5.40 mC | **CLAMPED**, **SHED** |

`strobe sched 1` → `ERR: speed must be 2.0-100.0 m/s`.

Then fire two of them dry and capture on the LA:
```
strobe sched 20 fire
strobe sched 10 fire
```

**Pass:** printed values match the table; the LA shows **10 × 50 µs at 2134 µs** and
**6 × 100 µs at 4267 µs**; both `completed, IRQ0 seen`.

> **Two assumptions are baked into the design's §15 table and neither was stated there.**
>
> - **10 pulses per burst** (hence 9 inter-pulse periods). Charge follows:
>   10 × 11 µs × 9 A = 0.99 mC ✓, 10 × 20 × 9 = 1.8 ✓, 10 × 50 × 9 = 4.5 ✓, 10 × 100 × 9 = 9.0 ✓.
> - **Transit is over 45.72 mm, not the ball's 42.67 mm diameter** (45.72/90 = 508 µs ✓ …).
>   ✅ **Source found 2026-10-02:** the extra ~3 mm is `config.beam_width_mm = 3.0f` in the
>   design's §13.1 — a placeholder optical line width marked "calibrate!", not a measurement.
>
> The design's "38 ms" burst at 10 m/s is the **unshed** 10-pulse span. After shedding,
> the burst is 6 pulses over 21.4 ms. The design keeps the spacing when it sheds, so the
> burst covers fewer freeze positions — not the same window more sparsely.

---

## 6b — Gate DAC only, still no LED bank

### Board state

| | |
|---|---|
| Firmware | same build as 6a |
| **J3 (LED bank)** | 🔴 **STILL DISCONNECTED** |
| **A7** | ✅ resolved in firmware 2026-10-02 — **verified on the bench in Step 1** |
| Rail | **up**; down while connecting probes |
| GPIO27 | **0** |
| Beam / detector | off / disarmed |
| Probes | **DMM on TP3** (Q9 gate, the DC setpoint) and **TP2** (+12 V), both to board GND. Scope on TP3 optional, for ripple. |

⚠ TP2 can exceed the logic analyser's 12 V analog limit — use the DMM or the scope there.

### Step 1 — A7: prove the ready LED and the gate DAC are independent

> **FW 1.85:** Expect `GPIO12 ready LED on SIO (always off)` and `REFUSED` for
> every `panel rdy` request below. D7 must remain dark and TP3 must still
> stay within the same < 5 mV limit. The on/off expectations are for older images.

**State:** rail up, gate 0.

```
strobe
strobe gate 50
panel rdy 100
panel rdy 0
panel rdy auto
```

**Expect:** `strobe` → `A7 : GPIO12 ready LED on SIO (on/off) ...`. After `strobe gate 50`,
TP3 ≈ **4.88 V**. Read TP3 after each `panel rdy`.

**Pass:** TP3 **does not move** when the ready LED is switched (within DMM noise, < 5 mV). The
ready LED itself, if the panel is fitted on J7, goes on at `100` and off at `0`.
Before 2026-10-02 these two shared one compare register; this step is the bench proof that
they no longer do.

### Step 2 — the interlock, both directions

**State:** gate still at 50 %.

```
strobe pulse 20
strobe gate 0
strobe pulse 20
strobe gate 25
```

**Expect, in order:**
1. `REFUSED -- nothing fired` / `gate DAC is not at zero, or was zeroed < 20 ms ago and
   Q9's gate is still decaying (dry mode never pulses with a setpoint)` (the 2026-10-05 image
   said "this build" instead of "dry mode").
2. `gate <- level 0 of 1024 (0.00 %)`; TP3 back to ~0 V. The command waits 20 ms, so the
   decay window has already passed when it returns.
3. `completed, IRQ0 seen` — a dry pulse, gate at zero.
4. `gate <- level 256 ...` — admitted, because the engine is idle again.

**Pass:** exactly that. Then `strobe gate 0`.

### Step 3 — ramp the setpoint

**State:** rail up, starting from gate 0. One command at a time; after each, wait for the
`settled 20 ms` line and **read TP3 and TP2 on the DMM**.

```
strobe gate 0
strobe gate 10
strobe gate 20
strobe gate 30
strobe gate 50
strobe gate 70
strobe gate 90
strobe gate 100
strobe gate 0
```

The CLI prints `nominal ... -> TP3` against an assumed 3.300 V. Board 3's threshold DAC
measured an **effective reference of 3.256 V** (§3.5) on the same +3V3 rail, so expect TP3
nearer 3 × 3.256 V × duty:

| `strobe gate` | DAC level | CLI nominal TP3 | Expected TP3 (3.256 V) | Pass band (±3 % + 30 mV) |
|---|---|---|---|---|
| 0 | 0 | 0.000 V | 0.000 V | ≤ 0.030 V |
| 10 | 102 | 0.986 V | 0.973 V | 0.914–1.032 V |
| 20 | 205 | 1.982 V | 1.956 V | 1.867–2.044 V |
| 30 | 307 | 2.968 V | 2.928 V | 2.811–3.046 V |
| 50 | 512 | 4.950 V | 4.884 V | 4.707–5.061 V |
| 70 | 717 | 6.932 V | 6.840 V | 6.604–7.075 V |
| 90 | 922 | 8.914 V | 8.795 V | 8.501–9.089 V |
| 100 | 1024 | 9.900 V | 9.768 V | **record** — may flatten |

The ±3 % is gain (R59/R60, 1 %) plus reference; the 30 mV is LM358 offset (±7 mV) × 3.
At 100 % the LM358 on +12 V plus U7's V_BE may not reach 9.8 V: **record where TP3 tops
out** rather than calling it a failure.

> ✅ **Board 1, 2026-10-06:** 50 % → **4.936 V**, 100 % → **9.88 V**, TP2 **12.31 V** throughout.
> Both points give 3 × **3.29 V** × duty, so board 1's gate DAC has an effective reference of
> ≈ 3.29 V (board 3's threshold DAC measured 3.256 V — a different board and DAC). **No
> flattening at 100 %.** The other ramp points were not recorded; the two that were sit inside
> their bands and on one straight line.

**Pass:**
- TP3 within the band from 0 % to 90 %, and monotonic.
- **TP2 moves by < 0.2 V** across the whole ramp (the +12 V budget is only ~5 mA from R15).
- TP3 is a clean DC level: on the scope, ripple well under 10 mV p-p, no oscillation.
- Back at `strobe gate 0`, TP3 ≤ 30 mV.

### Step 4 — rail-down zeroes the setpoint

```
strobe gate 50
off
stat
strobe
```

Repeat `stat` until **STANDBY, latch 0**. **Expect** `strobe` → `gate DAC : level 0 ...`. Then
read `stat` (STANDBY), send `on` once, wait 3 s, and read TP3: **≤ 30 mV**. The next power-up
never starts with a setpoint.

### What you are looking for

| Symptom | Meaning |
|---|---|
| TP3 tracks 3× the DAC, smooth | ✅ the gate chain is healthy |
| TP3 moves when `panel rdy` changes | 🔴 **A7 is back** — stop; GPIO12 is driving slice 6 again |
| TP3 oscillates, or rings when the setpoint steps | 🔴 gate-loop stability problem — look at R63 and the U6A/U7 loop **before going further** |
| TP2 sagging as TP3 rises | the +12 V budget is exceeded; check R15 |
| TP3 stuck near 0 V at every setpoint | check GPIO28 is PWM (`strobe` → `GPIO28 PWM`), then R55/R58 |

**Deferred to 6c — "TP3 during bursts".** Q9's gate should stay a steady DC level while Q10
switches; ringing there on a pulse edge would be a gate-loop problem. **This build cannot run
that check**: it never pulses with a setpoint. 6c's firmware change has to add it.

> ### ✅ A7 — resolved in firmware 2026-10-02
>
> **`GPIO28` (Gate_PWM) and `GPIO12` (the panel ready LED) are the same PWM channel** —
> slice 6A on RP2350B: the same **channel**, not just the same slice, so one compare register
> drove both pins. Whichever was configured second silently took over both, so the ready-LED
> brightness could have become the 9 A current setpoint, or the reverse — presenting as an
> analog fault in the gate chain.
>
> **The fix taken:** the ready LED gave up the PWM block. `panel.c` drives GPIO12 as plain SIO
> on/off (any brightness ≥ 50 % is on), `strobe.c` owns slice 6, and `strobe_init()`
> **panics** if GPIO12 is ever found on PWM again; every gate raise re-checks it. The board
> fix, `NEXT_BOARD_REV.md` CR-01, is now optional: it buys back ready-LED dimming only.
>
> See the PWM SLICE MAP in `board.h`. Two other pairs collide but are safe as long as
> **GPIO15 (the latch) and GPIO27 (the watchdog defeat) never go on PWM.**

---

## 6c — LED bank connected, current ramp

🔴 **This is the first step where real current flows. Everything before it exists to make this
boring.** Do not start it at the end of a session.

> **Firmware (2026-10-07): LIVE mode.** `strobe live on confirm` relaxes exactly one dry rule —
> a pulse may fire with the gate setpoint non-zero — and adds its own guards (all host-tested,
> numbers in `board.h`):
>
> | Guard | Value | What it does |
> |---|---|---|
> | Arming | from **gate 0** only; rail up, no fault, no Pi, GPIO27 SIO-low, A7, beam off, detector disarmed, ADC idle | `strobe live on` alone prints the checklist and arms nothing |
> | Watchdog | 1 s, **armed by live mode**, disarmed again on exit (unless you had armed it) | `wdog off` is refused while live |
> | CLI | only `help id stat pins adc5v fault off forceoff wdog strobe` | everything else that touches the ADC, the beam, the detector, flash or a reset is refused |
> | Ceiling | gate ≤ **level 717 = 70.0 %** → TP3 ≈ 6.9 V | the design expects 4.5–6 V at 9 A |
> | **Staircase** | each raise ≤ **31 levels (3.0 %, 0.30 V at TP3, ≤ ~1.8 A)** above the highest level already **fired and measured within limits** | no typed command can jump from a measured current to an unmeasured one **while the load stays connected**; re-arming restarts it from 0. Typed 3 % steps always fit. ⚠ A firing that measures **zero** current also counts as "within limits", so with J3 open the staircase climbs with no load — see the Step 3 stop rule (gap found 2026-10-07) |
> | Readback | **every** live firing: ADC0 alone at 500 ksps (2 µs/sample), 160 µs of baseline, then the pulse(s), 200 µs after. **Since the 2026-10-12 fix:** fired only after the ring has *written* 100 samples (else `NOT FIRED`, live ends); copy bounded by the DMA's write count; baseline = smaller of clock and DMA split, ≥ 50 samples, and the record proven complete by ADC/DMA hardware flags (no FIFO overflow/underflow, ADC free-running to the stop, clean DMA), cross-checked by bracketed SysTick snapshots, or `NO USABLE ADC0 DATA` | per-pulse plateau (edge samples dropped), peak, on-time; a `ring:` line with the ring start time and both splits; `strobe wave` dumps the record |
> | Overcurrent | plateau **> 10.8 A** (1.2 × 9 A) or any sample **> 13.0 A** | latches **`STROBE_OVERCURRENT`**, ends live mode, gate 0 |
> | Clamp / stuck-on | current **before** the pulse (baseline > 40 codes ≈ 0.24 A), **still on** at the end of the window, or **on > 200 µs** | latches **`STROBE_CLAMP`**, ends live mode, gate 0 |
> | Pacing | ≥ **100 ms** between firings; ≤ **30 mC per 10 s**, booked before firing at 9 A × the clamp-limited width | refused, not delayed (`strobe cal` waits instead) |
> | Live burst length | enable → IRQ0 ≤ **30 ms** (the readback window) | §15 at 10 m/s and faster fits (≤ 21.4 ms); 2 m/s does not |
> | Idle | **300 s** with no `strobe` command | live mode ends itself, gate 0 |
>
> Live mode also ends on `strobe live off`, `strobe off`, `off`/`forceoff`, the button, any
> fault, a Pi appearing, a firing that times out or is aborted, or an unusable ADC0 record.
> Every command that ends it prints `*** LIVE MODE ENDED: <why> ***`.

### Board state

| | |
|---|---|
| **Firmware** | the **2026-10-16 handover build**: `id` → `built : Oct 15 2026 22:09:11`, and the `fw` lines end `+ live readback: fixed floor, pulse shape check, two-sample overcurrent` / `(2026-10-15)`. 🔴 Not the `Oct  7` image (stale-baseline bug, §6 2026-10-12) |
| **Prerequisites on this board** | 6a and 6b **passed on this board**, and **TP3 at a static setpoint passed** (6b exit criteria: scope or LA analog, gate 0/50/90, no oscillation) — 🔴 not optional: an oscillating gate loop with current flowing is exactly what this step must never meet first |
| **J3 (LED bank)** | **CONNECTED** — for the first time. Connect it with the **PSU and USB both off** |
| PSU | **5.20 V, current limit ~3 A.** The pulses come from the VIR bulk caps; the PSU only sees the average |
| Rail | **up** (`on`) |
| GPIO27 | **0** (`strobe` → `U5 pulse limiter armed`) |
| Beam / detector / Pi | **off** / **disarmed** / **not connected** |
| Probes — attach every one with the board **unpowered** (rule 6) | **TP4** (CurrentSense, **135 mV/A**: 0.27 V at 2 A, 1.215 V at 9 A) on the scope: a **1× probe** (TP4 is the 0.135 Ω node, so 1× loading is nil, and there is no compensation to skew a 20 µs plateau; a TDS 1002 P2220 is ~6 MHz at 1×), or 10× only after PROBE CHECK. The channel's Probe menu must match the switch. Ground on a **wire soldered to R66's GND pad** (the pad farther from Q10) — that measures straight across the sense resistors. **Not TP1**: it is 72 mm away across the boost and picked up ±70–85 mV of spikes (≈ ±0.6 A apparent on TP4) on 2026-10-07. **The gate node** (Q9's gate; on board 1 the lead used on 2026-10-15) on a second channel, ground on the second R66 wire. Since the 1 µF rework it is the voltage that sets the current. **TP3** is optional on board 1, a diagnostic for when the gate moves. On a board without the rework, use TP3, which is the same node at µs scale there (`PROGRESS.md` §6, 2026-10-16). All leads: the table below. The LA analog channel (±10 V) is an acceptable substitute on TP4 and TP3 — **never** on TP2 (12.3 V), Q10's gate or the J3 screws (36 V). On board 1 (1 µF rework), the LA alone covers Steps 1–4 (`PROGRESS.md` §6, 2026-10-16); VIR needs a scope |
| FLIR | **on and pointed at Q9 and HS1 before the first pulse**, with tape or paint patches on Q9's tab and HS1 (bare metal reads falsely cool) |
| Nothing conductive near **D12 (36 V)** | |

#### Leads to solder for 6c/6d — all at once, PSU **and** USB off (added 2026-10-08)

Gaps are edge-to-edge copper to the nearest pad on another net, from the PCB file. Wire: 30 AWG
Kynar like the existing leads, 5–8 cm; strip ~3 mm at the board end, ~5 mm at the free end.

| # | Point | Net / use | Instrument | How to solder | Nearest other-net copper |
|---|---|---|---|---|---|
| — | **R33**, end farther from R57 | GPIO25 (commanded pulse) | Saleae D0; scope **EXT TRIG** (BNC-to-clip lead) | ✅ already on board 1 — keep | R57 GND pad 0.52 mm |
| — | **R61 pad 1** | U5 Q (after the clamp) | Saleae D1 | ✅ already on board 1 — keep; make sure it is not bent onto R65 | R65 GND 0.68 mm |
| G1, G2 | **R66 pad 1** — the pad **farther from Q10** (silkscreen R66: the 2512 beside R65, farther from R61) | **GND** = the low side of R65 ∥ R66 | G1: scope CH1 ground; G2: scope CH2 ground; Saleae and EXT TRIG grounds clip onto G1/G2 | two wires on the same pad | **4.6 mm** — the cleanest spot near the strobe |
| S1 | **TP3** (TH pad, 0.5 mm hole) | Q9 gate setpoint (U7 emitters) | scope CH2; DMM | feed the bare end **down through the hole from the top and solder on the bottom** (no parts on the bottom within 17 mm); keep the top fillet inside the 1 mm pad | 🔴 **C56 +12 V pad 0.59 mm** (top) |
| S2 | **TP4** (TH pad, 0.5 mm hole) | CurrentSense, 135 mV/A | scope CH1; optional Saleae analog | same: through the hole, soldered on the bottom | C54 GND pad 2.03 mm (top) |

Twist **S1 with G2** and **S2 with G1** from where they leave the board, so each probe's tip and
ground clip sit side by side (the residual loop is the ~14 mm across the board).

**Do NOT solder these:**
- **TP2 (+12 V)** — 1.92 mm from R15's **VIR (36 V)** pad; a bridge puts 36 V on the 12 V rail
  (U6, U7, U8). 6c/6d do not need it.
- **R65's GND pad** — 0.68 mm from R61 (U5 Q) and its existing wire.
- **R67** (the GND pad nearest TP3) — 0.85 mm from its own other pad, `PWR_LowSideD`; a bridge
  shorts Q10 drain-to-source, so current would flow whenever Q9's gate is up, **bypassing Q10,
  U5's clamp and the sense resistor**.
- Anything near **D12**. And no instrument ground on **TP1** or **TP5** — one ground point only.

**If a lead from the 6a scope session is still on R64 pad 2 (Q10 gate):** 6c/6d do not use it
(both scope channels are taken). Leave it, insulate the free end, dress it away from the board.

**Check before powering, DMM in Ω, everything still off:**

| From → to | Expect | If not |
|---|---|---|
| G1 / G2 → TP1 | ≈ 0 Ω | the ground wire is not on the GND pad |
| J3 pin 1 **screw** → C26's VIR pad | < 1 Ω | a cold J3 pin-1 joint (board 1, 2026-10-13): reflow it (`BRINGUP_NEW_BOARD.md` §1) |
| J3 pin 2 **screw** → Q9's tab | < 1 Ω | a cold J3 pin-2 or Q9-tab joint (board 1, 2026-10-13) |
| R61 pad 1 → GND | ≈ 1 kΩ (6a Step −1) | something bridged near R61 / R65 — stop and inspect |
| S1 (TP3) → G1 | kΩ range (R60 + R59 = 30 kΩ, lower through unpowered ICs) — **not ≈ 0** | TP3 bridged to C56's GND pad |
| S1 (TP3) → TP2 | **not ≈ 0** | 🔴 TP3 bridged to C56's +12 V pad — fix before power |
| S2 (TP4) | inspect both sides with magnification: no solder outside the pad | a TP4-to-GND bridge reads ≈ 0.135 Ω, too close to a short for a DMM, and it would **blind the firmware's overcurrent check**, which reads this node |

Not soldered: **VIR** by DMM on J3 pin 1's **screw** → G1. 🔴 **Required before the first live
pulse:** with the rail up (`on`), it must read **36 V, the same as C26**. On board 1 (2026-10-13)
the screw read 7 V against 36 V at C26: a cold joint on J3 pin 1. The whole first staircase ran
with no load, and the gate-0 Step 2 pulse proved nothing about Q9 with VIR applied. FLIR patches on Q9's tab and HS1
(tape or paint) — do them in the same unpowered session.

**TP4 = 135 mV/A** → 1.215 V at 9 A (0.61 V at 4.5 A single string, 2.43 V at 18 A). That is
`STROBE_SENSE_V_PER_A`. Scope: DC, 10 µs/div, **Single Seq** per firing. **100 mV/div up to ~5 A,
200 mV/div above** (on an 8-bit scope that is 4 / 8 mV per level — under 2 % of TP4 at 2 A and
< 1 % at 9 A). Read the plateau with cursors, not the Mean measurement (Mean averages the whole
record, including the off-time). Trigger on TP4 rising at ~50 mV, or from the U5 Q wire on R61.
U5 Q is the pulse Q10 receives: the current follows it within ~75 ns, and below the ~135 µs clamp
it equals GPIO25. R61 alone is enough for timing. R33 (GPIO25) is diagnostic: add it back if a
firing shows a pulse nobody commanded.

**Bandwidth limit: 20 MHz for every plateau reading** (measured 2026-10-08). At full bandwidth
each ~1 MHz boost edge rings the probe ground lead at ~450 MHz, ±15–40 mV on TP3 — about
±0.1–0.3 A apparent on TP4. A 20 µs pulse with ~1 µs edges loses nothing at 20 MHz. For the
**first live pulse only**, take one extra capture at full bandwidth to look at TP4's first
~150 ns for turn-on overshoot (the 6b gate-0 baseline predicts edge coupling there); pickup
rings that are also there with no pulse are not overshoot.

**With the MSO54B (available again 2026-10-08):** CH1 TP4, CH2 the gate node (TP3 on a board
without the rework) on the soldered leads, grounds on the R66 leads. Trigger from the U5 Q wire
on R61 (or GPIO25 on R33) into **Aux Trig** (BNC-to-clip lead, ~1.6 V), or on CH1 rising ~50 mV
with the 20 MHz limit on. The Saleae keeps U5 Q as digital timing, ground on an R66 lead.

**With a TDS 1002 + Saleae Logic Pro 8 (2026-10-07 kit):** the scope's two channels are **CH1 TP4**
and **CH2 the gate node** (TP3 on a board without the rework). Take the trigger from the U5 Q
wire on R61 (or GPIO25 on R33) into the scope's **EXT TRIG** (3.3 V logic, trigger level ~1.6 V).
That keeps both channels for analog and triggers within ~75 ns of the edge. The Saleae keeps
**U5 Q (R61)** as digital timing, and GPIO25 (R33) if the lead is on. Put a
third Saleae channel, in analog, on **TP4** too — **required with this kit for Step 5**: the
TDS's 2500-point record over a 21 ms burst is 10 µs per sample, too coarse for a 20 µs plateau: a 12-bit record of every firing to set against
ADC0 and `strobe wave` — with that channel's ground lead on an R66 ground wire as well, or it sees
the same boost pickup. Attach everything **unpowered**; every instrument ground goes to the **R66
GND pad wires** (never TP5), with the ground leads wrapped back along the probe bodies.

### Step 1 — identity and refusals, before any current (rail up, J3 connected)

```
id
strobe
```

| Expect | Pass |
|---|---|
| `id` → the 6c `fw` line and the new `built` stamp | ✅ right image |
| `strobe` → `strobe   : DRY.` … `GPIO27 … U5 pulse limiter armed`, `A7 … on SIO`, `limits   : … U5 clamp <= 137 us (board 1 measured 135)`, `live     : OFF -- last ended: not armed since boot`, `may arm  : yes …` | ✅ all present; ❌ any `***` line — stop |

**ADC0 at rest, and the BURST ring's start (added 2026-10-12)** — the live interlock judges
"current before the pulse" from ADC0's absolute level, and reads it from a ring that is switched
to BURST just before each firing. Prove both first, dry, gate 0:

```
adc 0 4096
adc ringtest 5
adc ringtest 100
```

**Pass:**
- `ch0 = ` **about 10 codes, 12 at most** (≤ 10 mV at the pin): the ADC's own offset. Board 1
  read 9 (2026-10-12), Board 5 10 (2026-11-23). ❌ Higher: stop. Hundreds of codes means GPIO40
  is not seeing TP4 (R32 4k7 is the only path). A small standing current hides inside the
  offset, so read TP4 itself on a DMM: under 2 mV (15 mA).
- `adc ringtest 5`: `written at` shows **2 µs per sample** (`+400:200`, `+800:400`); 4 µs
  per sample means the ADC is at half rate (the `13:55:58` image and earlier). Every run's
  `100 written` time is about 200 µs, well inside the 5000 µs the live path allows, and its `first … samples` are all ~10 codes (ADC0 at 0 A). Both its pairs, `warm
  cache` and `cold cache`, read **`covered`**: ~125 samples, brackets ≤ 40 cycles, residual
  inside the printed window.
- `adc ringtest 100` (summary only): **`PASS: every pair covered.`** Record the widest
  bracket and the residual range. They are the measured margins the live check relies on.
- ❌ Any `NOT COVERED` or `FAIL`: stop and send the output. Every live readback in those
  conditions would be NO USABLE DATA.
- Send the output either way: the first-sample time is the measurement of the late start seen on
  board 1 (`PROGRESS.md` §6 2026-10-12).
- ❌ `NEVER`, or samples like 2055 / 3038 (the IDLE channels): stop. Live firings would all be
  refused.

Now prove the arming guard and the CLI lock **before** anything can conduct:

```
strobe gate 3
strobe live on confirm
strobe gate 0
strobe live on
strobe live on confirm
wdog off
beam on
strobe gate 10
```

| Command | Expect | Pass |
|---|---|---|
| `strobe gate 3` | `gate <- level 31 of 1024 (3.03 %)` … `Dry pulses are now REFUSED` | dry rule unchanged |
| `strobe live on confirm` | `REFUSED: gate DAC is not at zero … Live mode NOT armed` | arming needs gate 0 |
| `strobe gate 0` | `gate <- level 0` | |
| `strobe live on` | the checklist, starting `LIVE MODE IS NOT ARMED` | nothing armed |
| `strobe live on confirm` | `LIVE: ARMED. Gate 0; the staircase starts from level 0. Watchdog ARMED (1 s).` | ✅ armed |
| `wdog off` | `REFUSED: live strobe mode is armed and requires the watchdog.` | |
| `beam on` | `REFUSED: 'beam' is not allowed while live strobe mode is armed.` | |
| `strobe gate 10` | `REFUSED: over the staircase limit …` and `Asked for level 102. Highest allowed now: level 31 (3.03 %) -- proven to 0.` | ✅ staircase works |

### Step 2 — the first live pulse, at gate 0: expect no current

```
strobe pulse 20
```

Expect (numbers vary by a few codes):
```
last     : LIVE 1 x 20 us -- completed, IRQ0 seen
           at gate level 0 (0.00 %, TP3 nominal 0.00 V); 0.18 mC booked
           ...
ADC0     : ~200 samples at 500 ksps, 76 before the edge; baseline <10 codes
           (<0.06 A); floor ... Verdict: within limits
           ring: first sample +.. us, 100 ready +... us after the switch;
           enable->post: ~125 samples, ~37500 cycles, brackets ../.. (<= 40), residual +..
             vs 300/sample, window +-..: covered
           baseline split by clock ~76, by DMA count ~78 (the smaller is used,
           >= 50 needed)
           no current pulse above the ~72 mA floor
```
**Pass:** verdict `within limits`, `no current pulse`; `covered`; the two splits within a few
samples of each other; **TP4 flat (< 10 mV)** on the scope; `strobe wave` all ~10 codes, start to end (no
2055 / 3038 — the IDLE channels). TP3 shows
only the ±0.3–0.4 V edge coupling already recorded in 6b. ❌ Any current at gate 0 → `strobe live
off`, `off`, and stop: Q9 is conducting with its gate at 0 V.

### Step 3 — the staircase: one 20 µs pulse per 3 % step

> 🔴 **Board 1, 2026-10-13: Step 3 STOPPED at gate 24 %.**
> - The current overshoots at turn-on: **3.3 A for ~2.5 µs on a 0.72 A setting**. The gate drive
>   lets Q9's gate float up for microseconds at turn-on (`NEXT_BOARD_REV.md` CR-23).
> - ADC0's half-peak readback reported that pulse as "no current" (`PROGRESS.md` §9).
> - **Do not resume Step 3 on any board until both are fixed.**
> - The analysed fix and the board-1 rework (1 µF at Q9's gate, behind R63; never at TP3)
>   are in `NEXT_BOARD_REV.md` CR-23.
> - ✅ **Board 1, 2026-10-15:** the rework is fitted and verified. At 24 % the current is flat
>   at 0.69-0.71 A from 0.1 µs, against a 3.3 A spike before.
>   - Step 3 resumes on board 1 up to 24 %, and 6d runs there (✅ 6d PASS 2026-10-15, below).
>   - **Above 24 %** waited for two things. The readback fix is ✅ on board 1 and bench-verified
>     (2026-10-16). The FLIR is still required. Other boards need the same rework first.
> - **Stop rule, on the scope or the Saleae** (corrected 2026-10-16):
>   - **Up to 24 %** (the re-climb): stop at any turn-on peak above 2× the settled current,
>     or above 2 A.
>   - **Above 24 %:** stop at a turn-on peak more than ~20 % above the settled current, Step
>     3's ringing criterion. The 2 A cap was for the sub-1 A re-climb; above 24 % it would stop
>     the climb at 2 A.
>   - With the fix (board 1 since 2026-10-16), the firmware also ends live mode on a spike over
>     1.25 × settled + 0.14 A (SHAPE). On the `14:43:50` image, ADC0's summary line cannot be
>     trusted for this.

```
strobe gate 3
strobe pulse 20
strobe gate 6
strobe pulse 20
strobe gate 9
strobe pulse 20
   ... in 3 % steps ...
```

Each `strobe pulse 20` prints the plateau and the TP4 voltage to expect for it:
```
  pulse  1:   1.234 A plateau   peak   1.260 A   on   20 us (10 samples)   +164 us
  measured charge 0.025 mC. TP4 should read 167 mV for 1.234 A (135 mV/A):
  compare it on the scope -- the two must agree.
```

**Expect:** nothing until TP3 passes Q9's threshold — IRLR2905 V_GS(th) is 1.0–2.0 V, so gate
~10–20 %, plus the source drop. After that, current rises by **at most ~1.8 A per 3 % step** (the
guards assume ≤ ~6 A per volt at TP3; less is normal). On-time **20 µs ± 2 µs** (2 µs samples).

**TP3 after each pulse:** Q10's turn-off kicks TP3 for ≈ 5 µs after the pulse ends: −0.3 to
−0.4 V at gate 0 (6b), and **+0.1–0.2 V once TP3 sits at a setpoint** (board 1, gate 3,
2026-10-12; `PROGRESS.md` §6). It is harmless while Q10 is off. Note its sign, size and recovery
time in the table's notes column. **Stop** if it rings, if it has not recovered ~20 µs after the
pulse, or if a similar upward kick appears at the **start** of the pulse. That last would show as
a hump over the first ~5 µs of TP4's plateau. **Board 1 since the 1 µF rework:** the kick is gone
(2026-10-15). Watch the gate node for the same signs, and TP3 only if the gate moves.

Record every step:

| gate % | TP3 (V) | ADC0 plateau (A) | TP4 plateau (mV) | TP4 → A (÷ 135 mV) | on-time (µs) | notes |
|---|---|---|---|---|---|---|

**Pass, per step:** verdict `within limits`; ADC0 and TP4 agree within **±5 % or ±0.1 A**, whichever
is larger; TP4's plateau flat after a rise of ≲ 1–2 µs, no ringing over ~20 % of the plateau; the
gate node (TP3 on a board without the rework) holds its DC level through the pulse (any dip
recovers within the pulse).

🔴 **Stop the ramp at the first step that measures 0.5–2.5 A and run 6d there** (below), then
come back. The clamp is proven with current at ~2 A before anything higher is fired.
✅ **Board 1, 2026-10-15:** run at 24 % (0.70 A), the first level inside 0.5–2.5 A — PASS (6d
below). It is not repeated at ~2 A: U5's clamp acts on Q10's gate drive and does not depend on
the LED current, and 6d is a one-off.

🔴 **Stop altogether** — `strobe live off`, then think — if: any `*** LIVE MODE ENDED ***`; ADC0
and TP4 disagree outside the band above; the current **jumps by more than ~2 A** in one 3 % step;
TP4 rings or oscillates; the gate node (TP3 without the rework) does not hold. The firmware stops
at **> 10.8 A** on its own; do not
let it be the thing that stops you.

🔴 **Stop if nothing is detected by gate 30 %** (TP3 ≈ 3.0 V, well past Q9's 1.0–2.0 V threshold):
`strobe live off`, `off`, **PSU and USB off**, then check J3 and the strings. **From image 1.65
onward**, firmware also enforces this guard (`STROBE_LIVE_OPEN_LOAD_GATE_MAX = 307` ≈ 30 %): without
detected current the staircase refuses steps past level `307`, `strobe cal` lands its last blind
step on `307`, and firing at `>= 307` with zero current drops the gate to 0, vetoes any Phase B
tail, and exits live mode (`STROBE_LIVE_EXIT_OPEN_LOAD`). On images before 1.65, a zero-current
firing still counted as "within limits" so an open load kept climbing — keep this physical stop
rule in all cases, especially for an **intermittent** connection. Re-seating J3 needs the board
unpowered, which ends live mode and restarts the staircase from 0.

### Step 4 — calibrate to 9 A

> **FW 1.85:** For the original 20/5-level sweep below use `strobe cal 9 full`.
> With a confirmed matching hint, `strobe cal 9` can use up to 30 blind levels
> per step (still stops at 307 without matched current) and up to 25 levels
> below 65 % of target before the fine climb. A hint never substitutes for a
> new measurement, session cap or three confirmations. All stop rules still apply.

Once the staircase has reached a few amps cleanly (and 6d has passed), let the firmware solve
the level. FLIR on Q9 and HS1 throughout.

```
strobe cal 9
```

It returns the gate to 0 and climbs again with one 20 µs pulse per step: 20 levels (~2 %) while
nothing is detected, then 5 levels (~0.5 %, ≤ ~0.3 A). It aborts above **10.8 A** (1.2 × target)
and fails at the ceiling. Then it interpolates the level, sets it, and fires **3 confirmation
pulses**. It paces itself (≥ 100 ms apart) and takes ~10–20 s. Any key aborts with the gate at 0.

Expect:
```
CAL: solving the gate level for 9.00 A -- one 20 us pulse per step from gate 0,
  ...
  step     ...   48.83 %   4.82 V    8.861 A
  step     ...   49.32 %   4.87 V    9.140 A
  confirm  ...   49.12 %   4.85 V    9.012 A
  ...
SOLVED: level 503 (49.12 %, TP3 nominal 4.85 V) for 9.00 A.
  confirmation mean 9.010 A (+0.1 %) over 3 pulses: every pulse within 5 % -- PASS
  Gate left at level 503. RAM only -- nothing is saved.
  Session cap: level 527 (51.46 %, TP3 nominal 5.08 V). No raise above it until
  the next cal or re-arm: it is where the current could first reach the
  10.8 A stop, at 0.075 A per level -- the steepest any board can have.
```
(The level and TP3 above are illustrative; the measurement is the point. The `Session cap`
lines come from the 2026-10-19 image on.)

**Pass:** `SOLVED … PASS`; on the confirmation pulses **TP4 = 1.215 V ± 5 %**; TP3 (or the gate
node, the same at DC) on the DMM at
the solved level — record it, and compare it with the design's **4.5–6 V** at 9 A (outside that is a
finding, not a failure). `strobe` → `cal      : 9.00 A -> level …` keeps it until a reset.

**The session cap (2026-10-19 image on)**, straight after a SOLVED cal, with nothing fired:
- `strobe live` → a `cap      : level N` line. Board 1 should read **~463 (45.2 %)**: its
  first point at or above 9 A was level 440 at 9.071 A on 2026-10-16.
- `strobe gate 46` (level 471) → `REFUSED: over this session's cap from 'strobe cal' ...`, gate
  unchanged.
- **Do not fire above the solved level to "test" the cap.** The refusal is the check.

**Board 1, 2026-11-10: PASS** (`PROGRESS.md` §6).
- `strobe cal 9` solved **level 439** again (42.87 %, TP3 nominal 4.24 V), with a confirmation
  mean of 9.013 A.
- Session cap **463** (45.21 %), as predicted. `strobe live` → `cap : level 463`.
- `strobe gate 46` (level 471) was refused, with the gate unchanged at 439.
- Before that, with the Pi still seated, `strobe live on confirm` answered `REFUSED: a Pi is
  present`: the interlock, seen with a real Pi.

`CAL FAILED: CEILING` means 9 A was not reached by 70 % (TP3 ≈ 6.9 V): record the highest current
and **stop** — do not raise the ceiling to get a pass. `OVERSHOOT` means one 0.5 % step jumped
past 10.8 A, far steeper than assumed: record it and stop.

### Step 4b — VIR, its sag and the headroom at 9 A (`PROGRESS.md` §3 Q13)

Single pulses at the solved 9 A level, with a scope on **VIR** and **VIR_RTN**. This measures:
- what the VIR bank can deliver: its capacitance, its ESR, and the boost's refill current;
- **how much headroom Q9 has.**

Then each Step 5 burst's sag is predicted **before it fires**. The slow-ball burst (6 × 100 µs at
9 A, 5.4 mC) would sag ~8 V with no boost refill, close to the estimated headroom. Run this
first, in the same session.

**Board state:** as Step 4 (live mode armed, gate at the solved level, FLIR on Q9, HS1 and D4),
plus:

| | |
|---|---|
| Scope | MSO54B (preferred), or the TDS 1002 — **10X probes on CH1 and CH2**, the channel menus set to 10X to match, after PROBE CHECK |
| CH1 | **VIR**: tip on **J3 pin 1** (clip the screw head or the wire under it) |
| CH2 | **VIR_RTN**: tip on **J3 pin 2** |
| TP4 | MSO54B CH3; on the TDS keep it on the Saleae |
| Trigger | U5 Q (the R61 wire) into Aux Trig / EXT TRIG, rising, ~1.6 V. On the TDS, a plain BNC-to-clip lead (1X; 1.19 V worked on 2026-10-12). A 10X probe there would deliver only ~0.33 V |
| Grounds | 🔴 **every probe ground on the R66 GND wire, never on J3 pin 2.** The scope's ground is mains earth. A ground clip on pin 2 joins the LED return to ground, bypassing Q9 and Q10, and the bank would light from the bulk caps with nothing in the path. |
| Attach | everything with the PSU **and** USB off; nothing conductive near D12 |
| Bandwidth | 20 MHz limit on CH1 and CH2 (boost-edge pickup) |

**Settings:**
- **CH1 (VIR):** AC coupling, which shows the change, 200 mV/div (500 mV/div for 100 µs). With a
  10X probe the AC corner is ~1 Hz, fine for windows up to ~5 ms.
  - At 1X the TDS's AC corner is up to 10 Hz, and the 5 ms recovery trace would droop by up to
    ~27 %. Keep CH1 at 10X.
- **CH2 (VIR_RTN):** DC, 5 V/div, no offset. It swings between ~VIR and ~10–13 V.
  - **On the TDS** (no offset control), put CH2's ground marker on the **bottom** graticule
    line. The screen then spans 0–40 V, with 36 V 0.8 div below the top. Centred, everything
    above 20 V is off-screen.
- **Probe compensation:** check both probes on PROBE COMP first (square corners). A
  mis-adjusted 10X probe adds an error that fades over ~100 µs, the length of these pulses. On
  CH2's ~23 V step, 5 % off is ~1 V of error in the headroom.
- **Horizontal:** 20 µs/div with the trigger at ~20 % for the pulse, and 500 µs/div for the
  recovery.
- **Acquisition:** High Res on the MSO54B; average 16 on the TDS.

**Commands** (the gate stays at the solved level; pacing is automatic):
```
strobe pulse 20
strobe pulse 50
strobe pulse 100
strobe pulse 100
```
Capture the first three at 20 µs/div, and the last at 500 µs/div. Save each as CSV, and keep
the scrollback.

**Optional confirmation shots** (added 2026-10-16, after the hiccup finding):
- **VIR, DC-coupled:**
  - CH1 DC, 5 V/div, ground marker on the bottom line, 100 ms/div, single sequence;
    `strobe pulse 100`.
  - Expect ~35.9 V, a ~1.4 V drop at the pulse, a further ~0.9 V slide over ~125 ms, and a
    snap back to ~35.9 V with no overshoot.
  - One ADC step is 0.2 V at this setting.
- **+5 V during the pulse (hiccup or UVLO):**
  - Move CH2's tip to **J8.2**, the latched +5 V. Turn the PSU and USB off to move it; the
    ground stays on R66.
  - DC, 1 V/div, with the position set so that 5 V sits near the centre. 50 µs/div, then
    500 µs/div; `strobe pulse 100`.
  - If +5 V stays above ~4.75 V, UVLO is ruled out (it trips at ~4.5 V, 4.25–4.72 V over
    tolerance), and the cause is hiccup.
  - Lower than that: stop and send it.
  - **On the logic analyser instead** (fine: +5 V is inside its ±10 V range):
    - A spare analog input on **J8.2**, with its ground on R66, attached with the PSU and USB
      off. Use a hook tip: J8.4 (+5 V) and J8.6 (GND) are right beside it.
    - Keep A1 (gate), A2 (TP4) and D3 (U5 Q). Analog at ~3 MS/s, ~300 ms after the D3
      trigger, so one capture holds both the dip and the restart ~125 ms later.
    - Fire, one capture each: `strobe pulse 100`, then `strobe sched 50 fire` (the boost
      refills after every pulse), then `strobe sched 10 fire`.
    - The same pass line, ~4.75 V. It also clears the Pi 5's ~4.63 V under-voltage flag.

**What to expect** (estimates, not pass criteria):
- **VIR (36.0 V before)** steps down at the edge by 9 A × the bank's ESR (~0.1–0.3 V). It then
  falls about linearly at ~9 A / C: ~0.27 / 0.68 / 1.36 V for 20 / 50 / 100 µs if C ≈ 660 µF and
  the boost adds little in that time. Afterwards it climbs back at the boost's refill rate:
  ~0.6 V/ms at the design's 0.4 A.
  - **Measured on board 1 (2026-10-16), after a 100 µs pulse: it does not climb back.** The
    LM5157 goes into hiccup. VIR stays down and sinks at ~7 V/s for ~125 ms, then snaps back
    within a few ms (`PROGRESS.md` §6). 20 µs pulses do not trip it (Step 5).
  - On AC coupling the snap-back shows a false overshoot that decays over ~0.5 s.
- **VIR_RTN (Q9's drain)** drops during the pulse to VIR minus the strings, their ballast
  (~1.8 V) and the harness. At 4.5 A per string the design guesses 21–23 V of string, so ~11–13 V.
- **Q9's headroom** is VIR_RTN − TP4 − Q10's drop (~0.18 V). The design estimate is 9–11 V. Q9
  needs ~1–1.5 V of it at 9 A (its gate overdrive), and the rest is what a burst may sag.
- **A 100 µs pulse** is ~0.9 mC and ~10 mJ in Q9. Read the FLIR after it.

**Pass:**
- no fault, every firing `within limits`, ADC0 and TP4 within ±5 %;
- the current flat through 100 µs: no DIP and no `NOT CLEAN`. A plateau that sags late in the
  pulse means the headroom ran out: stop and send it.

The step is a measurement: send the CSVs and the scrollback. C, the ESR, the refill and the
headroom are derived from them, and each Step 5 burst is predicted before it fires.

### Step 5 — bursts at the solved level

The gate is at the solved level after Step 4. FLIR after **every** burst.

```
strobe burst 20 500 4
strobe sched 50 fire
strobe sched 20 fire
strobe sched 10 fire
strobe wave
```

| Command | Fires | Booked |
|---|---|---|
| `strobe burst 20 500 4` | 4 × 20 µs, 520 µs period | 0.72 mC |
| `strobe sched 50 fire` | 10 × 20 µs at 853 µs (7.7 ms) | 1.80 mC |
| `strobe sched 20 fire` | 10 × 50 µs at 2134 µs (19.3 ms) | 4.50 mC |
| `strobe sched 10 fire` | 6 × 100 µs at 4267 µs (21.4 ms) — shed from 10 | 5.40 mC |

Each prints every pulse's plateau and a `burst   : min … max … first -> last …` line. `strobe wave`
dumps the last record (the 10 m/s burst) as `# capture … # end` CSV (~11 000 lines) — keep it; it
is the plateau-across-a-burst evidence. Take it from the **scrollback**, with the line limit raised
above that first: the Serial Monitor file log can reorder chunks (`HANDOFF.md` §4).

**Scope, and each burst's sag predicted before it fires** (from Step 4b, 2026-10-16;
`PROGRESS.md` §6):
- **Settings:**
  - CH1 VIR and CH2 VIR_RTN, both **DC, 5 V/div**, with the ground markers on the bottom line.
  - Single sequence, trigger on R61 as in Step 4b, and **Peak Detect**, so that each pulse's
    minimum is caught.
  - Timebase: 200 µs/div for the first burst, 1 ms/div for the second, and 2.5 ms/div for the
    last two.
- **What the predictions assume:**
  - The boost goes into hiccup in the first pulse, so **each burst runs from the bank alone**
    (C ≈ 680 µF).
  - On top of that come the ~0.15 V step at each edge and ~7 V/s of bleed.

| Burst | Charge | VIR sag by the end | VIR_RTN at the last pulse's end | Q9's V_DS there |
|---|---|---|---|---|
| `strobe burst 20 500 4` | 0.72 mC | ~1.2 V | ~12.7 V | ~11.3 V |
| `strobe sched 50 fire` | 1.80 mC | ~2.9 V | ~11.0 V | ~9.6 V |
| `strobe sched 20 fire` | 4.50 mC | ~6.9 V | ~7.0 V | ~5.6 V |
| `strobe sched 10 fire` | 5.40 mC | ~8.3 V | ~5.6 V | ~4.2 V |

- Each value is good to about ±1 V (C ±10 %, plus the photo readings).
- VIR is back at ~36 V about 130 ms after the first pulse.
- **Measured on board 1 (2026-10-16; `PROGRESS.md` §6):**
  - `burst 20 500 4` and `sched 50` stayed flat: the boost keeps up with 20 µs pulses.
  - `sched 20` sagged 7.4 V, and `sched 10` 8.8 V. The bank is ~600 µF, not 680 µF.
  - At `sched 10`'s last pulse, VIR_RTN was ~5.0 V, leaving ~3.5 V across Q9.
  - Every plateau was within limits, first → last within −0.4 %.
- **Stop rule:** after `sched 20`, read VIR_RTN at the end of its last pulse. If it is more
  than 1 V below ~7.0 V, stop and send it before `sched 10`. Q9 needs ~1–1.5 V, and `sched 10`
  goes ~1.4 V further.

**Pass:** no fault; every plateau within limits; ADC0 and TP4 agree on the first and last pulse;
**record** the first → last change and Q9's and HS1's temperature after each burst. HS1 must warm
with Q9: a hot Q9 over a cold heatsink means TIM1 is not coupling.

⚠ **The first → last change is not the VIR droop** (corrected 2026-10-15). Q9 holds the current
flat until its headroom runs out, so a flat plateau shows only that the margin was not used up,
not how much was left. VIR itself is measured on the scope, before and during these bursts:
`PROGRESS.md` §3 Q13. 🔴 **VIR and VIR_RTN (the J3 screws) are 36 V: use the MSO54B, or the TDS
1002 with 10X probes. Never the logic analyser**, whose analog inputs are ±10 V (12 V absolute
max). Probe grounds on the R66 GND wire only, **never on J3 pin 2** (VIR_RTN). The scope's
ground is mains earth, so a ground clip there joins the LED return to ground, bypassing Q9 and Q10.

### Step 6 — leave

```
strobe live off
off
```
Expect `live OFF: gate 0, engine stopped, GPIO25 low. Watchdog now off.` Disconnect J3 only with the
PSU and USB off.

**Board 1, 2026-11-10: done**, as expected, with no fault (`PROGRESS.md` §6).

### What to watch for

| Symptom | Meaning |
|---|---|
| Plateau **sags within a pulse** | VIR headroom exhausted — only ~9–11 V above the string Vf |
| Plateau **sags across a burst** | bulk caps depleting; shorten pulses or shed count |
| Rise slower than ~1–2 µs | harness inductance higher than expected |
| ADC0 and TP4 disagree | trust TP4; suspect the R32 path or ADC scaling |
| `*** LIVE MODE ENDED: OVERCURRENT -- fault latched ***` | a plateau over 10.8 A, two of any three samples in a row over it, or a sample over 13 A. From the readback-fix image, the firing's `OVERCURRENT (...)` line names the rule. Keep the log, `strobe wave` for the record, then `fault clear`. Do not re-arm until it is understood |
| `*** LIVE MODE ENDED: CURRENT OUTSIDE THE PULSE -- fault latched ***` | current before the edge, after the window, or on > 200 µs: **Q10 or U5 is not ending the pulse.** `off`, power down, and check GPIO27/Q8/U5/Q10 before anything else |
| `*** LIVE MODE ENDED: ADC0 readback unusable ***` | no usable record: too little baseline, or the record not proven complete (a `record:` line names why). Nothing is assumed safe without a reading, and the staircase does not move. Run `adc ringtest` and send it. (On `14:43:50`, more current pulses than fired also ended this way.) |
| `*** LIVE MODE ENDED: the current was not one clean pulse per pulse fired ***` (from the readback-fix image) | The firing's `NOT CLEAN:` line gives the pulse, the sample, the settled level and the bound. **OVERSHOOT** at a pulse's first sample: a turn-on spike, the CR-23 gate-drive problem; check the rework. **DIP** at a pulse's second sample: a rise slower than ~3 µs (harness inductance). **DIP** mid-pulse: a split plateau (gate-loop oscillation, a bad joint) or VIR headroom running out. **MORE CURRENT PULSES THAN WERE FIRED**: a U5 retrigger, ringing, or current between burst pulses (Q10 not fully off). No fault is latched and the staircase does not move. Keep `strobe wave`, compare with TP4, then decide |
| `REFUSED: too soon after the last live firing` / `rolling charge budget is used up` | pacing, by design: wait 0.1 s / up to 10 s |

### ⚠ Thermal — the FLIR's most important job on this board

**Q9 is dissipating real power in linear mode.** Image it and HS1 after *every* burst
sequence during the ramp.

**Also check HS1 is actually coupling.** A hot Q9 with a cold heatsink means the thermal
interface (TIM1) is not doing its job — and **no electrical measurement will ever tell you
that.** This is the one failure mode where the thermal camera is not a convenience but the
only instrument that works.

Emissivity: Q9's tab and the heatsink are metal and read **falsely cool**. Tape or paint a
patch on both before trusting any number.

**D4 (the 12 V zener) runs ~40 °C whenever VIR is up** (board 1, 23 °C ambient, 2026-10-16).
That is normal. It sinks the ~3.5 mA of R15's ~5 mA that the +12 V loads do not use, ~45 mW in
a SOD-123. It is the warmest part nearby while the strobe idles, and a warm D4 means the rail is
regulating. **If D4 drops toward room temperature with VIR up,** the +12 V loads are taking
R15's current: measure TP2 (12.3 V normal; 11.4–12.7 V is the zener's window).

Never run repeated bursts faster than the energy interlock allows.

---

## 6d — Clamp verification *with* current, once

**Run it inside 6c Step 3, at the first step that measures 0.5–2.5 A** — before the ramp goes
any higher.

### Board state

| | |
|---|---|
| **Live mode** | armed; gate at the **first level whose live pulse measured 0.5–2.5 A** (ideally ~2 A) |
| J3 | connected |
| GPIO27 | **0** — the point of the test is that the *hardware* clamp works |
| Probes | TP4 on the scope at **50 µs/div** (the pulse should be ~135 µs, not 1 ms) |

### Step

The firmware admits a live clamp test **only at the gate level of the most recent live firing,
and only if that firing measured 0.5–2.5 A** — so fire a 20 µs pulse at this level first (Step 3
already did) and then the clamp test, without touching the gate in between:

```
strobe pulse 20
strobe clamptest 1000
```

Expect:
```
6d CLAMP TEST WITH CURRENT: commanding 1000 us at gate level ... (... %).
  TP4 must show a pulse of about the U5 clamp (135 us on board 1), NOT
  1000 us. An on-time over 200 us latches STROBE_CLAMP and ends live mode.
last     : LIVE 1 x 1000 us -- completed, IRQ0 seen
  ...
  pulse  1:   2.0xx A plateau   ...   on  134-136 us (67-68 samples)   ...
```

**Pass:** ADC0 on-time **≈ the U5 clamp** (135 µs on board 1, ± 2 µs sampling) and **TP4 on the
scope shows the same width, not 1 ms**; the plateau matches the 20 µs pulse's; no fault.

> ✅ **Board 1, 2026-10-15: PASS** at gate 24 % (`PROGRESS.md` §6).
> - Firmware, two runs: `0.687 / 0.689 A plateau`, `on 134 us (67 samples)`, `within limits`.
> - Scope (CSV): U5 Q high **134.98 µs**. TP4's current is **135.0 µs** wide at 0.70 A, with
>   nothing after it to the end of the window (+360 µs).
> - The plateau matches the 20 µs pulse fired just before it (0.678 A) within 2 %.

🔴 **If TP4 shows ~1 ms, or the firmware prints `*** LIVE MODE ENDED: CURRENT OUTSIDE THE PULSE ***`,
stop immediately: `off`, power down.** The hardware clamp is not working, and every later step
assumes it is. (The firmware's 200 µs limit is a backstop for exactly this; at ~2 A a 1 ms pulse is
~2 mC and harmless.)

**Record the truncated width. Then never do this again** outside this guarded mode: a live
clamp test anywhere but a measured 0.5–2.5 A level is refused (`REFUSED: clamptest needs a live
firing at THIS gate level that measured 0.5-2.5 A`).

---

## Exit criteria

- [x] **6a/6b firmware written** (2026-10-02) — pulse command, PIO burst engine loaded and
      DMA-fed, schedule computation, `BURST_CHARGE_MAX_MC` interlock, gate DAC; host-tested.
      **Bench verification is the rest of this list.**
- [x] **U5 clamp measured**, `STROBE_SW_MAX_US` confirmed or corrected against it, §15 table
      re-derived only if U5 comes in below 100 µs — **board 1, 2026-10-06: 135 µs**, the same at
      200 and 1000 µs commanded, 6 fires, on the LA at U5 Q (R61). Margin to `STROBE_SW_MAX_US`
      100: **35 µs** → 100 kept; §15 table unaffected. Constant update pending (PROGRESS §6
      2026-10-06). Other boards: re-measure — this RC varies ~10 % board to board (U9 on
      board 1: 122.68 µs).
- [x] Commanded widths reproduce at Q10's gate, with a ~12 V level and clean edges —
      **board 1, 2026-10-06 (scope, `strobe pulse 20`):** U5 Q (R61) high for **20.000 µs**;
      Q10's gate follows it with **≈ 75 ns** rise delay and **≈ 80 ns** fall delay (50 % points),
      **10–90 % rise ≈ 55 ns, fall ≈ 45 ns**, so the gate pulse is the commanded width **+ ≈ 7 ns**.
      Gate high **≈ 12 V** (scope 11.9 → 12.8 V across the pulse — an uncompensated-probe creep;
      the DC truth is U8's VDD, TP2 = 12.31 V on the DMM). Monotonic, no double edges. R61 itself
      rings ~1 V at ~100 MHz for ~40 ns at both edges — most likely the probe's ground lead and the
      soldered wire; it does not reach the gate.
- [x] TP3 = 3 × DAC, smooth DC, TP2 holds — **board 1:** 50 % → **4.936 V**, 100 % → **9.88 V**
      (3 × an effective 3.29 V reference, linear to full scale, no flattening); TP2 **12.31 V**
      throughout. ✅ **Loop stability PASS, board 1, 2026-10-08** (MSO54B, soldered leads,
      ground on R66; result paragraph below). **The check (kept for other boards):** TP3 at a
      static setpoint — the loop stability check. **Scope
      preferred** (owner asked 2026-10-07): it reads < 10 mV p-p directly (the LA's ~4.9 mV/LSB
      cannot) and it sees a > 5 MHz parasitic in the follower, which the LA's ~5 MHz analog
      bandwidth cannot. **Scope route** (written for the **TDS 1002**, the scope on hand
      2026-10-07: 60 MHz, 1 GS/s, 8-bit, 2500 points, 2 channels, FFT under MATH): dry mode,
      J3 disconnected. Probe switch on **10×** and CH1 → Probe **10×**; run **PROBE CHECK** on
      the PROBE COMP terminal first and trim for a flat square wave; then take the CH2 probe
      **off** PROBE COMP. 🔴 **Ground: short wires soldered to R66's GND pad** — R66 is the 2512
      sense resistor paralleled with R65 and farther from R61; use its pad **farther from Q10** (the
      pad toward Q10 is CurrentSense) — **not TP1**, and **not R65** (R65's GND pad is 0.68 mm
      from R61, U5 Q; corrected 2026-10-08). TP1 is **72 mm** from TP3 with the LM5157 boost (U1,
      L1, D2) between them, and that loop picked up ±70–85 mV of boost spikes on the first attempt
      (below). R66's GND pad has no other-net copper within 4.6 mm; it is 14.4 mm from TP3,
      13.2 mm from TP4 and 40 mm from D12, and it is the right reference for TP4 in 6c (the low
      side of the sense resistors). Leads: see "Leads to solder for 6c/6d" in 6c's board state.
      Solder the wire and attach the probe with the board **unpowered**; wrap the probe's ground
      lead back along the probe body so the loop is as small as possible; ground **never on TP5**
      (`Strobe_GND`) — the scope's ground is mains earth. Rail up. CH1 **AC-coupled, 20 mV/div**
      (the minimum with a 10× probe: ~0.8 mV per level), **BW limit on** (the readout shows
      `Bw`; 20 MHz, far above the LM358 loop's < ~1 MHz, and it trims switching edges); trigger
      **Auto**, source CH1. **First a control capture:** probe tip **on the ground wire too**, at
      gate 0, 2.5 ms/div and 25 µs/div — whatever shows there is pickup, not TP3. Then tip on TP3
      at `strobe gate 0` (the reference), **50**, **90** and **100**, using **the same timebases
      at every gate**: **2.5 ms/div in Peak Detect** (so a MHz signal cannot alias away), then
      **25 µs/div** and **100 ns/div in Sample**. Read **Pk-Pk, Min, Max**; ignore **Cyc RMS**
      (the TDS 1000 has no plain RMS, and `?` means it found no cycle). **FFT at 25 µs/div**
      (MATH → Operation FFT, Source CH1, Window **Hanning**): 10 MS/s → 0–5 MHz, ~5 kHz bins,
      which covers the loop. Not at 1 GS/s: that spans 0–500 MHz in ~0.5 MHz bins and puts the
      whole loop band in the first bin. One extra 100 ns/div capture at gate 90 with BW limit
      **off** closes the > 20 MHz follower-parasitic case. Photograph each screen. **Pass:** the
      control capture shows the pickup floor; at 50/90/100 the band between any spikes, and the
      Pk-Pk, match gate 0 within a few mV; no sine and no FFT line that appears or grows with the
      setpoint. An oscillation of this loop would not be subtle: it grows until slew rate or
      output swing limits it (an LM358 at 0.3 V/µs allows ~1 V p-p at 100 kHz), so a sustained
      sine of tens to hundreds of mV that is absent at gate 0 → stop and send the photos. (A
      higher-end scope works the same way at 10 mV/div.)

      **First attempt, board 1, 2026-10-07 (TDS 1002, ground on TP1, BW limit on, FFT at
      1 GS/s):** the same bursty spikes at **all four** gates — Pk-Pk at 2.5 ms/div **143 / 160 /
      155 / 155 mV** (gate 0 / 50 / 90 / 100), ±70–85 mV peaks; between spikes a band of
      ~8–10 mV p-p at every gate; at 100 ns/div 14–26 mV p-p. Nothing grows with the setpoint;
      no sine at any timebase. Gate 0 (PWM static low, follower idle) and gate 100 (PWM static
      high) look the same as 50 and 90, so the spikes are neither the loop nor the DAC PWM —
      they are boost pickup in the 72 mm ground loop, and they are why the readings jumped
      (Pk-Pk depends on whether a burst lands in the record). **Reading: no sustained
      oscillation, but < 10 mV is not certified** — redo with the R66 ground above. A beaded
      ~12 µs pattern in the band at 25 µs/div (clearest at gate 90, also faintly at 50 and 100)
      is most likely the ~1.08 MHz boost beating against the display's 1 µs columns; the gate-0
      reference was taken at 50 µs/div, so the redo compares like with like. The ground on TP1
      was my instruction — I did not check where TP1 is; logged in `PROGRESS.md` §6.

      ✅ **Redo, board 1, 2026-10-08 — PASS** (MSO54B, TPP1000 10× on the soldered TP3 lead,
      ground on the R66 lead, AC, 20 mV/div, **full 500 MHz**, trigger CH1 rising 3.2 mV Auto;
      mean over 140–2815 acquisitions each; 14 photos in the owner's Downloads
      `Photos-1-001 (6)`):

      | gate | AC RMS, 200 µs/div (2 ms) | AC RMS, 2 µs/div | Pk-Pk, 200 µs/div |
      |---|---|---|---|
      | 0 | **3.80 mV** | 3.74 mV | 194 mV |
      | 50 | **3.60 mV** | 3.78 mV | 108 mV |
      | 90 | **3.72 mV** | 3.36 mV | 201 mV |
      | 100 | **3.82 mV** | 3.66 mV | 117 mV |

      - **The RMS is flat with the setpoint.** Even allowing ±0.3 mV of scatter per reading, a
        setpoint-dependent component is **< 2.5 mV rms (≈ 7 mV p-p as a sine)** anywhere in
        ~500 Hz–500 MHz, and none is visible. An oscillation of this loop would be ~0.1–1 V p-p
        (slew- or swing-limited) and absent at gate 0.
      - **Pk-Pk is all pickup.** It does not trend with the setpoint (gate 0 is among the highest),
        and the `Clipping` flag on every capture is the occasional spike past ±100 mV.
      - **What the noise is:** at 2 µs/div, spikes on a regular **~1.0 µs spacing**, the LM5157
        boost's ~1.05 MHz switching. At 10 ns/div each spike is a damped **~450 MHz ring**, the
        probe ground lead's resonance with the probe's 3.9 pF, excited by switching edges and
        visible because the scope ran at full bandwidth. Same at every gate.
      - **FFTs** (gate 0 and 90): taken at 2 µs/div (0–3.1 GHz, 50 kHz bins), so the loop band is
        in the leftmost pixels; it looks the same in both. The gate-90 FFT alone has a narrow
        line at **~850 MHz**: the cellular uplink band. It is most likely the phone taking the
        photos — beyond the scope's bandwidth, beyond anything U6/U7 can oscillate at, and Q9
        carries no current with J3 open.
      - **No control capture** (tip on the ground lead) was taken; gate 0 served as the
        reference, which is what the verdict rests on.

      The DAC ripple itself is
      µV after the two RC poles. What this checks is that the U6A + U7 loop is **stable** driving
      Q9's ~1.7 nF gate through R63 47 Ω. The owner's DMM showed TP3 steady to ±1 mV at the
      tested setpoints (2026-10-06). That is consistent with a stable loop, but it is not proof:
      a DMM in DC volts averages over ~100 ms, so a kHz–MHz oscillation centred on the setpoint
      reads as a steady number. **Logic-analyser route (accepted 2026-10-06; the fallback):**
      analog channel on TP3,
      ground on the R66 GND pad wire (not TP1 — see above), analog-only captures at gate **0** (reference: loop idle), **50** and **90**
      (not 100: 9.88 V is at the edge of the LA's ±10 V range). Take 50 MS/s × 20 ms and
      ~1–2 MS/s × 1 s at each. Pass: Vpp/RMS within a few mV of the gate-0 reference, and no
      spectral line above it (12-bit over ±10 V is ~4.9 mV/LSB, so it is the comparison and the
      spectrum that decide, not the raw Vpp). It covers the LM358-loop mode (< ~1 MHz, inside
      the ~5 MHz analog bandwidth) but not a > 5 MHz parasitic, which 6c's first pulse covers on
      TP3/TP4. **Never put the LA on TP2 (12.31 V) or Q10's gate (up to 12.6 V).**
- [x] PIO burst patterns verified on the LA, 1 µs granularity, IRQ on completion; PIO
      overhead constants confirmed or corrected — **board 1, 2026-10-06:** 5 single pulses and 4
      bursts all `completed, IRQ0 seen`; the owner reports the LA matched every width and period,
      so **no overhead correction** (2 / 8 µs kept). The LA files were not archived.
- [x] Energy interlock sheds pulses at 10 m/s — ✅ host-tested; `strobe sched 10 fire` →
      **6 × 100 µs at 4267 µs**, `SHED 10 -> 6` (board 1, 2026-10-06)
- [x] **A7 resolved** — ✅ in firmware; TP3 held at gate 50 % through `panel rdy 100 / 0 / auto`
      (board 1, 2026-10-06, owner-reported)
- [x] **6c firmware change** — pulses with a setpoint, under guards; watchdog armed; ADC0 per
      firing — **written 2026-10-07** (LIVE mode: `strobe live on confirm`, staircase, ceiling,
      overcurrent and stuck-on faults, pacing, `strobe cal`, `strobe wave`; 78/78 host tests).
      **Bench verification is the items below.** **2026-10-12:** the first live pulse found the
      stale-baseline readback bug; fix image `Oct 12 2026 14:43:50` (102/102), six review rounds and an ADC-rate bench fix,
      flashed on board 1 2026-10-12.
- [x] First live pulses: gate 0 → no current; 3 % staircase with ADC0 and TP4 agreeing (6c Steps 1–3)
      — **board 1, 2026-10-16** (readback-fix image). No current from 0 to 18 %. 0.11 A at 21 %,
      0.70 A at 24 %, 1.685 A at 27 %, 2.915 A at 30 %. ADC0 against the Saleae: within 0.5 %
      from 0.7 A up, and −7 mA at 0.1 A. No overshoot (`PROGRESS.md` §6).
- [x] **6d: U5 clamps with current** — `strobe clamptest 1000` at ~2 A ends at the clamp on TP4 —
      **board 1, 2026-10-15, at 24 % (0.70 A):** U5 Q 134.98 µs, TP4 135.0 µs, ADC0 134 µs; no
      current after it; no fault (`PROGRESS.md` §6).
- [x] Strobe current LUT built (`strobe cal 9` SOLVED, confirmation within 5 %), ADC0 agrees with TP4
      — **board 1, 2026-10-16:** four runs solved level 439 (42.87 %; once 438), and the
      confirmations read 8.973–9.023 A. TP3 4.233 V on the DMM, under the design's 4.5–6 V
      (a finding). The Saleae read 8.98 A, −0.4 % against ADC0. RAM only: re-run after a reset
      (`PROGRESS.md` §6). **Re-run 2026-11-10:** level 439 again, mean 9.013 A; session cap
      463, and a raise past it refused.
- [x] VIR and Q9's headroom measured at 9 A (6c Step 4b) — **board 1, 2026-10-16:** C ≈ 680 µF,
      a ~0.15 V step at the edge, and ~12.4 V across Q9 at the start of a 9 A pulse; 100 µs
      pulses held a flat 9.06 A. The boost goes into hiccup for ~125 ms after each shot
      (`PROGRESS.md` §6, `NEXT_BOARD_REV.md` CR-25).
- [x] Bursts at 9 A: plateau first → last recorded; no fault (6c Step 5) — **board 1,
      2026-10-16:** every burst `within limits`; first → last +0.1 / +0.1 / −0.3 / −0.4 %; VIR
      sags 0 / 0 / 7.4 / 8.8 V; ~3.5 V left across Q9. ADC0 and TP4 (Saleae) agree
      within ~1 % on the first and last pulse (`PROGRESS.md` §6).
- [x] TP3 steady with no ringing during bursts (6c Step 5). **Board 1, 2026-10-16, on the gate
      node (Saleae): PASS.** Between pulses it stays within ±1 mV through the 20/50/100 µs
      bursts; the dips of 3.6–8.8 mV recover in ~100 µs; no ringing (`PROGRESS.md` §6).
      **On board 1 (1 µF rework), use
      the gate node,** per the probe table: it sets the current. TP3's stability with the hold
      capacitor passed on 2026-10-15. **Baseline at gate 0
      (board 1, 2026-10-06):** Q10's edges couple into TP3 — ±0.3–0.4 V for ~150 ns at each
      edge, and a **−0.3 V step after turn-off that recovers in ≈ 5 µs**. Most likely path: Q10's
      Cgd → the shared Q9-source / Q10-drain node → Q9's large Cgs → TP3, with U7 (an unbiased
      push-pull follower) sitting in its crossover dead-band at 0 V, inside a slow LM358 loop. At
      a setpoint U7 conducts and should hold TP3 much more stiffly. **Compare against this in 6c,
      on TP3 and TP4.** **6c, board 1, gate 3 (2026-10-12):** the post-pulse kick is
      **+0.1–0.2 V**, with the same ≈ 5 µs recovery. The conducting NPN stops downward kicks only
      (`PROGRESS.md` §6).
- [x] Q9 and HS1 thermals sane, heatsink demonstrably coupling — **closed by the owner,
      2026-10-16:** thermals sane; coupling cannot be shown with these loads (`PROGRESS.md` §8).
      **Board 1, 2026-10-16:** no
      change on the FLIR after any burst, up to 5.4 mC. Coupling cannot be shown with these
      loads: a 5.4 mC burst puts only ~45 mJ into Q9. The owner decides whether "sane" closes
      this.
- [x] `PULSE_LIMIT_DISABLE` still 0, still with no CLI path — **2026-10-16:** GPIO27 is written
      only in `safe_state.c` (low); `gpio` refuses it (`cli.c`). Every live firing checks it
      is low before firing (`strobe.c`), so each burst above confirms it.

---

## ⚠ Two constraints Phase 3 established that bite here

### 1. Entering BURST destroys the detect and mic history

`adc_engine_set_mode()` restarts the ring, so the moment BURST is selected every ch5 and
ch7 sample already captured becomes unreadable — the stride changes and the de-interleave
no longer maps. BURST is `{0}` only.

So the firing path must be ordered:

```
comparator edge -> ADC refinement (ch5) + mic analysis (ch7) -> THEN adcmode burst
```

The Phase 4 design already runs the refinement inside the camera-handshake wait, which is
before the strobe, so the natural sequence is right. **The hazard is that nothing enforces
it and the failure is silent** — `adc_ring_view()` just returns false, the pass is flagged
`DQ_NO_ADC`, and the ADC column quietly disappears from the results. Full detail in
`ARCHITECTURE.md` **A9**.

**6c's live mode (2026-10-07)** selects BURST around every live firing (160 µs before the edge
to 200 µs after), freezes the ring, copies ch0 and returns to IDLE. Since the 2026-10-12 fix it
first waits until the ring has actually written 100 ADC0 samples, and copies only what the
DMA wrote (`ARCHITECTURE.md` A9). It is a bench path, not
the firing sequencer: arming it **requires the detector disarmed**, so there is no detect or
mic history to lose. Phase 7 wires the strobe into `shot.c`'s `SHOT_FIRING`, which is still
the only place the production path may select BURST.

### 2. Launching core 1 changes what `cfg_save()` has to do

`pico_multicore` is deliberately not linked today, so `flash_safe_execute()` takes its
single-core path. **The moment Phase 6 launches core 1, `flash_safe_execute_core_init()`
must be called on it.** Without that, core 1 executes XIP during a flash erase, which is a
hard fault rather than a corrupted write.

Also note `cfg_save()` refuses while the beam is on, the detector is armed, or the state is
not STANDBY/BENCH_RUNNING — a 4 KB erase blinds the `V5_MIN_SUSTAINED` monitor for tens of
milliseconds. **Consequence: calibration cannot be persisted between shots**, only at the
end of a session. That is the right trade, but plan the session around it.
