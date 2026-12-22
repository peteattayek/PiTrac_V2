# Hardware Offload Architecture

**Design goal: the CPU orchestrates, hardware executes.** Every periodic or
timing-critical signal should be produced or consumed by PWM, PIO, DMA or the ADC
sequencer, with the cores only setting things up and reading results.

This document audits every function against that goal, records what is already
compliant, and flags the places where the current code or the .md pseudocode falls
short. **Three of the findings were real problems, not stylistic preferences** — A1, A2 and
**A7**. ✅ **A1 and A2 were both fixed 2026-08-14** and A2 has since run on silicon (PIO2
SM0, GPIOBASE 16). ✅ **A7 was fixed in firmware 2026-10-02** (ready LED to SIO on/off,
gate DAC owns slice 6), pending its bench check in Phase 6b; the board-level fix, CR-01 in
`NEXT_BOARD_REV.md`, is now optional.

---

## Silicon budget

RP2350 gives us far more than this design needs, which means there is no reason to
economise by doing things in software:

| Resource | Total | Committed (2026-12-16) | Free |
|---|---|---|---|
| **PIO blocks** | **3** (PIO0/1/2), 4 SMs each = 12 SMs; 32 instructions each | **3 in use** (strobe PIO0 SM0, camera PIO1 SM0 since 2026-11-10, detect PIO2 SM0) + 1 planned (I²S PIO0 SM1) | **8 SMs** after the planned one. Instructions: **PIO0 32 of 32 used (0 free)** since FW `1.76` (`strobe_tail.pio` 0..18 + `strobe_gate.pio` 19 + `strobe_burst.pio` 20..31), PIO1 29, PIO2 8 |
| PWM slices | 12 | **5** (5, 6, 7, 10, 11 — slice 6 belongs to the gate DAC since A7's fix) | **7** |
| DMA channels | 16 | 3 in use (capture + ring + strobe burst), ~5 planned | 10 |
| ADC | 1 SAR, 500 ksps, round-robin + DMA | **continuous 32 KB ring** (A1 ✅) | — |
| Cores | 2 | **core 0 runs everything today**; core 1 is unused, planned for the hot path | — |

**Three PIO blocks is the headline number.** The .md's pseudocode assumes two
(PIO0 for strobe, PIO1 for I²S) and therefore does several things on the CPU that
could simply have their own state machine. We are not short of state machines.

---

## Current allocation

### ✅ Already fully offloaded

Status column: **bench** = proven on hardware; **built** = implemented, not yet bench-tested;
**planned** = no firmware yet.

| Function | Hardware | CPU cost | status |
|---|---|---|---|
| Beam carrier, GPIO31 | PWM slice **7B** | zero after setup | bench |
| Demod clock, GPIO39 | PWM slice **11B**, phase-locked | zero after setup | bench |
| Strobe current DAC, GPIO28 | PWM slice **6A** + 2-pole RC | zero | bench (6b/6c/6d PASS) |
| Comparator threshold DAC, GPIO44 | PWM slice 10A + 2-pole RC | zero | bench |
| Comparator edge timing, GPIO46 | **PIO2 SM0** (`detect.pio`), A2 | zero | bench (`detect`); shot path uses ADC5 software Schmitt (`1.67+`) |
| Panel LED brightness, GPIO11 | PWM slice 5B | see A4. GPIO12 is SIO since **A7**, always low from FW 1.85 | bench |
| ADC block capture | DMA, `DREQ_ADC` | zero during transfer | bench |
| Strobe burst train, GPIO25 | **PIO0 SM0** + DMA-fed schedule (`strobe_burst.pio` + `strobe_gate.pio` + Phase B `strobe_tail.pio` = **32/32 PIO0 slots** since `1.76`) | zero during burst | bench (6a–6d; WP5 live) |
| Camera handshake, GPIO8/9/10 | **PIO1 SM0** (`cam_handshake.pio`); its FIRE starts the strobe burst through PIO0's flag 4 (`strobe_gate.pio`) | zero | bench (7a/7b/7c.0/7c.1 PASS on board 1; **7c.2 PASS on Board 5, 2026-12-09**) |
| I²S mic, GPIO4/5/6 | **PIO0 SM1** + DMA (moved from PIO1 SM0 on 2026-11-10: the camera fills PIO1) | zero | **planned** — optional header path, no firmware; PIO0 has **0 free slots** since `1.76` |

> **Slice numbers corrected 2026-07-31.** This table previously said 3B / 7B / 2A. RP2350B
> has 12 slices and the mapping is not the RP2040 formula — for GPIO ≥ 32 it is
> `8 + ((gpio >> 1) & 3)`. The code was always right (it resolves at runtime via
> `pwm_gpio_to_slice_num()`); the documentation was not. Full map in `board.h`.

The carrier/demod phase lock is worth calling out as the model for the rest: two
counters preloaded while disabled, then enabled in a **single register write**, so
the relationship is exact and needs no CPU maintenance ever again.

> ✅ **Measured on hardware 2026-08-13, and it works exactly as designed.** Across **six**
> full `beam_configure()` teardown-and-reload cycles the carrier↔demod offset moved by
> **1.02 ns = 0.15 ticks** — half a logic-analyser sample at 500 MS/s. Commanded phase
> offsets of 0, 360, 720 and 1439 ticks all reproduced within 0.15 ticks, wrapped cleanly,
> and returned to the reference.
>
> The read-modify-write in `beam_slices_enable()` was confirmed too: with the beam running,
> `PWM_EN` read **0x8e0** — bits 7 and 11 (beam) set *alongside* bits 5 and 6 (panel LEDs),
> which the SDK's `pwm_set_mask_enabled()` would have cleared. **This is the pattern to copy
> for any future multi-peripheral start that must be simultaneous.**

---

## Findings

### ✅ A1 — FIXED 2026-08-14. Continuous DMA ring; nothing stops the ADC.

**Was:** `adc_read_avg()` called `adc_quiesce()` — stopping the ADC, draining the FIFO and
clearing round-robin — then polled 256 conversions in a blocking loop and restarted the
previous mode. The power FSM's supply monitor called it every 100 ms. Harmless while nothing
else used the ADC; it would have punched holes in the Phase 3 pre-trigger history and rotated
the round-robin channel phase ten times a second.

**Now:** IDLE, ARMED and BURST all free-run into a **32 KB DMA ring** that never stops.

| | |
|---|---|
| Ring | `ADC_RING_SAMPLES` = 16384 samples = 32 KB, aligned to its own size |
| DMA | **one** channel, RP2350 **ENDLESS** transfer mode (`TRANS_COUNT MODE = 0xf`) + hardware write-address ring wrap |
| History | **32.8 ms per channel in every mode** — covers a ball transit down to ~1.4 m/s (production `v_min` is 2.0 m/s) |
| CPU cost | **zero** |

**New API:**
- `adc_ring_avg(chan, n, &code)` — average the newest `n` samples of a channel already in the
  ring. Commands no conversions.
- `adc_ring_history(chan, dst, n)` — copy the newest `n` samples out, newest first. **This is
  the Phase 3 pre-trigger read**: after a comparator edge, pull the bump back out and find its
  own 50 % crossings.
- `adc_5vin_age_ms()` — staleness of the last +5V reading; `stat` displays it.

`adc_read_5vin_volts()` now averages ch1 out of the ring and disturbs nothing.

#### Two constraints that are load-bearing, not stylistic

**1. The round-robin channel count must be 1, 2 or 4.** The ring size has to be a whole
multiple of the channel count, or the channel phase rotates on every wrap and every
de-interleaved sample after that is mislabelled. A power-of-two ring can never be a multiple
of 3, so a 3-channel mode would need a self-chaining DMA and software phase tracking. This is
why ARMED stayed `{5,7}` rather than gaining ch1.

**2. Do not "fix" this with an A↔B DMA chain.** That was the first attempt and it is wrong: a
channel's transfer count does not reload itself, so after each channel has run its one lap
both counts sit at zero and the pair stalls silently. ENDLESS mode is the correct mechanism
and is RP2350-only — the RP2040 equivalent needs a control channel rewriting the count.

#### The one gap, accepted deliberately

**ch1 is not in the ARMED set**, so while armed `adc_read_5vin_volts()` **holds its last good
value** rather than stopping the ADC to fetch a fresh one. `adc_5vin_age_ms()` makes that
visible instead of silent, and `stat` prints `HELD` with the age.

This is safe because of the state flow: **`ARMED` → `BURST` (during the shot) → `IDLE`**, and
`IDLE` is `{1,2,5,7}` — so the supply is re-checked automatically after every shot without a
dedicated mode. The residual exposure is a PSU pulled *during* an armed window, which is a
deliberate trade against sampling the detect channel at half rate.

`adc_read_avg()` still exists and still stops the ring — it is now documented as disruptive
and belongs to the CLI's one-shot `adc <ch>` only. `adc_capture()` likewise; it is a bench
instrument and restores IDLE (and therefore the ring) when it finishes.

---

### ✅ A2 — DONE 2026-08-14. Comparator edge timing is a PIO state machine.

`src/detect.pio` + `src/pio_alloc.[ch]`. One SM waits for the rising edge on GPIO46, counts
at 1 MHz, and pushes the width as a single FIFO word on the fall. The count loop is exactly
2 cycles per tick, so the SM is clocked at 2 MHz — 150 MHz / 2 MHz = 75, an exact integer
divider with no fractional-divider jitter on the timebase. Asserted at init rather than
assumed.

#### The PIO block allocation is forced, not chosen

Each RP2350 PIO block has **one** `GPIOBASE` register holding only 0 or 16
(`PIO_GPIOBASE_BITS = 0x10`), giving a 32-pin window of GPIO 0–31 or 16–47. Every pin field
in that block — in/out/set/sideset bases and `jmp pin` — lives inside it.

| Pin | Function | Phase | Compatible base |
|---|---|---|---|
| GPIO 4/5/6 | I²S mic | 5 | **0 only** |
| GPIO 8/9/10 | camera strobe + trigger | 7 | **0 only** |
| GPIO 25 | Strobe_Pulse | 6 | either |
| **GPIO 46** | **D_Comparator** | **3/4** | **16 only** |

So the detector **cannot share a block with the cameras or the mic**. This is not a
performance trade — an allocation that violates it fails to configure, and the SDK returns
`PICO_ERROR_BAD_ALIGNMENT` from `pio_sm_set_config()`.

| Block | GPIOBASE | SM0 | SM1 |
|---|---|---|---|
| PIO0 | 0 | strobe (GPIO25), Ph6 — **built**: `strobe_tail.pio` (0..18) + `strobe_gate.pio` (19) + `strobe_burst.pio` (20..31) (**32/32 slots used, 0 free** since `1.76`) | I²S mic (GPIO4/5/6), Ph5 — *planned, optional (0 free PIO0 slots since 1.76)* |
| PIO1 | 0 | **camera handshake (GPIO8/9/10), Ph7 — built 2026-11-10** (29 instructions) | free |
| PIO2 | **16** | **detect (GPIO46) — built** (shot path migrated to ADC5 software Schmitt in `1.67+`) | free |

> **2026-11-10: the camera moved from PIO0 SM1 to PIO1 SM0, and the mic from PIO1 to PIO0.**
> The handshake program is 29 instructions; PIO0 had 20 free next to the strobe's 12 (later filled
> to **32/32** by Phase B `strobe_tail.pio` in offsets 0..18, completed with `pre_wait:` in `1.76`). RP2350's
> `irq prev` lets a state machine set a flag in the block numbered one below its own, so the
> camera's FIRE still reaches the strobe engine in PIO0 with no CPU in between (A3). Both blocks
> are base 0. `pio_alloc_init()` asserts that PIO1 is PIO0's next block.

