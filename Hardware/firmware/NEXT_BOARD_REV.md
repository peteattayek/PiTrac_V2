# Next Board Revision — Change List

**Status: open, accumulating.** Nothing here is committed to a layout yet.

This is the running list of hardware changes for the next spin of *The one board to rule
them all*, written as bring-up finds them. Every entry states **why** (with the measurement
or the mechanism, not just the request), **what to change**, **how to verify it worked**, and
**what firmware has to change with it** — because several of these break firmware silently if
the code is not updated in the same commit.

Cross-references to `Q<n>` are open questions in `PROGRESS.md` §3. `A<n>` are findings in
`ARCHITECTURE.md`.

---

## Summary

| # | Change | Priority | Effort | If skipped |
|---|---|---|---|---|
| **CR-01** | Ready LED and strobe gate DAC share PWM slice 6A | 🟢 Low — **fixed in firmware 2026-10-02** | 1 trace | Only cost now: no PWM dimming on the ready LED (SIO on/off) |
| **CR-02** | Virtual ground tracks the +5 V rail → false triggers | 🔴 **High — MEASURED ×7.43** | 1 part *or* 1 stage | ✅ **Confirmed on board 3 2026-08-31, at the predicted magnitude.** A 39 mV rail step reads as a ball at a 300 mV threshold; a rail sag *blinds* the detector. `PROGRESS.md` Q8, `BENCH_P3_DETECT.md` §3.6b |
| **CR-03** | R46/R47 100K → 10K | 🟡 Med | 2 parts | ADC read path stays ~5 % low, needs a firmware fudge factor. Q9 |
| **CR-04** | 10 kΩ pull-up on J8.37 | 🟡 Med | 1 part | Reset presents an ambiguous level to the Pi. Q10 |
| **CR-05** | Panel ring LED on always-on power | 🟡 Med | Rework J7 feed | No fault indication whenever the rail is down |
| **CR-06** | Larger terminals for +5 V power input and strobe output | 🟡 Med | 2 parts + footprints | Cannot land the intended power and strobe wiring |
| **CR-07** | 12 V shunt regulator burns ~40 mA at idle | 🟢 Low | Redesign | ~31 % of idle power, forever |
| **CR-08** | No PGOOD or VIR sense | 🟢 Low | Needs a free ADC | Boost readiness stays open-loop timed |
| **CR-09** | Mira220 1.8 V I/O translation | 🔴 **High — confirmed 2026-11-11: the camera does not level-shift (1.8 V trigger in, 1.8 V strobe out). Owner: fix on the next revision** | High | Both directions fail; 220 Ω fixes neither. Until then, an external TXS0108E module on every camera (`BRINGUP_NEW_BOARD.md` Step 13.4) |
| **CR-11** | Net `Strobe_GND` is not ground — rename it | 🟢 Low | Rename | A name that invites clipping a scope ground to Q11's drain |
| **CR-13** | U15 comparator has no hysteresis → chatters on every slow edge | 🔴 High (respin) | 1 resistor | One ball gives several edge pairs; the comparator transit becomes a lower bound and the ADC path has to carry those passes (firmware coalesces and flags them) |
| **CR-14** | U15's input common-mode ceiling (~3.5 V) is below what U12B drives (~5.2 V) | 🟡 Med | Supply/clamp change *or* part swap | Large returns can push the LM393 outside its valid input range, where some parts invert; ADC saturation is the early warning |
| **CR-16** | **Analog chain runs 0-5.2 V into a 3.3 V ADC** *(2026-12-24: evaluate dedicated switched `3.3 V` LDO `+3.3VA_SW` now that `U15` is retired & `CR-15`/`CR-19` are in)* | 🔴 High | Dedicated `3.3 V` LDO + `1.65 V` Vref *or* ADC dividers | **36 % of every signal is invisible to firmware**, and clipping corrupts the ADC reference (`~53 mV` droop on `ADC_AVDD`) |
| **CR-17** | No test point on the comparator input node | 🟡 Med | 1 pad | The detection decision node cannot be probed; TP8 gives the threshold but not the signal |
| **CR-18** | Mic high-pass corner may be too high at 2.41 kHz | 🟢 **Closed — keep stock `C84 = 2.2 nF` (`2.41 kHz`) & `U17` gain (2026-12-21 A/B)** | 0 parts (no change) | Historical 2026-08-31 clap showed 45 % energy `< 2.41 kHz`, but **2026-12-21 Board 1 (`4.4 nF`) vs Board 5 (`2.2 nF`) A/B** proved real putts & soft chips are `< 0.65 ms` HF clicks (`~0 dB` net SNR gain from lowering `C84`). Missed slow-putt/soft-chip `onset_valid` is purely FW (`1.83+` backlog). |
| **CR-15** | LED→PD crosstalk saturates the TIA | 🟡 **Mitigated** | Baffle (mech) | ✅ **Fixed on the bench 2026-08-19** — linear to 25 % duty with good baffles and hands clear. Board fix still wanted; the workaround relies on operator discipline |
| **CR-12** | Beam LED thermal path caps sustained duty at ~20 % | 🔴 High | **Vias + bigger sink** (fanless target) | Beam runs at 2/3 optical power while armed → worse Phase 3 SNR |
| **CR-19** | TIA feedback: 120 kΩ resistor and 1.5 pF capacitor | Requested 2026-09-30 | Feedback component values / BOM | Requested TIA feedback values are not incorporated |
| **CR-20** | Reduce the on-board green LED brightness | Requested 2026-09-30 | LED current-setting component | Green indicator remains too bright |
| **CR-21** | Test points on the strobe drive chain (U5 Q, Q10 gate), and a GND test point by TP3/TP4 | 🟡 Med — **a probe sparked at R61, 2026-10-05**; the only GND TP is 72 mm from TP3 (2026-10-07) | 3–4 test points | The clamped pulse can only be probed at R61, 0.58–1.15 mm from +12 V and GND pads; a TP1 ground picks up ±80 mV of boost |
| **CR-22** | Thermal relief on pads in copper pours | 🟡 Med — **both J3 joints were cold on board 1, 2026-10-13** | Zone settings + a DRC pass | Hand-soldered joints on pours stay suspect; on J3 the strobe ran open-circuit for a bench day |
| **CR-23** | Q9's gate floats up for microseconds at each turn-on (the gate drive pulls down only after a dead-band delay), so every pulse overshoots | 🔴 **High — measured 2026-10-13: 3.3 A peak on a 0.72 A setting** | Rework: 1 µF at Q9's gate. Next board: + R_iso, − U7 (net cheaper) | The first ~10 µs of every strobe pulse is wrong (overshoot, then sag); at 9 A the overshoot could reach tens of amps |
| **CR-24** | Test-point plan for the next board (consolidates CR-17, CR-21, CR-23's test points) | 🟡 Med — every bench phase has probed component pads; a probe sparked at R61 (board 2); TP2/TP3 sit 1.9/0.6 mm from 36 V/12 V copper | Layout only (test points cost no parts) | Soldered leads and pad-probing on every new board; the same spark and pickup risks |
| **CR-25** | The VIR boost (LM5157) goes into hiccup on 9 A pulses of 50 µs and longer, and VIR stays down ~125 ms | 🟡 Med — **measured on board 1, 2026-10-16** | A MODE resistor and/or C6, after a +5 V budget decision | No boost help in slow-ball bursts; each such shot leaves VIR ~2 V low for ~125 ms |
| **CR-27** | J8.17 (the Pi's second 3V3 pin) has no copper | 🟢 Low — **found on board 1, 2026-10-30** | 1 trace | Nothing with a Pi seated; J8.17 is not a bench 3.3 V point |
| **CR-26** | A seated, board-powered Pi cannot recover an RP2354 whose firmware no longer talks on the link | 🟢 Low — **firmware covers the normal case** (updates from the Pi with rollback, 2026-10-20) | Hold the latch through a reset, plus RUN and BOOTSEL to Pi GPIOs | An image that passes its trial but breaks the link needs a USB cable |
| **CR-28** | A temperature sensor at the beam LED (D11) | 🟡 Med — requested 2026-11-11 (owner) | 1 I2C sensor + 2 pull-ups on spare GPIOs | The beam's thermal margin is visible only to a FLIR at bring-up; in the field a blocked vent or a hot enclosure goes unseen, and so does the LED-temperature part of detection drift |
| **CR-29** | The board measures itself: a guided calibration without a scope, LA, DMM or FLIR | 🟡 Med — requested 2026-11-12 (owner) | An I2C ADC (two for every signal), a reference, 2 timing pins and CR-28's sensor, all on spare GPIOs | Every board needs a scope, LA, DMM and FLIR, and an operator who knows the board. This revision's five boards are brought up by hand |
| **CR-30** | Fixed `30 %` beam modulation with `0.5–3.0 A` programmable constant-current LED drive (deletes `R73/R74` ballast) | 🟢 **Superseded by `CR-34` (owner, 2026-12-12)** — kept for reference | `Vin ≤ 4.5 V` CC buck, `4.2 V` buck + strobe-style `Q_reg`/`C_hold` sink, or direct `+5 V` strobe-style sink; retune `U9` clamp | Replaced as preferred path by `CR-34` (`~2.0–2.4 A` separated ballast + `5–42 %` variable duty cycle, zero CC-stage BOM) |
| **CR-31** | Optional gated boxcar (`SW_GATE` + `C_hold`) synchronous demodulator + Rev 2 detect-chain architecture notes | 🟢 Low (optional — shines if duty drops to `10–15 %` × `5 A` outdoors) — logged 2026-12-08 (owner) | 1 analog switch + `R_int`/`C_hold` + buffer + 1 PIO GPIO | Existing 50/50 `U13` chopper integrates noise during LED-off dead time (`+2.2 dB` left on table at `30 %`; `+5.2–7.0 dB` if running narrow `10–15 %` high-peak pulses) |
| **CR-32** | DC servo ambient-IR sense tap, outdoor sunlight sink headroom, and `850 nm` bandpass filter (pairs with `CR-30`/`CR-34`) | 🟡 Med — requested 2026-12-09 (owner) | 1 ADC tap (`CR-29`) + `850 nm` filter + lower `R78` or transistor sink | No direct `D12` ambient-IR sensor to scale beam duty/power; stock `R78 = 100 kΩ` servo rails at `25 µA` (`U11A` blinds in bright sunlight) |
| **CR-33** | Switched continuous 850 nm IR ready-ball flood LED (ON only in `WAITING_FOR_BALL`, forced OFF when armed/firing) | 🟡 Med — requested 2026-12-11 (owner) | 1 IR LED + logic-level MOSFET + ballast or CC driver on 1 spare GPIO | Dark-garage `P6` Ready-for-Hit and live WebUI aiming preview have to rely on pulsed `shot probe` flashes (no smooth 15–30 fps dark live preview) or an external clip-on IR lamp |
| **CR-34** | **Preferred Rev 2 Beam & Optical Layout:** `~2.0–2.4 A` separated ballast + `5–42 %` variable duty cycle (`U9` clamp `~4.2–4.4 µs`), `5 %` standby wake + `1 hr` auto-off, `0°`-yaw cameras with `~24°–28°` uprange light sheet, and **delete `U16` mic subsystem** | ⭐ **Preferred (owner, 2026-12-12)** — supersedes `CR-30` | Change `R73/R74` (`~0.78–0.94 Ω` off `D11` island) + `U9` RC + `CR-12` vias + local MLCCs + angled light-sheet mount; **remove `U16` mic circuit** | Eliminates CC-driver & mic BOM/board area, cools `D11` with higher photon efficiency & `-35 %` `+5 V` ripple, enables `5 %` RG0 eye-safe standby wake in total darkness, and gives constant-depth `0°`-yaw stereo imaging across `~500 mm` with clubhead separated uprange |
| **CR-35** | **Fast `C81` HPF reset & strobe-blanking clamp on unused `U14.S2`** (cuts post-strobe / practice-swing / wake re-arm from `~2.5 s` to `< 0.4 s`) | ⭐ **Preferred (owner, 2026-12-12)** — pairs with `CR-34` & `CR-36` | **1 resistor (`1 kΩ` `0603` from `U14.S2` → `V_ped` per `CR-36`, or `GND` on Rev 1 rework)** — zero new ICs, zero new GPIOs! | `C81/R96` (`330 nF × 2 MΩ`, `τ = 0.66 s`, or `1 µF × 2 MΩ = 2.0 s`) forces a `2–6 s` settle after `beam on` or any `9 A` strobe burst (incl. practice swings); wiring `U14`'s unused `S2` throw through `1 kΩ` to `V_ped` gives `τ = 0.33–1.0 ms` (`2,000×` faster) reset/clamp using existing `GPIO33` (see `CR-36` if omitting `U14` altogether) |
| **CR-36** | **Positive `~0.35–0.50 V` DC pedestal on `U12B` (`R96`, `R100`/`R98`) & `U14` (`HPF_HOLD`) disposition** | 🔴 **High — measured in Batches 2–5 on Board 5 (2026-12-14)** — pairs with `CR-35` | Low-Z `~0.35–0.50 V` `V_ped` buffer + re-tie `R96`/`R100` (`R98`, `CR-35` `1 kΩ`); optional `C81 → 1 µF` or omit `U14` | `R96`/`R100` to `GND` parks `U12B` at `+13.75 mV` (`8–9` codes, `< 1 mV` downward margin); a clearing address reflection drives `U12B` `~400–600` codes below `0 V`, clamping `ADC5` for `~0.7–1.5 s` and shrinking `L_eff_X` from `40.15 mm` to `23–31 mm` (`Partial r = +0.916, p = 5.9e-9`, `N = 27`). Armed-wide `HPF_HOLD` is unsuitable; `HPF_TRACK` (`τ = 0.66 s` or `2.0 s`) covers down to `0.5 m/s` putts cleanly, so `U14` is needed only for `CR-35` fast reset (or optional pulse-gated `< 1–2 m/s` `HOLD`) and can otherwise be omitted |
| **CR-37** | **Investigate ribbon cable with alternating contacts between RP2354 PCB and strobe PCB** | 🟡 **Open investigation — requested 2026-12-18 (owner)** — relates to `CR-06`, `CR-11`, `CR-23` | Evaluate keyed IDC/FFC connector + alternating `VIR`/`Strobe_RET` pinout | Discrete strobe wires need bulky terminals (`CR-06`) and careful manual twisting (`CR-23` item 6) to keep `9 A` fast-edge loop inductance low inside a compact enclosure |
| **CR-38** | **Move `D11` and `D12` closer together: 40 → 30 mm** (smallest light-sheet trigger, for enclosure rev C) | 🟡 Med — requested 2026-12-23 (owner) | Layout only: move `D12` and its TIA 10 mm toward `D11`, clear a strip for the light baffle, turn `D12` 90° | Enclosure rev C still works at 40 mm, but its thinnest wall between two front openings stays at 5 mm instead of 10.5 mm |
| **CR-39** | **Wide-input `9–24 V → 5.2 V` onboard buck + USB-C PD `20 V` sink** — with **Option A** (`LM5157` `36 V` boost from switched `V_BUS`) vs **Option B** (boost-free `20 V` direct `3`-LED strobe strings) | 🟡 Med — requested 2026-12-24 (owner) | `9–24 V` USB-C PD sink (`≥ 2.0 A` @ `20 V`, works w/ `45 W` Pi 5 brick) + optional DC/XT30 + `5.2 V` sync buck + `3.3 V` standby buck; optionally delete `LM5157` (`Option B`) | Unit stays tied to an external `5.2 V` Meanwell + heavy `14 AWG` cable indoors, needs an external `PD + 5.2 V buck` box for outdoor batteries, and keeps `CR-25`'s `0.33 V` boost droop on the Pi 5 `+5 V` rail |
| **CR-40** | **Optional Pi 5 `SPI0` breakout header for a sunlight-readable onboard display** (E-Paper or Sharp Memory LCD) | 🟢 Low / Optional — requested 2026-12-24 (owner) | 1 keyed 10–12 pin header (`~$0.30`, `DNP`-able) + `33–100 Ω` series resistors; uses already-free `J8` `SPI0` + unused Pi GPIOs | Both Pi 5 `CAM/DISP` ports are occupied by the two Mira220 cameras, and `J8` is blocked by the seated board — without a routed `SPI0` header, adding an optional outdoor screen requires flying leads or micro-HDMI |

*CR-10 was never assigned.*

---

## CR-01 — 🟢 Ready LED and strobe gate DAC are the same PWM channel — optional since the firmware fix

> **Status 2026-10-02: resolved in firmware.** `panel.c` drives GPIO12 as SIO on/off and
> `strobe.c` owns slice 6, refusing to raise the gate if GPIO12 is ever found on PWM again
> (6b bench proof pending). The board change below is now **optional** — it only buys back
> ready-LED dimming. The analysis is the original finding, kept as written.

### Why

`GPIO12` (READY_LED) and `GPIO28` (GATE_PWM) both map to **slice 6, channel A** on RP2350B.
Same channel means a single compare register: the PWM block produces one output and the GPIO
mux routes it to both pins. They emit the **identical waveform** — frequency *and* duty.

`panel.c` configures 6A today. Phase 6b needs it for the 9 A strobe current setpoint.
Whichever is configured second silently takes over both, so the LED brightness becomes the
current setpoint or vice versa — presenting as an analog fault in the gate chain, which is
where you would waste the afternoon looking. Full detail in `ARCHITECTURE.md` A7.

**Root cause is a pin-numbering coincidence, not a design error.** With
`slice = (gpio>>1)&7` and `channel = gpio&1`, any two GPIOs **exactly 16 apart** land on the
same slice *and* channel. 12 and 28 are 16 apart. So are the other two colliding pairs.

### The change

**Move READY_LED from GPIO12 to GPIO13.** One trace. GPIO13 is unconnected today
(netlist: `unconnected-(U3-GPIO13-Pad12)`) and maps to **slice 6, channel B**.

That is the *good* kind of sharing: channels A and B of one slice share `TOP` and `DIV` —
hence a common frequency — but each has **its own compare register**, so duty cycles are
independent. The gate DAC dictates the frequency; the ready LED simply runs at whatever that
is, which it does not care about.

GPIO29 is the only other free pin and lands on the same 6B, so it is an equivalent
alternative if routing prefers it.

> **Check Q5's switching behaviour at the DAC's frequency.** The ready LED sink will now run
> at the gate DAC's PWM rate rather than ~1 kHz. A MOSFET is untroubled; a BJT's storage time
> could distort duty at low brightness. Confirm the part before committing.

### Do you actually need this?

**No — firmware resolves it with no board change at all**, by driving the ready LED as
plain on/off SIO and giving up PWM dimming on it. ✅ **That fix landed 2026-10-02**
(`panel.c`, `strobe.c`; `ARCHITECTURE.md` A7), bench check pending in 6b.

Make this change only if **PWM brightness control on the ready indicator is wanted.** It was
listed high priority because the *conflict* was high priority, not because the trace move is.

### Firmware impact

- `panel.c`: `PIN_READY_LED` → 13, and LED duty must be computed against the **shared** `TOP`
  that the gate DAC sets, not `PANEL_PWM_WRAP`.
- Slice 6's `wrap`/`clkdiv` become owned by the strobe code. `panel.c` must not reconfigure
  them.
- If the change is *not* made, `panel.c` must stop calling `gpio_set_function(PIN_READY_LED,
  GPIO_FUNC_PWM)` before Phase 6b. ✅ Done 2026-10-02.

### Verify

Scope GPIO13 and GPIO28 together with both active. Independent duty at a common frequency.

---

## CR-02 — 🔴 Virtual ground tracks the rail, so a rail step reads as a ball

### Why

`R75`/`R76` = 10K/10K buffered by U11C makes **+2V5 literally +5VA ÷ 2** — there is no 2.5 V
regulator. Measured **2.59 V** on the 5.2 V rail (`PROGRESS.md` §6, TP6/7/9/10 all agree).

So the entire detector chain's reference **moves with the rail**. A step ΔV on +5 V shifts
virtual ground by ΔV/2. While the baseline HPF is in **HOLD** — which is exactly when the
system is armed — that shift is not removed, passes through C81, and hits the comparator
amplified **×14.5**:

```
100 mV rail step  →  50 mV at virtual ground  →  725 mV at ADC5
```

against a threshold of typically 0.1–0.5 V. **That is a false trigger from a power event.**
And from Phase 6 the rail is *expected* to move: the strobe bursts sag it deliberately, which
is why the supply monitor carries a 500 ms debounce. This is `PROGRESS.md` **Q8**.

In TRACK mode the 0.66 s HPF removes it. In HOLD it does not. Armed means HOLD.

### Option A — unity differential amplifier (as requested)

Insert a **gain-1 difference amplifier taking TP9 − TP6, ahead of the HPF**:

```
TP9 ──┐
      ├── diff amp, gain 1 ── C81 / gated HPF ── U12B ×14.5 ── ADC5
TP6 ──┘   (subtracts the virtual ground)
```

Both inputs shift together on a rail step, so the difference rejects it. The ball signal,
which rides *on top of* virtual ground, passes through referenced to 0.

**Matching is what sets the rejection.** For a 4-resistor diff amp at gain 1, worst-case
CMRR ≈ 1/(2·tolerance):

| Resistors | CMRR | 100 mV CM → at ADC5 |
|---|---|---|
| 1 % | ~34 dB | ~29 mV |
| 0.1 % | ~54 dB | ~2.9 mV |
| Monolithic (AD8276 / INA-class) | ~86 dB | ~0.1 mV |

**Use a monolithic difference amplifier**, not discrete resistors — laser-trimmed matching,
one BOM line instead of five, and no risk of someone substituting a 1 % part later.

⚠ **Two details that will bite:**
1. The output is now **ground-referenced**, so a single-supply stage **clips any negative
   excursion**. Reference the diff amp output to a small positive offset (~0.3 V) rather than
   0 V, or confirm the signal is strictly unipolar in both directions.
2. The HPF's HOLD reference must move from +2V5 to whatever the new reference is. Do not
   leave it hanging off the old tracking node.

### Option B — regulate +2V5 instead ⭐ recommended

**Replace the R75/R76 divider with a real 2.5 V reference feeding U11C.** Keep U11C as the
buffer; it already sources and sinks the chain's bias current.

This kills the mechanism at source rather than cancelling it downstream:

| | Option A (diff amp) | Option B (reference) |
|---|---|---|
| Parts added | 1 diff amp (+ offset network) | 1 voltage reference |
| Removes the mechanism? | No — cancels it, limited by CMRR | **Yes — the reference stops moving** |
| New stage of noise/offset | Yes | No |
| Clipping/reference rework | Yes, see above | None — chain still centred |
| Residual on a 200 mV step | ~0.1–29 mV depending on matching | Op-amp PSRR only, ≲3 mV |

The chain re-centres from 2.59 V to 2.50 V, a 90 mV shift that the HPF removes as DC and that
costs negligible headroom on a 5.2 V rail.

**Recommendation: Option B**, unless there is a reason to keep the reference ratiometric.
It is fewer parts, no matching requirement, no clipping rework, and it makes every "2.50 V"
in the original .md correct after all.

### Firmware impact

Either option: the Q8 mitigation notes in `BENCH_P3_DETECT.md` can be dropped, and the armed
window no longer needs to be kept short for rail-stability reasons.

### Verify

While armed and holding, scope +5 V and ADC5 together and step the rail 200 mV. **Pass: no
visible step at ADC5.** This is the Phase 3 test Q8 already calls for — it becomes the
acceptance test for this change.

---

## CR-03 — 🟡 R46/R47 100K → 10K

### Why

The +5V_IN read path is **~5.9 % low**, localised on the bench (`PROGRESS.md` Q9):

| Measured | |
|---|---|
| J1 | 5.200 V |
| R46/R47 junction | 2.578 V (−0.85 %, fine for two 1 % parts) |
| ADC reports | 2.447 V (**−5.1 %** — the error is inside the ADC) |

Leakage was ruled out (the junction would have been dragged down; it was not) and a reference
error was ruled out by arithmetic. Residual cause is **ADC gain error plus incomplete
sample-and-hold settling through the 50 kΩ source**. The RP2350 wants **≤10 kΩ**.

This nearly broke Phase 1: uncalibrated, a good bench supply read as 4.89 V — below
`V5_MIN_FOR_LATCH` — so the firmware refused to latch and reported `USB_POWER_ONLY`.

### The change

**R46 = R47 = 10K.** Still ÷2, so the divider ratio is unchanged. Thevenin source impedance
drops 50 kΩ → **5 kΩ**, inside the ADC's requirement.

Cost: **260 µA** extra quiescent draw (5.2 V / 20 kΩ). Against a 32 mA standby budget that is
0.8 % — irrelevant.

### ⚠ Firmware impact — do not miss this

`ADC5V_SCALE_DEFAULT` is currently **1.063**, which exists *only* to compensate the error this
change removes. **Leave it at 1.063 and every reading is ~6 % HIGH**, which is worse than the
original bug: the board would happily latch on USB power.

**Same commit as the board change:**
1. Re-derive the scale on the new hardware (expect ≈ **1.00**, i.e. just the divider's −0.85 %).
2. Update the compile-time default in `board.h`.
3. Re-run `adc5vcal` and record in `PROGRESS.md` §6.
4. Re-verify Phase 1 test 1 (refuses to latch on USB) and test 5 (`SUPPLY_LOST`).

### Verify

DMM at J1 vs `adc5v`. Agreement within ~1 % with the scale at 1.000.

---

## CR-04 — 🟡 10 kΩ pull-up on J8.37

### Why

RP2350 pads reset with the **internal pull-down enabled** (`PADS_BANK0_GPIO43_RESET = 0x116`
→ PDE=1). GPIO43 is RPI5_SHUTDOWN and is **active-low**, so the reset default *is* the
asserted level, held from the reset edge until `safe_state_init()` runs.

Measured with a 20 kΩ emulated pull-up: 2.07 V against a 3.246 V rail → the pad's pull-down
is **~34 kΩ**, and a real Pi's ~50 kΩ pull-up would see **1.34 V** — below RP1's VIH.

### The change

**10 kΩ from J8.37 to the always-on +3V3.** With the measured 35.2 kΩ:

| | Level at J8.37 | Threshold | Margin |
|---|---|---|---|
| Through reset | 2.67 V | VIH 2.31 V | +0.36 V ✅ |
| Firmware asserting | 0.35 V | VIL 0.99 V | −0.63 V ✅ |

6.8 kΩ balances the margins (+0.51 / −0.52) if preferred. **Must go to +3V3, not the switched
+5 V** — the entire point is holding the line while the MCU is not running.

**Or to J8.1, the Pi's own 3V3 (2026-10-16).** A pull-up to the always-on +3V3 also feeds
~0.3 mA into an unpowered Pi's GPIO26 whenever the board sits in STANDBY. J8.1 is up in the
only case this item exists for, an MCU reset with the Pi running, and at 0 V when the Pi is
off. **Prefer J8.1 (2026-10-19):** the firmware now releases J8.37 whenever no Pi's 3V3 is
sensed, so a pull-up to the always-on +3V3 would be the only thing left feeding an unpowered
Pi.

### Honest priority note

This is **defence-in-depth, not a fix for a live hazard.** Every RP2354 reset *also* opens the
+5 V latch (R12 pulls Q2's gate low when the pad goes high-Z), so the Pi loses power in the
same instant the spurious request arrives. The GPIO43 level is a footnote to that.

Cheap and correct, so worth doing on a respin — but it does not gate anything, and it is not
what protects the Pi from a reset. Nothing on this list is; see "Not solved here" below.

### Verify

`BENCH_P8_PI.md` §8.4 — with a Pi up, J8.37 stays above 2.3 V and `journalctl` shows no
KEY_POWER event.

---

## CR-05 — 🟡 Panel ring LED on always-on power

### Why

J7.1/J7.5 feed the panel LED anodes from the **switched +5 V**, so both panel LEDs are
physically dark whenever the latch is open — including **STANDBY and every fault that drops
the rail**. Pre-latch feedback currently comes only from on-board D5/D6, which are not visible
from across a room and not on the enclosure.

The motivating case is exactly right: **if the Pi fails to shut down, `PI_SHUTDOWN_TIMEOUT`
fires and the FSM goes `FORCE_OFF` → `STANDBY` with the rail down** — so today the fault is
recorded and completely invisible on the panel.

> **Firmware is already correct for this.** `panel_pattern_for_state()` returns
> `PANEL_PAT_FAULT` whenever `fault_current() != FAULT_NONE` **regardless of state**, and
> `FORCE_OFF` does not clear the fault code. The double-blink is already being driven in
> STANDBY — the rail is the only thing stopping it reaching the LED. **This change makes an
> existing behaviour visible; it needs no new firmware logic.**

### The change

**Feed J7.1 (and J7.5) from +5V_IN — the always-on rail upstream of the latch — instead of
the switched +5 V.** Q4/Q5 and R48/R49 are unchanged; only the anode feed moves.

⚠ **+3V3 will not work.** The Adafruit 481 ring drops **~4.84 V** (measured: 0.365 V across
R48's 47 Ω = 7.8 mA). It cannot light from 3.3 V. +5V_IN is the only always-on rail high
enough.

### Consequences to accept

| | |
|---|---|
| **Standby current** | +7.8 mA whenever the ring is lit with the rail down. Standby is **32 mA** today, so a lit ring is ~40 mA — a **24 % increase**. Fine on a mains supply; note it if battery operation is ever considered. |
| **Connector pinout changes** | J7.1/J7.5 change rails. **Any existing harness must be reworked**, and a v1 harness on a v2 board would feed the LEDs from the wrong domain. Consider a mechanical key or a silkscreen revision marker. |
| **D7 (ready) too?** | Only the ring was requested. Moving **both** is more flexible and lets firmware decide; leaving D7 switched keeps "ready" meaning "rails up" for free. **Decide explicitly.** |

### Firmware impact

Not required, but now worth doing:
- `PANEL_PAT_OFF` for STANDBY becomes a real choice rather than a description of the wiring.
  A slow breath would read as "asleep but alive" instead of "dead".
- `BENCH.md` §1c.4 ("why the automatic patterns only show dark and solid in bench mode") is
  substantially obsoleted — most states become visible without a simulated Pi.

### Verify

Rail down, provoke a fault, confirm the ring double-blinks. Then `stat` to confirm the fault
code matches what the ring is showing.

---

## CR-06 — 🟡 Larger terminals for +5 V power input and strobe output

### Why

J1 is currently a **Würth 691137710002** (`CONN2_710002_WRE`, 2-position screw terminal). The
3.5 mm-pitch WR-TBL family tops out around **1.5 mm² / 16 AWG** — confirm against the
datasheet, but that is the family limit and it is why 14 AWG stranded will not land.

**Scope expanded 2026-09-30:** larger terminals are requested for both the **+5 V power
input** and the **strobe output**, not just J1.

### The change

A larger block for J1. Specify on **rating**, not only on wire gauge:

| Requirement | Value |
|---|---|
| Wire | **2.5 mm² (14 AWG) stranded**, with ferrules |
| Pitch | **5.00 or 5.08 mm** |
| Current | **≥15 A** (see below) |
| Positions | 2 |

**Size the current properly.** J1 carries +5V_IN, which feeds *everything*: a Pi 5 at up to
~5 A peak, the boost driving the strobe, the beam LED at ~0.95 A average, and the analog
chain. Realistic peak is **6–8 A**, so a 10 A part has little margin and 15 A is the sensible
choice. **Widen the PCB pours and pads to match** — a 15 A terminal on a trace sized for 3 A
achieves nothing.

Ferrules on stranded wire are worth specifying in the build docs: bare stranded under a screw
clamp relaxes over thermal cycles, and this is the connector where a loose joint browns out a
Pi.

**Also enlarge the strobe output terminal and its PCB footprint.** Select its wire capacity
and current rating for the intended strobe harness and pulse load; the exact replacement
part is still to be selected.

### Firmware impact

None expected from the terminal changes.

### Verify

Land 14 AWG stranded with a ferrule, torque to spec, then a thermal image at full load. The
input terminal should not be a hot spot relative to the pour. Verify that the intended
strobe wiring fits the new output terminal securely, and check it under the normal strobe
pulse load.

---

## CR-07 — 🟢 The 12 V shunt regulator dominates idle current

### Why

**R15 (4K7) drops VIR 36 V into the D4 zener continuously**, burning ~180 mW between resistor
and zener to produce a ~5 mA rail. That is **~40 mA of the 129 mA rail-up idle draw —
roughly 31 %**, purely to make the strobe gate-drive supply.

Inherent to a shunt regulator and fine as designed. Recorded in `PROGRESS.md` §2 as "the
first thing to revisit if idle power ever matters."

### The change

Only worth doing if idle power becomes a requirement. A small buck or a series regulator from
VIR would recover most of it. Not free: the 12 V rail feeds gate drive for the strobe, so
anything replacing it needs to hold up under the burst load the shunt handles trivially.

**Deliberately low priority** — do not spend layout risk on this unless there is a reason.

---

## CR-08 — 🟡 No PGOOD, no VIR sense — **cost a bench session 2026-08-18**

### Why

**All eight ADC-capable pins are committed**, so there is no way to measure the 36 V boost.
Boost readiness is therefore timed **open-loop** in `power_fsm.c` — `RAIL_SETTLE_MS` 250 ms,
covering an ~86 ms soft start plus margin. It works, but the firmware genuinely cannot tell
the difference between "boost came up" and "boost failed and we waited 250 ms."

> ### This stopped being theoretical on 2026-08-18
>
> A bench PSU left at a **0.3 A** current limit could not supply the startup inrush into VIR's
> bulk capacitance (~100 uF to 36 V is ~65 mJ, needing amps for a few milliseconds). The
> supply dropped into CC, **the boost never completed soft-start, and VIR parked at 27 V.**
>
> **Every downstream symptom pointed at the board rather than the supply**, because once
> parked the steady draw is tiny — the 12 V shunt pulls (27-12)/4K7 = 3.2 mA — so:
>
> - `+5V_IN` read a healthy **5.207 V** and the latch guard was satisfied
> - the sustained supply monitor never tripped, correctly
> - the CLI, the LED and the detect chain all worked
> - idle current was **80 mA** instead of ~129 mA, which reads as "less load", not "fault"
>
> Two boards showed it simultaneously, which made it look like a systematic assembly or BOM
> error. Time went into measuring the feedback divider, questioning the LM5157 reference
> voltage, and considering whether firmware could be involved — **none of which it could,
> since no MCU pin touches U1 at all.**
>
> **A single VIR sense would have made this instant.** The firmware knows the boost is
> supposed to be at 36 V and had no way to look.
>
> This also has a safety dimension for Phase 6: **the strobe runs from VIR.** A silently low
> rail means every strobe measurement is taken against the wrong supply, and the firmware
> would fire regardless because it cannot see the difference.

### Priority raised

From 🟢 to 🟡. Not because the mechanism changed, but because the failure mode is now
demonstrated to be **silent, plausible and expensive** rather than hypothetical.

### The change

Either free an ADC channel, or bring the LM5157's PGOOD (if available in the chosen variant)
to a spare digital input. A VIR tap through a large divider would also let the strobe code
verify headroom before firing rather than assuming it.

**Chosen 2026-10-16 (owner, with CR-25): an ADC tap on VIR, through a divider that draws
little current.**
- **PGOOD alone is not enough.** It goes low only below 90 % of VIR (~32.3 V; LM5157
  datasheet), so it misses a single shot's ~2 V hiccup dip. It would still catch a deep
  burst sag or a dead boost.
- **A sketch, to be checked against the RP2354's ADC input leakage:**
  - 1 MΩ from VIR to the pin, 82 kΩ to GND, and 100 nF at the pin;
  - 36 V reads 2.73 V, and full scale is ~43.5 V, above the boost's ~39.5 V OVP;
  - it draws **~33 µA (~1.2 mW)**. For scale, the 12 V shunt already takes ~5 mA from VIR
    (CR-07), ~150× more.
  - The 100 nF holds the pin for the ADC's sampling charge (τ ≈ 7.6 ms). That is fast enough
    to read VIR before a firing and to follow the ~125 ms hiccup recovery, but not the sag
    inside a pulse, which is not needed.
  - A higher resistance would cut the drain further, but pin leakage starts to matter: 1 µA
    into ~76 kΩ is ~1 V at VIR.
- **An ADC channel has to be freed:** all eight are allocated today. Three carry digital
  signals on ADC pins: GPIO43 (RPI5_SHUTDOWN), GPIO44 (Threshold_PWM) and GPIO46
  (D_Comparator). Moving one of them to a spare GPIO frees its channel; check the PWM slice
  map for GPIO44.
- **What the firmware gains:**
  - VIR before each firing: wait out a recovery, or refuse on a low rail.
  - VIR before and after each burst. With the readback's measured charge that gives the
    bank's capacitance every burst, which would show a weak or ageing bank against the 6 mC
    limit.

Note this competes for the same scarce resource as everything else analog. Listed so the
tradeoff is visible at layout time, not as a recommendation.

**CR-29 (2026-11-12) offers a second home for the tap:** a channel on an I2C housekeeping
ADC needs no RP2354 channel freed, and is fast enough for VIR before a firing and before and
after a burst. Owner's call at layout.

---

## CR-09 — 🔴 Mira220 1.8 V I/O translation — **Q6 ANSWERED 2026-08-14; translation still required**

### The sensor spec, from the datasheet

ams-OSRAM Mira220, **DS000642 v9-00 (2025-Sep-26)**, Tables 2 and 3:

| Symbol | Parameter | Min | Typ | Max |
|---|---|---|---|---|
| VDD18 | **I/O supply voltage** | 1.70 | **1.80** | 1.90 V |
| VDD18 | I/O supply, *absolute max* | | | 4.125 V |
| IVDD18 | **I/O supply current** | | | **0.6 mA** |
| VIH | High-level input | 0.7·VDD18 = **1.26 V** | | **VDD18 = 1.80 V** |
| VIL | Low-level input | VSS | | 0.3·VDD18 = 0.54 V |
| VOH | **High-level output** | 0.8·VDD18 = **1.44 V** | | VDD18 = 1.80 V |
| VOL | Low-level output | VSSIO | | 0.2·VDD18 = 0.36 V |
| ISCR | Input current, latch-up immunity | | ±100 mA | (JESD78D) |

**So Q6's question is answered: yes, the digital I/O is a 1.8 V domain, and there is no
3.3 V tolerance — VIH max is specified as VDD18 itself.**

### Both directions fail, and 220 Ω fixes neither

**Read direction — never guaranteed to work.** `Cam_Strobe_0/1` (GPIO8/9)
are RP2350 *inputs*. The sensor's guaranteed VOH minimum is **1.44 V** and its absolute
ceiling is 1.80 V, against an RP2350 VIH of **~2.15 V** (0.65 × IOVDD). **1.80 < 2.15**, so
no strobe high is guaranteed to read high, and the Phase 7 handshake cannot rely on it. A
typical CMOS input switches nearer 1.6 V, so a direct strobe might read on one board at room
temperature; the handshake would then rest on unspecified behaviour: a missed strobe (a
timeout, nothing fires) or a late one (a wrong `t_cam`).
- **Correction, 2026-11-21:** this paragraph said the inputs "never read high" and called it
  "a guaranteed functional failure". "Never guaranteed to read high" is the true statement. The
  conclusion stands: translate.

**Write direction — the damage path, quantified.** `D_Cam_Trigger` (GPIO10) drives 3.3 V
through R18 220 Ω into the sensor input, which clamps to VDD18 through its ESD diode:

```
I = (3.3 − (1.8 + 0.7)) / 220 Ω ≈ 3.6 mA
```

- **Latch-up is NOT the concern.** 3.6 mA against ISCR = ±100 mA is ~27× margin.
- **Rail injection IS.** The sensor's entire I/O supply draws **0.6 mA max**, so 3.6 mA of
  injection is **six times the rail's own consumption**. An LDO cannot sink, so VDD18 gets
  pulled up — out of its 1.70–1.90 V operating window, though still under the 4.125 V
  absolute max. Out-of-spec operation rather than instant destruction.
- **The genuinely destructive case is driving J4 while the camera is unpowered.** That
  back-powers VDD18 through the ESD diode and partially wakes the sensor through an I/O pin,
  violating the datasheet's power-up sequence. This is the one to avoid absolutely.

The 220 Ω resistors limit current, which helps the damage case a little. **They shift no
levels at all and fix neither direction.**

### The fix

Three signals need translating: one output (`D_Cam_Trigger`) and two inputs
(`Cam_Strobe_0/1`).

| Direction | Minimum viable | Preferred |
|---|---|---|
| 3.3 V → 1.8 V (trigger) | resistive divider — one extra resistor | part of the translator below |
| 1.8 V → 3.3 V (strobe ×2) | **a divider cannot step up** — translation is mandatory | |

Use a proper translator for all three rather than mixing approaches: a **TXB0104**-class
auto-direction part, or discrete **BSS138** MOSFET translators. Either needs a 1.8 V
reference available at J4 — **which the current J4 pinout does not provide** (pins 1, 2, 5, 6
are all GND). So J4 must gain a VDDIO pin **per camera**. A local 1.8 V regulator is not a safe
substitute: it would keep the translator's low side live while a camera is off (see "For the
next layout").

⚠ **Running the RP2350's bank 0 at 1.8 V is not an option** — it is a single IOVDD domain and
the rest of the board is 3.3 V.

### ✅ Answered by the owner, 2026-11-11: the camera does not level-shift

**The camera takes a 1.8 V trigger in and puts a 1.8 V strobe out.** The translation is
needed, and **the owner wants it fixed on the next board revision.**
- **Until then:** an external **TXS0108E** module between J4 and the camera (the owner has
  them). Its A side is on the camera's 1.8 V, and its B side on the board's 3.3 V.
- **J4 carries no supply.** The camera board has 1.8 V and 3.3 V output pins (owner).
  - **VA comes from the camera's 1.8 V.**
  - **VB comes from the board's 3.3 V, J5.2 (+3.3VA)**, the only 3.3 V on one of the board's
    headers. J8.1 and J8.17 are the Pi's 3V3, under the Pi's plug.
  - Not the camera's 3.3 V. The board can be on with the camera off, but not the reverse, so
    each side of the module must be powered by the side it talks to.
  - With VB on the camera's 3.3 V, a trigger high into an unpowered camera would back-power
    its 3.3 V rail through the module.
- The wiring is in `BRINGUP_NEW_BOARD.md` Step 13.4.

**For the next layout:**
- the translator on the board, for all three signals;
- its 3.3 V side on +3V3;
- the trigger held low through boot, whatever translator it is: GPIO10 is undriven for the
  first 140.6 ms after power-on, its pad reset with only the internal pull-down (measured
  2026-11-13, `PROGRESS.md` §6). A translator powered in that window, with pull-ups of its
  own, would lift it. An external pull-down sized for that translator settles it;
- **a translator per camera, each with its 1.8 V side from its own camera** (a VDDIO pin per
  camera added to J4). This is the bench wiring the owner kept (2026-11-20 and 2026-11-21;
  `WIRING_DIAGRAM.md` §7.2).
  - A Mira220's 1.8 V is up only while it streams (7c.0). One translator for both cameras, fed
    from a local 1.8 V regulator or from one camera, would drive a camera that is off: the
    back-feed this CR exists to prevent.
  - One translator for both is safe only if its OE is held low unless both cameras' 1.8 V
    are up. OE low puts the TXS0108E's I/Os in Hi-Z and turns its pull-ups off (TI SCES642).
    Even then, a camera powering down leaves a few-ms window with OE still high. The owner
    considered this for the bench on 2026-11-21 and kept two modules;
- the TXS0108E the owner already uses would do: push-pull, low speed, auto-direction.

**The rule stands: never connect J4 to a camera directly**, and never drive `D_Cam_Trigger`
high with the camera unpowered. Through the TXS0108E, an unpowered side isolates.

---

## CR-11 — 🟢 Rename the net `Strobe_GND`

It is **not ground.** `Strobe_GND` (netlist code from the beam chain) is Q11's **drain** — the
switched node between the ballast pair and the low-side FET, swinging 0.15 V to 5.2 V. TP5
sits on it.

The name actively invites someone to clip a scope ground lead there, which shorts the drain to
earth and puts ~3.3 A DC through the probe lead while bypassing U9's pulse clamp. It is the
one net on this board whose name could cause damage.

**Rename to something like `BEAM_LED_K` or `Q11_DRAIN`.** Costs nothing, prevents a class of
mistake that no amount of documentation reliably fixes. Same review pass should check for any
other net named `*_GND` that is not actually at ground potential.

---

## CR-12 — 🔴 The beam LED's thermal path limits sustained duty, and therefore SNR

### Why — measured 2026-08-13, not estimated

With the heatsink fitted, still air, 23 °C ambient:

| Duty | LED base | Junction (+6…9 K/W) | Margin to 145 °C |
|---|---|---|---|
| 25 % | 87.5 °C | 104–112 °C | 33–41 °C |
| **30 %** | **104 °C** (measured at the base, 10 min) | **123–133 °C** | **12–22 °C** ❌ |

**R_th LED→ambient ≈ 24.5 K/W**, confirmed at two independent duty points — it predicts 25 %
→ 89 °C and 30 % → 102 °C against measurements of 87.5 and 104.

⚠ **The 30 % figure is a lower bound.** It was still climbing at 10 minutes (+4 °C over the
second five), so there is a slow board/heatsink time constant far beyond the ~70 s local one.
A true plateau needs 20–30 minutes. It does not change the verdict — 12–22 °C of margin to an
absolute-maximum rating is already not an operating point.

**D11 and the ballast resistors run at the same temperature**, which is not the contradiction
it looks like: D11 carries 4× the power through a ~4× better path, and they sit millimetres
apart on shared copper.

**Where the resistance lives — remeasured 2026-08-14 with the IR camera pointed sideways at
the LED base** (an earlier reading off the domed lens was a 50 °C emissivity artifact and gave
a misleading split):

| Stage | R_th | Share |
|---|---|---|
| Junction → solder point | 6–9 K/W | datasheet, fixed |
| **Base → heatsink** | **~8.7 K/W** | **35 %** — 28 °C gradient at 3.23 W |
| **Heatsink → ambient** | **~16.4 K/W** | **65 %** |

⚠ **This corrects an earlier claim in this document that the interface was ~2 K/W and that
"better thermal compound buys nothing."** It is 35 % of the total, so the mounting path is
worth attention alongside airflow — though airflow is still the bigger single lever.

| Fix | Total R_th | Sustainable duty @ 23 °C |
|---|---|---|
| As-is | 24.5 K/W | ~24 % |
| **Airflow only** (2–3× on the sink) | ~14.7 | **~34 %** ✅ |
| Interface only (8.7 → 3) | ~19.6 | ~28 % |
| Both | ~9 | ~45 % |

### Why it matters beyond thermals

The beam is the *detection* beam — it must be on the entire time the system is armed waiting
for a ball, which is minutes, not milliseconds. So this is a **continuous** rating, not a
burst one. At 40 °C enclosure ambient every figure above shifts **+17 °C**, capping sustained
duty at **~18–20 %** against a 30 % design point.

**That is a ~⅓ reduction in optical power, which lands directly on Phase 3 detection SNR.**
It is a system-level constraint discovered thermally, and it should be resolved before the
carrier and threshold work in Phase 3 is tuned against an optical power the product cannot
sustain.

### Options, best value first

1. **Airflow.** Forced convection typically improves a heatsink 2–3×; 22 → ~9 K/W takes the
   total to ~12 K/W and makes **30 % viable even at 40 °C ambient**. Cheapest fix by far,
   but it adds a fan (noise, power, a moving part, an air path through the enclosure).
2. **A larger heatsink / more board copper.** No moving parts. Needs layout area and an
   honest airflow assumption for the enclosure.
3. **Accept ~20 % and re-plan the optical budget.** Legitimate, but decide it deliberately
   and feed it into Phase 3 rather than discovering it during `scan carrier`.
4. **Re-examine the operating point.** LED efficiency droops at high current density, so
   *lower peak current at higher duty* may give more optical output for the same heat. Same
   average current, better photons per watt. Whether the demodulator tolerates the duty
   change is a Phase 3 question — worth testing during `scan carrier` rather than assuming
   30 % / 3.1 A is optimal.
5. **Replace the resistive ballast with a current regulator.** R73/R74 burn **1.38 W at 25 %
   duty** — a third of D11's own 2.74 W, measured. It does *not* reduce D11's junction
   temperature (different parts), so it is not a fix for the core problem, but it removes a
   third of the beam's total thermal load from the board. Weigh against losing the ballast's
   simplicity and its role in making the current inherently stable.

### Measured temperature behaviour — better than assumed

Cold → hot (85 °C plateau) at 25 % duty: **current +1.7 %, power +0.6 %.** The LED's Vf
tempco at 3 A is only ~−0.5 mV/K for the stack, because most of Vf is I·Rs and series
resistance rises with temperature, opposing the bandgap term. **So there is no meaningful
thermal feedback and the operating point is very stable.**

⚠ **But optical output is not.** Radiant efficiency falls ~0.3–0.6 %/K, so the same ~76 K
junction rise costs roughly **25–45 % of the light** — invisible in every electrical
measurement. That is the real cost of running hot, and it is what makes this a Phase 3 SNR
issue rather than a reliability one.

### How to actually run 30 % indefinitely — the options, costed

**The target.** For a junction of **110 °C** (35 °C below the 145 °C absolute max, a normal
lifetime derating) at a **40 °C enclosure ambient**, with D11 dissipating 3.23 W:

```
required junction->ambient = (110 - 40) / 3.23 = 21.7 K/W
minus R_thJSP (6-9 K/W, fixed by the part)
=> required BASE->AMBIENT <= ~12.7 K/W        (currently 24.5)
```

**So roughly halve it.** No single easy change quite does that alone, which is why the table
below is about combinations.

#### A — Get heat out of the board (base→heatsink, currently 8.7 K/W, 35 %)

| Option | Est. effect | Notes |
|---|---|---|
| **Thermal vias under D11's pad** | 8.7 → **4–5 K/W** | The standard fix, and the cheapest. **Check whether the current layout has any** — if the heatsink is on the opposite side, every watt crosses the PCB through whatever vias exist. |
| **Copper coin / embedded slug** | 8.7 → **2–3 K/W** | Best-in-class, meaningful fab cost. Worth it only if vias prove insufficient. |
| **2 oz copper, larger pour** | ~15–25 % better | Cheap if the stackup is being revised anyway. |
| **Heatsink on D11's own side** | bypasses the board entirely | ⚠ D11 emits from the top, so a sink cannot cover it — would need a clamp onto the package sides/base. Mechanically awkward. |

#### B — Get heat out of the heatsink (→ambient, currently 16.4 K/W, 65 %)

| Option | Est. effect | Notes |
|---|---|---|
| **Fan / forced air** | 16.4 → **5.5–8 K/W** | 2–3× is typical. Biggest single lever. Costs a moving part, noise, power, and an enclosure air path. |
| **Larger heatsink** | roughly ∝ area; 2× fins ≈ 16.4 → **8 K/W** | No moving parts. Needs volume and layout area. |
| **Enclosure airflow path** | varies, can be large | Free if designed in; worthless if bolted on later. **Whatever the enclosure does is what actually sets ambient** — the bench figure of 23 °C will not hold. |

#### C — Make less heat in the first place ⭐ the option not usually considered

| Option | Est. effect | Notes |
|---|---|---|
| **Lower peak current, higher duty** | ~10 % less heat **and more light** | LED efficiency droops at high current density, and 3.1 A is 2× the part's 1.5 A DC rating. E.g. **1.55 A at 60 % duty** is the same average current but lower Vf (~3.1 V) → **2.88 W instead of 3.23 W**, with better photons per watt. **Needs a new ballast (0.54 → ~1.32 Ω) and Phase 3 must confirm the demodulator tolerates the duty change.** |
| **Two LEDs at half current each** | halves per-package heat, better efficiency | Same total optical output spread over two packages, each at lower current density. Costs board area, alignment work and a second part. |
| **Replace the resistive ballast with a current regulator** | removes **1.62 W** from the immediate area | It does *not* lower D11's junction directly — but R73/R74 sit millimetres away at the **same 104 °C**, so they raise D11's local ambient. The measured 24.5 K/W **includes that mutual heating**. |

#### D — Layout

**Separate the ballast resistors from D11's copper island.** Costs nothing but routing. Today
they share a thermal environment and heat each other; the whole beam section dissipates
**4.85 W** (3.23 LED + 1.62 ballast) into one small region.

#### Combinations that hit the target

| Combination | Base→ambient | 30 % @ 40 °C ambient |
|---|---|---|
| As-is | 24.5 | ❌ junction 133–162 °C |
| Fan only | ~14.7 | ⚠ ~115–124 °C — marginal |
| **Better TIM + larger heatsink (no fan)** | **~12–14** | ✅ **~104–118 °C — fanless, tight** |
| **Better TIM + ENIG + larger sink** | **~12** | ✅ **~104–113 °C — fanless** |
| **Better TIM + fan** | **~10–12** | ✅ **~98–110 °C, comfortable** |
| Better TIM + fan + lower peak current | ~10 @ 2.88 W | ✅ ~93–101 °C, with *more* light |

**Recommendation, revised after inspecting the layout: start with the TIM, not the board.**
The vias are already there and the board is thin, so the interface is where the 8.7 K/W lives.
A thinner, higher-conductivity insulating pad is a **materials change needing no board
revision at all**, worth 2–2.5 K/W on its own. **Try it on the existing hardware first** — it
also measures how much of that stage really is the TIM, which nothing else will tell you.

Then **ENIG + a larger bottom-side pour** on the next spin, plus a **larger heatsink**. That
combination reaches the target **fanless**, which keeps a moving part out of a device that
otherwise has none. Add the fan only if the enclosure proves worse than assumed.

**Measure after each change.** The base→heatsink gradient is directly observable: LED base
minus heatsink temperature, divided by 3.23 W. That is the number to watch, and it is the one
this document previously had wrong by 4×.

### Verify

Repeat the plateau test at the **worst-case enclosure ambient**, not on an open bench:

```
beam duty 30
# FLIR every minute until it stops rising -- allow 20-30 min, not 5
```

⚠ **Allow 20–30 minutes.** The 2026-08-14 run was still climbing at 10 min (+4 °C over the
second five), so there is a slow board/heatsink time constant well beyond the ~70 s local one.
A 5-minute reading will flatter the result.

**Measure the LED at its base, from the side.** A reading through the domed lens gave 53.6 °C
against a true ~104 °C. **Sanity rule: D11 must read hotter than the heatsink it feeds.**

**Pass:** junction, computed as `base + 9 K/W × P`, stays under **110 °C**.

Also record the **base → heatsink gradient** — that is the number that tells you whether the
vias/interface work paid off, and it is the stage this document previously got wrong by 4×.

With a sensor at D11 (CR-28), the plateau test runs without a FLIR, on every board and in the
field.

---

## Design rules for the next layout

1. **Never place two PWM functions on GPIOs 16 apart.** With `slice = (gpio>>1)&7` and
   `channel = gpio&1`, they land on the identical slice *and* channel and become one output
   on two pins. This board has **three** such pairs (12/28, 15/31, 11/27); only one is a live
   conflict, but the other two are landmines on the +5 V latch and the strobe watchdog defeat.
   Check the full map in `board.h` before assigning any new PWM.
2. **Any ADC input needs ≤10 kΩ source impedance.** CR-03 exists because a 50 kΩ divider
   cost 5 % of accuracy and nearly blocked Phase 1.
3. **Anything that must indicate a fault belongs on an always-on rail.** CR-05 exists because
   the fault indicator is fed from the rail that faults drop.
4. **Do not reference a signal chain to a divider off the rail it is trying to measure
   against.** CR-02 exists because the virtual ground tracks the supply.
5. **Bring out a ground pad next to every signal worth probing.** R69/R91 accidentally did
   this for the beam signals and it made Phase 2a straightforward; nothing else on the board
   is as convenient.

---

## Not solved by anything on this list

**An RP2354 reset is a hard power cut to the Pi.** The pads reset, GPIO15 goes high-Z, R12
pulls Q2's gate low, and the +5 V rail opens — no shutdown request, no sync, no warning. This
is true of *every* reset source: SW2, the CLI, the watchdog, a +5V_IN brownout.

**It is a deliberate tradeoff, not a defect.** R12's pull-down is what makes the latch
*fail-safe*: the rail opens if the MCU dies, which is the right behaviour on a board that
drives 9 A pulses. You cannot also have "the Pi survives an MCU reset" without a supervisor or
hold-up that would weaken exactly that property.

Current mitigations are firmware (`reset`/`bootsel` refuse while a Pi is powered) and
procedure (tape over SW2). **If a future revision wants to solve it properly it needs a
deliberate design decision** — a supervisor holding the latch through short MCU resets, with
its own watchdog so a genuinely dead MCU still drops the rail. That is a real design task, not
a component swap, and it should not be bolted on casually.

---

## When this list is acted on

Update `PROGRESS.md` — close Q8 (CR-02), Q9 (CR-03) and Q10 (CR-04), and move their
measurement rows in §6 (most are now in `PROGRESS_ARCHIVE.md` §6) to reference the revision
they were fixed in. A7 / CR-01 is already resolved in firmware; the trace move only restores
ready-LED dimming. Several bench
procedures change too; the ones that name specific voltages (2.59 V virtual ground, the 1.063
ADC scale) are written against **this** board and will be wrong on the next one.

---

## CR-13 — 🔴 U15 has no hysteresis, so the comparator chatters on every slow edge

### Why

`D_Comparator` (U15 pin 1) goes to R103 and GPIO46 and **nowhere else**. There is no
resistor from the output back to pin 3 anywhere on the board — I enumerated every net that
touches U15: `D_Comparator`, `Threshold_DC`, `Net-(U12B-OUT2)`, `+5V`, `GND`.

An open-loop comparator with no hysteresis reproduces its input noise as output chatter
whenever the input crosses the threshold slowly. A ball transit is *milliseconds* wide and
the signal is band-limited to 15.39 kHz by the LPF, so the edges are about as slow as edges
get — this is the worst case, not an edge case.

The consequence is not a missed ball. It is that **one ball produces several rising/falling
pairs**, and the transit between the first rise and the last fall is no longer measurable
from the edges alone: the notches between fragments are real time that the counter did not
count, and their widths are not recoverable after the fact.

### Firmware mitigation, already in place

`detect.c` coalesces fragments arriving within a tunable window and reports the **fragment
count** per pass. A chattered pass reports its comparator transit as an explicit **lower
bound** rather than pretending to a number it does not have, and the ADC-derived transit —
which works from the bump's own shape — carries that pass instead.

That is a correct answer, not a workaround: Phase 4 shows the ADC path is the more accurate
one anyway. But it costs the comparator path's whole reason for existing on those passes,
which is a ~1 µs deterministic answer with zero CPU.

### The fix

**One resistor from `D_Comparator` back to U15 pin 3.** With `Net-(U12B-OUT2)` driven from
U12B's output through R101's feedback network, positive feedback of a few tens of mV is
plenty:

```
V_hyst ≈ (V_OH − V_OL) × R_src / R_fb
```

R102 is already 1 k in series to ADC5; sizing R_fb around 1 M against U12B's output
impedance gives tens of millivolts of hysteresis, comfortably above the noise and far below
the smallest bump worth detecting. **Size it from the σ that `threshold sweep` measures** —
the 10–90 % width of the comparator's S-curve is exactly the input-referred noise this has
to exceed.

⚠ Note U15's output is **open collector** pulled to +3V3 by R103, while pin 3 swings toward
+5VA. The feedback network sees a 3.3 V swing, not 5 V — size against that.

### Priority

🔴 for a board respin. The firmware answer works and Phase 4 may well show the ADC path
should be primary regardless — but a detector whose fast path is unusable on slow targets is
carrying a defect, and this is one resistor.

---

## CR-14 — 🟡 U15's input common-mode ceiling is below what U12B can drive

### Why

**U15 (LM393) is powered from `+5V`, the digital rail** — not `+5VA`. Its input common-mode
range on a 5 V supply reaches only about **V+ − 1.5 V ≈ 3.5 V**.

**U12B (OPA4323) is rail-to-rail on +5VA** and will drive U15 pin 3 to ~5.2 V on a large
signal. Above ~3.5 V the comparator's inputs are outside their valid range, where LM393
behaviour is undefined and some parts **invert**.

An inverting comparator mid-transit produces a spurious falling edge, which the firmware
would see as the ball leaving the beam early — a short transit and an over-estimated speed,
on exactly the brightest, closest targets where confidence would otherwise be highest.

### What bounds it today

ADC5 saturates at code 4095 (3.3 V) before D14 conducts at ~3.6 V, so **ADC saturation is a
conservative early warning** that the comparator is approaching its limit — it fires below
the CM ceiling, from the same sample. `detect_refine()` flags it as `DQ_SATURATED`.

That is a detector, not a fix. It says the measurement is suspect; it does not keep the
comparator in range.

### The fix, in preference order

1. **Run U15 from +5VA and add a divider or clamp on pin 3** so the input cannot exceed
   V+ − 1.5 V. Also removes a digital-rail-to-analog-input coupling path that nothing else
   in the chain has.
2. **Swap U15 for a rail-to-rail-input comparator** (e.g. TLV3201/TLV7011 class). Cleaner,
   and would let CR-13's hysteresis resistor be sized without worrying about the input range
   at the same time.
3. **Keep the signal small.** Choose the U12B gain so the largest expected return stays under
   ~3.3 V — which the `cal gain` command already recommends, but it makes the gain choice a
   safety constraint rather than an SNR optimisation.

### Priority

🟡 — real, but it only bites on large signals, and option 3 avoids it at the cost of
dynamic range. **Measure the actual ceiling first:** sweep the threshold against signal
amplitude and find where GPIO46 stops tracking ADC5. That number decides whether this is
urgent or academic.

---

## CR-15 — 🟡 Beam coupling saturates the TIA — **MITIGATED ON THE BENCH 2026-08-19**

> ### ✅ FIXED with baffling — linear to 25 % duty
>
> Duty sweep with good baffles and hands clear of the optical path. `capture 0x04 400 500000`:
>
> | duty | min | max | swing | rails? |
> |---|---|---|---|---|
> | 2 % | 3084 | 3253 | 169 codes = 136 mV | no |
> | 4 % | 2750 | 3285 | 535 = 431 mV | no |
> | 8 % | 2373 | 3374 | 1001 = 807 mV | no |
> | 12 % | 1891 | 3418 | 1527 = 1231 mV | no |
> | **25 %** | **2076** | **3606** | 1530 = 1233 mV | **no** |
>
> **No saturation at any duty.** Pulse depth below the off-level fell from **2.58 V to
> 0.132 V at 2 % — about 20x.**
>
> Three independent checks that the measurement is sound:
>
> - **The servo signature tracks the model.** V_off = 2.59 + f x dV predicts the rise, and the
>   measured off-levels are 2.617 / 2.641 / 2.688 / 2.733 / 2.876 V for 2/4/8/12/25 %, against
>   2.589 V with the beam off.
> - **The excursion stops growing after 12 %** (1527 vs 1530 codes at 12 % and 25 %). Once the
>   pulse exceeds the TIA's 235 ns time constant it settles fully, and amplitude is then set by
>   *peak* photocurrent - which Phase 2 independently showed is flat against duty.
> - Captures are stable to a code or two, where the pre-baffle "control" moved 320 codes
>   between sessions.
>
> ⚠ **Low-duty numbers understate the excursion.** 500 ksps against 104.1667 kHz is exactly
> 4.8 samples per period, so the sampling is coherent and only **24 distinct phase points** are
> ever visited. At 2-4 % the pulse (192-384 ns) is far shorter than the 2 us sample interval,
> so the true bottom is rarely caught. **At 25 % it does not apply** - the settled 2.4 us pulse
> is wider than the interval - so the 2076 figure is trustworthy, which is the one that matters.
>
> ### CR-16 is now the binding constraint, not this one
>
> | | margin at 25 % duty |
> |---|---|
> | min 2076 -> op-amp rail (0 V) | 1.67 V |
> | max 3606 -> **ADC ceiling (3.3 V)** | **0.39 V** <- tightest |
> | max 3606 -> op-amp rail (5.2 V) | 2.30 V |
>
> Exactly as predicted: the ADC clips before the op-amp rails. 0.39 V is not much, so a
> brighter target or more ambient could still clip **ADC2**. That is the health monitor rather
> than the detection path, so it is a nuisance rather than a blocker - but read future TIA
> captures with it in mind.
>
> **Priority dropped from red to yellow.** The bench is unblocked and Phase 3 can proceed. The
> board change is still worth making, because the fix currently depends on baffling and on
> operator discipline about hands.

### Original finding (retained): beam coupling saturates the TIA above ~2-3 % duty — CONFIRMED ON TWO BOARDS

> ### ⚠ CORRECTION 2026-08-19 — only the BOTTOM clipping is real
>
> Every beam-on ADC2 capture was read as the op-amp railing at **both** extremes. That is wrong.
> **`4095` is the ADC's 3.3 V ceiling, not the op-amp's 5.2 V rail** (CR-16). Confirmed on a
> logic analyser in analog mode at 50 MS/s: TP7's top is clean, with well over a volt in hand.
>
> **The bottom clipping at ~0 V is real**, and here is why the asymmetry is inherent rather
> than surprising:
>
> 1. The TIA is **inverting**, so the beam pulse is always a **downward** excursion.
> 2. The DC servo forces the **mean** of TIA_Out to 2.59 V, not its resting level. With the
>    output slammed low during each pulse, the off-level must sit **above** 2.59 V to average
>    out: `(1 - f) x V_off = 2.59`, where f is the fraction of the period spent depressed.
> 3. The crosstalk swing (~2.5-3.8 V) exceeds the room below V_off (~2.6-2.9 V), so the bottom
>    rails while the top has ~2 V spare.
>
> **Checked against measurement.** At 2 % duty the pulse is 192 ns plus a ~700 ns recovery tail
> (3 x the TIA's 235 ns time constant), giving f = 0.093 and `V_off = 2.59/0.907 = 2.86 V`.
> **Measured off-level: 3540 codes = 2.85 V.**
>
> V_off rises with duty — roughly 3.2-3.4 V at 12 % and ~3.8 V at 25 % — which is why the top
> eventually reads 4095. **That is the ADC clipping, with the op-amp still ~1.4 V from its rail.**
>
> ### The bottom clipping still matters, and this is the reason
>
> It is tempting to dismiss it since the useful signal sits higher up. It cannot be dismissed:
> U13/U12A is a **synchronous demodulator**, correlating the signal against the carrier across
> the whole period, pulse included. **A ball reflects extra light during the LED's on-time — and
> if the TIA is already railed at 0 V through that interval, the extra light produces no extra
> output.** The detector is blind at exactly the moment the ball signal exists.
>
> So CR-15 survives, at half its original size: the ceiling numbers below are correct, the
> mechanism is correct, and only the "both rails" characterisation was instrument artifact.

> ### ✅ Confirmed as a DESIGN property, 2026-08-18
>
> Board 2, independently assembled, run through the identical duty sweep with no optical baffle:
>
> | duty | board 2 TIA_Out | board 1 TIA_Out |
> |---|---|---|
> | 2 % | **339 - 3672 linear** | 597 - 3709 linear |
> | 3 % | **8** - 3680 railed | 98 - 3791 linear |
> | 4 % | 5 - 3775 railed | 5 - 3798 railed |
> | 6 % | 4 - 3981 railed | 4 - 4095 both rails |
> | 8 % / 10 % / 12 % / 25 % | 3 - **4095** bottom railed; top is the ADC ceiling, not the op-amp | - |
>
> **Highest linear duty: board 1 = 3 %, board 2 = 2 %.** Same ceiling within one measurement
> step, and the crosstalk swing at 2 % agrees closely (2.51 V vs 2.69 V).
>
> **Two independent boards saturating at the same duty rules out an assembly artifact.** The
> front end has no meaningful headroom for beam coupling by design, and the fix is required
> rather than optional. Board 2 being marginally worse is ordinary unit-to-unit variation in
> LED output, photodiode responsivity and mechanical spacing.
>
> ⚠ This confirms the **magnitude**, not the **mechanism**. The run was without a baffle, so
> optical crosstalk and beam-current coupling both remain in play. See the correction below,
> and the resistor-substitution test that settles it.

### The measurement, 2026-08-17

`capture 0x04 400 500000` (ADC2 = TIA_Out) with the beam running, no target:

| beam duty | TIA_Out codes | state |
|---|---|---|
| **2 %** | 600 … 3709 | linear |
| **10 %** | 2 … 4095 | **saturated, both rails** |
| **25 %** | 3 … 4095 | **saturated, both rails** |

> ### ⚠ CORRECTION 2026-08-17 — the mechanism is OPEN, not settled
>
> This CR originally asserted the coupling was optical, on the grounds that saturation scales
> with duty while edge-coupled pickup would be duty-independent. **That reasoning is wrong.**
>
> The duty scaling is fully explained by **TIA settling** — the light pulse is shorter than
> the 235 ns feedback time constant (R80 470 k × 0.5 pF, a 677 kHz pole) at low duty, so the
> output never reaches full amplitude:
>
> | duty | pulse width | settling |
> |---|---|---|
> | 2 % | 192 ns | 56 % |
> | 3 % | 288 ns | 71 % |
> | 4 % | 384 ns | 80 % |
> | 8 % | 768 ns | 96 % |
>
> **An electrically coupled current pulse at the summing node would be exactly as wide as the
> LED on-time and would settle identically.** So the duty sweep shows only that the
> disturbance is a pulse synchronous with the drive — which both mechanisms produce.
>
> **Two direct optical tests came back negative and were discounted at the time:** shading the
> photodiode changed nothing (explained away as retroreflection), and a baffle changed nothing.
> On the evidence as it stands, **electrical coupling is now the more likely explanation.**
>
> Candidate electrical paths, none yet excluded:
> - **+5VA is fed from +5V through FB2**, and the beam puts 3 A pulses on +5V. U11's PSRR at
>   104 kHz is poor, and because C66 filters +2V5 at 31.8 Hz the virtual ground does *not*
>   follow — so the op-amp sees the full rail step relative to its own reference.
> - **D12's cathode sits on VIR through R77 10 kΩ.** VIR ripple couples through the
>   photodiode's junction capacitance (~10–20 pF at 36 V ≈ 100 kΩ at 104 kHz) directly into
>   the summing node; 100 mV of ripple injects ~1 µA.
> - Stray capacitance from the switching node into the 470 kΩ summing node. ~0.1 pF against a
>   5 V/50 ns edge is enough to inject 10 µA.
>
> **Discriminating test:** drop the carrier to ~10 kHz and capture ADC2 at 500 ksps, giving 50
> samples per period and no aliasing. Optical crosstalk is a pulse as wide as the LED on-time
> (~12 samples at 25 %); edge-coupled pickup is a 1–2 sample spike at each transition with a
> flat level between. **Do this before committing to any fix** — a baffle is worthless if the
> path is electrical, and the two fixes share nothing.
>
> ⚠ Note also that 850 nm passes through many materials that look opaque, including most black
> plastics. A negative baffle result is only trustworthy with foil, thick card or anodised metal.

At 2 % the crosstalk swing is 3109 codes = **2.50 V**, so the leakage photocurrent is
2.50 V / R80 470 kΩ = **~5.3 µA peak**.

### Why it saturates

The TIA idles at 2.59 V with about ±2.6 V of headroom. **A 2.50 V crosstalk swing uses 96 %
of it at the lowest usable duty.** There is essentially no headroom for crosstalk at all.

The DC servo then makes it worse as duty rises. It nulls the *mean*, so wider pulses push the
baseline up to compensate — driving the off level toward the positive rail while the on level
already sits near the negative one. Both extremes rail, which is the `4095 / 2` pattern above.

### Why it matters far more than a saturated front end usually would

Saturation does not stay contained in the TIA:

1. The demodulator receives a **full-scale square wave** instead of a small signal.
2. **Correction, 2026-11-03:** the original explanation here used an OPA4323 slew rate of
   1.5 V/µs and inferred slew limiting from a 3.3 µs full-scale transition. That part
   specification was wrong: TI's OPAx323 datasheet specifies 33 V/µs typical. The measured
   clipping/carrier feedthrough remains evidence, but the claimed slew-limiting mechanism
   was not established by that calculation.
3. Once the TIA clips, small-signal filter calculations alone do not establish the
   downstream large-signal waveform; measure it rather than assuming the mechanism.
4. Measured result: **313 mV p-p of carrier on ADC5**, where the small-signal prediction
   (66 dB of rejection at 104 kHz) says ~18 mV. The 18× discrepancy *is* the slew limiting.

Consequences if not fixed:

- **Any comparator threshold below ~250 mV chatters at 104 kHz continuously.** That is not a
  detector.
- 313 mV is ~4× the measured ambient-flicker floor, so it would dominate every `scan carrier`
  SNR figure — the exact quantity that scan exists to compare.
- It would not announce itself. The numbers would simply be wrong.

### The fix

⚠ **Conditional on the mechanism — see the correction above. Establish that first.**

*If optical:* **a baffle between D11 and D12** — a mechanical change, not a PCB one. Crosstalk and signal are the same physical quantity
(reflected 850 nm light), so it cannot be filtered electrically; it has to be stopped
optically before it reaches the photodiode.

Sizing: the isolation needed is the ratio between the current crosstalk and the amount that
leaves adequate headroom at the intended operating duty. Take the max-linear-duty measurement
first and size from that rather than guessing.

Secondary options, both with real costs:

| Option | Cost |
|---|---|
| Reduce R80 below 470 kΩ | Lowers crosstalk swing *and* ball sensitivity by the same factor — no net SNR gain |
| Run at 2 % duty | Linear, but ~12× less optical power and therefore ~12× less signal |
| Faster op-amps in the LPF | Treats the symptom; the TIA is still saturated and its output is meaningless |

### Verify

`capture 0x04 400 500000` at the intended operating duty: no sample at 4095 or near 0.
Then `capture 0x20 400 500000` should show the carrier gone from ADC5, not merely reduced.

### ✅ MECHANISM CONFIRMED OPTICAL, 2026-08-19

Established with improved baffles: **the vast majority of the coupling is optical.** The
resistor substitution was not needed. The mitigation ranking below therefore applies as
written, and the aperture option is the one that matters.

> ### 🔴 A large part of it was the OPERATOR'S HAND
>
> A hand held in front of the board reflects the LED straight back into D12. **This is what
> made the earlier baffle comparisons uninterpretable** - the no-baffle control moved 320
> codes between sessions (339 then 19 at 2 % duty) with nothing nominally changed, and a hand
> at a varying distance is precisely a variable reflector.
>
> **Consequences for every optical measurement on this board:**
>
> - **Keep hands, arms and torso clear of the optical path while capturing.** Trigger captures
>   from the keyboard and stay back.
> - Anything reflective in front of the board is part of the experiment: bench surfaces, the
>   scope, a coffee cup.
> - This is a strong argument for the **aperture / field stop** mitigation, which rejects
>   off-axis returns by construction rather than relying on the operator's discipline.
>
> It also explains, in hindsight, the drift that was blamed on thermal state and ambient light.
> Neither was wrong as a mechanism; this one was simply larger.

### Mitigation options - ranked

#### The framing that ranks them

**Crosstalk and ball signal are the same light** - 850 nm, same emitter, same detector. So
nothing that scales *both* improves detection; it only moves where the chain clips. Options
fall into two categories, and only one of them is a fix:

| category | what it does |
|---|---|
| **Change the ratio** (geometry) | the only real fix |
| **Restore linearity** (gain, duty, attenuation) | makes the chain usable again, ratio unchanged |

#### 1. Aperture or field stop over D12 - the only ratio fix ⭐

Crosstalk and signal differ in **direction**, not wavelength or amplitude. Crosstalk is
near-field leakage from an emitter millimetres away; the ball is at a specific distance and
angle. **An aperture restricting D12's acceptance angle to where the ball actually is
attenuates off-axis crosstalk far more than on-axis signal.**

This is the only intervention that improves the quantity that matters. Everything else below
just buys headroom.

#### 2. Lower R80 (Rf) - the best linearity fix, and close to free

> ### TRIED ON HARDWARE 2026-08-25 (board 3) - CONFIRMED, and it over-delivered
>
> **154 kOhm soldered in parallel with R80, and 100 pF C0G across ONE leg of the C68/C70
> series pair.** Calculated result:
>
> | | stock | board 3 |
> |---|---|---|
> | Rf | 470 kOhm | **116.0 kOhm** (4.05x less) |
> | Cf | 0.500 pF | **0.990 pF** |
> | TIA pole | 677.3 kHz | **1.386 MHz** |
> | lag at 104.1667 kHz | 8.74 deg | **4.30 deg** |
> | DC servo corner | 2.267 Hz | **0.559 Hz** (tau 285 ms) |
>
> **The compensation ratio is essentially UNCHANGED, which is worth knowing before anyone
> reads this as a stability fix.** Against the table below (Cin ~20 pF, OPA4323 8 MHz GBW):
> Cf/Cf_required was **0.5/0.92 = 0.54** stock and is **0.99/1.85 = 0.53** now. Expect
> **similar overshoot at roughly twice the frequency** (the ~700 kHz ring measured on board 2
> should move toward ~1.4 MHz), not less ringing.
>
> **To actually damp it**, add ~1 pF across the OTHER leg as well: legs of 101 pF and 2 pF give
> Cf = **1.96 pF** against the 1.85 pF wanted, i.e. maximally flat. That is the change to make
> if the TP7 edge still peaks.
>
> **2026-11-03 correction to that historical sizing argument:** OPA4323's nominal GBW is
> **20 MHz**, not 8 MHz (TI datasheet). With the same unverified Cin = 20 pF estimate,
> the formula below gives about **1.17 pF at 116 kohm**, not 1.85 pF. The older numerical
> compensation ratios and "maximally flat" claim above are superseded. The observed ringing
> is not retracted; actual compensation still needs the same-instrument edge measurement.
>
> **MEASURED 2026-08-25**, and every quality gate passed (sat 0 %, quad null 0.0,
> h3 0.101 against an intrinsic 0.111, PURE DELAY, model within 3.5 ticks of `cal demod`):
>
> | at 104166 Hz | board 2 (stock) | **board 3** | predicted |
> |---|---|---|---|
> | `demod_phase_ticks` | 1343 | **1311** | 1325 |
> | chain delay | 553 ns | **340 ns** | 435 ns |
>
> 🔴 **The phase moved 1.80x further than the pole change alone predicts** - 32 ticks against
> 17.8. Splitting the TIA's own contribution out leaves a **non-TIA delay of 320 ns on board 2
> and 225 ns on board 3**, i.e. a 95 ns board-to-board difference in a path nobody has measured
> (GPIO31 -> U10 -> U9 -> FET -> D11).
>
> 🔵 **The experiment could not separate the two**, because board 3 was never calibrated
> before the rework. **A rework acceptance test needs a BEFORE run on the SAME board** - it
> costs 26 s. The measurement that would settle it outright is two LA channels on GPIO31 and
> TP7, read directly.
>
> ⚠ **Model quality did drop:** residual 0.23 deg on board 3 against 0.07-0.08 deg on board 2,
> and the delay now trends +8.4 % across 80-200 kHz where board 2 gave -3.5 % and -0.05 %.
> Both are inside what the span figure can resolve (see the 8/25 rows in `PROGRESS.md`), but
> the 3x worse residual is worth watching if more boards get reworked.

Currently 470 kOhm. Reducing it scales crosstalk and signal down together, restoring
linearity without touching the ratio.

**It costs almost nothing in SNR, because shot noise dominates.** With the measured ~8 uA of
crosstalk photocurrent:

```
shot noise (8 uA)      sqrt(2qI)      = 1.60 pA/rtHz
R80 thermal (470 kOhm) sqrt(4kT/Rf)   = 0.19 pA/rtHz     <- 8.5x smaller
```

Signal and shot noise both scale with Rf at the output, so **shot-limited SNR is unchanged**.
Only Rf's own thermal contribution degrades, and it is 8.5x below the floor.

**Bonus: bandwidth.** Rf x Cf sets the TIA time constant. 470 kOhm x 0.5 pF = 235 ns, which is
longer than the light pulse at low duty - so at 2 % only ~56 % of the amplitude ever appears.
Drop to 100 kOhm and tau falls to ~50 ns, so even a 192 ns pulse settles fully.

⚠ **But it changes the compensation, and C68/C70 must be revisited in the same change.**
The rough sizing estimate is `Cf ~= sqrt(Cin / (2*pi*Rf*GBW))`. **Corrected 2026-11-03:**
use OPA4323's **20 MHz typical GBW**, not the 8 MHz previously quoted here
([TI datasheet](https://www.ti.com/lit/ds/symlink/opa4323.pdf)). Cin remains an estimate at
20 pF, so this is not a measured optimum or a guaranteed stability boundary.

| Rf | Cf estimate, Cin 20 pF / GBW 20 MHz | Cf fitted / proposed |
|---|---|---|
| 470 kOhm | ~0.58 pF | **0.5 pF**, stock |
| 116 kOhm | ~1.17 pF | **0.99 pF**, board 3's existing rework |
| 120.475 kOhm | ~1.15 pF | **1.5 pF**, CR-19 existing-board target; acceptance pending |
| 100 kOhm | ~1.26 pF | 0.5 pF would be well below this estimate |

The board may already be under-compensated at 470 kOhm. **Scope TP7 for ringing on the pulse
edges before changing anything** - if it peaks today, that is worth knowing independently.

*(Cin is an estimate. Confirm D12's junction capacitance from the VBPW34FAS datasheet at the
actual reverse bias, which is 36 V when the supply is set correctly.)*

#### 3. Lower duty - diagnostic tool, not an operating point

Restores linearity, but costs optical power **and** makes settling worse: at 2 % the 192 ns
pulse is shorter than the 235 ns time constant, so amplitude is lost as well as light. Useful
for characterisation. Not somewhere to operate.

#### 4. ND filter on the photodiode - worse than lowering Rf, twice over

**First problem: most ND filters are not neutral at 850 nm.** "Neutral density" means neutral
across the **visible** spectrum. Absorptive glass, gelatin and most photographic ND filters
become substantially **transparent in the near-IR** - an ND8 giving 3 stops at 550 nm can be
close to ND1 at 850 nm. Without transmission data at 850 nm specifically, you may be
attenuating nothing. **This is the same trap as black plastic that is not opaque in the IR.**

**Second problem: it costs SNR where lowering Rf does not.** An ND filter reduces the
*photocurrent*, so it reduces shot noise too - and shot-limited SNR scales as **sqrt(T)**. Cut
the light 4x and lose 2x in SNR. Lowering Rf leaves the photocurrent untouched and is
SNR-neutral for the same linearity gain.

⚠ Also: a **reflective** (metallic-coated) ND could bounce light back toward the LED and create
new coupling paths.

#### Recommended combination

**Aperture for the ratio, plus a modest R80 reduction (with C68/C70 revisited) for headroom** -
keeping duty at 25 % so the optical power is retained.

⚠ **Whatever is fitted - aperture, baffle or filter - mount it clear of the board.** D12's
cathode sits at 36 V through R77, and bare foil laid across it destroyed U11B on board 1
(`PROGRESS.md` section 11).


---

## CR-16 — 🔴 The analog chain runs 0-5.2 V into a 3.3 V ADC

### Why

Every op-amp in the detect chain (U11, U12) is an **OPA4323 on +5VA**, rail-to-rail, so each
output can swing **0 to 5.2 V**. The RP2350's ADC full scale is **3.3 V**.

| node | signal range | ADC sees |
|---|---|---|
| `TIA_Out` (ADC2) | 0 - 5.2 V, idles 2.59 V | 0 - 3.3 V |
| `Net-(U12B-OUT2)` (ADC5 via R102) | 0 - 5.2 V, idles near 0 V | 0 - 3.3 V |

**Roughly 36 % of the available range is invisible to the firmware.** On the TIA monitor it is
worse than that: the node idles at 2.59 V with 2.61 V of headroom above, and the ADC can see
only 0.71 V of it.

### It is not a passive limit — clipping corrupts the reference

Above ~3.6 V the protection diode conducts into +3V3 through the 1 kOhm series resistor:

```
(5.2 - 3.6) / 1 kOhm = 1.6 mA  ->  through R27 (33 Ohm to ADC_AVDD)  ->  ~53 mV of droop
```

**The ADC's own reference sags whenever a monitored signal clips.** At a 104 kHz carrier that
happens every 9.6 us while the ADC samples every 2 us, so during any beam-on capture the
reference is being disturbed continuously. Readings taken near a clipping event are not
trustworthy in either direction.

### What this cost

**It invalidated a chunk of the CR-15 investigation.** Beam-on ADC2 captures were read as
showing the op-amp railing at BOTH extremes. The upper "rail" was the ADC at 3.3 V; the op-amp
was linear with ~1.4 V still in hand. Confirmed on a logic analyser in analog mode at 50 MS/s,
where TP7's top looks clean and only the bottom rails.

It also caps the detect path: `ADC_CH_DETECT` can only measure up to 3.3 V of a signal that
reaches 5.2 V, so **the usable dynamic range is dTP9 <= 228 mV at the as-built x14.5 gain**,
set by the ADC rather than by anything in the analog design.

And the comparator inherits the same asymmetry: `Threshold_DC` is generated by a GPIO PWM DAC
and therefore reaches only **0 - 3.3 V**, while the signal it is compared against swings to
5.2 V. **The upper 1.9 V of the signal cannot be thresholded at all.**

### Options

| Option | Cost |
|---|---|
| **Run the detect chain from a dedicated quiet `3.3 V` LDO (`+3.3VA_SW`)** *(re-evaluated 2026-12-24 — see below)* | Cleanest match to the `3.3 V` ADC, kills `D13`/`D14` reference droop, adds `60–80 dB` PSRR over `+5 V`; now very attractive with `U15` retired, `CR-15` baffling, and `CR-19` `120 kΩ` |
| **Scale the ADC taps** - a divider ahead of ADC2 and ADC5 | Two resistors each. Costs signal-to-noise and needs the firmware scale factors updated in the same commit |
| **Reference the ADC to a higher rail** | Not available; ADC_AVDD is tied to +3V3 |
| **Accept it and document the ceiling** | What we do today, but it must then be stated everywhere a measurement is taken |

### Option to evaluate (2026-12-24): dedicated switched `3.3 V` analog rail (`+3.3VA_SW`)

*Added 2026-12-24 (owner):* With hardware comparator `U15` (`LM393`) retired in firmware `1.67`,
`CR-15` optical baffling solved, and `CR-19` lowering TIA `R80` from `470 kΩ` to `120 kΩ`, moving
the photodiode analog chain (`U11`, `U12`, `U13`, `U14`) from `+5VA` to a **dedicated switched
`3.3 V` analog rail** is worth evaluating as the cleanest `CR-16` fix:

- **Drop-in IC compatibility:** `OPA4323` (`U11`/`U12`) is rated `1.7–5.5 V` rail-to-rail (`20 MHz`
  GBW, `30 V/µs` slew); `TMUX1219` (`U13`/`U14`) is rated `1.08–5.5 V` (`R_ON` `~2 Ω → ~3–4 Ω`,
  negligible against `10 kΩ` / `1 kΩ` / `2 MΩ`).
- **Wins:** Eliminates `D13`/`D14` overdrive and the `~53 mV` `ADC_AVDD` reference droop; exposes
  `100 %` of `TIA_Out` on `ADC2` centered at `~1.65 V` (`~2048` codes); preserves the full
  `0.35–3.3 V` `ADC5` (`U12B`) output range (with `CR-36`'s pedestal); and feeding a dedicated
  low-noise `3.3 V` LDO (e.g., `TPS7A2033` / `LP5907-3.3`, `~$0.30`) from **switched `+5 V`** adds
  `60–80 dB` PSRR against beam/strobe/Pi `+5 V` ripple while keeping standby draw at `0 µA`.
- **Repercussions & required design adjustments:**
  1. **Do not share digital `+3V3`:** Sharing RP2354's always-on `+3V3` couples MCU/USB/LED rail
     steps into the `×14.5` chain (`CR-02`) and wastes `~13 mA` (`8 × 1.6 mA`) in standby. Keep a
     dedicated switched low-noise LDO and drive `U11C` from a real **`1.65 V` (or `1.50 V`) voltage
     reference** (`CR-02`). `V_ref` must stay symmetric near mid-rail because `U12A` is a `±1`
     sign-flipper around `V_ref`.
  2. **`−34 %` upstream headroom (`±2.5 V → ±1.65 V`):** With `CR-19` (`R80 = 120 kΩ`), `30 %`-duty
     asymmetric swing (`0.70 × ΔV` downward) still handles **`2.36 Vpp` (`~19.5 µA` peak)** —
     `2.6×` more photocurrent headroom than stock `470 kΩ` on `5 V` (`±5.3 µA`), against `~0.31 Vpp`
     baffled crosstalk. `TP9` (`+1.64 V` above `V_ref`) still sits `8×` above `ADC5`'s `~0.20 V`
     `ΔTP9` clip ceiling at `×14.5` gain (only slightly tighter if ever tapping `TP9` directly for
     extreme close shanks per `CR-31`).
  3. **DC servo sunlight ceiling drops `25 µA → 16.5 µA`** with stock `R78 = 100 kΩ`
     (`1.65 V / 100 kΩ`). Pair with **`CR-32`** (`850 nm` narrowband filter + smaller `R78` or
     transistor/FET current-sink servo, which sinks `> 1 mA` cleanly on `3.3 V`).
  4. **`D12` (`VBPW34FAS`) cathode reverse bias (separate decision from op-amp rail):** Because
     `D12`'s anode sits at `V_ref = 1.65 V`, tying `D12`'s cathode to `+3.3VA_SW` gives only
     **`V_R = 1.65 V`** across the photodiode:
     - **If biasing `D12` from `3.3 V`:** `C_D` rises from `~12 pF` (`36 V`) to **`~35–40 pF` typ
       (`~55 pF` max)** → raise `CR-19` `C_f` from `1.5 pF` to **`2.2–2.7 pF`** (`~500–600 kHz`
       TIA BW, `+0.5 dB` dark noise, fine at `104 kHz`), and **shrink `R77` from `10 kΩ` to
       `220–470 Ω` + `10 µF` bypass** (otherwise `165 µA` of sunlight across `10 kΩ` collapses
       `V_R` to `0 V` and forward-biases `D12`).
     - **Recommended sweet spot:** run `U11`/`U12`/`U13`/`U14` on **`+3.3VA_SW`**, and bias `D12`
       cathode from **switched `+5.2 V`** via **`470 Ω` + `10 µF` RC filter**. Gives
       **`V_R = 3.55 V`** (`C_D ≈ 22 pF`, `C_f = 1.8–2.2 pF`, handles `> 3 mA` direct sun),
       **completely removes `36 V` / `20 V` `VIR` from the analog corner**, and limits fault
       current on a shorted `D12` to `3.4 mA` (inside `OPA4323`'s `±10 mA` input clamp).
  5. **Firmware impact:** Update `ADC2` (`TIA_Out`) idle/health checks from `~2.59 V` (`~3215`
     codes) to **`~1.65 V` (`~2048` codes)**; `ADC5` thresholds and `CR-36` pedestal stay unchanged.

⚠ **Whichever is chosen, `detect.h`'s DETECT_SAT_CODE and the dTP9 clip table in
BENCH_P3_DETECT.md must change in the same commit**, or the firmware will keep flagging
saturation at the wrong level.

### Verify

With the beam at 25 % duty, scope `TIA_Out` and compare against `capture 0x04`. The scope
should show the off-level around 3.8 V while the ADC reads 4095. If they agree, the fix worked.

---

## CR-17 — 🟡 The detection decision node has no test point

### Why

`Net-(U12B-OUT2)` is the signal the comparator actually thresholds and the node the ADC
refinement measures. It is the single most important node in the detection chain, and it is
**the only one in that chain with no test point**:

```
U15.3 (+ input) -- Net-(U12B-OUT2) -- U12.7
                                   |- R101.2  (27K feedback)
                                   |- R102.2  (1K to ADC5)

U15.2 (- input) -- Threshold_DC -- TP8        <- has a test point
```

So the **threshold** can be probed but the **signal it is compared against** cannot. Today the
only access is a resistor pad (R102 pad 2 or R101 pad 2) identified by continuity to U15 pin 3,
or U12 pin 7 on a TSSOP-14.

For comparison, TP3 exists for `Net-(U7-E1)` and TP4 for `CurrentSense_ADC` - both less
central to the board's purpose.

### The change

**One test point on `Net-(U12B-OUT2)`.** Same 1.0 mm THT pad as TP1-TP10, placed near TP8 so
the two comparator inputs can be probed together with a two-channel scope. (Placement and pad
rules: CR-24.)

That single addition makes the detection decision directly observable: signal, threshold, and
the margin between them, live.

### Why it matters more than a convenience

ADC5 is this node **through R102 with a D14 clamp**, i.e. a copy truncated at 3.3 V (CR-16). So
without this test point there is **no way to observe the true comparator input at all** - not
by firmware, not on the bench. Every conclusion about detection margin currently rests on a
clipped copy.

---

## CR-18 — 🟢 Closed: keep stock `C84 = 2.2 nF` (`2.41 kHz` HPF) & current `U17` gain

### Historical question (2026-08-31)

A clap test measured 45 % of its energy below `2.41 kHz`, raising the question of whether
raising `C84` (`2.2 nF` → `4.4–10 nF`) would help soft putts and chips (`BENCH_P5_P7_MIC_CAMERA.md`
Phase 5).

### Silicon-verified A/B verdict (2026-12-21)

Simultaneous A/B capture comparing **Board 1** (`C84 = 4.4 nF`, `1.21 kHz` HPF, `50 ksps`) vs
**Board 5** (`C84 = 2.2 nF`, `2.41 kHz` HPF, `125 ksps`):

- Putts (`N = 4`, `2.28–8.12 mph`) and soft lofted chips (`N = 3`, `9.37–12.24 mph`, `26–29°` VLA)
  are all **`< 0.65 ms` high-frequency broadband clicks**: **`65–81 %`** of putt energy and
  **`53–74 %`** of soft-chip energy sit in `10–25 kHz` (only `1.8–2.4 % < 1.2 kHz` on putts and
  `5.8–7.9 % < 2.4 kHz` on chips).
- Lowering `C84` from `2.2 nF` (`2.41 kHz`) → `4.4 nF` (`1.21 kHz`) gave only **`+2.9 %..+8.4 %`
  (`+0.3..+0.7 dB`)** peak gain on real shots — offset by **`+5.7 %` higher noise floor (`~0 dB`
  net SNR)** — while boosting a low-frequency floor tap (`#02`, `20.6 % < 2.4 kHz`) by **`+13.7 %`**.
- Stock Board 5 (`2.41 kHz`, `125 ksps`) matched Board 1 on `q28` (`180` vs `184` counts,
  `lead = 24.06 ms`) and read **`1.5–2.5×` louder** on chips `q31`/`q33` (`27`/`17` vs `11` counts).

### PCB v5 decision & firmware follow-up

- **No hardware change (if keeping `U16` per `CR-34`):** **keep stock `C84 = 2.2 nF` (`2.41 kHz`
  HPF) and current `U17` gain** (drivers already reach `2,043–2,044 / 2,047` counts full scale on
  Board 5).
- **Firmware follow-up (`FW 1.83+` backlog, not analog HPF):** missed `onset_valid` on slow putts
  (`q27` `3.87 mph`, `102` counts on B1 → `4` on B5) and soft chips (`q31`/`q33`, `27`/`17` counts
  on B5 vs `onset_thresh = 32`) is purely firmware — (1) latch streaming `O(1)` mic peak/timestamp
  over `~200 ms` so `< 10 mph` impacts (`40–175 ms` before `t_fall`) don't scroll off the
  `32.74 ms` DMA ring snapshot, and (2) replace/augment `onset_thresh = 32` with a
  `0.5–1 ms / 30 ms` causal `STA/LTA` energy detector (quiet max `1.41`, `11`-count chips
  `4.3–5.4`, `18–21`-count `2.3 mph` putts `9.6–10.6`).

---

## CR-19 — TIA feedback resistor and capacitor values

### Why

Requested for the next board revision on **2026-09-30**.

### The change

- Change the **TIA feedback resistor R80 to 120 kΩ**.
- Change the **TIA feedback capacitor to 1.5 pF**.

The current schematic uses C68 and C70 in series for the feedback capacitance. Confirm the
updated capacitor topology and component allocation when implementing the 1.5 pF target;
do not apply that value to both existing capacitors without checking the resulting
feedback capacitance.

### Existing-board rework with the owner's available parts

[REWORK_ORIGINAL_BOARDS.md](REWORK_ORIGINAL_BOARDS.md) gives the step-by-step plan:
**162 kohm in parallel with R80 470 kohm gives 120.475 kohm**; add **2 pF C0G/NP0 in parallel
with each original 1 pF C68/C70**, making two 3 pF sections in series, **1.5 pF total**.
Keep the original three parts; remove incompatible earlier parallel rework first.
This approximates the requested 120 kohm / 1.5 pF target with the available inventory;
the exact assembly is **not yet bench-accepted**. The same plan includes CR-23's gate hold.

### Firmware impact

Recheck detector gain, demodulator phase calibration, and detection thresholds against the
revised feedback network. Update revision-specific hardware references and bench expectations
when the schematic changes.

### Verify

Check the revised schematic and BOM for the 120 kΩ / 1.5 pF targets, then measure TIA
stability, carrier response, and detection margin on the new board.

---

## CR-20 — Reduce the on-board green LED brightness

### Why

The on-board green LED is too bright; brightness reduction was requested on **2026-09-30**.
This request concerns the board indicator, not the external panel ring LED.

### The change

Reduce the green LED's drive current while keeping it clearly visible as an indicator.
Select the revised current-setting component value during the board revision design;
no specific brightness or resistor value has been requested.

### Firmware impact

None expected for a hardware current reduction. This does not replace the separate ready
LED / PWM-channel change in CR-01.

### Verify

Compare the indicator with the current board under the same supply and lighting conditions.
Confirm reduced brightness and clear visibility.

---

## CR-21 — 🟡 Test points on the strobe drive chain, away from +12 V

### Why

The clamped strobe pulse (U5 Q, net `Net-(U5A-Q)`) has **no test point**. Its only exposed
copper is U5 pin 5 (0.35 mm pad, 0.5 mm pitch) and **R61**, an 0805 0 Ω link that sits in U8's
decoupling: R61 pad 2 is **0.58 mm** from GND (R62.1) and **0.75 mm** from +12 V (C54.1, 4.7 µF);
pad 1 is 0.68 mm from GND (R65.1) and 1.15 mm from +12 V. On **2026-10-05 a hand-held probe on
R61 sparked on board 2** (see `PROGRESS.md` §6). A slip from R61 onto C54.1 puts 12 V on U5's
3.3 V output. The Q10 gate (after U8, up to 12.6 V) has the same problem, at R64. This is the
same class of finding as CR-17 (no test point on the comparator node).

### The change

Add test points, each with **≥ 1.5 mm clearance to any other exposed copper** and a nearby GND
point for a probe ground (the consolidated plan for the whole board is CR-24):

- **TP on `Net-(U5A-Q)`** (U5 Q, 3.3 V logic) — the U5 clamp measurement.
- **TP on `Net-(Q10-G)`** (Q10 gate, 0–12 V) — U8 drive level and edges.
- Optionally **TP on `Strobe_Pulse`**, which today is probed at R57.
- **A GND test point within ~5 mm of TP3 and TP4** (added 2026-10-08, data below), and move
  **TP3 away from C56's +12 V pad** (0.59 mm today). The board's only GND test point, TP1, is
  **72 mm** from TP3 with the LM5157 boost between them. Grounding the scope there put ±70–85 mV
  of boost bursts on TP3 (`PROGRESS.md` §6 2026-10-07); on TP4 that reads as ±0.6 A of apparent
  strobe current. Today the workaround is soldered leads on R66's GND pad
  (`BENCH_P6_STROBE.md` 6c, "Leads to solder").

### Firmware impact

None.

### Verify

Each test point is reachable with a 10× scope probe and a ground spring without touching
another pad. 6a.1 can be run with only clip leads on test points.

---

## CR-22 — 🟡 Thermal relief on pads in copper pours

### Why

Every copper pour on this layout connects to its pads **solid** (zone pad connection "yes"),
including the inner GND (In1) and +5V (In2) planes. A solid connection to a large pour sinks
the iron's heat, so a hand-soldered joint can look acceptable and still not wet the pin.

On **board 1, 2026-10-13, both J3 pins were cold** (`PROGRESS.md` §6):
- C26 read 36 V while the J3 screw read 7 V.
- Two 6c staircases ran with the LED bank open-circuit.

The owner reports that the pours make these joints hard to solder. `BRINGUP_NEW_BOARD.md` §1
now inspects them on every board.

### The change

- **Thermal relief for through-hole pads** in every pour (zone properties → pad connections →
  thermal reliefs, or per footprint).
  - Size the spokes for the current: J3 carries the ~9 A strobe pulses (2 strings × 4.5 A), and
    J1 the board's input current.
  - The fill's default spoke (0.508 mm) is a thermal-pad default, not a current rating.
- **SMD power pads that are reflowed may stay solid** where the heat path matters: Q9's tab,
  the LM5157 and U3 exposed pads. Note that on the assembly drawing, so nobody hand-solders them
  without preheat.
- Do it with **CR-06** (larger terminals for the +5 V input and the strobe output): both touch
  J1 and J3.

### Firmware impact

None.

### Verify

- The zone fill shows spokes on every through-hole pad in a pour.
- A hand-soldered J3 wets through to the far side with an ordinary iron.
- The §1 joint inspection passes on the first board built.

---

## CR-23 — 🔴 Q9's gate floats up for microseconds at each turn-on, so every pulse overshoots

### Why

Measured on board 1, 2026-10-13 (`PROGRESS.md` §6), with single 20 µs pulses and the Saleae on
TP4:

| gate | TP3 | turn-on peak | sag | settled |
|---|---|---|---|---|
| 21 % | 2.08 V | 0.34 A at 0.5–1 µs | 0.04 A at 7–9 µs | 0.10 A from ~9 µs |
| 24 % | 2.38 V | **3.3 A for ~2.5 µs** | 0.34 A at 7–8 µs | 0.72 A from ~9 µs |

- TP3 (AC-coupled, 200 mV/div) rises by **more than 0.7 V** at turn-on and holds ~2 µs. It falls
  ~0.2 V below its setpoint by ~7 µs, then snaps back, mirroring the current.
- A 50 µs pulse showed one recovery, then steady current. This is a transient, not an
  oscillation.

**Mechanism** (consistent with every capture; not yet simulated):
- Q9 is a source follower. The 0.135 Ω sense resistor (plus Q10) is meant to limit its current:
  I ≈ (V_TP3 − Vgs)/R. That works only while the gate is held as the source rises.
- U7 (MMDT2227, an unbiased complementary follower inside the LM358 loop; feedback from TP3)
  holds the gate against downward moves, because the NPN conducts. It does not hold it against
  upward ones: the PNP is off across a ±V_BE dead band, and only the LM358 (0.3–0.5 V/µs) can
  bring it in.
  - U7 **can** pull down. The problem is the **transition** into pulling down: U7's dead band,
    plus the LM358's own output-stage crossover when its load current reverses direction.
  - TI documents microsecond-scale recovery for the LM358 in that case, and notes that older
    simulation models omit it (Astra's review, 2026-10-13).
- At turn-on the source rises with the current (3.3 A × ~0.16 Ω ≈ 0.5 V). Q9's ~1.7 nF Cgs
  carries the gate up with it, so Vgs barely falls, and the current runs to Q9's transfer-curve
  value at the full setpoint Vgs.
- After ~2–3 µs the LM358 brings the PNP in and pulls TP3 down. It overshoots low (the sag), and
  the NPN re-engages at ~8–9 µs.
- The ~+3 V TP3 kick after turn-off is the same one-sidedness.

**Consequences:**
- §15's 5–20 µs strobe pulses sit inside the transient.
- At the 9 A setting (TP3 ≈ 4.5–6 V) the turn-on current would be limited only by Q9 at that
  Vgs and by the LED strings, ballast and wiring: plausibly tens of amps for microseconds.
- The firmware's 13 A peak check acts after the pulse, and U5 limits width, not amplitude.
- Board 1's 6c Step 3 stopped at gate 24 % for this.

### No rework hook on the board

- Every part in the gate drive is fitted. There is **no DNP footprint and no 0 Ω link** between
  the LM358 and Q9's gate.
  - The only 0 Ω on the strobe sheet is R61, in the pulse path (U5 Q → U8).
  - The board's DNP options (C9, R11, R98) are elsewhere.
- U6B, the LM358's second half, is unused but tied off in copper (+ to GND, − to its output).
- Usable points:
  - Q9's gate lead and its 2.2 × 1.2 mm pad;
  - R63 (0402, 47 Ω);
  - R66's GND pad, where the G1/G2 leads already are;
  - TP3, but it is the follower output, on the **loop side** of R63.
- Neighbours to respect:
  - **R67 sits 0.65 mm from Q9's gate pad.** Its pads are GND and `PWR_LowSideD`, and a bridge
    across R67 bypasses Q10 and the sense resistors.
  - Three VIR (36 V) vias are ~1.8 mm below-left of the gate pad.

### Options considered

| Option | Fixes the root cause? | Parts (JLC) | Risk | Verdict |
|---|---|---|---|---|
| **A. Gate-hold capacitor** at Q9's gate, behind R63 | **Yes**: divides every charge the gate receives by ~500 | +1 MLCC (1 µF 0805 X7R, C28323, already on the BOM) | Loop stability (modelled below); setpoint changes slow from µs to ~0.1 ms (firmware already waits 20 ms) | **Recommended**, for the rework and the next board |
| B. Class-AB bias for U7 | Partly: removes the dead band | +2–4 basic parts; impossible on board 1 (U7's two bases are one copper node) | Bias current must fit the ~5 mA +12 V shunt (CR-07); the gate can still move at edges | Not needed with A |
| C. Passive gate pull-down | Only at a few mA (to sink the bootstrap charge in < 1 µs) | +1 resistor | The +12 V rail has ~5 mA in total (R15 4K7 from VIR) | Rejected |
| D. Faster op-amp, same footprint | No: it shortens the dead-band crossing, but the gate still floats | Extended part | A capacitive load inside a faster loop | Rejected |
| E. Current-mode loop (feedback from TP4) | Changes the problem | Fast op-amp (extended), compensation | **Windup**: with Q10 open between pulses the loop saturates, and the gate starts each pulse at the rail | Rejected |
| F. Firmware only | No | — | The gate is a DC node; firmware cannot act within a pulse | Rejected (the readback fix is still needed) |
| G. Cascode MOSFET above Q9 (gate at a fixed DC) | No: it stops the drain swing coupling into Q9's gate (Miller), but the dominant push is the **source** rising with current. At turn-on the drain swing actually pulls the gate the other way. | +1 power MOSFET (D-PAK) and a bias network | Its own gate would need holding too | Rejected for this problem (it would share Q9's dissipation, a separate topic) |
| H. Discrete transistor amplifier replacing U6A/U7 | Only with >5-10 MHz loop bandwidth around a 1.7 nF gate and class-A/AB bias | Several transistors and resistors | Stability; bias current against the ~5 mA +12 V budget; Vbe drift on DC accuracy | Rejected: the gate's correct value is DC, so this is a charge-storage problem, not a gain or speed problem |

### What U7 is for, and why it can go

- U7 is a unity-gain current booster between the LM358 and Q9's gate. Its NPN pushes up from
  +12 V and its PNP pulls down to GND. The loop's feedback from TP3 corrects its ~0.6 V drop at
  DC.
- The design note calls it "a complementary emitter-follower inside the loop". The usual reasons
  for such a stage are more gate current than the op-amp gives, and keeping the op-amp from
  driving ~1.7 nF directly.
- **But this gate never needs to move fast.** The setpoint is filtered by the 2.62 ms DAC ladder
  and changes only between bursts.
- And with no bias, only one of its transistors conducts at a time, with a ~1.2 V dead zone
  between them. That dead zone is what lets the gate float during the pulse edge.
- With C_hold, the capacitor supplies every fast charge, and U7 has nothing left to do.
  - Removing it saves an extended part, removes the dead zone, and lets the gate reach a true
    0 V (U7's PNP leaves ~0.6 V).
  - The risk is the LM358's unspecified output resistance. Hence R_iso >= 100 Ohm, the
    "fit exactly one" footprints, and the board-1 stage-2 test before committing.
  - Keeping U7 is also fine (modelled 76-86 deg with C_hold): a cost and simplicity choice, not
    a safety one.

### Why option A works

With C_hold from the gate to the sense-resistor ground, any charge pushed into the gate moves it
by ΔQ / C_hold instead of ΔQ / ~1.8 nF. That covers the bootstrap through Cgs as the source rises,
the Miller charge through Cgd as the drain moves, Q10's edge, and L·di/dt pumping.

Residual errors at 9 A, with ~0.6 µF effective (X7R at bias). 1 mV on the gate is ≈ 4 mA at 9 A,
with gm ≈ 10 S and 0.16 Ω of source resistance.

| Mechanism | Charge | Gate moves | Current error at 9 A |
|---|---|---|---|
| Source rises with current (1.44 V × 1.5 nF) | 2.2 nC | ~4 mV | ~15 mA |
| Source idle level (~3 V) collapses at turn-on | ~4.5 nC | ~8 mV **down**; recovers through R63 (τ ≈ 30–50 µs) | ~30 mA |
| Drain swing (~8 V × ~0.2 nF) | ~1.6 nC | ~3 mV | ~10 mA |
| L·di/dt pumping | a few nC | ~5 mV | ~20 mA |

- The total is ≲ 20 mV, about 1 % at 9 A. **These are predictions, not a demonstrated worst
  case.** (Astra's review, 2026-10-13.)
  - The budget covers charge coupled through the MOSFET only. The driver can also charge C_hold
    through R63 while TP3 is disturbed: 0.7 V at TP3 for 3 µs would move 0.6 µF by ~71 mV.
  - With the gate held, TP3 should no longer swing like that, but this must be measured, not
    assumed.
  - Signs differ by row: the source rising pushes the gate up, its collapse pulls it down.
- Measured today: **≥ 0.7 V** at 24 %. U7's PNP only clamps the gate at about +1.15 V (its dead
  band).
- The fix does not depend on which injection path dominates.

**Effect on pulse edges: none.** (Owner's question, 2026-10-13.)
- Q10 makes the edges. Q9's gate only sets the pulse height, and it is meant to sit still at a
  DC level between bursts. C_hold just makes it sit still.
- **Rise:** Q10 switches in ~50 ns. With Q9's gate held, Q9 is briefly over-driven at turn-on
  (its source starts at its idle level), so the current climbs as fast as the LED loop allows,
  di/dt ≈ headroom / L. At 9 A, ~10 V of headroom over ~0.3-1 µH of loop gives an estimated
  0.3-0.9 µs. Twisted, short leads lower L.
- **Fall:** when Q10 opens, the bank current freewheels through D10 against the LEDs' own
  forward voltage, so it falls in ~0.1-0.3 µs. Q9's gate is not involved.
- **What it does change:** the flat top. Today it carries the 3.3 A spike and the sag to ~9 µs;
  with C_hold it should be flat from the end of the rise. Pulse-to-pulse repeatability in bursts
  improves too, since each pulse moves the gate a few mV and it recovers in ~50 µs.
- **The only thing it slows is a setpoint change:** from µs to ~50-100 µs. The firmware changes
  the gate only between bursts, and waits 20 ms.
- **Minor:** Q10 now also discharges Q9's source node through Cgs at turn-on (~3 V × 1.5 nF ≈
  4.5 nC). That is a ~0.1 A blip lasting tens of ns, invisible to ADC0.

### Loop stability (small-signal model — predictions only)

A linear model. **It omits U7's dead band and the LM358's output-stage crossover, which is the
behaviour being fixed.** Its numbers rank the options; only the bench decides.

**Model (assumptions, not measurements):**
- LM358: GBW 0.7–1.1 MHz, with a second pole set for ~60° unity-gain margin.
- U7's NPN: r_e = 26 mV / (V_TP3 / 30 kΩ).
- Load: the 30 kΩ divider ∥ (R63 + C_hold + ~1.7 nF of gate).
- Feedback: β = 1/3.

| Capacitor | Where | Phase margin over TP3 = 1–9 V |
|---|---|---|
| none (as built) | — | 31–69° (lowest at low TP3); consistent with 6b's pass |
| 100 nF | Q9 gate (behind R63) | 39–77° |
| 470 nF | Q9 gate | 65–84° |
| **1 µF** | **Q9 gate** | **76–86°** |
| 2.2 µF | Q9 gate | 83–87° |
| 1 µF | **TP3, with no R63 in between** | **1–4°: it would oscillate** |

- **Predicted:** bigger is better, as long as R63 sits between the loop and the capacitor. The
  R63·C zero then falls below the loop crossover.
- **Never fit it at TP3.**
- A 1X probe on TP3 (~130 pF) changes nothing.

### Board-1 rework (a bench test of option A)

- **Part:** 1 µF X7R 0805, ≥ 25 V. C24's part (Samsung CL21B105KBFNNNE, 50 V) is ideal.
  470 nF–2.2 µF X7R is **predicted** to work (unverified); do not go below 470 nF, and do not
  use Y5V.
- **Board state:** unpowered (PSU and USB off), VIR < 1 V at C26.
- **Keep U6, U7 and every resistor unchanged** for this first experiment.
- **Gate end:** a short 30 AWG wire soldered to the top of Q9's **gate lead** (the D-PAK lead
  nearest TP3 and R63), close to the body and away from R67.
- **Ground end:** the capacitor's other terminal soldered to **R66's GND pad** (the pad with
  G1/G2, farther from Q10). Wire ≤ 20 mm.
- **Do not use R67's pads**, and keep clear of the VIR vias below-left of the gate pad.
- **DMM before power:**
  - Q9 gate → G1 reads like a capacitor (low, then climbing), not a short.
  - R67, pad to pad, still reads ≈ 56 kΩ.
  - Q9 gate → Q9 source does not read ~0.
- **Verification (revised after Astra's review):**
  1. **Dry, J3 disconnected:** 6b's TP3 stability check, plus **command settling**. With DC
     coupling on the **gate node** (the capacitor junction), record:
     - its response to a setpoint step;
     - its decay after `strobe gate 0`: the voltage at 20 ms, and the time to < 0.1 V.
  2. **Loaded:** 6c Step 2, then re-climb from gate 3 in 3 % steps.
     - **Gate each step on the measured peak current:** stop at a peak > 2x the settled level,
       or > 2 A.
     - 24 % is **not** a pre-cleared level; the modified circuit's transient is unknown.
     - 24 % stays the ceiling until the readback fix.
  - **Probes** (attach with the board unpowered; short grounds on the R66 GND pad):
    - first the **gate node and TP4** together;
    - then **TP3 and the gate node** together;
    - DC coupling for absolute gate voltage and shutdown.
  - **Instruments:** the Saleae Logic Pro 8 analog channel and the TDS on 1X probes are both
    only ~5–6 MHz. For anything faster (the edge spike), use a compensated 10X probe after
    PROBE CHECK, or the MSO54B.
  - **Pass, judged on the gate node and TP4:**
    - the gate holds steady through the pulse;
    - no turn-on overshoot;
    - the current settles within ≤ 2 µs;
    - the 10-90 % rise is no slower than before;
    - no HF oscillation.
  - **The edge spike is investigated, not excluded.** Compare it with the pre-rework captures.
  - **TP3 is secondary:** R63 deliberately lets TP3 and the gate behave differently.
- **Optional second stage, only after stage 1 is understood** (tests the next-board circuit):
  - Remove U7, and bridge a base pad to an emitter pad with **0 Ω** (pads 2 and 1 are adjacent;
    do not touch pad 3, GND, or pad 6, +12 V).
  - TP3 then *is* the op-amp output. R60 senses before R63, and R63 acts as R_iso (47 Ω,
    against the proposed 100 Ω). That is the next-board circuit.
  - **Correction:** I first wrote 100 Ω here. That would put R60's sense point after the new
    resistor, which is a different circuit (Astra's review).
  - Recheck the zero-command decay: without U7, the LM358 sinks only ~50 µA near 0 V.

### Recommended change for the next board

1. **C_hold:** 1 µF X7R 0805 (C28323, already on the BOM) from Q9's gate to the sense-resistor
   ground, ≤ 3 mm from the gate pin, with its own via to the R65/R66 GND copper.
2. **R_iso = 100 Ω** (basic 0402) between the driver and C_hold, taking over R63's role. Add a
   **0 Ω gate-stopper footprint** between C_hold and Q9's gate; fit 2.2–4.7 Ω only if HF
   oscillation appears.
3. **Drop U7** (MMDT2227, an extended part). Drive R_iso from the LM358's output, and take the
   R60/R59 feedback from the op-amp side of R_iso.
   - **Why R60 senses before R_iso:**
     - Sensing after it would put the 1 µF directly at the feedback point, with nothing to
       isolate it. That is the same failure as fitting the capacitor at TP3: predicted to
       oscillate.
     - No DC current flows through R_iso (the gate and C_hold draw none), so the gate still
       sits at exactly the regulated voltage.
     - The two nodes differ only for microseconds during a pulse, and holding the gate through
       those microseconds is C_hold's job.
   - Modelled phase margin: 78–87° for an LM358 output resistance of 100 Ω–3 kΩ, with R_iso
     100–220 Ω. A prediction; the LM358's crossover is not in the model.
   - Fallbacks, in order: keep U7, then a faster op-amp. A true current-feedback loop stays an
     option, but it needs deliberate handling of the interval when Q10 is off.
   - **Fit-one footprints:** U7's footprint is DNP, and a 0 Ω from its base net to its emitter
     net is **fitted** by default. To fall back, fit U7 and remove the 0 Ω.
4. A DNP footprint for a compensation capacitor across R60 (op-amp output → inverting input).
5. **Test points** (the full plan for the board is CR-24):
   - **Keep TP3 on the feedback node** (the op-amp output, before R_iso). Its meaning, 3 × the DAC
     voltage, stays the same, so the firmware's "TP3 ... V" messages and every bench procedure
     stay valid.
   - **Add a new test point on the held gate node** (after R_iso, at C_hold). That is the node
     that sets the current, and the one the acceptance checks use.
   - Add a GND test point within ~5 mm of both, and keep TP3 away from +12 V pads (CR-21; today
     it is 0.59 mm from C56).
   - Topology:
     ```
     LM358 out -> [U7 DNP | 0R fitted] -> TP3 (R60 feedback taps here) -> R_iso 100R
         -> gate node (C_hold 1 uF to sense GND; new gate TP) -> R_stop 0R -> Q9 gate
     ```
6. **LED-bank leads:** a tightly twisted pair, as short as practical. On 2026-10-13, twisting
   cut the turn-on edge spike from 72 to 35 mV and the turn-off lobe from −74 to −22 mV
   (`PROGRESS.md` §6). Specify it in the harness drawing alongside CR-06.

**Net BOM against today's board:**
- −1 extended part (MMDT2227, C41375117).
- +1 placement of C28323, already on the BOM.
- R63's value changes from 47 Ω to 100 Ω: one new basic line.
- +2 0 Ω placements (R_stop and the U7 bypass). Reuse R61's 0805 0 Ω line (C17477) if the
  footprints allow.
- All basic parts, so no new setup fee, and the extended-part fee is saved.

**Trade-off accepted:** the settled current still depends on Q9's Vgs, which drifts with
temperature. The firmware's per-pulse readback and `strobe cal` correct for that. Only a
current-mode loop would remove it, and that brings option E's problems.

### Firmware impact

- The readback fix (`PROGRESS.md` §9, "Half-peak threshold") is still required. It is
  independent of this change. It was written 2026-10-15 and is under review.
- **`DAC_SETTLE_MS` (20 ms, sized for the 2.62 ms ladder):**
  - With C_hold behind R63, the gate follows the setpoint with an extra ~50 µs (rework) to
    ~100 µs (R_iso 100 Ω), well inside 20 ms.
  - On zeroing, U7's PNP (or the op-amp) pulls the gate to ~0.6 V within ~0.3 ms. The last
    ~0.6 V then decays through R59 + R60 (30 kΩ × 1 µF ≈ 30 ms).
  - **Predicted, not established:** the final tail starts only once the DAC ladder has fallen
    (~3–7 ms after the command, depending on the starting level). So at 20 ms the gate may still
    be ~0.3–0.4 V.
  - Q9's V_GS(th) minimum (1.0 V) is a test point at 250 µA, not an on/off boundary.
  - **Measure the gate voltage and the resulting current after commanding zero** before the
    dry-pulse interlock's "decayed to zero" model is re-derived and reviewed. Recheck if U7 is
    removed.
  - **Measured on board 1, 2026-10-15** (1 µF 50 V X5R, C_eff ~0.5-0.8 µF; U7 fitted; from 30 %):
    - the gate tracks TP3 within ±3 mV;
    - < 1.0 V at 2.8 ms, **0.35 V at 20 ms**, < 0.1 V at ~69 ms.
    - **Confirmed 2026-10-16: no current at that gate voltage.** The staircase read nothing above
      ADC0's 72 mA floor, and nothing on the Saleae, with the gate up to 1.78 V (18 %). Q9's
      fitted threshold is ~2.06 V. The 20 ms dry-pulse interlock is safe on board 1 from any
      level: ~0.4 V at 20 ms after zeroing from 100 % (estimated). `PROGRESS.md` §6, gate
      settling.
- **Board-1 stage 1 verified, 2026-10-15** (`PROGRESS.md` §6):
  - at 24 %, 0.690-0.712 A from 0.1 µs (before: 3.3 A for ~2.5 µs);
  - a ~20 ns rise;
  - the gate node moves +2 to +6 mV;
  - TP3's kicks are gone;
  - the residual ~1 MHz on TP4 is boost pickup (present with Q10 off).
- Large setpoint steps draw C_hold's charge from the +12 V shunt rail (C54, C24 and the rest).
  - A 5 V step costs ~5 µC, a ~1 V sag that recovers in ~1 ms.
  - Live-mode steps are ≤ 0.3 V.
- Dropping U7 does not change the DAC-to-gate relation.
- Re-run `strobe cal` after any change.

### Verify

- Saleae and scope on TP4, at ~1 A and at the 9 A setting: the current is within ±5 % of its
  settled value from ≤ 1–2 µs after the edge (6c Step 3's pass criterion).
- The held gate node moves < ~20–50 mV at turn-on (TP3 is secondary).
- 6b's TP3 stability check passes: no oscillation at static setpoints, no ringing at pulse edges,
  and no HF oscillation at full bandwidth.

---

## CR-24 — 🟡 Test-point plan for the next board

This consolidates the test-point items of CR-17, CR-21 and CR-23, and adds what the bench
phases have needed since. Those CRs keep their reasons; the placement plan lives here.

### Why

Every bench phase so far has had to probe component pads or solder leads where a test point
should have been:

| Where we probed instead | For | Problem | Source |
|---|---|---|---|
| R33 / R57 | GPIO25 `Strobe_Pulse`: the scope EXT trigger and LA timing in every Phase 6 session | a soldered lead; R57's GND pad is 0.38 mm from its signal pad | `BENCH_P6_STROBE.md` 6a |
| R61 pad 1 | U5 Q, the clamped pulse | **a probe sparked on board 2 (2026-10-05)**; the pads are 0.58–1.15 mm from +12 V and GND | CR-21 |
| R64 pad 2 | Q10 gate, 0–12 V | a soldered lead; Q10's gate pin is 0.53 mm from its drain | 6a |
| R66's GND pad (the G1/G2 leads) | a probe ground near TP3/TP4 | the only GND test point, TP1, is 72 mm away; grounding there put ±70–85 mV of boost pickup on TP3 | `PROGRESS.md` §6 2026-10-07; `HANDOFF.md` §8 |
| Q9's gate lead | the held gate (CR-23) | no access at all | CR-23 |
| R102 pad 2 | the comparator + input, the detection decision node | no test point at all | CR-17; `BENCH_P3_DETECT.md` §3.6 |
| D11 pad 1, with TP5 | beam LED current, differential across R73+R74 | a two-probe differential on component pads | `BENCH_P2_BEAM.md` 2b |
| J5 pins 4/6 | a probe ground for the beam area | no local GND | `BENCH_P2_BEAM.md` |
| J3 pin 1 screw, C26 | VIR (36 V) | the screw is the only safe point, and both J3 joints were cold on board 1 (2026-10-13) | `BRINGUP_NEW_BOARD.md` §2; CR-22 |
| J8.2, J8.1, J8.37 | the latched +5 V rail, the Pi's 3V3, the shutdown handshake | covered once a Pi is fitted | `BENCH.md` Phase 1; `BENCH_P8_PI.md` |
| J4.3, J4.7, J4.8 | the camera trigger and strobe lines | covered once cameras are fitted | `BENCH_P5_P7_MIC_CAMERA.md` Phase 7 |
| R11 pad 1 (empty) | the LM5157 SW node | **fine as it is**: the empty snubber pad is a good probe point | `BENCH_P3_DETECT.md` §3.6 |

And some existing test points sit too close to other nets (edge to edge, from the PCB file):

| TP | Net | Problem |
|---|---|---|
| TP2 | +12 V | **1.92 mm from R15's VIR (36 V) pad.** A bridge puts 36 V on the 12 V rail. |
| TP3 | gate setpoint | **0.59 mm from C56's +12 V pad** |
| TP9 | LPF output | ≈ 0.4 mm from U12 pin 9, an op-amp input |
| TP10 | demodulator output | ≈ 0.8 mm from R91 (`Demodulation_PWM`) |
| TP8 | threshold | ≈ 0.45 mm from a GND via |
| TP5 | `Strobe_GND` | the **name** invites a scope ground clip on a switched drain (CR-11) |

### Rules for every test point

1. **Pad:** THT, ~1.6 mm pad and ~0.8 mm drill, so it takes a hook clip or a soldered 30 AWG
   lead. Use **thermal relief** (CR-22).
2. **Clearance:**
   - ≥ 1.5 mm edge to edge to any other exposed copper;
   - ≥ 3 mm from VIR, +12 V and +5 V copper, unless the test point is that rail.
3. **A GND test point within ~5 mm of every analog or fast test point.** Ideally use
   signal/GND pairs 2.54–5 mm apart, so a probe's ground spring reaches.
4. **Named nets.** No `Net-(U7-E1)`-style auto-names.
5. **Silkscreen** the TP number, net name and nominal voltage, e.g. `TP3 GATE_SET 0-10V`.
6. **Cluster by function** (strobe, power, detect, beam, camera/Pi), so a two-channel scope sees
   related nodes together.
7. **No test point where a probe slip is dangerous** (see "Do not add" below).

### Keep, move, rename: TP1–TP10

**Remove: none.** Every existing test point is used in a procedure: bring-up, 6b/6c, and
Phases 2–3. The hazards are fixed by moving TP2 and TP3 and renaming TP5's net, not by deleting
anything.

| TP | Net | Action |
|---|---|---|
| TP1 | GND | **Keep**, as the DMM and clip ground. It must not be used as a scope ground for the strobe or detect areas; the new local GND test points replace it there. |
| TP2 | +12 V | **Keep, and move** it ≥ 3 mm from VIR copper (R15). Add a GND test point beside it. Used in bring-up and 6b. |
| TP3 | gate setpoint (the op-amp output, before R_iso) | **Keep, and move** it ≥ 1.5 mm from +12 V (C56). Rename the net `GATE_SET`. Its meaning (3 × the DAC) is unchanged. CR-21, CR-23. |
| TP4 | `CurrentSense_ADC` | **Keep.** Add the sense-return pair (below). |
| TP5 | `Strobe_GND` (Q11 drain, the beam LED's low side) | **Keep, and rename** the net (`BEAM_LED_K`, CR-11) and its silkscreen. Add a GND test point nearby: today the nearest GND copper is ~4.4 mm away, and procedures borrow J5's pins. |
| TP6 | +2V5 | **Keep.** It shares the detect-area GND test point. |
| TP7 | `TIA_Out` | **Keep.** |
| TP8 | `Threshold_DC` | **Keep**, ≥ 1.5 mm from other copper, with the comparator + input test point beside it (CR-17). |
| TP9 | LPF output (U12C) | **Keep, and move** it ≥ 1.5 mm from U12's pins. Name the net. |
| TP10 | `Demodulated_Signal` | **Keep, and move** it ≥ 1.5 mm from R91. |

### Add

| Priority | New test point | Net | Why | Source |
|---|---|---|---|---|
| **P1** | STROBE_PULSE | `Strobe_Pulse` (GPIO25, between R33 and U5) | the scope EXT trigger and LA timing reference in every Phase 6 session | CR-21 |
| **P1** | U5_Q | `Net-(U5A-Q)` | the U5 clamp measurement; replaces probing R61 (the board-2 spark) | CR-21 |
| **P1** | Q10_GATE | `Net-(Q10-G)` (0–12 V) | U8's drive level and edges; replaces R64 pad 2 | CR-21 |
| **P1** | GATE | Q9's gate node (after R_iso, at C_hold) | the node that sets the current, and the one CR-23's checks use | CR-23 |
| **P1** | SENSE_RTN | GND at R65/R66's low side | a Kelvin pair with TP4, and the local probe ground for TP3, TP4 and GATE; replaces the R66 solder leads | CR-21 |
| **P1** | COMP_IN | `Net-(U12B-OUT2)`, the comparator + input | the detection decision node, beside TP8 | CR-17 |
| **P1** | GND, one per cluster | GND | strobe, detect, beam and power clusters | `HANDOFF.md` §8 |
| P2 | VIR_MON | VIR **through a 10 kΩ series resistor** (basic 0402/0603) | safe access to 36 V for bring-up and burst droop: a slip cannot short VIR. A 10X probe through 10 kΩ still passes µs-scale droop (~150 ns with ~15 pF). | `BRINGUP_NEW_BOARD.md` §2; 6c Step 5 |
| P2 | BEAM_LED_A | `Net-(D11-Pad1)` (the top of the ballast pair) | with TP5, the differential beam-LED current (0.54 V/A) | `BENCH_P2_BEAM.md` 2b |
| P2 | +5V | the latched +5 V rail | the latch and supply-pull tests with a Pi fitted (today J8.2) | `BENCH.md` Phase 1 |
| P2 | CAM_TRIG, CAM_STROBE_0, CAM_STROBE_1 | `D_Cam_Trigger`, `Cam_Strobe_0/1`, after CR-09's level translation | Phase 7 timing with the cameras fitted (today the J4 pins) | `BENCH_P5_P7_MIC_CAMERA.md` |
| P3 | +3V3, +5VA, +1V1 | the rails | bring-up rail checks without hunting for pads | `BENCH.md` 0.5 |
| P3 | COMP_OUT | `D_Comparator` | pairs with COMP_IN and TP8 for comparator timing | Phase 3 |
| P3 | 5V_IN_ADC | the R46/R47 junction (ADC1) | `adc5vcal` and CR-03 checks, by DMM | `BRINGUP_NEW_BOARD.md` §4 |
| P3 | RPI5_SHUTDOWN | the J8.37 net | the Pi handshake with a Pi fitted | `BENCH_P8_PI.md` |

### Do not add

- **No test point on `PWR_LowSideD`** (Q9's source and Q10's drain). A probe or clip slipping to
  GND there bypasses Q10, U5's clamp and the sense resistors; this is the R67 hazard. Diagnose
  that node from TP4 and the GATE test point.
- **No bare test point on VIR.** Use VIR_MON through its series resistor, and the J3 screw for a
  DMM.
- **No test point on the LM5157 SW node.** Keep using R11's empty snubber pad, with a 10X probe
  and a short ground spring.

### Firmware and docs impact

- **Firmware:** none, except that messages naming test points (`strobe gate` prints "TP3 …")
  should use the new net names.
- **Docs to rewrite for the new test points:**
  - the "Leads to solder" table in `BENCH_P6_STROBE.md`;
  - the probe tables in `BENCH_P2_BEAM.md`, `BENCH_P3_DETECT.md`, `BENCH_P5_P7_MIC_CAMERA.md`
    and `BENCH_P8_PI.md`;
  - `BRINGUP_NEW_BOARD.md` §2.

### Verify

- **DRC:** every test point meets the clearance rules, and every analog or fast test point has a
  GND test point within 5 mm.
- **On the first board:** a 10X probe with a ground spring reaches every signal/GND pair, and
  strobe bring-up (6a–6c) needs no soldered leads.

---

## CR-25 — 🟡 The VIR boost goes into hiccup on 9 A pulses of 50 µs and longer

### Why

Measured on board 1, 2026-10-16 (`PROGRESS.md` §6, 6c Step 4b):
- **After a 9 A × 100 µs pulse VIR does not refill.** It sinks a further ~0.9 V at ~7 V/s (the
  R15/D4 bleed) for **~125 ms**, then snaps back.
  - On DC coupling: 36.2 V, then 34.2 V at the lowest, then 36.2 V again, with no overshoot.
- **The setting:** U1 is an LM5157 with MODE = R6 ∥ R7 = 37.5 kΩ, which the datasheet defines as
  "hiccup enabled, spread spectrum enabled".
- **The timing:**
  - 64 cycles of current limit stop the boost for 32 768 cycles (~31 ms at ~1.05 MHz), with SS
    pulled low.
  - C6's 1 µF soft start then needs ~94 ms to climb past FB before switching resumes.
- **Which shots trip it** (Step 5, 2026-10-16): a 9 A load holds the ~0.8 A boost in current
  limit.
  - The boost refills ~0.25 mC in the first ~0.3 ms, then trips if more is still owed.
  - 20 µs pulses (0.18 mC each) never trip it: bursts of them keep VIR flat.
  - 50 µs and 100 µs pulses trip it on the first pulse, and the rest of the burst runs from
    the bank (~600 µF).

### Options (decide together; none is free)

- **Keep hiccup, as now.**
  - Slow-ball bursts run from the bank alone. The bank is sized for that: the slow-ball burst
    sags ~8.8 V (measured) against ~11 V of headroom.
  - VIR is back ~130 ms after a shot.
  - It also caps what the boost takes from +5 V. Document it as the design.
- **Disable hiccup** (MODE 100 kΩ: hiccup off, spread spectrum still on).
  - VIR would refill at the current limit, ~0.8 A out, so ~1 ms after a 100 µs pulse.
  - But the boost then pulls ~7 A from +5 V for that time. That is past a 3 A bench limit, and
    it comes from the rail the Pi shares.
  - Only with a +5 V budget for it, or an input current limit.
- **LM51571** (minimum ILIM 4.33 A instead of 6.5 A): about two thirds of the +5 V peak, and a
  slower refill.
- **A faster restart:** a smaller C6 shortens the ~94 ms.
  - The floor is start-up into ~680 µF. The soft start must stay long enough that the boost is
    not still current-limited when it ends, or it hiccups at power-up.
- **A VIR tap for the firmware** (`PROGRESS.md` Q13) would let it see the sag and wait for the
  recovery.

### Verify

- Scope VIR (DC) after a 9 A × 100 µs pulse: the chosen recovery time, and no overshoot.
- Scope +5 V during the refill: within the budget chosen above, and no UVLO restart.
- Start-up from an empty bank: no hiccup loop.

### Decision (owner, 2026-10-16)

**Keep hiccup (option 1), and add the VIR monitor (option 5, CR-08) with a low-drain
divider.** Options 2–4 are not taken up.

**Measured on +5 V the same day** (`PROGRESS.md` §6):
- The outage is hiccup, not UVLO. +5 V never came near the 4.25–4.72 V UVLO trip.
- **Every refill at the current limit dips +5 V by ~0.30–0.33 V for ~0.28 ms:** once per
  slow-ball shot, and after every pulse of a fast-ball burst (ten in 7.7 ms). The minimum
  was ≈ 4.85 V without a Pi.
- **The Pi shares this rail.** With its own load the dips approach the Pi 5's ~4.63 V
  under-voltage flag. For the next board, consider:
  - local bulk capacitance on the boost input;
  - a lower-impedance 5 V feed (and a PSU that holds its output through ~7 A steps);
  - or a lower switch current limit (the LM51571), giving smaller but longer refills.
  - Phase 8 measures it with the Pi running (`BENCH_P8_PI.md`, first seating).

### Firmware and docs impact

- None for hiccup itself.
- If the refill becomes fast, the burst budget (`BURST_CHARGE_MAX_MC`) and the Step 5
  predictions change.

---

## CR-26 — 🟢 Recovering the RP2354 from a seated Pi

### Why

Any RP2354 reset opens the +5 V latch (R12 pulls Q2's gate low), so a Pi powered by the board
loses its power the moment the RP2354 resets. SWD from a seated Pi and the boot ROM's BOOTSEL
and UART paths all end in a reset, and RUN and BOOTSEL are not on J8 anyway.

Since 2026-10-20 the firmware covers the normal case (`PROGRESS.md` §6, 2026-10-20;
`DEVELOPER_GUIDE.md` §9.4): the Pi sends a new image over the serial link, the board installs it
into the other A/B partition after shutting the Pi down, and the boot ROM rolls back an image
that never buys itself. What it cannot cover:
- **an image that buys itself and then cannot talk on the link** (a broken protocol, a hang
  after init);
- a failed install whose partition the board cannot clear (`INSTALL FAILED: CLEANUP`). That
  needs flash that refuses both programming and erasing.

Only USB recovers such a board today.

### What to change (for a field unit without USB access)

1. **Hold the latch through an RP2354 reset:** a latching gate driver or a small supervisor that
   keeps Q2 closed until the firmware either re-asserts GPIO15 or a timeout releases it. This
   weakens the fail-safe that R12 gives today (the rail opens if the MCU dies), so the hold must
   be bounded in time.
2. **Wire RUN and BOOTSEL (QSPI_SS) to two spare Pi GPIOs**, each through a series resistor,
   so a seated Pi can force BOOTSEL and flash the RP2354 with picotool over its own USB or SWD.

Neither is needed for the update path that exists. Both together are what a board sealed in a
product would want.

### Verify

- With a Pi seated and running, an RP2354 reset (SW2) does not drop the Pi's +5 V, and the latch
  releases by itself if the firmware never comes back.
- From the Pi: BOOTSEL via the new lines, then `picotool load -x`, with the Pi still running.

### Firmware impact

- Boot: re-assert the latch early, within the hold time, when a Pi was powered before the
  reset.
- The `reset`/`bootsel` guards in `cli.c` could then relax. The telemetry's "power cut" count
  would need the hold's own signal to tell a held reset from a cut.

---

## CR-27 — 🟢 J8.17 (the Pi's second 3V3 pin) has no copper

### Why

The schematic puts J8.1 and J8.17, the Pi header's two 3V3 pins, on net `+3V3_Pi5`, which feeds
the Pi-presence divider R45/R44 into GPIO24. The layout routes only J8.1: one F.Cu track from
J8.1 to R45 pin 1. Pad 17 has no track, via or zone.
- `kicad-cli pcb drc` on the `.kicad_pcb` reports it as the board's **only** unconnected item.
- The fab gerbers in `jlcpcb/` (the same content as the zip that was sent) flash pad 17 on all
  four layers, with nothing touching it. Every board of this order has it.

Found 2026-10-30 on board 1: a shunt from J8.15 to J8.17, meant to feed RPI5_ON from the bench
3.3 V on J8.1, left J8.15 at about 0 V (`PROGRESS.md` §6, 2026-10-30).

### Impact

- **With a Pi seated: none.** The Pi's two 3V3 pins are the same rail on the Pi, so J8.1 alone
  carries the presence sense.
- **On the bench:** J8.17 is not a 3.3 V point, even with J8.1 fed. Simulate the Pi from J5.2
  (`BENCH.md` Phase 1b).

### The change

Route J8.17 to J8.1 or to R45 pin 1, on any layer. Before ordering, run the DRC and get
**0 unconnected items**.

### Verify

Bare board: continuity from J8.1 to J8.17. The DRC report shows 0 unconnected items.

### Firmware impact

None.

---

## CR-28 — 🟡 A temperature sensor at the beam LED (D11)

Requested by the owner on 2026-11-11, during Board 4's §6.4.

### Why

**D11 is the hottest part on the board, and it runs closest to its rating.** At 25 % duty its
base reaches 87.5–98 °C, so the junction is at 104–122 °C against a 145 °C maximum (CR-12).

| Board | LED base | Heatsink |
|---|---|---|
| 1 | 87.5 °C | — |
| 2 | 98 °C at 10 min | — |
| 4 | **92.9 °C at the 20-minute plateau** | 68.1 °C |

**That margin depends on things that vary from unit to unit and in the field:**
- the thermal pad and clamping;
- the heatsink's airflow;
- the enclosure ambient. At 40 °C every figure shifts +17 °C (CR-12).

**Today nothing on the board can see it.**
- The only checks are a FLIR at bring-up (`BRINGUP_NEW_BOARD.md` Step 6.4) and the firmware's
  duty ceiling, which assumes a bench environment.
- A blocked vent, a failed fan (if CR-12 adds one) or a hot enclosure goes unnoticed until the
  LED degrades.
- A board shipped to someone without a FLIR, as Board 4 is, has no thermal check at all.

**It also matters for detection.**
- Radiant efficiency falls ~0.3–0.6 %/K, so cold to hot costs 25–45 % of the light (CR-12).
- Detection sensitivity therefore drifts with LED temperature.
- The calibration's "warm" state is a 5-minute timer (Step 9.1), not a measurement. Board 4
  took 20 minutes to plateau: 88.2, 91.5, 92.1, 92.9 °C at 5, 10, 15, 20 min.

### The change

**A digital temperature sensor on I2C, preferred over an NTC.**
- **Every ADC input is already in use** (`board.h`): GPIO40–47 are channels 0, 1, 2, 5 and 7
  (analog), and 3, 4 and 6 (digital functions).
- **An NTC would need two changes:**
  - one of those digital functions moved to a spare GPIO. GPIO43 `RPI5_SHUTDOWN`, a plain
    output, is the easiest. CR-08 wants that freed channel too, for VIR sense;
  - a sixth channel in the ADC round robin. That changes the interleave every other channel is
    timed against: the 500 ksps engine, with its coverage proof.
- **A digital sensor stays outside the ADC engine entirely.** I2C-capable spare pins exist:
  GPIO16/17 (I2C0) or GPIO22/23 (I2C1), all unconnected today.
- **CR-29 puts a housekeeping ADC on the same bus** (2026-11-12). With both, bring-up needs
  no FLIR, scope, LA or DMM.

**Parts:**
- an I2C sensor rated to **125 °C or more** (D11's base reached 104 °C at 30 % on board 1),
  ±1 °C class;
- 2 × 4.7 kΩ pull-ups to +3V3;
- the sensor powered from the always-on +3V3, so it reads with the rail down too.

**Placement:**
- as close to D11's thermal pad as the layout allows, on copper thermally tied to D11's
  island. D11's pad is on +5V, so the sensor sits beside it, or on the bottom-side pour that
  the vias feed (CR-12).
- If CR-12 separates R73/R74 from D11's island, keep the sensor on D11's side.
- **It reads board copper near the base, not the junction.** Junction ≈ reading + offset +
  6–9 K/W × P(D11), where P(D11) is 2.74 W at 25 %. Establish the offset once per design
  against a FLIR reading of the base from the side.

### Firmware impact

A driver: an I2C read at ~1 Hz, and a temperature line in `stat` and `beam`. Then, in order of
value:
1. **Bring-up without a FLIR:** Step 6.4's plateau, read from the sensor.
2. **A hard beam limit:** `beam off` and a fault above a set reading.
   - Prefer off to a duty derate. The demod phase depends on the duty (`cal_duty`;
     `phase_ticks = t_chain − (duty/2)·(TOP+1)`), so a derate would need the phase
     recomputed.
   - The duty ceiling stays the primary control.
3. **Calibration:** "warm" becomes a measured condition, e.g. under 0.5 °C of change in the
   last minute, instead of a 5-minute timer. Record the temperature with `cal demod` and
   `cal model`.
4. **Halt telemetry:** the peak temperature.

### Verify

1. **Bring-up Step 6.4 at 25 %:**
   - read the sensor and the FLIR (base, from the side) every 5 minutes to the plateau;
   - record the offset and the time constant.
2. **The firmware limit:**
   - restrict the heatsink's airflow, or run at the worst-case ambient;
   - check that the limit trips at its set point, with the beam off and the fault readable in
     `stat`.

---

## CR-29 — 🟡 The board measures itself: a guided calibration without a scope, LA, DMM or FLIR

Requested by the owner on 2026-11-12.
- **The guided calibration script waits for this revision.** This revision's five prototype
  boards are brought up by hand with `BRINGUP_NEW_BOARD.md`.
- The script's plan is recorded here, under "The guided calibration", because what it can
  automate depends on this hardware.

### Why

**Bring-up needs instruments a user will not have, and an operator who knows where to put
them.** `BRINGUP_NEW_BOARD.md` covers only per-board work (its Background A), yet it needs:
- **a scope or LA:** Step 5.4 (the latch through a reset), 6.2 and 6.3 (TP5, the U9 clamp),
  and 12.2 part 6 (U5's clamp dry, on soldered leads). Step 2.2 is already optional
  (Background E);
- **a FLIR:** Step 6.4;
- **a DMM:** Steps 2.1, 4.2, 5.2–5.5, 7.1, 12.2 parts 1 and 5, and 12.3.

**Some of those points take no hand-held tip on a powered board:** TP3, TP6, TP9 and TP10
(`HANDOFF.md` §3 rule 8). Without soldered leads they cannot be read at all.

**Every hand reading can be misread or mistyped.** Board 4's TP3 was typed as 8.94 V instead
of 4.94 V, and that started a fault analysis (2026-11-11).

**What varies from board to board is slow, or is already measured another way.**
- DC levels, clamp widths around 120 µs and temperatures need no fast converter.
- The 340–600 ns chain delay comes from the lock-in phase (`cal demod`), not from sampling.
- So the board can measure all of it itself.

**Not proposed, and why:**
- **Ringing checks.** Ringing is set by layout and part values, so every board of a revision
  rings the same unless a part is wrong. Check it once per revision with a scope, on a lab
  board with leads soldered, not per board.
- **A high-speed ADC.** A 1–3 MSPS part is only 2–6× ADC0, and still blind to MHz ringing.
  Capturing ringing needs tens of MSPS on 8 or more pins.
- **More RAM.** Each reading is a few bytes. Image 1.7 leaves about 100 KB of the 520 KB
  free, and 288 KB of the rest is the update staging buffer (`fw_update.h`).

### The change

All three parts use spare pins.
- **13 GPIOs are unconnected:** 13, 16, 17, 20–23, 26, 29, 30, 34, 35 and 38.
- None of them reaches the RP2354's ADC, whose eight pins are all in use (CR-08).

**1. A housekeeping ADC on I2C, with a precision reference.** It goes on CR-28's bus (GPIO16/17
or 22/23).

| Priority | Signal | Replaces |
|---|---|---|
| 1 | **VIR** (36 V), with CR-08's divider rechecked against this ADC's input | Steps 2.1 and 12.3 (the J3 screw); CR-08's VIR sense |
| 2 | **The latched +5 V** (J8.2's net) | the DMM watching the rail in Steps 5.2, 5.3 and 5.5. ADC1 sees only +5V_IN, before the latch |
| 3 | **+5V_IN** | the DMM at J1 in Step 4.2: a second converter on a second reference |
| 4 | **+12 V** (TP2) | Step 2.1 |
| 5 | **TP3**, Q9's gate setpoint | Step 12.2 part 5 |
| 6 | **TIA_Out** (TP7) | Step 7.1 |
| 7 | **+2V5** (TP6) | Steps 2.1 and 7.1 |
| 8 | **D11's average current** (TP5 through an RC) | Step 6.2, together with the lock-in |
| 9, 10 | **TP9, TP10** | Step 7.1. Lowest priority: `cal demod` already reports a clipping stage as `saturated` |

- **The first eight fit one 8-channel part.** A second part at another address on the same
  bus takes 9 and 10.
- **Why I2C, rather than an analog MUX into an RP2354 ADC pin:**
  - **§4 keeps an independent check.** On the RP2354's own ADC, the +5 V safety reading would
    be checked against the same converter and reference it is calibrated with. A second
    converter cross-checks it at every boot, not only at bring-up. It also checks the PSU's
    5.20 V before anything is calibrated.
  - **Nothing moves.** A MUX needs an ADC pin freed (GPIO43, the one CR-08 wants) and a
    channel added to the ADC engine's round robin (CR-28's reason for I2C).
- **The reference:** its error has to be a small fraction of the §4 margin. The latch needs
  5.05 V from a 5.20 V supply, about 3 %. Aim for the 0.1 % class, with a separate reference
  part if the ADC's own is looser.
- **Tap only low-impedance nodes** (op-amp outputs and rails). Put a series resistor at each
  node, so a tap's capacitance or a failed part cannot disturb the circuit.
  - **Never C81 or the TIA input.** HOLD leakage of 50–250 pA already matters there (Step
    7.2). An ADC input or a switch leaks that much, more when warm.
  - Keep the taps' traces away from D12 and the TIA input.
- **VIR's divider:** two resistors in series on the 36 V side, so one shorted resistor cannot
  put 36 V on the ADC.
- **Power it from the always-on +3V3,** like CR-28's sensor, so it reads with the rail down.

**2. Two timing pins into PIO: U5's Q and U9's output.**
- PIO times a pulse to one system clock, 6.7 ns at 150 MHz. The ADC resolves 2 µs.
- They measure U9's clamp (Step 6.3, 109–136 µs) and U5's (Step 12.2 part 6, 118–137 µs) on
  every board. They can also check U5's clamp on every live pulse.
- U5's Q is the pulse at R61 pad 1 today (CR-21). U9 is a 74LVC1G123 (`BENCH_P2_BEAM.md`).
  Confirm U5's part and both supplies at layout, and divide if either is above 3.3 V.
- Put a series resistor at each tap. Choose the pins against the PIO and PWM slice maps
  (`ARCHITECTURE.md` A2).

**3. CR-28's temperature sensor, on the same bus.** One side-by-side run against a FLIR per
revision gives its offset (CR-28's Verify). From then on it replaces Step 6.4's FLIR.

### What still needs the user

The script asks for each of these, then checks the result itself:
- **the PSU:** set it, and switch it off for Step 5.5;
- **J2 and J3:** fit and remove each when asked;
- **the baffle** (§8) and **the calibration card** (§9). If the enclosure fixes where a
  reflector sits, calibrating inside it removes the card search;
- **a look at the pour joints** (Step 1.2, CR-22).

Step 0.1 (R80, the TIA variant) exists for this revision's reworked boards. With CR-19's values
on every board, it goes.

**SW2 is not in the user's flow.** Owner, 2026-11-12: SW2 is never pressed in normal
operation, only by developers. Step 5.4 stays in `BRINGUP_NEW_BOARD.md` as a developer check.
- **Its per-board part is R12,** which holds Q2's gate off while GPIO15 is high-Z in reset
  ("Not solved by anything on this list", above).
- **A self-test with no button, to check at design time:**
  - with no Pi: `on`, then a firmware reset. Every reset source opens the latch (the same
    section);
  - at boot, before the firmware drives GPIO15, read the latched rail twice ~20 ms apart.
    Falling means R12 alone held the latch off. With no Pi, Board 4's rail fell from 5.26 V
    to 1.0 V in 260 ms;
  - **what it cannot see:** a glitch shorter than the gap between the reads. That stays a
    scope check, once per revision.

### The guided calibration

**A host script, `tools/pitrac_cal.py`** (Python 3 and pyserial), runs over USB. The Pi link
cannot carry it: its allowlist has no calibration commands (`link_proto.h`).

| Stage | From `BRINGUP_NEW_BOARD.md` | The user | The script and the board |
|---|---|---|---|
| 1. Unpowered | 1.2 | looks at the J1 and J3 joints | — |
| 2. USB only | 1.3, 1.4, 3.1, 5.1 | plugs in USB | flashes with picotool; `id`, `pins`; no latch on USB |
| 3. Rails and the +5 V scale 🔴 | 2.1, 2.3, 4 | sets the PSU to 5.20 V / 2 A; fits and removes J2 | reads +5V_IN on both converters, then VIR, +12 V and +2V5; trims and saves the scale |
| 4. Latch 🔴 | 5.2, 5.3, 5.5; the self-test for 5.4 | presses the panel button; switches the PSU off when asked | reads the latched rail through each |
| 5. Beam | 6.1, 6.3, 6.4, 6.5 | — | PWM readback; U9's clamp; 25 % until the sensor plateaus |
| 6. Detect chain | 7.1, 7.2 | — | the DC levels; `hpf test` |
| 7. Baffle | 8.2 | fits the baffle | the duty sweep |
| 8. Demod phase | 9.1–9.5 | moves the card as told | "warm" by measurement (CR-28); `cal demod` until 50–70 %; `cal model`; `cfg save` |
| 9. Threshold | 10.1–10.7 | — | all of it, with 10.3's phase search and the vref/Vos solve |
| 10. Strobe | 12.2–12.4 | connects J3 | TP3's setpoints; U5's clamp; the first current; `strobe cal 9` |
| 11. Hand-off | 11 | — | `cfg` checked against the measurements; the report |

**How it behaves:**
- **One action per prompt,** in physical units.
  - The pass bands live in one table in the script, each tagged with its
    `BRINGUP_NEW_BOARD.md` step.
  - Extend `check_doc_links.py` to catch a stale tag.
- **It can send only listed commands.**
  - No `gpio` writes, `wdog`, `bootsel` or `pisim`.
  - `reset` only for the 5.4 self-test.
  - A beam duty over 25 % is refused in code.
  - The strobe runs only in its own stage, under the firmware's live guards.
- **`stat` and `fault` before every stage.** A Pi present, a latched fault or an unexpected
  state stops it.
- **On any failure, Ctrl-C or a lost port:** `strobe live off`, `beam duty 2`, `beam off`,
  `off`, then a check for `STANDBY`. It never retries a failed safety gate and never changes
  a limit.
- **Records** go in `captures/cal_<UID>_<date>/`:
  - every byte to and from the board;
  - `report.md`, the sign-off column with `BRINGUP_NEW_BOARD.md`'s row names;
  - `report.json`.

  `--resume` continues after the last passed stage.
- **Results the script reads:** one `key=value` line per result.
  - These lines are added in the same image as this revision's drivers, so the script does
    not parse prose.
  - The script is tested against recorded sessions in a replay mode, with no board.

**Open, for when it is built:** whether the strobe stage is in the first version, or follows
once the rest is proven.

### Firmware impact

- An I2C driver for the ADC and the sensor: ~1 Hz housekeeping, and readings on demand during
  calibration. A line in `stat`.
- **The +5V_IN cross-check at boot.** It sits on the 🔴 latch path. It needs an owner decision
  first: how far apart the two converters may read, and what the board does when they disagree
  (refusing to latch is the obvious answer).
- VIR before each firing (CR-08).
- PIO pulse-width programs for the two timing pins (`pio_alloc.c`).
- **The 5.4 self-test:** the boot reads happen before GPIO15 is driven. They run only when a
  flag set before the reset asks for them.
- The result lines for the script.
- **Every item touches a safety path:** the latch, the strobe or the beam. Each gets an
  independent review, as usual (`HANDOFF.md` §5 rule 8).

### Verify

On the first board of the revision, a lab board with leads soldered:
1. **Everything side by side.** Run the full `BRINGUP_NEW_BOARD.md` with a scope, LA, DMM and
   FLIR, then the script, on the same board.
   - Every reading agrees within the instruments' accuracy.
   - The timing pins match the LA within 1 µs.
2. **The +5V_IN cross-check trips** on a disagreement injected in a test build.
3. **The 5.4 self-test catches a missing R12.** With no Pi on J8 and R12 lifted, the test
   fails. With R12 refitted, it passes.
4. **The sensor's offset** against the FLIR (CR-28's Verify).

---

## CR-30 — 🟢 Fixed `30 %` beam modulation with `0.5–3.0 A` programmable constant-current LED drive *(superseded by `CR-34`)*

> **Status 2026-12-12 (owner):** Superseded as the preferred Rev 2 beam path by **`CR-34`**
> (`~2.0–2.4 A` separated resistive ballast + `5–42 %` variable PWM duty cycle, zero CC-driver
> BOM). Original `CR-30` analysis is preserved below for reference if a future outdoor-only spin
> ever wants regulated DC `+5 V` draw.

*Requested 2026-12-08 (owner).*

### Why

Today's `/LED Trigger/` circuit (`+5V` → `D11` `VSMA1085250x02` `Vf ≈ 3.4 V` → `R73` `0R27` + `R74` `0R27` 2512 ballast → `Q11` `AO3400A` low-side switch, driven by `GPIO31` → `U9` `74LVC1G123` → `U10` `MCP1416` → `R72` `4R7`) runs `D11` at a fixed `~3.05 A` peak set solely by `(V_5V − Vf) / 0.54 Ω` and varies optical power only by PWM duty (`≤ 25 %` sustained due to `CR-12`).

Replacing the `R73/R74` resistive ballast with a **programmable `0.5–3.0 A` constant-current driver** at a **fixed `30 %` duty** (`104.17 kHz`, `2.88 µs` ON pulse) gives:
- **Deletes `R73` and `R74` (`2× 2512`):** removes `~1.45 W` of ballast heat sitting millimetres from `D11` on shared copper at `30 % × 3.0 A` (directly relieving `CR-12`).
- **Regulated, programmable `0.5–3.0 A` current:** eliminates `+5 V` supply-voltage and `D11` `Vf`-temperature current drift, and provides clean phase-invariant indoor/outdoor power scaling without changing duty.
- **Generous `±36°` flat demod-phase plateau (`30 %` inside `U13`'s `50 %` window):** insensitive to a few degrees of phase drift, while keeping average current at `I_avg = 0.30 × 3.0 A = 0.90 A` (`60 %` of `D11`'s `1.5 A` max DC rating; thermal sustainability at `0.90 A` average still depends on `CR-12` vias/heatsink and `CR-28` temp monitoring).
- **Smooth DC draw on `+5 V`:** a buck-stage front end draws `~0.7 A` smooth DC at `30 % × 3.0 A` instead of `3 A` `104 kHz` square waves slamming `+5 V` (`CR-02`).

**Note on `U13` demodulation math (verified from netlist 2026-12-08):** `U13` (`TMUX1219`) switches `U12A` (`+1`/`−1`) at `50 %` duty into the continuous-time 4th-order `15.39 kHz` LPF, so `V_LPF ∝ I_peak × D = I_avg`. Thus `30 % × 3.0 A` and `50 % × 1.8 A` produce the same `V_LPF` and SNR on the current 50/50 demodulator; staying at `30 %` buys the `±36°` phase plateau and `≤ 0.90 A` average-current ceiling rather than an SNR boost per average watt. (To gain an SNR advantage from short high-peak pulses at equal `I_avg`, `U13` would need to become a gated boxcar demodulator that opens during the LED-off dead time.) Also, 2026-12-08 Board 5 tests confirmed varying duty dynamically on the current rev is not worthwhile (`ADC2 = 2.576 V` and `ADC5 σ = 4.51–4.66 mV` stayed flat from dim garage to worst-case open-garage daylight, while far balls dropped to `277` codes at `25 %`).

### The change — topology & verified `Vin ≤ 4.5 V` candidates

**Critical `Vin` constraint:** Board power is **`+5.0–5.2 V`**, which rules out common `6–7 V`-min automotive LED drivers (`LM3409` `6.0 V` min, `TPS92515` `5.5 V` startup / `2 A`, `TPS92641` `7.0 V` min, `TPS92518` `6.5 V` min, `MPQ7200` `6.0 V` min). Also, **do not** PWM-dim an ordinary buck LED driver's slow `EN`/`DIM` pin at `104.17 kHz` — inductor ramp time smears `2.88 µs` pulses into triangles.

Four viable `5 V`-rail architectures (`0.5–3.0 A` at `104.17 kHz`, `30 %` duty, deleting `R73/R74`):

| Option | Part(s) | `Vin` / `Iout` | Approx. qty-1 cost | Notes & caveats |
|---|---|---|---|---|
| **A. Monolithic IFD buck LED driver** | TI **`TPS922054`** *(spread-spectrum OFF; `TPS922055` has SS ON)* | `4.5–65 V` / `4 A` int. FET | **~$2.10–$2.70** *(~$1.10–$1.60 @ 1k)* | `256:1` `ADIM` analog dimming, `f_sw` to `2.2 MHz` (park at `1.667 MHz` = `16× f_c` even harmonic), Inductive Fast Dimming (`150 ns` min pulse). **Verify on datasheet/EVM:** confirm `104.17 kHz` / `2.88 µs` direct `PWM`-pin fidelity and check built-in LED-short protection before attaching an external shunt FET. |
| **B1. Shunt-FET buck controller (mid-cost)** | ADI/Maxim **`MAX20078`** + external FET + `Q11` shunt | `4.5–65 V` / ext. FET `3 A+` | **~$7.40–$7.60** *(IC only)* | Explicitly built for high-frequency shunt-FET dimming (`Vout → 0 V` safe) with `REFI` analog dimming. `Q11` (`AO3400A` or `~5–10 mΩ` DFN FET) shunts `D11` for `< 30 ns` edges. |
| **B2. High-current pulsed buck controller** | ADI **`LT3744`** + external FETs | `3.3–36 V` / `20 A` cont. | **~$13.50–$16.60** *(IC only)* | Purpose-built for fast-pulsed high-current IR/projector LEDs down to `3.3 V`; bulletproof but high BOM cost. |
| **B3. Shunt-FET dual buck (`2 A`/ch note)** | TI **`TPS92519-Q1`** | `4.5–65 V` / `2 A` per ch (dual) | **~$3.10–$4.50** | Explicitly built for high-frequency shunt-FET dimming (`±4 %`). Tops out at `2 A` single-channel (needs `2 A` cap or paralleled dual channels for `3 A`). |
| **C. `4.2 V` buck + strobe-style `Q_reg`/`C_hold` sink** ⭐ *(updated 2026-12-09)* | TI **`TPS62827`** (`4 A` buck @ **`~4.2 V`**) + `5 V` RRIO op-amp + `R_iso` + `1 µF` `C_hold` + logic-level `Q_reg` + `0.10 Ω` `R_sense` + existing **`U9 → U10 → Q11`** | `2.5–5.5 V` / `4 A` | **~$2.30 total** *(~$1.40 buck IC)* | Reuses the **`CR-23`-fixed strobe source-follower** (no `U7`; `Q_reg`'s gate sits at a quiet DC voltage held by `1 µF` `C_hold` while `Q11` makes proven `< 50 ns` edges — **zero** fast-op-amp windup or turn-on spike). `4.2 V` leaves `≥ 0.40 V` `Q_reg` saturation margin above `D11` (`3.4 V`) + `R_sense` (`0.30 V`) + `Q11` (`0.09 V`) at `3.0 A` while cutting linear heat from `1.62 W` to **`~0.72 W`** (`~0.36 W` at `1.5 A`, plus `~0.15 W` buck), deleting `R73/R74`, keeping native series `U9` fail-safe polarity, and drawing smooth `~0.75 A` DC from `+5 V`. Close a slow (`~100 Hz`) average-`V_sense` loop (clamped when `beam off`) or let firmware trim the gate DAC via `CR-29`'s average-current ADC to eliminate `V_GS(T)` drift. |
| **D. Strobe-style `Q_reg`/`C_hold` sink direct from `+5 V`** *(no buck; added 2026-12-09)* | Same **`CR-23`-fixed strobe source-follower** as Option C (`5 V` RRIO op-amp + `R_iso` + `1 µF` `C_hold` + D-PAK/SO-8 `Q_reg` + `0.15–0.20 Ω` `R_sense` + existing **`U9 → U10 → Q11`**) fed straight from `+5 V` | `+5.0–5.2 V` / `3 A` | **~$0.80 total** *(zero inductor / switcher)* | Simplest, lowest-BOM, already-proven circuit on the board: `< 50 ns` edges, native series `U9` fail-safe polarity, drives `Q_reg`'s gate from `+5 V` (never loads the `5 mA` `+12 V` shunt rail, `CR-07`). **Trade-offs vs. Option C:** (1) burns **`~1.62 W`** linearly across `Q_reg + R_sense` at `3.0 A / 30 %` (`~0.81 W` at `1.5 A` indoors) — same heat as `R73/R74`, so place `Q_reg`/`R_sense` away from `D11`; (2) still pulses `3 A` at `104.17 kHz` on `+5 V` (requires generous local MLCC + bulk decoupling at `D11`'s anode, plus `CR-02`'s real `2.5 V` reference); (3) `Q_reg` warms `+35–45 °C` continuously, causing `~+15–25 %` upward `V_GS(T)` current drift if left open-loop — mitigate with slow RC-averaged `V_sense` feedback (`0.30 · I_peak · R_sense`, clamped during `beam off`) or firmware DAC trim via `CR-29`. |

**Mandatory safety checks for every option:**
1. **Shunt-FET fail-safe polarity (Options B1–B3):** Unlike series switching (where `Q11` OFF = `D11` OFF), in shunt-FET mode `Q11` OFF leaves `D11` **ON at `100 %` DC (`3 A`)**. A stuck or idle `GPIO31` (`U9` / retriggerable watchdog) **must disable the buck driver's `EN` pin** so every firmware fault fails to **`0 A`**, never DC current.
2. **Retune `U9` clamp (`74LVC1G123`):** Match the hardware single-pulse limit to `30 %` at `104.17 kHz` (`2.88 µs` nominal) so DC-stuck `GPIO31` cannot cook `D11`.
3. **Thermal pairing:** Keep `CR-12`'s improved `D11` thermal vias/heatsink and `CR-28`'s temperature sensor; `30 % × 3.0 A` (`0.90 A` avg, `~3.06 W` in `D11`) needs lower `R_th` than Board 1/5's `24.5 K/W` (`104 °C` base) for sustained running.

### Firmware impact

- Add LED current-setpoint control (PWM-DAC or I2C DAC sharing `CR-28`/`CR-29`'s bus) with a hard firmware current ceiling (`≤ 3.0 A`), safe low power-on default (beam off at boot), and `cfg` persistence.
- Fix nominal operating carrier duty to `30 %` (updating `BEAM_DUTY_MAX`, `beam_duty_allowed()`, and `beam clamp` test for the retuned `U9` pulse limit; invert GPIO/shunt polarity in `beam.c` if a shunt-FET topology is chosen).
- Keep current/duty changes refused while `shot` is active (`SHOT_ARMED` / `SHOT_SETTLING`), except immediate quench (`beam off` / `0 A`).

### Verify

1. **Pulse fidelity & `+5 V` ripple:** Scope `D11` current (across the `~0.10 Ω` sense resistor) and `+5 V` rail at `104.17 kHz`, `30 %` duty, `0.5 A`, `1.5 A`, and `3.0 A`: confirm flat plateau (`< 5 %` turn-on overshoot — no `CR-23` spike), `< 50 ns` rise/fall edges, and smooth `+5 V` DC draw.
2. **Thermal soak (`CR-12` / `CR-28`):** 20–30 min FLIR soak at `3.0 A / 30 %`; confirm `D11` base stays comfortably below Board 1/5's `104 °C` with no ballast hot spots.
3. **Phase invariance & linearity:** Run `cal demod` at `0.5 A`, `1.5 A`, and `3.0 A` at fixed `30 %` duty; confirm optimal `beam phase` shifts `< 2°` and `ADC5` ball return scales linearly with commanded current.
4. **Fault / watchdog clamp:** Hold `GPIO31` DC high (`beam clamp`) and DC low; verify `U9` / buck `EN` forces `D11` current to **`0 A`** cleanly with zero sustained DC conduction.

---

## CR-31 — 🟢 Optional gated boxcar (`SW_GATE` + `C_hold`) demodulator & Rev 2 detect-chain notes

*Logged 2026-12-08 (owner).* Companion note to `CR-30`, `CR-13`, `CR-14`, `CR-16`, and `CR-19`.

### Why

In the current `/Photodiode Amplification/` sheet (`The_One_Board_To_Rule_Them_All.net`),
`U13` (`TMUX1219`) drives `U12A` as a **50/50 synchronous `±1` chopper** (`+1` for `50 %` of
the `9.6 µs` carrier period, `−1` for `50 %`) straight into the continuous-time 4th-order
`15.39 kHz` Sallen-Key LPF (`R87/R88/C75/C77`, `R90/R92/C78/C79`).

Because the LPF integrates continuously over `100 %` of the period:
- Demodulated output is `V_LPF = (1/T) ∫ (±1)·V_TIA(t) dt = V_peak · D ∝ I_peak · D = I_avg`.
- Whenever LED duty `D < 50 %`, `U13` keeps passing TIA and photodiode shot noise during the
  `(1 − 2·D)` fraction of the period when the LED is dark (and no dark-reference subtraction is
  needed beyond a matching `D`-wide OFF sample).
- Gating off that dead time with a **boxcar / track-and-hold switch (`SW_GATE` + `C_hold`)**
  improves SNR by **`1 / √(2·D)`** at equal average LED current (`I_avg`):

| Operating point (all `≤ 0.90 A` avg LED heat) | Active noise window (`2·D`) | SNR gain vs. 50/50 `U13` | Assessment |
|---|---:|---:|---|
| **`30 %` duty × `3.0 A`** (`0.90 A` avg) | `60 %` | **`1.29×` (`+2.2 dB`)** | Modest — Board 5 already measured `49 σ` on `277`-code far balls in worst-case bright daylight (`2026-12-08`) |
| **`15 %` duty × `5.0 A`** (`0.75 A` avg, `D11` max pulsed `5 A`) | `30 %` | **`1.83×` (`+5.2 dB`)** | **Strong win** — nearly `2×` SNR at the exact same LED heat as today's `25 % × 3 A` |
| **`10 %` duty × `5.0 A`** (`0.50 A` avg, `33 %` cooler) | `20 %` | **`2.24×` (`+7.0 dB`)** *(net `+3.5 dB` vs today at 2/3 power)* | Best for extreme outdoor sunlight *(lower carrier to `~50–70 kHz` so TIA settling fits cleanly inside the `10 %` pulse)* |

### The change (if adopting a boxcar demodulator)

```text
TIA_Out ──▶ U13 / U12A (±1 amp: +1 during D ON, −1 during D dark ref)
              ──▶ [SW_GATE: CLOSED during D ON and D dark ref; OPEN during (1 − 2D) dead time]
              ──▶ R_int ──▶ C_hold (to +2V5) ──▶ unity buffer ──▶ 4th-order Sallen-Key LPF
```

**Design rules — do not shortcut these:**
1. **Never float `U12A.IN1+` (`U13.D`):** Do not try to make `U13` itself go open-circuit at the
   op-amp non-inverting input; `U12A.IN1+` has no DC bias path and will rail. Put `SW_GATE`
   (e.g., `TMUX1208` / `TS5A3159` low-charge-injection SPST) **after `U12A`'s output** driving
   `R_int` into `C_hold`.
2. **Hold on `C_hold`, do not short to `+2V5`:** Opening `SW_GATE` into `C_hold` holds the
   demodulated voltage across the dead time (`V_out = 0.50 · V_peak` instead of diluting to
   `D · V_peak`, giving `1/(2D) = 1.67×` extra pre-`U12B` signal gain at `30 %` alongside the
   `1/√(2D)` SNR gain).
3. **Buffer `C_hold` before the Sallen-Key LPF:** Do not place `SW_GATE` inside `R87/C75`'s
   active Sallen-Key feedback loop; opening the switch would shift or destabilize the filter
   poles.
4. **Strict equal `+1` and `−1` gate widths:** The LED-ON (`+1`) and dark-reference (`−1`)
   closed windows must have **identical duration (`D · T`)** to `< 0.1 %` so steady DC ambient
   and `100/120 Hz` room flicker cancel completely. Drive both `Demod_Sign` (`U13`) and
   `Demod_Gate` (`SW_GATE`) from the same RP2354 PIO/PWM timebase (one spare GPIO, `6.67 ns`
   cycle-exact matching).
5. **Check TIA settling time:** On Board 5 (`R80 = 120 kΩ`, `CR-19`), TIA settling is `< 0.3 µs`
   — ample for `30 %` at `104.17 kHz` (`2.88 µs`). If narrowing to `10 %` (`0.96 µs`), either
   drop the carrier to `~50–70 kHz` or add a short blanking margin inside the gate window.

### Related Rev 2 detect-chain architecture notes (2026-12-08 bench findings)

Recorded here so future spins do not re-derive them:
- **Retiring `U15` (LM393) from shot triggering (`CR-13` / `CR-14`):** Firmware `1.67` (Option B)
  moves detected-shot triggering to a software Schmitt trigger directly on the `125 ksps` `ADC5`
  DMA ring with 2-level clipped-flank FWHM recovery. Once proven on hardware, `U15`, `R103`, and
  the `GPIO44` threshold DAC (`R86/C74/R89/C76/TP8`) become candidates for deletion on Rev 2,
  freeing **`GPIO44` (`ADC4`) and `GPIO46` (`ADC6`)** (which also solves `CR-08`'s free-ADC
  shortage for VIR sense!).
- **Do NOT reduce `R80` below `120 kΩ` or `U12B` (`R101 = 27 kΩ`, `14.5×`) lightly:** On Board 5
  (2026-12-08), `R80 = 120 kΩ` kept `ADC2` completely flat at `2.576 V` (`p-p 112–235` codes,
  `0` saturation) in worst-case open-garage daylight, and `14.5×` `U12B` gain kept far/dim balls
  at `277` codes (`49 σ` above `σ = 5.59` bright-room noise). If unclipped dual-range sensing is
  ever wanted in hardware alongside `ADC5`, tap **`TP9`** (post-demod, post-LPF, `228 mV` =
  `ADC5` full scale, ~`10×` extra headroom) onto a freed ADC pin — **not** raw `ADC2`.
- **Software `I/Q` demod directly on raw `ADC2` (TIA):** Not recommended on the RP2354's internal
  12-bit SAR (`125 ksps/ch` in 4-ch `ARMED` forces `f_c ≤ 31.25 kHz`, loses ~`2` bits of
  dim-ball SNR vs. `~29×` post-demod analog gain, and aliases wideband TIA/`800 kHz` boost noise
  without an analog anti-aliasing bandpass filter). Only worth considering on a future rev if
  paired with an external **16-bit, `1–2 MSPS` SPI/PIO ADC + 2-pole anti-aliasing filter** (or an
  AC-coupled bandpass pre-amp), which would then delete `U13`, LPF, `U14`/`C81`, `U12B`, and
  phase calibration altogether.

### Firmware impact (if CR-31 boxcar is fitted)

- Drive `Demod_Gate` alongside `Demod_Sign` from synchronized PIO/PWM outputs (`beam.c`) with
  identical `+1` and `−1` closed durations matching `D`, aligned to `beam phase`.
- Update `cal demod` / `cal model` for the narrower phase plateau (`±(50% − D)` becomes
  `0°` flat width when `SW_GATE` matches `D` exactly, requiring accurate phase lock or a slightly
  wider gate).

### Verify (if CR-31 boxcar is fitted)

1. **DC / flicker rejection:** With `beam off` under bright `120 Hz` garage lighting, verify
   `ADC5` quiet baseline and `σ` match or beat the 50/50 `U13` baseline (any DC offset shift
   indicates `+1` vs. `−1` gate width mismatch or switch charge injection).
2. **SNR gain check:** Run identical far/dim ball passes at the same `I_avg` comparing 50/50 gate
   (always closed) vs. `2·D` boxcar gate; verify measured `SNR` improves by `~1/√(2·D)` (`~+2.2 dB`
   at `30 %`, `~+5.2 dB` at `15 %`) with zero Sallen-Key ringing on the ball envelope.

---

## CR-32 — 🟡 DC servo ambient-IR sense tap, outdoor sunlight sink headroom, and `850 nm` bandpass filter

*Requested 2026-12-09 (owner).* Pairs with `CR-30` (programmable `0.5–3.0 A` beam current),
`CR-29` (I2C housekeeping ADC), `CR-19` (`R80 = 120 kΩ / 1.5 pF`), and `CR-31` (optional narrow-duty
boxcar for direct sunlight).

### Why

1. **Built-in `850 nm` ambient sensor at `D12` for ~$0 BOM:**
   In steady state, the DC servo (`U11` `OPA4323` integrator `R83 = 1 MΩ / C73 = 330 nF` + unity
   inverter `R84/R85 = 10 kΩ / 10 kΩ`) injects an equal and opposite DC current through
   `R78 = 100 kΩ` into `U11A`'s `+2V5` summing node:

   ```text
   |V_servo − 2.5 V| = I_dc × R78   (100 mV per µA with stock R78 = 100 kΩ)
   ```

   Reading this low-impedance op-amp output with **`beam off`** (at arming / between shots) gives
   the exact ambient IR photocurrent hitting `D12` through its actual baffle and filter — unlike
   the Mira220 cameras, which sit dark/idle in slave trigger mode while armed and view the hitting
   mat through their lenses rather than `D12`'s wide FOV. Reading it with **`beam on`** gives
   `I_amb + I_crosstalk` and warns firmware before the servo approaches its rail.

2. **Photodiode shot-noise physics sets the `CR-30` current scaling law:**
   Steady ambient `850 nm` light does **not** directly shift the demodulated `ADC5` baseline (both
   the DC servo and `104.17 kHz` `U13` lock-in reject DC and `100/120 Hz` lighting flicker), but it
   raises photodiode **shot noise**: `i_n,shot = √(2 · q · I_amb)`. Once `I_amb` exceeds `~1–2 µA`
   (where shot noise overtakes the `0.55 pA/√Hz` `R80 ∥ R78` thermal floor), maintaining constant
   SNR requires scaling `I_LED ∝ √I_amb`:
   - **Dim indoor / garage (`I_amb ≲ 1–2 µA`):** noise floor is flat (Board 5 2026-12-08 measured
     `ADC5 σ = 4.51–4.66 mV` from dark to open-garage daylight). Dialing `CR-30` **down** to
     `1.0–1.5 A` runs `D11` much cooler (`CR-12`), lowers crosstalk, and eliminates close-ball
     `ADC5` saturation while preserving ample far-ball SNR.
   - **Sunlit bay / outdoor (`I_amb = 20–200 µA`):** shot noise climbs `3–10×`, so firmware uses
     `V_servo` to ramp `I_LED` up toward `3.0 A`.

3. **Stock `R78 = 100 kΩ` servo rails at `25 µA` — unsafe for bright outdoor sun:**
   On `+5VA` centred at `+2V5` (`±2.5 V` swing), the servo saturates at
   `I_dc,max = 2.5 V / 100 kΩ = 25 µA`. That is fine indoors and in a shaded garage, but
   `VBPW34FAS` (`7.5 mm²`, `~0.65 A/W`, wide `~780–1050 nm` built-in daylight filter) can reach
   `100–500 µA` in bright sunlight — slamming the servo into the rail and blinding `U11A`.

4. **Do NOT raise TIA `R80` back above `120 kΩ` (`CR-19`) to chase dark-room sensitivity:**
   Although TIA feedback-resistor current noise scales as `√(4kT / R_f)` (`0.37 → 0.19 pA/√Hz`
   from `120 kΩ → 470 kΩ`), parallel `R78 = 100 kΩ` (`0.41 pA/√Hz`) caps the net improvement to
   only **`1.7 dB`** (`0.55 → 0.45 pA/√Hz`), and shot noise dominates above `~0.9 µA` anyway.
   Meanwhile `470 kΩ` gives up **`4×` TIA AC headroom** (`±5.3 µA` vs. `±20.8 µA` peak) and forces
   `C_f = 0.5 pF` (`C68`/`C70` series), where `0.2–0.4 pF` of PCB stray capacitance shifts the TIA
   pole `30–45 %` board to board (`884 kHz` / `< 0.3 µs` settling at `120 kΩ / 1.5 pF` is far
   faster and more repeatable). Keep **`R80 = 120 kΩ / 1.5 pF`** (`CR-19`) and get headroom from
   `CR-16` + `CR-30` (plus an optional `TP9` ADC tap per `CR-31`).

### The change

1. **DC servo ambient-sense tap:**
   Tap the low-impedance op-amp output driving `R78` (or the current-sink sense node below —
   **never** `U11A`'s summing node or `C73`) through a series resistor (e.g. `10 kΩ`) and `0–3.3 V`
   divider into a spare channel of **`CR-29`'s I2C housekeeping ADC** (or a freed RP2354 ADC pin
   once `U15` / `GPIO44,46` are retired).

2. **Optical `850 nm` narrowband bandpass filter over `D12`:**
   Add an `850 ± 20–25 nm` interference bandpass filter in front of `D12` (instead of relying only
   on `VBPW34FAS`'s wide `~780–1050 nm` plastic daylight filter). Cuts broadband solar IR
   photocurrent by `~4–5×`, simultaneously lowering both servo DC current and ambient shot noise.

3. **Higher-headroom DC servo sink (required if outdoor / sunlit-bay use is targeted; choose one):**
   - **Option A — Lower `R78` (simplest):** Drop `R78` from `100 kΩ` to **`10 kΩ`**
     (`I_dc,max = 250 µA`, `10 mV / µA`) and scale `R83·C73` up `10×` to hold the same `~0.58 Hz`
     closed-loop servo corner (`f_servo = f_int · R80 / R78`). Trades `+7.7 dB` dark-room resistor
     noise (`0.55 → 1.33 pA/√Hz` — still small against Board 5's `49 σ` far-ball margin, and
     irrelevant once daylight shot noise exceeds `~5 pA/√Hz`).
   - **Option B — Servo-controlled transistor/FET current sink (best dynamic range):** Replace
     `R78` with a servo-driven NPN or N-FET current sink + emitter/source sense resistor (e.g.
     `1–2 kΩ`). Sinks `> 1 mA` of direct sunlight with near-zero Johnson noise in a dark room, and
     the voltage across the sense resistor gives a clean linear `I_dc` readout (or `V_be` for
     logarithmic multi-decade range).

### Firmware impact

- Sample `V_servo` on the `CR-29` I2C ADC (or freed RP2354 ADC):
  - **`beam off`** (idle / pre-arm): compute `I_amb` in `µA` and report it in `stat` / telemetry.
  - **`beam on`**: monitor servo headroom and warn/fault if `V_servo` approaches within `10–15 %`
    of the rail (prevents silent `U11A` blinding in direct sunlight).
- Optional auto-current policy for `CR-30`: choose `I_LED` (`[0.5 A, 3.0 A]`) from `I_amb` at
  idle/arm time (scaling `∝ √I_amb` above the indoor shot-noise knee, e.g. `1.0–1.5 A` indoors up
  to `3.0 A` in bright sun) — **never** change `I_LED` while armed (`SHOT_ARMED` / `SHOT_SETTLING`).

### Verify

1. **Ambient readout linearity & ceiling:** With `beam off`, illuminate `D12` with a variable
   `850 nm` source (or sunlight) across `< 1 µA` to `≥ 200 µA`; verify `V_servo` tracks `I_dc`
   linearly while `TP7` (`TIA_Out`) stays pinned at `+2V5` with zero DC drift.
2. **Dark-room noise check:** In a dark room with `beam on` (`1.5 A` and `3.0 A`), confirm `ADC5`
   quiet `σ` and far-ball SNR (`≫ 20 σ`) remain healthy with the chosen servo sink option.
3. **`850 nm` bandpass rejection:** Measure `I_amb` and daylight `ADC5 σ` in direct sun with and
   without the narrowband filter; verify `≥ 3–4×` drop in solar DC current and `~2×` drop in `σ`.
4. **Closed-loop `CR-30` scaling:** Verify firmware selects low current (`~1.0–1.5 A`) indoors with
   zero close-ball `ADC5` clipping, ramps smoothly toward `3.0 A` under bright ambient IR, and
   never alters `I_LED` mid-arm.

---

## CR-33 — 🟡 Switched 850 nm IR ready-ball flood LED (for dark-garage P6 & live preview)

*Requested 2026-12-11 (owner).*

### Why

Both Mira220 cameras carry `850 nm` narrowband bandpass filters to reject visible room and
daylight flicker. In a dark garage (overhead LEDs/fluorescents emit almost zero `850 nm`), the
hitting mat is completely dark to both cameras unless the high-current strobe fires.

The `1.72` candidate provides a `shot probe` command and an idle `ch7` tap counter for future
`P6` Ready-for-Hit integration. Its default probe is `10 µs` (`<= 15 µs`, `>= 1.5 s`
interval); dark-garage ball recognition has not been demonstrated by the firmware tests. Pulsed
`<= 0.67 Hz` probes cannot provide a smooth `15–30 fps` dark live WebUI aiming preview, and
relying on an external clip-on IR lamp leaves continuous `850 nm` stray light shining during
optical detection (raising `D12` ambient shot noise and risking `U11A` servo headroom loss).

A small board-controlled continuous `850 nm` flood LED that is **ON only in `WAITING_FOR_BALL`
(`SHOT_IDLE`) and guaranteed OFF before arming or firing** gives smooth dark-garage `P6`
detection and `15–30 fps` WebUI aiming preview with zero optical interference on armed shots.

### The change

Add a dedicated low-power continuous `850 nm` IR ready-ball flood channel:
- **Emitter:** One `850 nm` wide-angle diffused IR LED (target `90–120°` **full** viewing angle).
  Candidate drive range: `100–300 mA` DC, subject to emitter, thermal and photobiological
  safety qualification in the final enclosure. Do not equate LED forward power with
  total board dissipation or assume invisible IR is eye-safe.
- **Power & current regulation:** Fed from the switched **`+5 V`** rail (so standby/rail-down
  guarantees `0 mA`) through a **current-limiting resistor or linear CC regulator** and a
  **logic-level N-MOSFET** low-side switch (use `R_ds(on)` guaranteed at the GPIO drive voltage).
  At `5 V`, `300 mA` the channel takes `1.5 W`; at `Vf = 1.5 V` the ballast/linear stage
  alone dissipates about `1.05 W`. Size and derate it for worst-case supply, `Vf` and ambient.
- **Control pin & fail-safe polarity:** Driven from **1 spare RP2354B GPIO** (e.g., from the
  unconnected pool in `CR-29`: GPIOs `13, 16, 17, 20–23, 26, 29, 30, 34, 35, 38`) with a
  **`10–100 kΩ` hardware pull-down** directly on the MOSFET gate so MCU reset, BOOTSEL, or
  high-Z pad state unconditionally forces the LED **OFF**. Keep it **SIO on/off** (never PWM on
  a slice colliding with `GATE_PWM`, `MOD_PWM`, `THRESHOLD_PWM`, `SYSTEM_READY`, or `IRQ_OUT`;
  see `board.h` PWM slice collision map).
- **Mechanical baffling:** Place and optically baffle the flood emitter from **`D12`
  (`VBPW34FAS`)** so direct PCB/bezel crosstalk cannot hit the TIA even if toggled during bench
  diagnostics.

### Firmware impact

- **SIO on/off driver (`safe_state.c` / `beam.c` or dedicated helper):** Default **OFF** at boot,
  in `safe_state()`, and on every rail-down or fault transition.
- **Mandatory optical interlock:** Force flood **OFF** unconditionally before entering
  `SHOT_SETTLING` or `SHOT_ARMED`, and before starting a probe, camera handshake, or strobe
  from idle. Keep it off through firing and whenever `fault_current() != FAULT_NONE` or
  `!power_rails_ready()`.
- **CLI & Pi-link command (`flood on|off`):** Admitted over USB and Protocol 5 `LINK_CLI`;
  **`on` strictly refused** unless ready-ball illumination is requested, `shot_state() == SHOT_IDLE`,
  `fault_current() == FAULT_NONE`, and `power_rails_ready()`. Always allow `off`.

### Verify

1. **Boot / reset / fault fail-safe OFF:** Confirm with a DMM/scope across the gate pull-down and
   current-sense resistor that the flood LED draws **`0 mA`** through power-on, MCU `reset`,
   BOOTSEL, `STANDBY`, and any latched fault (`FAULT_CAM_TIMEOUT`, `FAULT_SUPPLY_LOST`).
2. **Dark-garage brightness & thermal soak:** In a completely dark garage with `flood on`, verify
   both Mira220 cameras image a golf ball on the hitting mat at **`>= 40–80 DN`** at `25 ms`
   exposure (smooth `15–30 fps` WebUI preview & reliable `P6` ball lock), and confirm `< 15 °C`
   temperature rise on the flood LED / CC driver over a 20–30 min FLIR soak.
3. **Arming optical interlock & zero `ch5` baseline shift:** With `flood on` in `SHOT_IDLE`, issue
   `shot arm` / `shot arm live`; verify firmware forces the flood MOSFET gate to `0 V` before
   `SHOT_SETTLING`, refuses `flood on` while armed, and leaves the settled `ch5` baseline within
   **`<= 2` ADC codes** of a flood-never-enabled control run.

---

## CR-34 — ⭐ Preferred Rev 2 Beam Drive (`~2.0–2.4 A`, `5–42 %` Variable Duty), `5 %` Standby Wake & `0°`-Yaw / Uprange-Angled Light Sheet

*Owner preferred Rev 2 upgrade — logged 2026-12-12 (supersedes `CR-30`'s programmable CC driver).*

### Why

On the existing `50/50` synchronous demodulator (`U13/U12A` + `15.39 kHz` Sallen-Key LPF),
`V_LPF ∝ I_peak · D = I_avg`, so varying PWM duty cycle scales optical signal and average LED
heat almost identically to programmable current control — with **zero extra CC-driver BOM or
bring-up risk**.

Lowering peak `D11` (`VSMA1085250x02`, `1.5 A` DC rating) current from `~3.1 A` to **`~2.0–2.4 A`**
and widening the allowed duty ceiling from `25 %` to **`40–42 %`** improves every operating point:
- **Higher photon efficiency & cooler `D11`:** At `2.0 A` (`Vf ≈ 3.25 V` vs. `3.65 V` at `3.0 A`),
  the same `0.75 A` average current (`37.5 % × 2.0 A` vs. `25 % × 3.0 A`) cuts `D11` dissipation
  by `~11 %` (`2.74 → 2.44 W`) and reduces high-current-density droop (`~10 %` more light/W),
  while moving `~0.3 W` out of `D11` into the separated ballast resistors.
- **Smaller `+5 V` rail ripple:** Cuts `104.17 kHz` switching current steps by `~35 %`.
- **Clean low-duty standby wake (`5–7.5 %`):** At `2.0 A`, `5–7.5 %` duty (`480–720 ns`,
  `0.10–0.15 A` avg, `~0.33–0.49 W` in `D11`) stays **ice cold**, sits comfortably inside
  **IEC 62471 Exempt Group (RG0)** even at `200 mm` (`~30–45 W/m² < 100 W/m²`), stays cleanly
  longer than Board 5's `~300 ns` `120 kΩ` TIA settling time, and detects a **club/hand wave in
  total darkness** with zero ambient light or extra wake sensor.
- **Why cap at `40–42 %` (NOT `50 %`):** On a `50/50` square-wave LO (`U13`), the flat phase
  plateau is `±(25 % − D/2)`. At `50 %` the plateau collapses to `0 µs` and the `~0.3 µs` TIA
  falling tail spills into the `−1` half-cycle; at **`40–42 %`** (`3.84–4.03 µs`), `~0.4–0.5 µs`
  of flat margin remains for TIA settling and FET stretch.
- **Paired optical layout (`0°`-yaw cameras + `~24°–28°` uprange light sheet):**
  Bench analysis of `42` real `12°`-pod stereo shots (`dataset_yaw12_v1`/`v2`, 2026-12-12) showed
  that tilting the cameras `12°` caused `62 %` `1/Z²` strobe brightness loss (`Z = 400 → 650 mm`),
  ball radius shrinkage (`60 → 35 px`), and iron clubhead overlap when the tee sat only `~100 mm`
  uprange (`s_0 ≈ 0.23 · D_travel`). Keeping **both stereo cameras at `0°` yaw** while angling
  **only the light sheet `~24°–28°` uprange** (aligned near the left edge of `CAM0`'s `32.9°`
  half-FOV) places the ball exit at the exact same left pixel column (`x ≈ 150–250 px`) across
  all golfer distances `Y = 300–600 mm`, moves legs/shoes/impact clubhead outside the left edge,
  and delivers **`~475–510 mm` of constant-depth, constant-brightness, constant-focus stereo
  flight** while still measuring automatic `v_beam` (`L_eff ≈ L_0 / cos(θ)`, `±7.5–11 %` over
  `±10°` HLA — ample for club-free LUT bin selection from `1 m/s` putts to `170 mph` drivers).

### The change

1. **Ballast & layout (`R73/R74` + `CR-12`):**
   - Change `R73/R74` from `2 × 0.27 Ω` (`0.54 Ω`, `~3.05 A`) to **`2 × 0.47 Ω` (`0.94 Ω`, `~2.0 A`
     @ `5.17 V`)** or **`2 × 0.39 Ω` (`0.78 Ω`, `~2.4 A`)** (2512, `≥ 3 W` each).
   - **Route `R73/R74` on their own copper island separated from `D11`** (zero mutual heating),
     add dense **thermal vias under `D11`'s pad** + larger heatsink/airflow (`CR-12`), and place
     generous **local MLCC decoupling right at `D11`'s `+5 V` anode** (`CR-02`).
2. **Hardware one-shot clamp (`U9`, `74LVC1G123`):**
   - Retune `U9`'s RC single-pulse limit from `~2.4 µs` to **`~4.2–4.4 µs`** (`~44–46 %` at
     `104.17 kHz`) so a stuck-high `GPIO31` still hardware-clamps cleanly below `50 %` and can
     never run DC current through `D11`.
3. **Optical / mechanical geometry:**
   - *Enclosure rev C (2026-12-23) uses a straight light sheet (`0°`) instead of the angled one below. That is a mounting choice; the board layout for both is in `CR-38`.*
   - Mount both Mira220 cameras at **`0°` yaw** (parallel to target line) and angle the light-sheet
     emitter/photodiode optics (`D11`/`D12` + baffle) **`~24°–28°` uprange** so the vertical fan
     intersects the left edge (`x ≈ 150–250 px`) of `CAM0`'s FOV.
4. **Microphone (`U16`) deletion (cost & PCB space savings):**
   - With `5 %` standby light-sheet wake, automatic `v_beam` optical triggering, and **allow-and-discard
     practice swings** (0-ball frames tossed in `~122 ms`, re-armed in `< 0.4 s` when paired with
     `CR-35` fast HPF reset!), **the `U16` microphone subsystem can be deleted** on Rev 2 to save
     BOM cost and substantial PCB area (also freeing `ADC ch7` / `GPIO47`).
   - *Trade-off recorded honestly:* deleting `U16` removes acoustic fallback (`mic_backup`) for
     far-teed (`Y > 550 mm`) or low mat-skimming balls that miss the optical light sheet, so optical
     sheet alignment and `~20–42 %` duty headroom become solely responsible for catching low drivers.

### Firmware impact

- Update `BEAM_DUTY_MAX` to **`42 %`** (matching retuned `U9` `~4.2–4.4 µs` hardware clamp,
  verified via `beam clamp` and Step 6.3b drive-stretch check).
- Support tiered duty profiles: **`5–7 %` standby wake** (detects club/hand wave across the
  sheet in total darkness → ramps to active duty `15–25 %` indoor or `35–42 %` outdoor, settling
  in `~2.5 s` while golfer takes stance), rolling **idle cooldown** back to `5 %` after `5–10 min`
  of no shots, and clean **`1 hour` full PiTrac auto-shutdown** if unattended.
- Calibrate `detect path` to the angled chord (`~43–45 mm` for `24°–28°`) using existing `detect path`
  CLI (`1.71+`).

### Verify

1. **Current & `U9` clamp:** Scope differential voltage across `R73+R74` at `104.17 kHz` (`5 %`,
   `20 %`, `42 %`): confirm `~2.0–2.4 A` flat plateau, `< 50 ns` edges, and `beam clamp` (`GPIO31`
   DC high) strictly clamped at `~4.2–4.4 µs` with `0 A` DC conduction.
2. **Demod phase & standby linearity:** Run `cal demod` at `42 %` and confirm `5 %`, `20 %`, and
   `42 %` all sit cleanly on the flat `+1` phase plateau with zero phase re-cal and clean club-wave
   detection at `5 %` in a dark room.
3. **Thermal soak (`CR-12`/`CR-28`):** 20–30 min FLIR soak at `20 %` (indoor) and `42 %` (outdoor
   ceiling) in the closed enclosure; confirm `D11` stays well below `T_j = 110 °C` with `R73/R74`
   thermally isolated from `D11`.
4. **Angled `v_beam` accuracy:** Verify stereo speed vs. `v_beam` across `1 m/s` putts, irons, and
   drivers at `0°`-yaw cameras + `~24°–28°` light sheet (`detect path` within `±10 %` over `±10°` HLA).

---

## CR-35 — ⭐ Fast `C81` HPF Reset & Strobe-Blanking Clamp via Unused `U14.S2`

*Requested 2026-12-12 (owner) — pairs with `CR-34` (mic-free optical triggering with allow-and-discard practice swings).*

### Why

Per the verified netlist (`HARDWARE_REFERENCE.md` §10), the detect-chain gated HPF uses:
- **`C81 = 330 nF`** (`TP9` / `U12C.OUT3` → `U14.D` / `R99` → `U12B`),
- **`U14 = TMUX1219DBVR`** (SPDT analog switch, `SEL = GPIO33 HPF_Toggle`),
- **`U14.S1` → `R96 = 2 MΩ` → `GND`** (`τ = 330 nF × 2 MΩ = 0.66 s`, `f_c = 0.241 Hz`), and
- **`U14.S2` = UNCONNECTED** (previously left floating for `HPF_HOLD`, which firmware `1.68+` retired in favor of `HPF_TRACK` due to `~15–17 s` open-node leakage drift).

Because `τ = 0.66 s`, every `beam on` transition (e.g., waking from `5 %` standby → `20–42 %` active)
and every `9 A` strobe firing (which briefly saturates `D12` and slams `ADC5` to `4095`) forces
**`~2.0–3.1 s` (`~3–4.5 τ`)** of recovery before `SHOT_SETTLING` converges and the Ready LED turns
back on.

With `U14.S2` already sitting unused on the existing SPDT switch, wiring **`1 kΩ` from `U14.S2` → `V_ped`**
(per `CR-36`; `GND` only on single-supply Rev 1 bench rework)
turns `GPIO33 = 1` from an unused floating `HOLD` state into a **`0.33 ms` (`2,000×` faster!) fast-reset
and strobe-blanking clamp** at **zero new ICs, zero new GPIOs, and ~$0.002 BOM**. *(Note: per
`CR-36`, `HPF_HOLD` is not needed for normal play or slow putts once `U12B` has `V_ped` downward
headroom; keep `U14` only if using this `CR-35` fast-reset clamp — or omit `U14` altogether if
software post-strobe cooldown is acceptable.)*

### The change

- Connect **`R_hpf_rst = 1 kΩ` (`0603`)** between **`U14.S2` (pin 6)** and **`CR-36`'s low-impedance
  `V_ped` (`~0.35–0.50 V`) node** — **not `GND`** once `CR-36` is incorporated, so `U14.S1` (`R96 = 2 MΩ`),
  `U14.S2` (`1 kΩ`), and `R100`/`R98` all share the same `V_ped` reference and clamping `C81` never
  yanks `U12B.IN+` to the negative rail.
- **Electrical stress check:** During `GPIO33 = 1` (`S2` closed), `C81` (`330 nF`, or `1 µF` if enlarged
  per `CR-36`) charges/discharges through `1 kΩ` with **`τ_fast = 0.33 ms`** (`1.0 ms` at `1 µF`;
  `15 τ = 5–15 ms`). Even across a full `3.3 V` step at `U12C` (`TP9`), peak transient current is
  `≤ 3.3 mA` — well within both `U12C` output drive and `TMUX1219`'s `30 mA` continuous switch
  current rating.
- **Alternative (if ever replacing `U12C`/`C81` topology later):** DC-coupled demodulation (`TP9`)
  with firmware baseline subtraction removes `C81` entirely, but requires verifying `U12B`'s `14.5×`
  gain doesn't rail on static room-return DC offset (`TP9` ambient baseline). Using **`U14.S2` + `1 kΩ`**
  preserves the proven AC-coupled `14.5×` sensitivity while giving sub-`10 ms` reset!

### Firmware impact

- Repurpose `GPIO33 = 1` (`HPF_FAST_RESET` on Rev 2 board profile; keep `HPF_TRACK` at `GPIO33 = 0`):
  1. **Strobe-blanking clamp:** Assert `GPIO33 = 1` right before firing any live strobe burst (keeping
     `U12B.IN+` clamped near `V_ped` / `0 V` so the `9 A` flash never pumps `C81` onto the rail) and hold for
     `~10–20 ms` after the burst completes (once `D12`/TIA + `15 kHz` Sallen-Key LPF have settled),
     then release `GPIO33 = 0` (`HPF_TRACK`).
  2. **Beam-step fast settle:** Assert `GPIO33 = 1` for `~10–20 ms` after any `beam on` or duty jump
     (`5 %` standby → `20–42 %` active), then release `GPIO33 = 0` before entering `SHOT_SETTLING`.
  3. **Pi post-live cooldown:** Can drop from `2000 ms` (`PITRAC_V4_POST_LIVE_COOLDOWN_MS`) to
     **`~100–200 ms`**, cutting total `practice swing → green Ready LED` recovery from `~2.5 s` to
     **`~0.3–0.4 s`** (including `~122 ms` YOLO26 0-ball rejection)!

### Verify

1. **Fast step settle:** Scope `TP9` and `ADC5` across `beam duty 5 → 42` with a `15 ms` `GPIO33 = 1`
   clamp pulse; confirm `ADC5` returns within `<= 20 codes` of quiet baseline in **`< 50 ms`**
   (vs. `~2.5–3.1 s` without clamp) with zero `U12B` latchup or charge-injection glitch after release.
2. **Post-live-strobe recovery:** Fire a `9 A` live burst with `GPIO33 = 1` held across the burst +
   `15 ms` tail; confirm `ADC5` settles within `< 100 ms` and `shot arm live` reaches `SHOT_ARMED`
   in **`< 0.4 s`** end-to-end (including Pi `0`-ball discard on a simulated practice swing).
3. **Slow-putt passband preservation:** With `GPIO33 = 0` (`S1` = `2 MΩ`), verify a `1.0 m/s` putt
   (`~40–80 ms` pulse) shows identical `0.241 Hz` (`0.080 Hz` if `C81 = 1 µF`) `HPF_TRACK` waveform
   to Board 5 (no leakage through off-state `S2`).

---

## CR-36 — 🔴 Positive DC Pedestal on `U12B` (`R96`, `R100`/`R98`) & `U14` (`HPF_HOLD`) Disposition

*Found in Batches 2–5 on Board 5 (2026-12-14) — pairs with `CR-35` (shared `V_ped` return).*

### Why

`U12B` (`OPA4323`, single-supply `+5VA / GND`, non-inverting gain `G = 1 + R101 / (R100 || R98) = 14.5`)
terminates **both** `R96` (`2 MΩ` HPF return from `U14.S1`) and `R100` (`2 kΩ` feedback return, plus
unpopulated `R98`) directly to **`GND`**. Because `U12B` has no negative supply, its settled `HPF_TRACK`
output sits on the negative-rail floor at **`+13.75 mV` (`8–9` ADC codes)** with **`< 1 mV` downward
headroom at `U12B+`**.

That breaks whenever an address/club/hand reflection leaves `TP9` slightly elevated (`+25..+35 mV`,
which `C81`/`R96` settles across `τ = 0.66 s`) and then clears on the backswing:
- The clearing negative step at `TP9` drives `U12B` **`~400–600` codes below `0 V`**, silently clamping
  `ADC5` at `8–9` codes for **`~0.7–1.5 s`**.
- A ball crossing during that clamped recovery sits on a hidden negative floor: the bottom of the
  Gaussian crossing is truncated below `8–9` codes, collapsing apparent `L_eff_X` from **`40.15 ± 0.73 mm`**
  down to **`23–31 mm`** (`Partial r(ln adc_peak, L_eff_X | Y, Z, v) = +0.916, p = 5.9e-9`, `N = 27`
  Dec 14 shots across Batches 2–5).
- By contrast, in **Batch 5** (`N = 8` unclamped `HPF_TRACK` shots where a positive baseline offset
  `adc_base = 19..162` codes kept `U12B` off `GND`, `v_3d = 4.33..24.38 m/s`, `adc_us = 1.65..10.17 ms`),
  `L_eff_X` stayed tightly centered at **`40.15 ± 0.73 mm`** with **zero measurable `HPF_TRACK` droop
  shrinkage**: `r(adc_ms, L_eff_X) = -0.288` (`p = 0.489`, slope `-0.064 mm/ms`), slow half (`v < 10 m/s`,
  `n = 4`) mean `39.93 ± 0.56 mm` vs. fast half (`v >= 12 m/s`, `n = 4`) `40.37 ± 0.90 mm` (`p = 0.446`).

### The change

1. **Bias `U12B` to a modest low-impedance positive DC pedestal `V_ped` (`~0.35–0.50 V`):**
   - Generate **`V_ped ≈ 0.40 V`** (`0.35–0.50 V`, `~430–620` ADC codes at `ADC5`) via a **low-impedance
     unity-gain op-amp buffer** fed from a clean regulated reference (e.g., `+3V3` or `CR-02` Option B's
     `+2V5_REF`, decoupled with a local MLCC — **never** raw `+5VA`, which would couple rail sag at
     unity DC gain).
   - Terminate **all** `U12B`-side DC returns to `V_ped` instead of `GND`:
     - **`R96` (`2 MΩ`)** (`U14.S1` / HPF return),
     - **`R100` (`2 kΩ`)** and **`R98` (DNP)** (non-inverting feedback return — tying this to the
       low-Z `V_ped` buffer keeps `G_DC = 1.0` and preserves `G_AC = 14.5`, whereas driving `R100` from
       an unbuffered divider would degrade AC gain and inject divider noise), and
     - **`CR-35`'s `R_hpf_rst` (`1 kΩ` on `U14.S2`)** if `U14` is retained for fast reset.
   - **Headroom balance:** At `V_ped = 0.35–0.50 V` (`~430–620` codes on `0..3.30 V` / `4095`), `ADC5`
     loses only **`~10–15 %`** of upward headroom (leaving `~3,460–3,650` codes before `DETECT_SAT_CODE = 4080`),
     while gaining **`400–600` codes (`-24` to `-34 mV` at `TP9`)** of unclipped downward range so
     `detect_shot.c` measures the true shifted baseline without rail truncation.
2. **Optional `C81` increase (`330 nF → 1 µF`, `τ = 0.66 s → 2.0 s`):**
   - Optional if ultra-slow lag putts (`< 1 m/s`) need `< 1.5 %` pulse-width accuracy (see `U14` analysis
     below); pairs cleanly with `CR-35`'s `1 kΩ` reset (`τ_fast = 1.0 ms`, full reset in `15 ms`).

### `U14` (`TMUX1219` `HPF_HOLD`) disposition & slow-putt droop verdict

- **Armed-wide `HPF_HOLD` is unsuitable for normal play:** Apart from open-node drift on Rev 1's floating
  `S2`, holding DC unfiltered causes any leg, shoe, or club reflection at address to raise the DC floor
  until it either saturates `ADC5` or trips `DSHOT_ADC_DRIFT_FAULT` (firmware `1.70+` boots and arms
  strictly in `HPF_TRACK` unless the user explicitly runs `shot cfg hpf hold`).
- **Exact numerical simulation** of a unit Gaussian optical crossing `g(t) = exp(-4 ln 2 · (t / W)²)`
  with physical sheet FWHM `W = 40.15 mm / v` through a 1st-order HPF (`R96 = 2 MΩ`) shows `HPF_TRACK`
  droop alone is benign once `V_ped` removes the `0 V` clamp:

| `v` (m/s) | `W` (ms) | `τ = 0.66 s` (`330 nF`) droop / FWHM err / undershoot | `τ = 2.0 s` (`1 µF`) droop / FWHM err / undershoot |
|---:|---:|---:|---:|
| `0.50` | `80.30` | `6.10 %` / `-4.01 %` (`+4.18 %` `v_beam`) / `11.30 %` | `2.09 %` / `-1.46 %` (`+1.48 %` `v_beam`) / `4.05 %` |
| `1.00` | `40.15` | `3.14 %` / `-2.16 %` (`+2.20 %` `v_beam`) / `6.00 %` | `1.06 %` / `-0.75 %` (`+0.76 %` `v_beam`) / `2.07 %` |
| `1.50` | `26.77` | `2.12 %` / `-1.48 %` (`+1.50 %` `v_beam`) / `4.09 %` | `0.71 %` / `-0.50 %` (`+0.51 %` `v_beam`) / `1.40 %` |
| `2.00` | `20.08` | `1.59 %` / `-1.12 %` (`+1.13 %` `v_beam`) / `3.10 %` | `0.53 %` / `-0.38 %` (`+0.38 %` `v_beam`) / `1.05 %` |
| `4.33` | `9.27` | `0.74 %` / `-0.53 %` (`+0.53 %` `v_beam`) / `1.46 %` | `0.25 %` / `-0.18 %` (`+0.18 %` `v_beam`) / `0.49 %` |
| `10.00` | `4.02` | `0.32 %` / `-0.23 %` (`+0.23 %` `v_beam`) / `0.64 %` | `0.11 %` / `-0.08 %` (`+0.08 %` `v_beam`) / `0.21 %` |
| `25.00` | `1.61` | `0.13 %` / `-0.09 %` (`+0.09 %` `v_beam`) / `0.26 %` | `0.04 %` / `-0.03 %` (`+0.03 %` `v_beam`) / `0.09 %` |
| `50.00` | `0.80` | `0.065 %` / `-0.047 %` (`+0.047 %` `v_beam`) / `0.13 %` | `0.021 %` / `-0.015 %` (`+0.015 %` `v_beam`) / `0.043 %` |

  *(Undershoot is trailing negative depth as `%` of attenuated pulse peak; `τ = 1.5 s` / `750 nF` sits
  linearly in between: `1.92 %` / `0.99 %` FWHM error at `0.5` / `1.0 m/s`.)*

- **Verdict on `U14`:**
  - **Keep `U14` only for `CR-35`'s `1 kΩ` fast-reset / strobe-blanking clamp on `U14.S2`** (returned
    to `V_ped`, cutting post-strobe / wake settle from `2–6 s` to `< 20 ms`), **or** — only if `CR-35`
    is not implemented — solely for **pulse-gated `HOLD`** asserted during a slow `< 1–2 m/s` putt
    transit once triggered (never armed-wide).
  - **Otherwise omit `U14` completely** (connecting `C81`/`R99`/`R96` directly to `V_ped`), simplifying
    BOM and freeing `GPIO33`: `τ = 0.66 s` already keeps `v >= 1.0 m/s` FWHM error within `2.16 %`
    (`4.01 %` even at `0.5 m/s` lag putts), and `C81 = 1 µF` (`τ = 2.0 s`) pushes `0.5 m/s` lag-putt
    error down to `1.46 %` with `4.05 %` undershoot — cleanly inside `V_ped`'s downward headroom.

### Firmware impact

- `detect_shot.c` (`detect_adc_init()`) already thresholds dynamically relative to the measured
  pre-ball `base_code` (`thr_high = base_code + thr_high_delta`, bounded below `DETECT_SAT_CODE = 4080`),
  so shifting `base_code` to `~430–620` codes requires no detection-algorithm change.
- Update any idle-baseline diagnostics or comparator threshold expectations (`Threshold_DC` for `U15`,
  `hpf test` baseline check) from `~0 V` to `V_ped`.
- Keep `HPF_TRACK` as boot/armed default (`shot.c` / `detect.c`); if `U14` is omitted, retire
  `PIN_HPF_TOGGLE` (`GPIO33`).

### Verify

1. **Pedestal & downward headroom:** With beam ON and quiet, confirm `ADC5` settles at **`~430–620`
   codes (`0.35–0.50 V`)** with unchanged noise (`σ ≈ 5–6` codes). Wave a club/hand into and back out
   of the sheet (`+30 mV` settled at `TP9` then cleared): confirm `ADC5` swings cleanly **below**
   `V_ped` (`~100–200` codes) and recovers along `τ = 0.66 s` (or `2.0 s`) without ever pinning at `8–9` codes.
2. **Zero `L_eff_X` truncation:** Shoot iron/wedge shots immediately after standing/address reflections
   in the beam edge; confirm `detect_shot.c` captures the true shifted baseline and `L_eff_X` holds
   `~40.15 ± 0.7 mm` with zero `23–31 mm` bottom-truncated outliers.
3. **Slow-putt verification:** Roll `0.5–1.5 m/s` putts in `HPF_TRACK`; confirm unclipped trailing
   undershoot (`<= 11.3 %` of peak at `τ = 0.66 s`, `<= 4.05 %` at `τ = 2.0 s`) and `v_beam` within
   `< 5 %` of stereo.

---

## CR-37 — 🟡 Investigate ribbon cable with alternating contacts between RP2354 PCB and strobe PCB

> **Status: open investigation (requested by owner, 2026-12-18).** Cross-references `CR-06`
> (strobe output terminal), `CR-11` (rename `Strobe_GND` → `Strobe_RET`), and `CR-23` item 6
> (low-inductance LED-bank leads).

### Why

Connecting the RP2354 main PCB (`J3`) to the separate `IR_LED_Strobe` PCB with a flat ribbon
cable (IDC or FFC/FPC) using **alternating forward/return contacts** (`VIR` / `Strobe_RET` /
`VIR` / `Strobe_RET` / …) could solve three problems at once compared to heavy discrete leads on
a screw terminal:

1. **Lower loop inductance (`L_loop`):** Placing every `VIR` conductor directly between adjacent
   `Strobe_RET` conductors cancels magnetic flux tightly across the full run length. In `CR-23`
   (2026-10-13), simply twisting discrete LED-bank leads cut the turn-on edge spike from `72` to
   `35 mV` and the turn-off lobe from `−74` to `−22 mV` (`PROGRESS.md` §6); an alternating-contact
   ribbon cable makes that low-inductance geometry repeatable by construction.
2. **Parallel peak-current sharing & low DCR:** Paralleling multiple conductors per rail spreads
   the `9 A` peak pulse (`10–50 µs`, very low average current `≤ 3 mA` under the `30 mC / 10 s` cap)
   across many contacts while keeping total harness resistance low.
3. **Cleaner compact-enclosure routing:** A flat, keyed harness routes cleanly inside the tight
   monolithic/protective enclosure (`MidB200` / `Sym ±12°`) without bulky screw terminals (`CR-06`)
   or stiff heavy-gauge pairs straining `J3` solder joints (`CR-22`).

### What to investigate

1. **Candidate cable & connector families:** Compare shrouded/keyed `2.54 mm` or `1.27 mm` IDC
   ribbon cable (e.g., `28 AWG` / `30 AWG`, `10`–`20` conductors) against `0.5 mm` / `1.0 mm`
   pitch FFC/FPC with locking ZIF or clip connectors at the target enclosure run length.
2. **Peak pulse current, contact resistance, and voltage clearance (`36 V`):**
   - Confirm per-pin peak pulse margin (`9 A / (N/2)` per contact, e.g., `1.8 A/pin` for 10-way or
     `0.9 A/pin` for 20-way) including derating if one or two contacts have higher resistance.
   - Verify conductor-to-conductor and pin-to-pin voltage rating and creepage/clearance for
     **`36 V` differential** (`VIR` vs `Strobe_RET` on adjacent contacts).
3. **Short-circuit & mis-insertion safety:** Adjacent `VIR`/`Strobe_RET` contacts mean a skewed
   unkeyed insertion or solder bridge shorts across the LED bank (putting full `36 V` into Q9/Q11
   when fired). Require a **polarized/shrouded connector** (or FFC with ear-lock retention) and
   consider placing `Strobe_RET` on both outer edges for mechanical/EMI margin.
4. **Inductance & switching-edge comparison:** Compare estimated/measured loop inductance, DCR,
   and inter-conductor capacitance against the current tightly twisted discrete pair (`CR-23`
   item 6).
5. **Scope disposition with `CR-06`:** If adopted, update `CR-06` so only the `+5 V` input (`J1`)
   uses a larger screw terminal while `J3` moves to the selected ribbon connector (matched on
   both the RP2354 PCB and the `IR_LED_Strobe` PCB).

### Firmware impact

None expected if `L_loop` and DCR stay equal to or lower than the current twisted pair; re-run
`strobe cal 9` after any harness change since Q9 headroom and sense-node ringing can shift
slightly.

### Verify

Bench-test the candidate ribbon harness on a `9 A` strobe bank (`10 µs` and `20 µs` pulses) and
compare `TP4` turn-on spike, turn-off undershoot lobe, plateau flatness, and `strobe cal 9` gate
level directly against the baseline tightly twisted discrete pair (`CR-23`). Inspect connector
temperature and contact integrity after repeated mating cycles and full-rate bursts.

---

## CR-38 — 🟡 Move `D11` and `D12` closer together: 40 → 30 mm

> **Status: requested by the owner, 2026-12-23.** Calculated and checked in CAD, not built or
> bench-tested. Relates to `CR-12` (LED cooling), `CR-15` (LED light leaking into the photodiode),
> `CR-28` (temperature sensor at `D11`) and `CR-34` (beam drive and light-sheet direction).

### Why

**Enclosure rev C stays upright for both hands** and is turned around its vertical axis. Its
optics therefore sit on one vertical line: lower camera, `D11`, `D12`, strobe, upper camera. The
light sheet points straight ahead and the strobe is level.

**The `D11`–`D12` spacing decides how much plastic is left between the front openings**, and
that plastic takes the golf-ball hits. With the strobe level at 135 mm, cameras at ±13.3° and
two rows of strobe LEDs:

| Spacing | Thinnest wall between two front openings | Baffle between the two lenses |
|---:|---:|---:|
| 40 mm (today) | 5 mm | 15.7 mm |
| **30 mm** | **10.5 mm** | **6.4 mm** |
| 27 mm | 12 mm | 3.6 mm |
| 26.4 mm | 12 mm | 3.0 mm (the minimum) |

**Why stop at 30 mm:** going to 27 mm adds only 1.5 mm to the walls, but nearly halves the baffle.
Leaking LED light is a proven problem here: before the bench was baffled, 2 % duty pulled the TIA
2.58 V below an off-level of 2.59 V (`CR-15`). A 30 mm board also still fits a box that is flipped
upside down, which needs at least 28.3 mm.

### The change

1. **Place `D12` 30.0 mm above `D11`, on the same vertical line** (40.0 mm today).
   - Never side by side. The LED and photodiode sheets would then cross at only one distance, and
     the beam speed would depend on where the ball is.
   - Move `D12` and its TIA down, not `D11` up. `D11` is 12.6 mm from the board's lower edge; keep
     it within 17 mm, to clear the lower camera.
2. **Keep a strip free for the baffle:** 12.5 to 19.5 mm above `D11` and 14 mm to either side. No
   parts and no test points, only flat solder mask, so an opaque, non-conductive wall can sit on
   the board.
   - `R73`, `R74`, `Q11` and `C60` are in or next to that strip today, and `R77` and `C67` are
     where `D12` will go. Move them to the sides.
   - Moving `R73`/`R74` away from `D11` is also what `CR-12` and `CR-34` ask for.
3. **Turn `D12` (`VBPW34FAS`) by 90°**, so its 36 V cathode pad points sideways. Today that pad is
   3.2 mm below `D12`'s centre, on the side facing `D11`.
4. **Keep these as they are:**
   - the domed ±28° emitter for `D11`. The lens does not focus vertically, so a flat, wide-angle
     LED would waste its light above and below the ball;
   - `D11`'s 21 × 21 mm rear heatsink, which still fits, with the thermal vias from `CR-12`;
   - at least 10 mm without metal fasteners around `D12`'s cathode pad;
   - the four M2 holes around the pair. They hold the lenses and the photodiode slit in line with
     the diodes to within 0.2 mm sideways.

**The strobe board has to be the two-row version** (owner, 2026-12-23). Four rows need 11.5 mm
more height.

**Lenses that go with it:** two 1-inch acrylic half-rods, each cut to 21.6 mm, flat side toward the
board and about 17.3 mm from the diodes. In rev C the trigger sits low, so the LED rod is centred
1.9 mm above `D11` and the photodiode rod on `D12`. A trigger centred at 135 mm needs different
offsets: 1.3 mm below `D11` and 3.2 mm below `D12`.

### Firmware impact

None in code: no pin or timing changes, and the beam duty limits stay the same. The optics are
new, so re-run `cal demod`, `cal model` and `detect path`.

### Verify

1. **Leaking light:** fit the lenses, the slit and the baffle, keep hands clear and repeat
   `CR-15`'s duty sweep (`capture 0x04 400 500000` at 2, 4, 8, 12 and 25 %). The TIA must not reach
   either rail, and the swing at 25 % must not exceed the 1530 codes measured at 40 mm.
2. **Signal:** compare with a 40 mm board in the same enclosure, with a ball centred 21, 100 and
   180 mm above the mat at 380 and 430 mm. Calculation says they should match to within 2 %.
3. **Temperature:** `D11`'s base at 25 % duty must be no hotter than today (`CR-12`: 87.5–98 °C).
4. **Alignment:** `D11` and `D12` within 0.1 mm sideways on the assembled board.

---

## CR-39 — 🟡 Wide-input `9–24 V → 5.2 V @ 10 A` onboard buck + USB-C PD `20 V` sink

> **Status: requested by the owner, 2026-12-24.** Architecture & BOM vetted, schematic/layout
> not started. Relates to `CR-03` (`+5V_IN` sense), `CR-06` (power input terminal), `CR-07`
> (`12 V` rail), `CR-25` (`VIR` boost rail sag), `CR-29` (housekeeping ADC), and
> `BURNDOWN.md` `R7` (outdoor field power).

### Why

Today `J1` accepts regulated **`5.2 V` directly** from an external Meanwell `LRS-75-5` (clamped at
`6.0 V` by `D1` `SMBJ6.0A`). That carries the full Pi 5 + `36 V` boost + `3 A` beam current
(`~4–6 A` peaks) over external cabling where even tens of milliohms of wire/connector drop pull
the rail toward Pi 5's `4.64 V` brownout warning and the `LM5157` `4.52 V` UVLO.

Moving regulation onto the board (`9–24 V` in → local `5.20 V` buck) solves indoor and outdoor
power together for `~$6–$8` in added PCB BOM (and lets the exact same passives accept `20 V`
USB-C PD, `20 V Max` tool batteries, and `18 V` tool batteries interchangeably — both `"20 V Max"`
and `"18 V"` tool packs are identical `5S` Li-ion `15.0–21.0 V` batteries):
- **Indoors:** runs from a standard **`45 W` Raspberry Pi 5 USB-C PD supply (`20 V @ 2.25 A`,
  `RP-008438-DS`)**, any `65 W` USB-C PD brick, or a `$15` `19–20 V` laptop charger instead of an
  open-frame Meanwell `LRS-75-5` and bulky `14 AWG` cable (roughly cost-neutral on total system
  BOM).
- **Outdoors (optional, `$0` extra for indoor-only users):** plugs straight into **any
  off-the-shelf `45–100 W` USB-C PD laptop power bank** (`20 V` rail, airline-safe `≤ 100 Wh`,
  `~5–6 h` runtime) or an **`18 V / 20 V Max` power-tool battery** (or `12 V` LiFePO4 pack under
  Option A) with **zero external step-down box** and **zero internal lithium-battery
  shipping/UN38.3 burden** if selling boards or kits.
- **Electrical margin:** pulling `~0.5–1.5 A` at `12–20 V` cuts external cable current `3–4×`
  and eliminates cable-drop brownouts at `J8`.

### The change

1. **Wide-input power entry (`9–24 V`, `V_BUS`):**
   - **Dedicated USB-C PD Power-In port** (kept separate from `J6` MCU bench USB-C) with an
     autonomous PD sink IC (e.g. `CH224K`, `HUSB238`, or `STUSB4500`) configured to request
     **`20 V @ ≥ 2.0 A`** (fallback `15 V @ ≥ 2.5 A` or `12 V @ ≥ 3.0 A` — accepting `≥ 2.0 A`
     at `20 V` ensures the official **`45 W` Pi 5 charger (`20 V / 2.25 A`)** negotiates `20 V`
     cleanly). Gate the main buck `EN` on `V_BUS ≥ 9 V` (or `≥ 14 V` if using Option B) so a
     plain `5 V` phone charger cannot attempt to boot the Pi.
   - **Optional auxiliary DC barrel / XT30 input** (`9–24 V`, ideal-diode / dual-FET OR'd with
     the USB-C PD port) for `18 V / 20 V Max` power-tool battery docks, `12 V` LiFePO4 packs
     (Option A), or standard `19–20 V` laptop bricks.
   - **Input protection:** `28–30 V` TVS and `≥ 30 V` reverse-polarity P-FET/ideal-diode on
     `V_BUS`; move the `6.0 V` clamp (`SMBJ6.0A`) to the local `5.2 V` buck output.
2. **Onboard synchronous `9–24 V → 5.20 V` main buck:**
   - Place a high-efficiency synchronous buck (`5.15–5.20 V` output, short heavy pour straight to
     `J8` pins 2/4 and the board's `+5 V` loads). Sizing: **`≥ 6–8 A`** suffices once the strobe
     moves onto `V_BUS` (Options A or B below); size **`≥ 10 A`** only if the boost stays on
     `+5 V`.
   - Either feed `+5V_IN` ahead of `Q3` or use the buck's own `EN` pin as the soft latch
     (eliminating `Q3`'s pass-FET drop while preserving fail-safe pull-down on `LATCH_CONTROL`
     through MCU reset).
3. **Wide-input `+3V3` standby micro-buck (replaces `U2` `NCP1117-3.3` on `V_BUS`):**
   - Do **not** feed `NCP1117-3.3` from `20 V` (exceeds its `15 V` max rating and wastes standby
     power). Use a small `30–40 V`-rated low-$I_q$ synchronous buck (`~100–300 mA`, e.g.
     `LMR51406`/`TPS560430` class) from `V_BUS` → `+3V3` always-on, diode-OR'd with `J6` USB-C
     (`D8` + `3.3 V` LDO) so bench flashing/CLI over `J6` still powers only the RP2354B and
     refuses to latch the Pi or strobe rail.
4. **Strobe / `VIR` rail architecture (two options to decide before schematic capture):**
   - **Option A — Keep `LM5157` `36 V` boost, fed from switched `V_BUS` (`9–24 V → 36 V`):**
     - **Mandatory safety gate:** place a `≥ 30 V` high-side disconnect P-FET / load switch
       (driven by `LATCH_CONTROL`) **ahead of `L1`/`D2`**, because a boost converter's inductor
       and rectifier diode pass `V_BUS` straight through to `VIR` even when `LM5157` is disabled;
       without the upstream FET, `VIR` would stay live at `20 V` in standby (`safe_off_proven`
       requires `VIR = 0 V`).
     - Cuts boost step-up ratio from `7×` (`85.6 %` duty, `~82 %` eff) to `1.8–3×` (`44–67 %`
       duty, **`~93–95 %` eff**), delivers `~3×` faster `VIR` refill at the same switch current
       limit, and **completely isolates the Pi 5 `5.2 V` rail and `+5VA` from `CR-25`'s `0.33 V`
       strobe-refill dips**.
     - Reuses existing `5`-LED `IR_LED_Strobe` PCBs untouched, works with `12 V` LiFePO4 packs,
       and uses `100 %` of an `18 V / 20 V Max` tool battery down to `15 V`. (Retune `LM5157`
       `R3/R4` UVLO for `~8.5 V / 8.0 V`, check `L1` `6.8–10 µH`, and retune `R5/C2`.)
   - **Option B — Delete the `36 V` boost completely (`20 V` direct-drive `3`-LED strobe strings):**
     - **Why `3`-LED strings (and NOT `4`-LED strings):** Vishay `VSMA1085400X02` is `3.9 V` typ
       (`4.4 V` max) at `4.5–5 A` pulsed (`100 µs`). A **`4`-LED string** needs `19.6 V` typ /
       `21.6 V` max (drops out on `20 V` sag and fails on `18 V` batteries — **no-go**). A
       **`3`-LED string** needs `11.7 V` typ (`13.2 V` max) + `1.2–1.5 V` ballast (`0.27–0.33 Ω`)
       + `2.2–2.5 V` sink/sense (`0.068 Ω` sense at `13.5–18 A` + `Q10` + `Q9`) = **`~15.3 V`
       typ / `~17.2 V` worst-case max**. (`940 nm` `VSMA1094400X02` has even more headroom.)
     - **Strobe array geometry & `18 A` sink BOM updates (preserves `CR-38` 2-row height!):**
       `4` parallel strings of `3` LEDs (`12` LEDs total, `+20 %` optical power vs. today's `10`
       LEDs, **`18 A`** sink current at `4.5 A`/string; or `3 × 3 = 9` LEDs @ `13.5 A`) laid out
       as **`2 rows × 6 LEDs`** (two `3`-LED strings side-by-side per row) so enclosure rev C's
       two-row window height stays unchanged. Required BOM updates vs. Board v4 for `18 A`:
       - **`Q9` (`IRLR2905`, D-PAK `55 V / 42 A`):** already fine (`V_DS` drops `~13.5 → ~5 V`,
         cutting peak pulse power from `~122 W` to `~90 W`).
       - **`Q10` (`AO3400A`, SOT-23) → `≤ 5–10 mΩ` `SO-8` / `DFN3×3` / `D-PAK` logic-level FET:**
         `AO3400A` (`~28 mΩ`) drops `~0.50 V` and crowds SOT-23 bondwires at `18 A`; upgrading
         (`~$0.15`) restores pulse margin and reclaims `~0.4 V` of headroom.
       - **`R65 ∥ R66` (`0.135 Ω`) → `0.068 Ω`:** keeps the exact `1.22 V` `CurrentSense_ADC`
         scale and saves `1.2 V` of headroom (`0.135 Ω × 18 A = 2.43 V` would eat into margin).
       - **`D10` (`SS26` `2 A` SMA) → `3–5 A` Schottky (`SS54` / `B540C`):** harness inductive
         energy ($\frac{1}{2} L I^2$) quadruples at `2×` current.
       - **`18 A` harness / layout:** either pair with **`CR-37`** (alternating
         `V_BUS`/`Strobe_RET` ribbon — e.g., `16`-pin = `8` pairs, `2.25 A`/pair) **or** move
         `C_strobe + Q9/Q10/D10/R_sense` onto the `IR_LED_Strobe` PCB so the `18 A` loop stays
         `~1 cm` long and the inter-board cable carries only `~1 A` DC refill + logic
         `Gate`/`Pulse` signals.
     - **Mandatory current-limited refill into `C_strobe`:** put **`~1,360–2,000 µF` `25 V`**
       — e.g., **`2× Rubycon 25TPV820M10X10.5`** (`1,640 µF`, `0.33 J` at `20 V`, **exact drop-in
       same-family / same `10 × 10.5 mm` footprint** as Board v4's `C13`/`C15`
       `50TPV330M10X10.5` `660 µF / 0.43 J`), or **`2× 680 µF 25 V` solid-polymer** for `~3×`
       lower ESR at `18 A`, plus upgrading the `8× 1206` local ceramics (`C16–C21/C23/C26`) from
       `2.2 µF 50 V` (`~8 µF` derated) to `10 µF 35–50 V X7R` (`~30–40 µF` effective) — behind
       the switched `V_BUS` latch FET, fed through a **`~0.8–1.0 A` current limiter (or `10 Ω`
       resistor)** so startup inrush and post-burst refill never trip a `45 W` USB-C PD charger's
       `2.25 A` OCP or sag the Pi 5 buck. Because Option B has no `CR-25` boost hiccup, `~1 A`
       (`1 mC/ms`) fully refills the bank between slow-ball pulses (`PIV` `20 µs` @ `8.3 ms` gap =
       `0.36 mC` → `0.18–0.26 V` sag; `PUTT` `35 µs` @ `20–35 ms` gap = `0.63 mC` →
       `0.32–0.46 V` sag). The real un-refilled worst case is a fast `SHORT 5 × 20 µs` burst
       (`1.80 mC` at `18 A`, or `1.35 mC` on `3 × 3`): **`0.90–1.32 V`** sag (plus
       `~0.20–0.25 V` ESR step across `2` parallel cans; refills in `~2 ms`; average refill
       dissipation `< 0.03 W`). *(Only add a 3rd `1,000 µF` can if zero-refill back-to-back
       legacy `5 × 100 µs` `9 mC` bursts are required.)*
     - **Benefits:** deletes `LM5157`, `8.5 A` `L1`, `D2`, `GNDA`, `1 MHz` boost EMI near the
       TIA, `CR-25` hiccup, and the `36 V` hazard on `D12` (max board voltage drops to `21 V`;
       `VBPW34FAS` capacitance at `15–20 V` is `~13–15 pF` vs `~10–12 pF` at `36 V`, fine with
       `CR-19`'s `120 kΩ / 1.5 pF` TIA; `Q9` peak pulse power drops from `122 W` to `~90 W`;
       `CR-07`'s `12 V` gate rail becomes a tiny `12 V` LDO off switched `V_BUS`).
     - **Tradeoffs:** requires respinning the 2-layer `IR_LED_Strobe` PCB from `5`-LED to `3`-LED
       strings, drops `12 V` battery support, and on `18 V / 20 V Max` `5S` tool batteries holds
       full `100 µs` constant-current regulation over the top `~75–85 %` of the pack (`21 V → ~17 V`;
       set firmware low-battery warning/cutoff near `16.5–16.8 V`, which also extends Li-ion life).

### Firmware impact

- Existing `ADC1` (`+5V_IN ÷ 2`, `CR-03`) continues sensing the regulated `5.2 V` output, so
  existing rail-health checks and USB-only latch refusal remain intact.
- Add a `V_BUS` resistor divider to a housekeeping ADC channel (`CR-29` I2C ADC) to report input
  source / battery voltage in `stat` and `pitrac-web`, and trigger an orderly Pi shutdown
  (`RPI5_SHUTDOWN`) if a battery pack drops below its configured low-voltage cutoff.
- If `Q3` is replaced by the buck `EN` pin, verify `LATCH_CONTROL` polarity and pull-down so an
  RP2354 reset still drops `+5 V` safely (unless `CR-26` hold is also implemented).

### Verify

1. **Full load across sources:** Run Pi 5 + dual Mira220 + armed `25 %` beam + `10×` live
   `5×20 µs` and `5×100 µs` strobe bursts from (a) a **`45 W` Pi 5 USB-C PD brick (`20 V / 2.25 A`)**,
   (b) a `65 W` USB-C PD power bank (`20 V`), and (c) an `18 V / 20 V Max` tool battery (or bench
   PSU swept `16.5 → 21.0 V`, plus `12.0 V` for Option A). Confirm `J8.2/4` stays within
   **`5.10–5.25 V`** with `< 100 mV` droop, zero USB-C PD OCP resets, and `0` Pi under-voltage
   flags (`vcgencmd get_throttled == 0x0`).
2. **Low-voltage / `5 V` charger interlock:** Plug a plain `5 V / 2 A` USB charger into the PD
   power port; confirm the main `5.2 V` buck stays disabled and firmware reports under-voltage.
3. **Thermal plateau:** 30-minute armed run (`Pi 5` + `25 %` beam + periodic shots) at `12 V` and
   `20 V` input; confirm buck IC and inductor stay `< 70 °C` on FLIR at `25 °C` ambient.
4. **Standby draw:** With Pi latched OFF, measure `V_BUS` quiescent draw (`< 5 mA` at `20 V` so a
   left-connected battery pack does not drain overnight).

---

## CR-40 — 🟢 Optional Pi 5 `SPI0` breakout header for a sunlight-readable onboard display

> **Status: requested by the owner, 2026-12-24.** Pin mapping verified against `J8` in
> `The_One_Board_To_Rule_Them_All.md` and `HARDWARE_REFERENCE.md`; layout not started. Relates
> to `CR-27` (`J8.17` 3V3 copper) and `BURNDOWN.md` `R7` (optional sunlight-readable display).

### Why

For outdoor driving-range sessions without staring at a glossy phone screen in direct sun, an
optional small onboard display showing 6 large numbers (Ball Speed, Est. Carry, VLA, HLA,
Backspin, Sidespin) + Ready/Battery/Wi-Fi QR code is a major usability win while costing
**`$0` for indoor-only builds** (header left unpopulated or unused, enclosure fitted with a
snap-in blank plate).

Two Pi 5 / Board v4 constraints dictate the interface:
1. **MIPI-DSI is unavailable:** both Pi 5 `CAM/DISP` ports (`0` and `1`) are occupied by the
   two Mira220 cameras.
2. **Default Waveshare/HAT display pinouts collide with Board v4:** standard Pi e-Paper HATs
   default to `GPIO17` (`RST`), `GPIO24` (`BUSY`), and `GPIO25` (`DC`), which Board v4 already
   uses on `J8` for `IRQ_OUT` (`GPIO17`), `SWDIO` (`GPIO24`), and `SWCLK` (`GPIO25`). Because
   Board v4 occupies the entire `J8` 40-pin socket, a dedicated keyed header routing the
   **collision-free** unused Pi `SPI0` and GPIO pins cleanly avoids flying leads or pin conflicts.

Target off-the-shelf panels supported directly by this single header:
- **`4.2"` fast partial-refresh E-Paper (`400×300`)**: e.g. Waveshare `4.2"` V2 SPI module or
  frontlit Good Display `GDEY042T81-FL02` (`0.3–0.4 s` partial update, `~26 mW` refresh, `0 mW`
  idle, noon-sunlight readable + indoor frontlight).
- **`2.7"` Sharp Memory-in-Pixel LCD (`400×240`)**: e.g. `LS027B7DH01` (bare panel + ZIF or
  Adafruit #4694 breakout; instant LCD refresh, `< 1 mW` static, noon-sunlight readable).

### The change

1. **Add one keyed `12-pin` (`2×6` IDC or `1×12` JST-GH / `2.54 mm`) optional display header**
   (`J_DISP`, `DNP`-able for indoor-only builds) near the top/rear board edge for clean routing
   to an enclosure lid/side bezel, carrying only **unused** `J8` Pi pins:

   | Header Pin | Signal | Source (`J8` / Rail) | Pi GPIO | Display Role (E-Paper / Sharp MIP) |
   |---:|---|---|---|---|
   | 1 | `GND` | `GND` | — | Ground |
   | 2 | `+3V3_PI` | `J8.1/17` *(Pi 3.3 V out)* | — | 3.3 V logic / E-Paper module power |
   | 3 | `+5V` | Switched `+5V` rail | — | 5 V breakout power (e.g. Sharp #4694 / frontlight boost) |
   | 4 | `SPI0_MOSI` | `J8.19` | `GPIO10` | SPI `DIN` / `SI` |
   | 5 | `SPI0_MISO` | `J8.21` | `GPIO9` | Optional SPI readback (unused on most displays) |
   | 6 | `SPI0_SCLK` | `J8.23` | `GPIO11` | SPI `CLK` / `SCLK` |
   | 7 | `SPI0_CE0` | `J8.24` | `GPIO8` | SPI `CS` (`CE0`) |
   | 8 | `DISP_DC` | `J8.29` | `GPIO5` | E-Paper `DC` (or Sharp `EXTCOMIN`) |
   | 9 | `DISP_RST` | `J8.31` | `GPIO6` | E-Paper `RST` (or Sharp `DISP` enable) |
   | 10 | `DISP_BUSY` | `J8.33` | `GPIO13` | E-Paper `BUSY` input |
   | 11 | `DISP_BL_PWM` | `J8.32` | `GPIO12` | Optional frontlight / side-LED PWM dimmer (`PWM0`) |
   | 12 | `GND` | `GND` | — | Ground return (pairs with clock/data in ribbon cable) |

2. **Power-domain rule (critical):**
   - Feed logic power from **`+3V3_PI` (`J8.1/17`, with `CR-27` routed) and switched `+5V`**,
     **never** from the RP2354's always-on `+3V3` rail. That guarantees the display drops
     cleanly when the Pi shuts down and cannot back-power unpowered Pi 5 GPIOs in standby.
   - Keep total `+3V3_PI` draw well under `100 mA` (E-Paper refresh is `~10 mA`; drive any
     high-current frontlight/backlight boost from switched `+5V`).
3. **Signal integrity & clearance:**
   - Place **`33–47 Ω` series resistors** at `J8` on `MOSI`, `SCLK`, and `CS0` to damp ringing
     over a `100–200 mm` internal ribbon cable and protect Pi 5 RP1 pins.
   - Route the header and cable path well clear of `VIR` (`36 V`), `J3` strobe harness
     (`CR-37`), and `D12`'s high-impedance TIA/cathode zone (`CR-38`).
   - Add a `100 nF` + `10 µF` local decoupling pair on `+3V3_PI` and `+5V` right at `J_DISP`.

### Firmware impact

- **RP2354B firmware: none.** All pins pass straight from Pi 5 `J8` to `J_DISP`; RP2354B never
  touches them.
- **Pi 5 software:** Enable `dtparam=spi=on` and run an optional lightweight display service
  (subscribing to `pitrac-web` shot WebSocket / `/api/v2/board/status`) using `spidev0.0` +
  `libgpiod` with explicit pin overrides (`DC=5`, `RST=6`, `BUSY=13`, `BL=12`) instead of
  Waveshare's conflicting defaults (`17/24/25`).

### Verify

1. **Zero pin conflict:** With a Waveshare `4.2"` V2 E-Paper (or Sharp `LS027B7DH01`) connected
   to `J_DISP`, verify `IRQ_OUT` (`GPIO17`), `SWD` (`GPIO24/25` OpenOCD probe), `System_Ready`
   (`GPIO27`), and `UART1` (`GPIO14/15`) operate with zero errors while refreshing the display.
2. **Standby isolation:** Latch the Pi OFF; confirm `J_DISP` `+3V3_PI`, `+5V`, and all SPI/GPIO
   pins read `< 0.1 V` (zero back-powering from RP2354 always-on `+3V3`).
3. **EMI / optical check:** Trigger continuous E-Paper/MIP partial refreshes while armed at
   `25 %` beam duty; confirm zero added noise or false triggers on `ADC5` (`Detect_ADC`).