Two constraints that are easy to violate silently:

1. **`pio_set_gpio_base()` refuses once a block has instructions loaded** — it checks the
   used-instruction-space mask. Hence one `pio_alloc_init()` from `main()` before every
   other init. Getting this wrong compiles fine and fails at run time.
2. **Pin numbers passed to `sm_config_set_in_pins()` / `set_jmp_pin()` are ABSOLUTE.**
   `pio_sm_set_config()` translates them against the base via the `pinhi` mechanism. Pass
   46, not 46−16. Verified against SDK 2.3.0.

`pio_alloc.c` carries `_Static_assert`s that each committed pin falls inside its block's
window, so a future pin move is a compile error rather than a bench mystery.

#### No glitch filter in the PIO, deliberately

U15 has no hysteresis (`NEXT_BOARD_REV.md` CR-13), so slow edges chatter. Filtering in PIO
would bake a policy into hardware before the chatter had ever been measured, and would hide
exactly what Phase 4 exists to characterise. Every fragment is pushed; `detect_service()`
coalesces and **counts** them, and the count is the measurement.

---

### 🟡 A2 (original analysis, retained)

The .md (§13.6) puts a GPIO IRQ on GPIO46 with a RAM-resident handler, ~1–2 µs.
That works, but a PIO state machine does it strictly better:

| | GPIO IRQ | PIO SM |
|---|---|---|
| Latency | ~1–2 µs | deterministic, sub-µs |
| Jitter | varies with what else is running | **none** |
| CPU cost | an ISR per edge, plus flash-XIP stall risk | zero |
| Measures transit directly | no — two timestamps, subtract in software | **yes, one FIFO word** |

A PIO program that waits for a rising edge, counts at 1 MHz until the falling edge,
and pushes the count gives you the **transit time directly** with no interrupt, no
handler, and no possibility of being delayed by a USB or UART interrupt at the
wrong moment.

Core 1 then blocks on the FIFO and does the arithmetic at its leisure. Absolute
time, if wanted, is one `time_us_64()` read when the word arrives — precision there
does not matter, only the *interval* does.

**Cost:** one state machine out of eight free. **Recommended for Phase 4.**

Keep a GPIO IRQ as well if you want an immediate wake, but take the *timing* from
the PIO word.

---

### 🔴 A9 — The ADC ring is ONE resource with MODE-SCOPED contents

`adc_engine_set_mode()` calls `ring_stop()` then `ring_start()`, which resets the DMA
write address and changes the round-robin stride. **Every sample already in the ring
becomes unreadable at that instant** — not stale, unreadable, because the de-interleave
depends on a stride that just changed.

| Mode | Channels | What is readable |
|---|---|---|
| IDLE | 1, 2, 5, 7 | supply, TIA, detect, mic |
| ARMED | 5, 7 | detect, mic |
| **BURST** | **0 only** | **strobe current — detect and mic history are GONE** |

Three phases want this resource in the same instant, and the conflict is not obvious
from any single one of them:

- **Phase 3/4** pulls the detect bump out of the ring *after* the comparator edge, to
  get an amplitude-independent transit.
- **Phase 5** pulls the shot audio out of the ring for the same reason.
- **Phase 6** needs BURST for the per-pulse strobe current, and entering it destroys
  both of the above.

**The ordering constraint, which belongs in the firing path and not in a comment in one
module:**

```
comparator edge  →  ADC refinement (ch5) AND mic analysis (ch7)  →  THEN BURST
                    ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
                    all of this must COMPLETE before the mode changes
```

The Phase 4 design already puts the refinement inside the camera-handshake wait, which
is before the strobe fires — so the natural sequence is correct. The hazard is that
nothing *enforces* it, and the failure is silent: `adc_ring_view()` simply returns false
once ch5 leaves the round-robin, the pass is flagged `DQ_NO_ADC`, and the experiment
quietly loses its ADC column.

**When the firing path is written in Phase 6, `adc_engine_set_mode(ADC_MODE_BURST)` must
be the last thing it does before the burst, not the first.**

> **2026-10-07 — the bench live path (6c) is not the firing path.** `strobe.c`'s live mode
> selects BURST around each bench firing (160 µs before the edge to 200 µs after), then
> `adc_ring_freeze_copy()` stops the conversions, copies ch0 with nothing racing the copy —
> only samples written since BURST started — and the engine returns to IDLE. Arming live mode
> **requires the detector disarmed**, so there is no ch5/ch7 history to lose. The production
> ordering rule above still governs `shot.c`'s `SHOT_FIRING` in Phase 7.
>
> **2026-11-10 — Phase 7's firing path does not touch the ADC yet.** A test shot (`cam shot`)
> starts at the camera handshake and fires its burst DRY, so it never selects BURST. A detected
> pass ends at `SHOT_ANALYSING` as "not implemented" (no ball speed). The rule above applies when
> a detected pass first fires.
>
> **2026-10-12 — the BURST ring can start late.** On board 1, ~440 µs after the switch to BURST
> the ring held only 122 ADC0 samples (≈ 244 µs). `adc_ring_freeze_copy()` sized its copy from
> elapsed time, so the oldest 86 samples it returned were the IDLE ring's leftovers, and they
> latched a false `STROBE_CLAMP`. **The cause, found the same day: the ADC ran at half rate**
> (DIV 95; `adc_ring_math.h`), so the ring was not late. At the true 500 ksps it starts within
> about 5 µs, and the 100-sample baseline is ready 198–200 µs after the switch (`PROGRESS.md` §6,
> 2026-10-12). Now the copy is bounded by the DMA's own write index as well as the clock
> (`adc_ring_math.h`). The live path waits until the ring has **written** the baseline before
> firing, and refuses (`NOT FIRED`) if it has not within 5 ms. The baseline split is the smaller
> of the clock count and the DMA count. The record is judged only if acquisition is proven
> **gap-free** from the enable through the post window. Two snapshots are taken, from SRAM
> with interrupts off. Each brackets a DMA landing between two SysTick readings, so it carries
> its own measured uncertainty; a bracket wider than 40 cycles is rejected. The landings must
> be samples × 300 cycles apart (2 µs at 150 MHz; one crystal), within the brackets plus a
> 20-cycle DMA allowance (≤ ±60), so not one sample can be missing.
>
> The independent review drove this over three rounds. An ADC stopping or pausing *after* the
> wait otherwise left records judged "within limits". A ±4-sample allowance hid a 6 µs gap.
> And a flash-resident snapshot with an *assumed* latency could have cancelled one missing
> sample with a cache-miss delay. **Any future acquisition check must measure its own timing
> uncertainty, not assume it.**
>
> **Round 6: the proof no longer rests on timing.** The datasheet guarantees that a lost
> conversion sets the sticky `FCS.OVER` (12.4.3.4), and that the ADC free-runs while
> `START_MANY` is set. So `adc_ring_freeze_copy()` proves a record complete from flags:
> - `START_MANY` and `EN` held to the stop, then `READY`;
> - the FIFO drained by the DMA;
> - a completed DMA stop with no bus error;
> - no `OVER` and no `UNDER`.
>
> The SysTick snapshots are a cross-check that can only reject. The same flags gate the
> +5V_IN reader. **Any ring reader that relies on round-robin channel labels must check
> `FCS.OVER`: an overflow rotates the channel order.** The detect path's
> `adc_ring_view()`/`history()` do not yet (§9).
>
> **Bench, same day: every ring mode ran at HALF its stated rate.** `set_rate()` used DIV = 95
> for 500 ksps, and the ADC ignores a trigger that lands during a conversion. The datasheet wants
> DIV = 0 for back to back, or n ≥ 96. Fixed in `Oct 12 2026 14:43:50`. The "late ring start"
> above was this. IDLE, ARMED and BURST now run at the 125 / 250 / 500 ksps per channel this
> section states. Ring timing recorded before the fix is 2× compressed (PROGRESS §9). **Any future reader of a freshly switched ring —
> including Phase 7's `SHOT_FIRING` — must count what the DMA wrote, not what the clock says
> it should have.** `adc_ring_history()` / `adc_ring_view()` do not bound by the mode start at
> all. That is harmless while ARMED, because it runs for seconds before a pass, but it is not
> safe straight after a switch.

---

### 🟡 A3 — The camera handshake is a PIO state machine. Built 2026-11-10; image 1.5 (the review's fixes) passed its independent confirm review; 7a and 7b PASS on board 1 (2026-11-13)

**What was built** (`src/cam_handshake.pio`, `src/camera.c`, `src/cam_plan.c`, `src/strobe_gate.pio`):

- **PIO1 SM0, full system clock.** It raises D_Cam_Trigger, then polls both Cam_Strobe inputs
  every 5 cycles (33.3 ns). The poll loop has one path, which is what makes the count a time.
- **Both strobes from ONE sample** (independent review H7-F1, fixed in 1.5). `mov isr, ~pins`
  reads GPIO8 and GPIO9 in the same clock (IN_BASE GPIO8, IN_COUNT 2); `in null, 30` keeps only
  those two inverted bits, so the ISR is zero exactly when both were high in that sample. Image
  1.4 read them with `jmp pin` and `mov y, pins` one clock apart, and took a hand-over from one
  strobe to the other between the reads for "both exposing".
- **It FIREs at max(first delay, t_cam)**: the .md's `delay_us(max(0, first_delay_us - t_cam))`,
  done by the state machine itself. The first delay counts down while it polls. Strobes seen
  inside it: it reports the count, waits out the rest, then FIREs. Seen after it: it FIREs 13
  cycles later, so the delay clamps to zero and nothing underflows. The OSR is the phase flag
  (`out x, 32` empties it), because X counts and Y holds the sample.
- **FIRE is `irq prev set 4`**: flag 4 of PIO0. The strobe engine for a camera-gated burst starts
  on `strobe_gate.pio`, one `wait 1 irq 4` loaded in the word just below the burst program, and
  falls into the burst's first instruction. The burst program and its timing (6a) are unchanged.
  The first edge comes 4–5 µs after FIRE, from the burst engine's 1 MHz tick.
- **Timeout in PIO.** No strobes by the timeout: the trigger drops, a TIMEOUT word is pushed,
  and there is no `irq` on that path, so the gate cannot open. The CPU then stops the strobe
  engine -- GPIO25 to SIO low, the state machine disabled -- and only THEN reads its PC and IRQ0:
  a PC still on the gate is the proof that nothing fired (the program never jumps back to it).
  Only that proof certifies `CAM_TIMEOUT`; anything else is an engine fault. Every way a gated
  burst ends records the same read-back (independent review H7-F2: 1.4 inferred it from the
  outcome, and called a power abort mid-pulse "never opened").
- **The CPU only orchestrates**: it sends three counts (the first delay, the late window, the
  hold) and reads two words. It has a backstop deadline per state (`shot.c`).
- **Proof before the bench:**
  - `tests/cam_pio_test.c` runs the assembled programs (pioasm's own output) in a cycle-counting
    PIO model (`tests/pio_sim.c`). It checks every constant in `cam_plan.h`, the 7a loopback and
    timeout, the 7b delays, a cycle-by-cycle sweep across the first-delay boundary, the
    gate-then-burst timing, strobes that hand over without overlapping at every poll phase, and
    4000 waveforms against the rule "FIRE exactly when one sample saw both".
  - `tests/engine_test.c` runs the unchanged `strobe.c`, `camera.c`, `shot.c` and the CLI's `gpio`
    command against a register model (`tests/sdk_standin/`): the gate read-back on every way a
    burst can end, and the trigger's rail rule.
  - Deliberate mutations of every fix, timing constant and rule were all caught
    (`captures/review_2026-11-10/`).

**Original analysis (2026-08), kept:**

.md §13.6 does:

```c
if (!wait_both(PIN_CAM_STROBE_0, PIN_CAM_STROBE_1, HIGH, 5ms)) { ... }
```

That is a spin loop burning a core for 100–300 µs (the assumed t_cam; 7c.1 measured about
0.2 µs, 2026-11-18) on every shot, in the most
timing-sensitive window in the whole system.

**Better:** a PIO SM that asserts D_Cam_Trigger, waits for both Cam_Strobe inputs
high, and pushes the elapsed count. That produces `t_cam` as a measured number for
free — the same value the .md wants — with no spinning and no timeout bookkeeping
in software.

Two inputs and one output on one SM is straightforward: `wait 1 pin` twice, or read
both into ISR and mask.

**Cost:** one more state machine. **Recommended for Phase 7b**, where the
delayed-response simulation gives an easy way to verify it.

(Neither suggestion survived contact with the timeout: `wait` cannot time out, so the program
polls instead. Image 1.4 polled with `jmp pin` for one strobe and `mov y, pins` for the other,
one clock apart, which the review showed is not "both at once" (H7-F1). 1.5 reads both in one
`mov` -- the "read both into ISR and mask" above.)

---

### 🟢 A4 — Panel LED patterns run at superloop rate

`panel_update()` recomputes a pattern and writes two PWM levels on **every**
superloop iteration — thousands of times per second for effects that change at
1–50 Hz.

Harmless today. Worth changing anyway, for one reason: when core 0 gets busy with
the UART protocol and USB CDC in Phase 8, LED timing becomes hostage to loop
latency and the patterns will visibly stutter.

**Fix:** drive `panel_update()` from a `repeating_timer` at 50 Hz. Bounded, off the
superloop, immune to loop jitter. Ten-line change; do it whenever convenient.

> **Partly addressed 2026-07-31.** Automatic patterns now run on `power_state_elapsed_ms()`
> rather than free-running time, so every state starts its waveform at the beginning. That
> fixed a real symptom — `POWERING_ON` was catching an arbitrary slice of its breath cycle
> and could land near zero brightness, looking as though the state never happened. **The
> call rate is still superloop, so the A4 fix itself is still outstanding.**

---

### ✅ A7 — The ready LED and the strobe current DAC are on the same PWM channel

**Found 2026-07-31. Fixed in firmware 2026-10-02; bench check is `BENCH_P6_STROBE.md` 6b Step 1.**

`GPIO12` (READY_LED) and `GPIO28` (GATE_PWM) both map to **slice 6, channel A** — the same
*channel*, not merely the same slice. That distinction is the entire problem:

| | Shares | Result |
|---|---|---|
| Same slice, **different** channel (6A vs 6B) | `TOP` and `DIV` | Common frequency, **independent duty** — each channel has its own compare register. Perfectly usable. |
| Same slice, **same** channel (6A and 6A) | `TOP`, `DIV` **and the compare register** | **Identical waveform on both pins.** One output, routed by the GPIO mux to two places. |

So this is not "same frequency, different duty," and letting whichever function needs a
specific frequency win does not help — **the duty is shared too**, and the duty *is* the
current setpoint.

Any two GPIOs **16 apart** collide this way: `slice = (gpio>>1)&7` wraps while the channel
bit `gpio&1` is unchanged. All three pairs on this board (12/28, 15/31, 11/27) are exactly
16 apart. **Design rule for the next spin: never put two PWM functions on GPIOs 16 apart.**
Slice 6 channel B (GPIO13/GPIO29) is unassigned — had the ready LED been routed to GPIO13,
it and the gate DAC would have coexisted. This is a layout accident, not a firmware one.

Before the fix, `panel.c` configured 6A (wrap 999, div 150, for ~1 kHz). Phase 6b needs that same
channel for the strobe current setpoint DAC. **Whichever is configured second silently takes
over both**, so the ready-LED brightness becomes the 9 A current setpoint, or the current
setpoint becomes the LED brightness. Neither failure announces itself.

**Fix: the ready LED gives up the PWM block.** Both GPIO numbers are fixed by the PCB, so
the slice collision cannot be routed around — one function has to yield, and a status
indicator is obviously it. Options, cheapest first:

1. **Plain on/off** via SIO. D7 is a single ready indicator; brightness control is a luxury.
2. **Software PWM from the 50 Hz timer** proposed in A4, if dimming is wanted.

Do it in **6b**, before the gate DAC is first configured — not after, because the symptom
(LED brightness moving the strobe setpoint) is exactly the kind of thing that reads as an
analog fault.

> ✅ **Done 2026-10-02, option 1.** `panel.c` drives GPIO12 as SIO on/off (any brightness
> ≥ 50 % lights it); `strobe.c` configures slice 6 for the gate DAC; `strobe_init()` panics
> if GPIO12 is ever found on PWM, and every gate raise re-checks it. Landed in the same
> change that added the gate DAC, as this section required. Bench proof: TP3 must not move
> when `panel rdy` changes (6b Step 1).

> **FW 1.85:** The ring on GPIO11 now carries readiness. GPIO12 stays SIO
> low even under CLI overrides; neither `gpio` nor `panel rdy` can raise it.

**Two more pairs collide but are currently safe**, and both are on safety-critical pins:

| Pair | Slice | Why it is safe | What breaks it |
|---|---|---|---|
| GPIO15 LATCH_CONTROL / GPIO31 MOD_PWM | 7B | GPIO15 stays SIO | Putting GPIO15 on PWM would switch the **+5 V rail — the Pi's power** — at the beam carrier frequency |
| GPIO11 PWR_BTN_LED / GPIO27 PULSE_LIMIT_DIS | 5B | GPIO27 stays SIO | Putting GPIO27 on PWM would toggle the **strobe watchdog defeat line** at the panel LED's ~1 kHz |

Neither is a bug today. Both are landmines for anyone who adds a PWM without checking the
map in `board.h`.

**Board fix proposed:** `NEXT_BOARD_REV.md` **CR-01** — move READY_LED to GPIO13 (slice 6B,
unconnected today). Same slice as the gate DAC so a shared frequency, but a *different
channel*, hence its own compare register and independent duty. One trace.

---

### 🟢 A8 — Status commands should read hardware, not firmware's opinion of it

**Added 2026-08-13 after it cost a bench session.**

`beam` originally reported `s_on`, `s_top`, `s_duty`, `s_phase` — all **software** state. When
the beam appeared dead on the logic analyser, that output said "ON, 104166 Hz, 2 % duty" and
proved nothing: it could not distinguish *firmware is not driving the pin* from *the probe is
wrong*. (It was the probe — a missing ground.)

`beam` now also dumps the silicon: `PWM_EN`, both slices' `CSR`/`TOP`/`CC`/`DIV`, the GPIO
`funcsel`, the **pad ISO bit** (RP2350-specific — pads reset isolated, and a set ISO bit means
no output regardless of what the peripheral is doing), and the **live counter sampled three
times** so a frozen slice is obvious at a glance.

**The general rule for anything driving hardware we then measure externally:** the status
command should read back registers, not mirror the variables that were written. Everything
offloaded to PWM/PIO/DMA has this property — the CPU sets it up and then has no idea whether
it is still working. Worth applying to the strobe burst engine (Phase 6) and the camera
handshake (Phase 7), where a silently-stopped state machine would otherwise look identical to
a wiring fault.

---

### 🟢 A5 — UART to the Pi must never block

Written 2026-10-20 (`pi_link.c`; under review). At 921600 baud with framed binary
packets, **RX goes through DMA** into a 2 KB ring, and frame parsing is done from the
ring on core 0. **TX is polled, not DMA:** the board answers one request at a time,
each answer at most 261 bytes, and the superloop feeds the 32-byte FIFO only while it
has room, so nothing ever waits on it. The specification asked for DMA both ways; what
it was protecting is kept.

Never `uart_putc()` in a loop — that is exactly the kind of blocking that must not
exist on the core also running the power FSM.

---

### 🟢 A6 — Blocking bench commands are fine, and should stay labelled

`beam ramp`, `beam sweep`, `panel demo` and `capture` all block for seconds. So does the
hardware-readback block in `beam`, which busy-waits ~4 µs to sample the PWM counter twice.

**That is correct for bench tooling** — they are interactive commands where the
operator is watching a scope, and non-blocking versions would add state machines
for no benefit. They are explicitly *not* part of the run-time path.

The rule to hold: **nothing in the armed or firing path may block.** Bench commands
are allowed to; production paths are not.

⚠ **That stops being free once the watchdog is armed (6c onward).** On this board a watchdog
reset is a hard power cut, so every long bench command must keep calling
`pitrac_service()` / `pitrac_yield_ms()`. **Checked 2026-10-07:** `level`, `hpf test`,
`cal demod` and `cal model` yield throughout — the longest unserviced stretch is `cal.c`'s
chopped-average window, 10 ms at the 20 Hz chop every caller uses — and the `capture` CSV dumps
now call `pitrac_service()` every 256 lines. **One exception remains:** `adc_capture()` waits
on its DMA for n / rate seconds without servicing (16384 samples at 1 kHz = 16 s), so with the
watchdog armed by `wdog on` a slow block capture resets the board (§9 backlog). Live strobe mode,
which arms the watchdog itself, cannot reach it: its CLI allowlist refuses `capture`.

---

## Target allocation

| Function | Where it goes | Status |
|---|---|---|
| Beam carrier | PWM **7B** | ✅ done — **validated on hardware**, see above |
| Demod clock | PWM **11B**, phase-locked | ✅ done — **0.15 ticks across 6 reconfigurations** |
| Gate DAC | PWM **6A** | ✅ bench (`6b`/`6c`/`6d` PASS) |
| Threshold DAC | PWM 10A | ✅ done |
| Panel LEDs | PWR 5B + 50 Hz timer; **RDY off PWM entirely** | 🟢 A4; ✅ **A7** (RDY is SIO) |
| Strobe burst | **PIO0 SM0** (base 0) + DMA | ✅ bench (`6a`–`6d`; `32/32` PIO0 slots incl. Phase B `strobe_tail.pio` since `1.76`) |
| **Comparator transit timing** | **PIO2 SM0 (base 16)** | ✅ **A2 done** — *not* PIO0; shot path uses ADC5 software Schmitt (`1.67+`) |
| **Camera trigger/strobe handshake** | **PIO1 SM0** (base 0); FIRE → PIO0 flag 4 | ✅ **A3 bench** (`7a`/`7b`/`7c.0`/`7c.1` PASS on board 1; **`7c.2` PASS on Board 5, 2026-12-09**, `t_cam` ~0.2 µs) |
| I²S mic | **PIO0 SM1** (base 0) + DMA | planned (**0 free PIO0 slots** since `1.76`) |
| Detect + mic acquisition | ADC round-robin → **continuous DMA ring** | ✅ **A1 done** |
| Strobe current capture | ADC ch0 → DMA, burst window | ✅ **done** (`6c` / WP5 live readback) |
| Pi UART | RX DMA ring; TX polled without blocking | ✅ **A5 bench** (Protocol 4/5, `0x07..0x0A`) |
| Power FSM, CLI, calibration, reporting | **CPU — correctly** | ✅ |

⚠ **This table previously said comparator timing goes on PIO0 SM1. That is not
implementable.** PIO0 must be `GPIOBASE = 0` to reach the strobe (GPIO25) and camera
(GPIO8/9/10) pins, and GPIO46 is only reachable at base 16. One block, one base. The
detector therefore gets its own block — see A2.

After A1–A3, the entire hot path is hardware: a ball transit produces a PIO FIFO
word, the camera handshake produces another, the burst plays out of DMA, and the
current waveform lands in a buffer. **Core 1 does arithmetic between events and
nothing during them.**

---

## What genuinely belongs on the CPU

Offloading is not free, and these are correctly software:

- **Power FSM** — millisecond timescales, complex branching, no timing pressure.
- **Burst schedule computation** — a few hundred µs of float math, done before FIRE.
  This line used to say the camera handshake donates that window.
  - 7c.1 measured `t_cam` at about 0.2 µs: one Mira220 in slave mode, its return on both
    strobe inputs (2026-11-18). So it donates almost none.
  - The window is the **first delay**: FIRE comes at the first delay whenever that is
    longer than `t_cam`.
  - With a first delay of 0, FIRE follows the strobes at `t_cam` + 0.087 µs, and there is
    no window. Shot 8 detected at 0.227 µs and fired at 0.313 µs.
  - Budget the math inside the first delay, or before the trigger (review note V112-N2).
- **Calibration routines** — sweeps, statistics, argmax. Inherently sequential.
- **CLI, UART protocol, config** — slow path by definition.
- **Fault policy** — needs judgement, not determinism.

The test to apply: *does this have to happen at a specific time, or merely soon?*
Specific time → hardware. Soon → CPU.
