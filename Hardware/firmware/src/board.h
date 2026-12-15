// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// board.h -- PiTrac "The one board to rule them all" Rev V1
//
// SINGLE SOURCE OF TRUTH for pins and hardware constants.
//
// Every GPIO below was verified against The_One_Board_To_Rule_Them_All.net
// (KiCad netlist export), not just the documentation. If you change a number
// here, re-check the netlist.
//
// Read the HARDWARE FACTS block before touching anything. Several of these are
// load-bearing and are exactly the kind of thing that gets "cleaned up" by
// someone who doesn't know the board.

#ifndef PITRAC_BOARD_H
#define PITRAC_BOARD_H

#include <stdint.h>

// ===========================================================================
// HARDWARE FACTS THAT CONSTRAIN THE FIRMWARE -- do not "simplify" these away
// ===========================================================================
//
// 1. PIN_PWR_TOGGLE (GPIO14) has NO EXTERNAL PULL-UP. The internal pull-up is
//    load-bearing. R42 1K + C40 100 nF give ~100 us of hardware filtering only.
//
// 2. PIN_PULSE_LIMIT_DIS (GPIO27) DEFEATS THE STROBE HARDWARE WATCHDOG.
//    It is written 0 in exactly one place (safe_state()) and nowhere else.
//    There must be no CLI path and no config flag that raises it until the
//    strobe phase is fully characterised. A stuck-high strobe with the
//    watchdog defeated destroys the LED bank and possibly Q9.
//
// 3. The +5V latch (GPIO15) IS THE PI 5's POWER SWITCH. Raising it with a Pi
//    seated and no orderly shutdown corrupts the SD card. Raising it on
//    USB-only power browns out everything. Guarded by V5_MIN_FOR_LATCH at latch
//    time and V5_MIN_SUSTAINED continuously thereafter.
//
// 4. D_COMPARATOR (GPIO46) has an EXTERNAL 10K pull-up (R103). Do not enable
//    an internal pull.
//
// 5. The beam LED is NOT driven directly by the MCU. PIN_MOD_PWM feeds a
//    74LVC1G123 one-shot (U9) that hardware-clamps every high phase. There is
//    no disable path on the beam watchdog -- by design, no DC beam mode exists.
//
// 6. Both one-shots (U5 strobe, U9 beam) run from +3V3, not 5 V. This matters
//    for the clamp width -- see STROBE_HW_LIMIT_US.
//
// 7. Panel LEDs on J7 are fed from the SWITCHED +5V rail. They cannot indicate
//    standby. Use the on-board D5/D6 (always-on +3V3) for pre-latch feedback.
//
// 8. RP2350 erratum E9 (check your die revision): a GPIO input with the
//    INTERNAL PULL-DOWN enabled, driven from a high-impedance source, can latch
//    around 2.2 V instead of pulling to 0. PIN_CAM_STROBE_0/1 and PIN_RPI5_ON
//    are exactly that configuration when the connectors are unpopulated.
//    Never use them as a safety interlock without software confirmation.

// ===========================================================================
// GPIO MAP  (netlist-verified against U3 pin functions)
// ===========================================================================

// --- Raspberry Pi 5 interface (J8 40-pin header) ---------------------------
#define PIN_RPI5_ON          0   // in  : Pi userspace up      (J8.15 <- Pi GPIO22, R29 1K)
#define PIN_HANDSHAKE_0      1   // bidir spare                (J8.16 <-> Pi GPIO23, R36 1K)
#define PIN_SYSTEM_READY     2   // out : armed mirror         (J8.13 -> Pi GPIO27, R41 1K)
#define PIN_IRQ_OUT          3   // out : capture-complete     (J8.11 -> Pi GPIO17, R43 1K)
#define PIN_HANDSHAKE_1      7   // bidir spare                (J8.36 <-> Pi GPIO16, R37 1K)
#define PIN_PI_3V3_SENSE    24   // in  : Pi 3V3 present. R45 10K / R44 100K divider
                                 //       -> 3.3 V * 0.909 = 3.0 V when the Pi is powered.
                                 //       !! The Pi 5's header 3V3 does NOT fall at halt
                                 //       (measured 2026-11-09, BENCH_P8_PI.md 8.1/8.2): this
                                 //       shows power, not "the Pi is down". RPI5_ON is the
                                 //       only down indicator that works (power_pi_is_down()).
#define PIN_RPI5_SHUTDOWN   43   // out : shutdown request     (J8.37 -> Pi GPIO26, R39 1K)

// --- External I2S microphone (J5) ------------------------------------------
#define PIN_I2S_SCK          4   // out (PIO1)  J5.5, R28 220R
#define PIN_I2S_WS           5   // out (PIO1)  J5.3, R26 220R
#define PIN_I2S_DATA         6   // in  (PIO1)  J5.1, R25 220R

// --- Cameras (J4) -----------------------------------------------------------
#define PIN_CAM_STROBE_0     8   // in  : cam0 exposure active (J4.7, R19 220R)
#define PIN_CAM_STROBE_1     9   // in  : cam1 exposure active (J4.8, R24 220R)
#define PIN_CAM_TRIGGER     10   // out : both cameras         (J4.3/4, R18 220R)

// --- Panel (J7) and on-board indicators ------------------------------------
#define PIN_PWR_BTN_LED     11   // out : panel button LED, Q4 sink via R48 47R.  SWITCHED +5V.
#define PIN_READY_LED       12   // out : panel ready LED,  Q5 sink via R49 220R. SWITCHED +5V.
#define PIN_LED_RED         18   // out : on-board D6, 120R, ACTIVE HIGH, always-on +3V3
#define PIN_LED_YELLOW      19   // out : on-board D5, 120R, ACTIVE HIGH, always-on +3V3

// --- Power control ----------------------------------------------------------
#define PIN_PWR_TOGGLE      14   // in  : panel button, ACTIVE LOW, INTERNAL PULL-UP REQUIRED
#define PIN_LATCH_CONTROL   15   // out : high = +5V rail on. Q2 gate; R12 10K pulldown.

// --- Strobe -----------------------------------------------------------------
#define PIN_STROBE_PULSE    25   // out (PIO0) : hardware-clamped pulse gate. R57 1K pulldown.
#define PIN_PULSE_LIMIT_DIS 27   // out : DANGER -- defeats the strobe watchdog. TEST ONLY.
#define PIN_GATE_PWM        28   // out (PWM 6A) : strobe current setpoint DAC
                                 //   *** SHARES SLICE 6A WITH PIN_READY_LED (GPIO12).
                                 //   *** Resolved in firmware 2026-10-02: GPIO12 is SIO
                                 //   *** on/off and strobe.c owns slice 6. See the map.

// --- Optical chain ----------------------------------------------------------
#define PIN_MOD_PWM         31   // out (PWM 7B) : beam carrier. R69 1K pulldown.
                                 //   *** shares slice 7B with PIN_LATCH_CONTROL (GPIO15).
                                 //   *** GPIO15 MUST STAY SIO. See the PWM SLICE MAP below.
#define PIN_HPF_TOGGLE      33   // out : U14 TMUX1219 SEL. 0 = TRACK, 1 = HOLD -- see below.
#define PIN_DEMOD_PWM       39   // out (PWM 11B): demod clock, phase-locked to slice 7
#define PIN_THRESHOLD_PWM   44   // out (PWM 10A): comparator threshold DAC (also ADC4 -- never sample)
#define PIN_D_COMPARATOR    46   // in  : ball-detect comparator. EXTERNAL 10K pull-up (R103).

// --- U14 gated HPF: which SEL level selects which path -----------------------
//
// ✅ RESOLVED ON HARDWARE 2026-08-17, and confirmed against the datasheet.
//
// U14 is a TMUX1219 SPDT. Only ONE throw is connected:
//   S1 -> R96 2M -> GND    with C81 330 nF this is the 0.66 s HPF  ("TRACK")
//   S2 -> NOT CONNECTED    the node floats, C81 holds its charge   ("HOLD")
//
// So HOLD is a genuine open, not a second filter corner. In HOLD the U12B input
// DC level is undefined and drifts on op-amp bias current and switch leakage --
// that is a real, unbounded effect, and it is the state the detector runs in
// while armed.
//
// TMUX1219 truth table (TI datasheet): SEL = 0 -> S1 to D, SEL = 1 -> S2 to D.
// The unselected source goes high-impedance. Therefore on THIS board:
//
//        GPIO33 = 0  ->  S1  ->  R96/GND  ->  TRACK
//        GPIO33 = 1  ->  S2  ->  open     ->  HOLD
//
// **The netlist could not tell us this** -- it encodes only the pin name "SEL" --
// and BENCH_P3_DETECT.md's original assumption that `gpio 33 1` = TRACK was
// backwards. Two independent lines of evidence now agree: `hpf test` on hardware
// reported INVERTED relative to the old constant, and the datasheet truth table
// says the same thing.
//
// Nothing else in the firmware may compare against PIN_HPF_TOGGLE's raw level.
#define HPF_SEL_TRACK        0    // level that selects S1 (the 2M/GND leg)

// C81, the hold capacitor. Used to turn the measured HOLD drift rate into a
// leakage current, which is the number that actually bounds the armed window.
#define HPF_C81_F            330e-9f
#define HPF_SEL_HOLD         (!HPF_SEL_TRACK)

// --- Misc -------------------------------------------------------------------
#define PIN_USB_ENABLE      32   // out : USB-A accessory VBUS switch (Q6 -> Q7)
#define PIN_UART_TX         36   // out : UART1 -> Pi RXD  (J8.10, R30 220R)
#define PIN_UART_RX         37   // in  : UART1 <- Pi TXD  (J8.8,  R31 220R)
                                 // Both connected to UART1 only while a Pi is up
                                 // (safe_state_pi_uart_lines()); the link is pi_link.c.

// ===========================================================================
// ADC CHANNELS  (RP2350B: ADC channel n == GPIO 40+n)
// ===========================================================================
// PWM SLICE MAP -- READ THIS BEFORE PUTTING ANY PIN ON GPIO_FUNC_PWM
// ===========================================================================
//
// RP2350B has 12 slices and the GPIO->slice mapping is NOT the RP2040 formula.
// From SDK 2.3.0 hardware/pwm.h:
//
//     gpio < 32 :  slice = (gpio >> 1) & 7          channel = gpio & 1
//     gpio >= 32:  slice = 8 + ((gpio >> 1) & 3)    channel = gpio & 1
//
// Getting this wrong is easy and the earlier comments in this file did (GPIO28
// was documented as "2A", GPIO31 as "3B", GPIO39 as "7B" -- all wrong).
//
//   GPIO11  PWR_BTN_LED       slice  5B    panel, PWM, active
//   GPIO12  READY_LED         slice  6A    SIO ONLY (on/off) since 2026-10-02
//   GPIO15  LATCH_CONTROL     slice  7B    SIO ONLY
//   GPIO27  PULSE_LIMIT_DIS   slice  5B    SIO ONLY
//   GPIO28  GATE_PWM          slice  6A    strobe DAC, PWM, owned by strobe.c
//   GPIO31  MOD_PWM           slice  7B    beam carrier, PWM, active
//   GPIO39  DEMOD_PWM         slice 11B    demod clock, PWM, active
//   GPIO44  THRESHOLD_PWM     slice 10A    comparator DAC, Phase 3
//
// THREE PAIRS COLLIDE, and in every case it is the SAME CHANNEL, not merely the
// same slice. That distinction is the whole problem:
//
//   same slice, DIFFERENT channel (6A vs 6B) -> shares TOP and DIV, so a common
//       frequency, but each channel has its OWN compare register. Independent
//       duty cycles. This is fine and is the normal way to get two PWMs from one
//       slice.
//   same slice, SAME channel (6A and 6A)     -> ONE compare register. The block
//       produces a single output and the GPIO mux routes it to both pins. They
//       emit the IDENTICAL waveform. There is no second register to write, so
//       "let the one that needs a specific frequency win" does not help --
//       the duty is shared too.
//
// Any two GPIOs **16 apart** collide this way: slice = (gpio>>1)&7 wraps and the
// channel bit (gpio&1) is unchanged. 12/28, 15/31, 11/27 are all exactly 16 apart.
// **Design rule for the next board spin: never put two PWM functions on GPIOs
// 16 apart.** Note slice 6 channel B (GPIO13/GPIO29) is unassigned -- had the
// ready LED been routed to GPIO13, it and GPIO28 would have coexisted perfectly.
//
// 1. GPIO12 READY_LED  vs GPIO28 GATE_PWM   -- slice 6A. RESOLVED IN FIRMWARE
//    2026-10-02 (ARCHITECTURE.md A7). Whichever pin was configured second used to
//    take over both, so LED brightness could have become the strobe current
//    setpoint. The ready LED now gives up the PWM block: panel.c drives it as SIO
//    on/off, and strobe.c owns slice 6 and refuses to raise the gate if GPIO12 is
//    ever found on GPIO_FUNC_PWM again. Never put GPIO12 back on PWM.
//
// 2. GPIO15 LATCH_CONTROL vs GPIO31 MOD_PWM -- slice 7B. Safe ONLY because GPIO15
//    stays SIO. If GPIO15 were ever set to GPIO_FUNC_PWM it would switch the +5V
//    rail -- the Pi's power -- at the beam carrier frequency and duty. NEVER put
//    GPIO15 on PWM.
//
// 3. GPIO11 PWR_BTN_LED vs GPIO27 PULSE_LIMIT_DIS -- slice 5B. Safe ONLY because
//    GPIO27 stays SIO (see hard rule 2 above). If GPIO27 were ever set to
//    GPIO_FUNC_PWM it would toggle the strobe hardware watchdog defeat line at the
//    panel LED's ~1 kHz. NEVER put GPIO27 on PWM.
//
// beam.c and panel.c both resolve slices at runtime via pwm_gpio_to_slice_num(),
// so the CODE has always been correct. It was the documentation that was wrong.
//
// ===========================================================================
#define ADC_FIRST_GPIO      40

#define ADC_CH_CURRENT       0   // GPIO40 : strobe current sense, 135 mV/A (R65||R66 = 0.135R)
#define ADC_CH_5VIN          1   // GPIO41 : +5V_IN / 2 (R46 100K / R47 100K)
#define ADC_CH_TIA           2   // GPIO42 : raw TIA carrier (R82 1K + D13 BAT54S clamp)
// channel 3 = GPIO43 = RPI5_SHUTDOWN  -> digital output, NEVER sample
// channel 4 = GPIO44 = Threshold_PWM  -> digital output, NEVER sample
#define ADC_CH_DETECT        5   // GPIO45 : post-filter detect signal (comparator + input)
// channel 6 = GPIO46 = D_Comparator   -> digital input,  NEVER sample
#define ADC_CH_MIC           7   // GPIO47 : mic amp, 1.65 V bias

// Mask of channels that are safe to sample. Anything outside this is a pin
// configured as a digital output; sampling it is a bug, not a measurement.
#define ADC_VALID_MASK  ((1u << ADC_CH_CURRENT) | (1u << ADC_CH_5VIN) | \
                         (1u << ADC_CH_TIA)     | (1u << ADC_CH_DETECT) | \
                         (1u << ADC_CH_MIC))

// ===========================================================================
// ELECTRICAL / SCALING CONSTANTS
// ===========================================================================

#define ADC_VREF_V           3.3f
#define ADC_FULL_SCALE       4095.0f

// +5V_IN monitor: R46/R47 = 100K/100K -> exactly /2 nominal.
// cal.adc1_scale trims the real divider + ADC INL (both ~1%), which matters
// because we are discriminating 2.30 V from 2.60 V.
#define V5IN_DIVIDER         2.0f

// --- The USB-vs-external-supply discriminator -------------------------------
//
// MEASURED ON THIS BOARD (2026-07-29):
//   USB-C only     4.85 V   (host VBUS 5.2 V less ~0.35 V across D8, an SS14)
//   Bench PSU / Meanwell   5.20 V
//
// Two DIFFERENT thresholds, because the two checks answer different questions.
//
// V5_MIN_FOR_LATCH -- asked in STANDBY, BEFORE closing the latch, with no load
// on the +5V rail. "Is there a real supply, or only USB?" Latching on USB would
// brown out the Pi and sit below the boost's 4.74 V UVLO.
//
// Sits at the midpoint of the two measured values, ~170 mV from each. The
// original single 4.90 V threshold left only 50 mV above the USB reading -- at
// the ADC pin that is ~25 mV, or about 31 codes, and the R46/R47 divider's two
// 1% resistors can contribute +/-50 mV of error at 5 V by themselves. Since
// `adc5vcal` is RAM-only and lost on every reset, this guard has to be right
// UNCALIBRATED on a cold boot, so it needs real margin.
//
// TRADE-OFF, made knowingly: a supply below ~5.05 V will now be refused. The
// design specifies a Meanwell LRS-75-5 set to 5.2 V, so set bench supplies to
// 5.2 V. If you deliberately want to run lower, lower this -- but re-measure
// your USB-only voltage first and keep the gap.
#define V5_MIN_FOR_LATCH     5.05f

// V5_MIN_UNDER_LOAD -- asked in POWERING_ON, AFTER the latch closed, with the
// Pi and the boost now drawing. A real supply legitimately sags here, so reusing
// the discriminator threshold would false-fault. This is a genuine-collapse
// floor only: set below the boost UVLO (4.74 V on / 4.52 V off) and the Pi 5's
// 4.64 V brownout warning, above its 4.2 V fatal threshold.
#define V5_MIN_UNDER_LOAD    4.60f

// V5_MIN_SUSTAINED -- polled continuously WHILE LATCHED. Catches the supply being
// removed after the latch already closed, which the one-shot check at latch time
// cannot see.
//
// The failure it prevents (found on the bench 2026-07-30): latch on with both USB
// and the bench supply connected, then unplug the bench supply. Q3 stays closed, so
// the +5V rail -- Pi, boost, beam LED, analog -- is now fed from USB VBUS through
// D8, an SS14 rated 1 A. With no Pi that looks stable and harmless. With a Pi 5 on
// the header it is a multi-amp load through a 1 A diode: brownout, SD corruption,
// and a cooked D8.
//
// Set above the USB-only level (~4.6-4.85 V measured, port dependent) and above the
// Pi 5's 4.64 V brownout warning, so we act before the Pi notices.
#define V5_MIN_SUSTAINED     4.90f

// Debounce, and it is load-bearing. From Phase 6 the rail is EXPECTED to sag during
// strobe bursts -- the boost UVLO is deliberately bracketed at 4.74/4.52 V for that
// reason. A bare threshold would trip on every shot. A removed supply is a sustained
// low; burst sag is milliseconds. Requiring half a second of continuous low cleanly
// separates the two.
#define V5_LOW_DEBOUNCE_MS      500
#define V5_MONITOR_INTERVAL_MS  100   // ~0.5 ms of ADC work per 100 ms

// Strobe current sense: 0.135 R -> 135 mV/A, read through R32 4K7.
#define STROBE_SENSE_V_PER_A 0.135f

// ===========================================================================
// TIMING / CARRIER CONSTANTS
// ===========================================================================

#define SYSCLK_HZ            150000000u

// Beam carrier. TOP+1 = 1440 divides 150 MHz exactly, and 30 % lands on an
// integer level (432), so both duty and demod phase are exact.
//   f = 150e6 / 1440 = 104166.67 Hz
//   phase resolution = 1 tick = 6.67 ns = 0.25 deg
// THIS IS THE FINAL CARRIER. Decided 2026-08-28: one frequency for every board
// and every user, chosen for uniformity over per-board SNR. A per-board carrier
// would need a scan, a `cal model` re-fit and a recorded frequency per board,
// repeated on every replacement -- for a few percent of signal.
//
// DO NOT pick a carrier with `scan carrier`'s "BEST by SNR". That command is a
// VERIFICATION now, not an optimisation, and its SNR column cannot rank
// frequencies anyway: the scan chops the beam, halving its average duty, so the
// LED cools through the run and `signal` climbs with ELAPSED TIME. Board 3's
// nine rows came out pre-sorted -- 1 in 363,000 by chance. See cal.c.
//
// The folding concern that motivated the scan is MEASURED CLEAR (2026-08-31).
// A square-wave demodulator folds anything near an odd harmonic n*fc down to
// |fi - n*fc|, and the only switcher tone on +5 V is a dithered band at
// 762.9-833.1 kHz. `scan carrier 95000 115000 9` put 7*fc INSIDE that band at
// three separate points and sigma_noise stayed flat, so it does not couple.
// (The 1.055 MHz nominal this comment used to quote was never confirmed and is
// ~24 % off the measured tone. See BENCH_P3_DETECT.md 3.6.)
#define CARRIER_TOP_DEFAULT  1439u
#define CARRIER_LEVEL_30PCT   432u   // 432/1440 = exactly 30.000 %
#define DEMOD_LEVEL_50PCT     720u

// ---------------------------------------------------------------------------
// HIGH-BANK PWM COLLISIONS -- the "16 apart" rule above is WRONG above GPIO32.
//
// The slice map earlier in this file says "any two GPIOs 16 apart collide",
// which is true for GPIO < 32 where slice = (gpio>>1)&7. Above 32 the SDK uses
// slice = 8 + ((gpio>>1)&3), so the index has period 8, NOT 16 -- and the
// collision pairs in the high bank are EIGHT apart. Verified against SDK 2.3.0
// PWM_GPIO_SLICE_NUM().
//
//   GPIO36 UART_TX      vs GPIO44 THRESHOLD_PWM  -> slice 10A  *** SEE BELOW ***
//   GPIO37 UART_RX      vs GPIO45 ADC_CH_DETECT  -> slice 10B  safe (ADC in)
//   GPIO39 DEMOD_PWM    vs GPIO47 ADC_CH_MIC     -> slice 11B  safe (ADC in)
//   GPIO33 HPF_TOGGLE   vs GPIO41 ADC_CH_5VIN    -> slice  8B  safe (ADC in)
//   GPIO35 (unassigned) vs GPIO43 RPI5_SHUTDOWN  -> slice  9B  safe (both SIO)
//   GPIO38 (unassigned) vs GPIO46 D_COMPARATOR   -> slice 11A  safe (input)
//
// *** GPIO36 / GPIO44 IS A LIVE PAIR. *** Threshold_PWM is a real PWM output as
// of Phase 3. UART_TX coexists ONLY because it stays SIO / GPIO_FUNC_UART.
// If GPIO36 is ever put on GPIO_FUNC_PWM, the UART to the Pi and the comparator
// threshold become one compare register: the threshold would move with the
// serial data, and the Pi link would carry the threshold duty. NEVER PUT GPIO36
// ON PWM. This is the same failure as CR-01, found the same way, one bank up.
//
// Design rule for the next board spin, corrected: below GPIO32 keep PWM
// functions off pins 16 apart; at or above GPIO32, off pins 8 apart.
//
// TWO MORE PAIRS, found 2026-08-14 by GENERATING the table instead of writing
// it by hand (tools/netlist_report.py). Neither is in the list above, and both
// are the kind of thing an ordinary-sounding change walks straight into:
//
//   GPIO2  SYSTEM_READY  vs GPIO18 LED_RED     -- slice 1A
//   GPIO3  IRQ_OUT       vs GPIO19 LED_YELLOW  -- slice 1B
//
// Both status LEDs are plain SIO on/off today, so nothing is broken. But "dim
// the status LEDs with PWM" is a completely reasonable request, and doing it
// would silently start toggling SYSTEM_READY or IRQ_OUT -- both Pi-facing
// signals. If the status LEDs ever need brightness control, use software PWM off
// the 50 Hz timer the way ARCHITECTURE.md A4 describes for the panel ring.
//
// THE FULL, GENERATED COLLISION TABLE LIVES IN /HARDWARE_REFERENCE.md section 11.
// This comment is a summary of it and can go stale; that file cannot, because it
// is regenerated from the netlist and `--check` fails if it drifts.
// ---------------------------------------------------------------------------

// NOTE: there are deliberately no PWM_SLICE_* constants here.
//
// There used to be four, and THREE OF THEM WERE WRONG -- they carried the same
// 3B/7B/2A numbering that the PWM SLICE MAP above was corrected for on
// 2026-07-31, and were simply missed in that pass. Nothing referenced them, so
// the error was invisible. Every slice in this firmware is resolved at runtime
// with pwm_gpio_to_slice_num() / pwm_gpio_to_channel(), which cannot go stale
// when a pin moves. Keep it that way: if you need a slice number, ask the SDK.
//
// U9 BEAM ONE-SHOT CLAMP.
//
// Modulation_PWM feeds a 74LVC1G123 monostable wired A=GND, B=~CLR. A rising
// edge triggers it; the LED high phase is min(commanded, t_w) and NOTHING can
// defeat it. Measured on this board 2026-08-13: t_w = 122.68 us, spread 0.22 us
// over 1291 pulses.
//
// This is SEPARATE from STROBE_HW_LIMIT_US below even though both are the same
// part and RC. They have already diverged: U5 measured 135 us on board 1 against
// U9's 122.68 us. A shared constant would silently move the beam's safety check
// with the strobe's.
//
// Board 1's figure, for what `beam` and `beam clamp` print as an ESTIMATE. No
// check uses it, and no check uses any U9 width (image 1.16, review finding
// V115-F2): the duty ceiling is on the PWM pin's high time (beam.h), and U9's
// ~CLR is that pin, so U9 itself can only shorten the pulse. Widths of this circuit measured so far: U9 120.96 and 122.68 us
// (boards 4 and 1), U5 134 and 135 us (boards 5 and 1; the same part, R and C).
// Board 5's U9 has not been measured. No maximum is published for this R and C
// (R68 56 k 1 %, C57 2.2 nF C0G 5 %: R*C 115.9-130.7 us; TI gives K in K*R*C only
// as typical curves), so a width of any board is not known until it is measured.
// Images 1.14 and 1.15 bounded the LED's duty with 122 us and then 200 us; neither
// held for every board.
#define BEAM_ONESHOT_CLAMP_US    122u    // U9, MEASURED 2026-08-13 (122.68 us)

// Average-current ceiling for the beam: since image 1.16 the Modulation_PWM pin's
// high time as a share of its period (beam.h). The LED's duty is the pin's plus
// the drive chain's stretch times the frequency, measured per board (owner,
// 2026-11-26; image 1.17, review finding V116-F1). 35 % is the design ceiling;
// CR-12 lowered the intended sustained operating point to 25 % (base ~87.5 C)
// because 30 % puts the junction at 123-133 C against a 145 C max.
#define BEAM_DUTY_CEILING      0.35f
#define BEAM_DUTY_OPERATING    0.25f   // Phase 3 onward; see NEXT_BOARD_REV CR-12

// THE CARRIER'S RANGE, enforced in beam.c for every path that sets it (`beam freq`,
// `beam sweep`, `beam clamp`, `cal model`, `scan carrier`, a restore, the saved
// config): beam_configure() refuses anything else and changes nothing (owner,
// 2026-11-26; image 1.17, review finding V116-F1). Until 1.16 the CLI took 1 Hz to
// 75 MHz, far past anything measured.
//  - 1 kHz is `beam clamp`'s, the lowest anything uses. At 25 % the pin's longest
//    pulse is then 250 us, whatever U9 does.
//  - 200 kHz is above everything in use: the carrier is 104.17 kHz, and `cal model`
//    and `scan carrier` default to 80-200 kHz. Board 1's Q2 sweep went to 250 kHz
//    (BENCH_P2_BEAM.md 2d), but it read the duty to two figures (1.2 of 4.0 us),
//    which bounds the chain's stretch only to about +-50 ns. BRINGUP_NEW_BOARD.md
//    Step 6.3b measures each board's at the carrier and at 150 and 200 kHz.
#define BEAM_FREQ_MIN_HZ          1000u
#define BEAM_FREQ_MAX_HZ        200000u
// The same range as a period in sysclk ticks (divider x (TOP + 1)): 750..150000.
#define BEAM_PERIOD_MIN_TICKS   (SYSCLK_HZ / BEAM_FREQ_MAX_HZ)
#define BEAM_PERIOD_MAX_TICKS   (SYSCLK_HZ / BEAM_FREQ_MIN_HZ)

// DAC PWM: TOP+1 = 1024 -> 146.5 kHz, 3.2 mV steps.
//
// Shared by both PWM DACs, because their filters are identical 10K/0.1uF ladders
// (netlist, rechecked 2026-10-02): the comparator threshold DAC (GPIO44, R86/C74
// then R89/C76) and the strobe gate DAC (GPIO28, R55/C52 then R58/C53).
//
// Filtered by R86/C74 then R89/C76 (10K/0.1uF each). Those are NOT two
// independent 1 ms poles -- the second section loads the first, so the real
// poles of the cascaded ladder are at RC/0.382 = 2.62 ms and RC/2.618 = 0.382 ms.
// Settle to 5 tau of the DOMINANT pole, not of the isolated 1 ms product.
#define DAC_TOP              1023u
#define DAC_SETTLE_MS          20u    // 5 x 2.62 ms dominant pole, rounded up

// ---------------------------------------------------------------------------
// U5 STROBE ONE-SHOT CLAMP -- MEASURED.
//
// The number moved three times, so the history matters. The .md quoted 113 us
// for both 74LVC1G123 one-shots. The datasheet's K ~= 0.7 at 3.3 V predicted
// ~86 us from R = 56K, C = 2.2 nF. U9 -- the identical circuit, BOM-confirmed --
// measured 122.68 us on 2026-08-13 (spread 0.22 us over 1291 pulses), so K ~ 1.0.
// U5 itself measured 135 us on board 1 in 6a.1 (2026-10-06), the same at 200 and
// 1000 us commanded. The RC therefore varies ~10 % between parts.
//
// STROBE_HW_LIMIT_US is a WORST CASE, not one board's number: board 1's 135 us
// plus a little for parts not yet measured. It is the longest pulse the
// hardware can deliver, which is what the charge interlock must assume when a
// request is longer than the clamp. A board that measures above it in 6a.1
// raises it. (It was STROBE_HW_LIMIT_US_ASSUMED = 122, U9's value, until
// 2026-10-07.)
//
// STROBE_SW_MAX_US must stay BELOW every board's clamp, or slow-ball pulses get
// truncated by hardware instead of controlled by firmware. 100 us sits 35 us
// under board 1's U5. It also meets the .md S15 slow-ball row (100 us at
// 10 m/s); the 73 us limit before 2026-08-13 did not. A board whose U5 measures
// under ~110 us needs a look at this margin.
#define STROBE_HW_LIMIT_US         137    // U5 worst case; board 1 measured 135 us (6a.1)
#define STROBE_SW_MAX_US           100    // meets .md S15 at 10 m/s; 35 us under board 1's U5
#define STROBE_MIN_GAP_US          150    // let the VIR bulk caps breathe between pulses

// How long past the nominal enable->IRQ0 time a firing may run before the engine
// is stopped and the run reported as TIMEOUT.
#define STROBE_TIMEOUT_MARGIN_US 20000u

// Per-burst charge ceiling, in millicoulombs. BENCH_P6_STROBE 6a.3 has referred
// to this constant since it was written; it did not exist until 2026-08-28.
//
// Charge per burst is (pulses x width x current). At the design 10 pulses and
// 9 A, the .md S15 schedule gives:
//
//   ball    width    charge      vs 6.0 mC
//   90 m/s   11 us   0.99 mC     fine
//   50 m/s   20 us   1.80 mC     fine
//   20 m/s   50 us   4.50 mC     fine, 25 % margin
//   10 m/s  100 us   9.00 mC     *** OVER -- the interlock must SHED pulses ***
//
// So the slow-ball row is the only one that trips it, and shedding there is the
// designed behaviour rather than an error. The design (.md 13.4) sheds pulses
// and KEEPS THE SPACING, down to BURST_PULSES_MIN: at 10 m/s the burst becomes
// 6 pulses spanning 21.4 ms instead of 10 spanning 38.5 ms -- fewer freeze
// positions, not sparser ones. (This comment used to say shedding "costs sample
// density, not coverage". That contradicted the design and is withdrawn.)
//
// What the number is: a VIR sag budget, Q = C x dV = ~670 uF x ~9 V (.md 13.1,
// section 15), keeping headroom over the LED string Vf. It is not a thermal
// limit.
//
// MEASURED ON BOARD 1 (6c Steps 4b and 5, 2026-10-16; PROGRESS.md section 6):
// the bank is ~600 uF, not the ~670 uF assumed (677 nominal). The boost goes
// into hiccup after a 50 or 100 us pulse at 9 A, so a burst runs from the bank
// alone apart from ~0.25 mC in its first ~0.3 ms. The 5.4 mC slow-ball burst
// sagged VIR 8.8 V and left ~3.5 V across Q9 against its ~1-1.5 V need; a 6 mC
// burst should leave ~2.5 V. The owner kept 6 mC (2026-10-16); the readback's
// shape check is the guard if a weaker bank runs short. Do not raise it to make
// a test pass.
#define BURST_CHARGE_MAX_MC        6.0f
#define BURST_PULSES_NOMINAL       10u    // S15 assumes 10 per burst, 9 gaps
#define BURST_PULSES_MIN            3u    // .md 13.4: shed no further than this

// Schedule inputs from the design (.md 13.1 config, 13.4 compute_schedule()).
// Integer micrometres so period rounding is exact. Raised from 42670 um (1.00x
// ball diameter) to 54000 um (1.265x ball diameter) so +5-10% v_beam bias never
// causes physical ball overlap between adjacent flashes, matching the minimum
// gap in the aperiodic non-overlapping pulse schedule.
#define STROBE_BLUR_BUDGET_UM      1000u   // max ball travel during one pulse
#define STROBE_FREEZE_SPACING_UM  54000u   // 1.265x ball diameter min non-overlapping spacing
#define STROBE_V_MIN_MPS            2.0f   // .md 13.1 plausibility window
#define STROBE_V_MAX_MPS          100.0f

// The DESIGN target (2 strings x 4.5 A). It is what `strobe cal` solves for by
// default (6c) and the current at which burst charge is evaluated -- always the
// design value, never a measured one, so the charge limits stay pessimistic.
#define STROBE_TARGET_CURRENT_A     9.0f

// The DAC filter output feeds U6A, a non-inverting stage referenced to ground:
// gain = 1 + R60 20K / R59 10K = 3 (netlist 2026-10-02). U7, a complementary
// emitter follower, drives TP3 and closes the loop, so TP3 = 3 x the filtered
// DAC. U6 runs from +12 V, so TP3 cannot reach 3 x 3.3 V = 9.9 V exactly: expect
// it to flatten somewhere near the top. R59 + R60 also load TP3 with 30K to GND.
#define STROBE_GATE_AMP_GAIN        3.0f

// Bench-command bounds. Written without a `u` suffix so cli.c can stringify them
// into `help`, which keeps the help text from drifting away from the limits.
#define STROBE_MIN_WIDTH_US          5     // .md 13.4 clamp floor; PIO encodes >= 3
#define STROBE_CLAMPTEST_MAX_US   2000     // 6a.1 only: deliberately past the U5 clamp
#define STROBE_MAX_GAP_US        50000     // sanity bound on a typed manual gap
#define STROBE_BURST_MAX_PULSES     16

// ---------------------------------------------------------------------------
// 6c/6d LIVE MODE -- the first firmware that can command LED-bank current.
//
// Bench guards, not production limits: Phase 7's firing path will need its own.
// The policy is in strobe_plan.c and the measurement in strobe_live.c, both
// host-tested.
//
// THE ESTIMATE THE GUARDS WERE SIZED FROM. There is no analog servo: current =
// (TP3 - Vgs(Q9)) / (R65||R66 0.135 R + Q10's Rds(on) ~0.02 R), so at most
// ~6 A per volt at TP3, less once Q9's own transconductance is counted. One DAC
// level is 3.29 V x 3 / 1024 = 9.6 mV at TP3, so at most ~0.06 A. The design
// expected TP3 ~4.5-6 V at 9 A.
// MEASURED ON BOARD 1 (6c Step 4, 2026-10-16): 9 A at level 439 (42.9 %, TP3
// 4.233 V on the DMM), and ~0.049 A per level (~5.1 A/V) near 9 A.
// ---------------------------------------------------------------------------

// Gate ceiling while live: 717 of 1024 = 70.0 % (what `strobe gate 70` asks for)
// -> TP3 ~6.9 V, above the 4.5-6 V the design expected at 9 A. `strobe cal`
// fails at it rather than pass it.
// It is the OUTER bound only. Board 1 reaches 9 A at TP3 4.23 V (42.9 %), so at
// ~5 A/V the ceiling would ask for far more than the 10.8 A stop (2026-10-16).
// What bounds the current is the per-firing OVERCURRENT checks, the staircase,
// and -- once `strobe cal` has solved -- the session cap below (owner's option c,
// 2026-10-16).
#define STROBE_LIVE_GATE_CEILING      717u

// THE STAIRCASE RULE. While live, the gate may be raised to at most this many
// levels above the highest level already FIRED AND MEASURED within limits since
// live mode was armed. 31 levels = 3.0 % = 0.30 V at TP3 = at most ~1.8 A. So, WHILE
// THE LOAD STAYS CONNECTED, no typed command can jump from a measured current to an
// unmeasured one more than ~1.8 A higher. Arming starts the staircase again from 0.
// Typed steps of 3 % (`strobe gate 3`, 6, 9 ... 69, 70) always fit: 3 % rounds to
// 30 or 31 levels.
#define STROBE_LIVE_GATE_STEP_MAX      31u

// OPEN-LOAD STAIRCASE GUARD (HANDOFF.md section 3 Rule 9; BENCH_P6_STROBE.md 6c
// Step 3; v1.65). Below 30 % gate Q9 may still sit below Vgs(th) and legitimately
// read zero current, so the staircase may climb through sub-threshold levels.
// At or above 30 % (307 of 1024 = 29.98 %, what `strobe gate 30` asks for;
// TP3 ~2.96 V), a connected LED bank conducts well above the ~72 mA detect floor.
// A step after a dark read is capped at this checkpoint BEFORE it fires.
// Firing at level >= STROBE_LIVE_OPEN_LOAD_GATE_MAX with zero detected current
// (open load / unplugged J3) NEVER advances the staircase, vetoes Phase B tail,
// drops the gate to 0, and exits live mode with STROBE_LIVE_EXIT_OPEN_LOAD.
#define STROBE_LIVE_OPEN_LOAD_GATE_MAX 307u

// Stop current: 1.2 x the 9 A design target (BENCH_P6 6c). Any of these latches
// FAULT_STROBE_OVERCURRENT and leaves live mode with the gate at 0:
//   - a plateau (a pulse's mean) above I_STOP;
//   - a level above I_STOP held for two samples in a row (2026-10-15: a pulse
//     that creeps up as Q9 heats can cross it with its mean still under);
//   - two of ANY three consecutive samples above I_STOP, anywhere in the record
//     (2026-10-15, the owner's decision on independent review's recommendation:
//     repeated over-limit peaks -- ringing, an oscillating gate loop -- passed the
//     two rules above whenever the mean stayed under and no two adjacent samples
//     were both over, e.g. 9 / 12 A alternating; test policy_two_of_three);
//   - any single sample above I_PEAK_STOP.
// These are SAMPLED rules, 2 us apart -- not a guarantee about every 2 us of
// current: an excursion can fall between samples. The scope on TP4 stays the
// primary check for ringing (6c Step 3); the firmware is the backstop.
#define STROBE_LIVE_I_STOP_A         10.8f
#define STROBE_LIVE_I_PEAK_STOP_A    13.0f

// Pacing. Pulses come from the VIR bulk caps and the PSU only sees the average:
//   - at least 100 ms between live firings (a burst is one firing);
//   - at most 30 mC in any 10 s, booked BEFORE firing at the 9 A design current
//     and the clamp-limited width -- pessimistic by construction. 30 mC per 10 s
//     is 3 mA average from VIR. A 20 us pulse books 0.18 mC; a burst at the
//     6 mC BURST_CHARGE_MAX_MC limit books 6 mC, so five of those per 10 s.
#define STROBE_LIVE_MIN_INTERVAL_MS     100u
#define STROBE_LIVE_BUDGET_MC          30.0f
#define STROBE_LIVE_BUDGET_WINDOW_MS  10000u
#define STROBE_LIVE_BUDGET_SLOTS        128u   // > window / interval: cannot fill

// Live mode drops itself after this long with no strobe command: gate to 0,
// and the watchdog it armed back off.
#define STROBE_LIVE_IDLE_TIMEOUT_MS  300000u

// ADC0 readback. BURST mode is ch0 alone at 500 ksps = 2 us per sample, into the
// 16384-sample ring (32.768 ms).
//   WATCH_MAX : the watched first 28 ms window (fits the 32.768 ms ring and the
//               31.5 ms BURST_HARD_STOP with PRE baseline, POST turn-off
//               headroom, ARMED->BURST switch latency, and default 1 ms camera
//               launch margin; blocking strobe_run() also requires
//               enable->IRQ0 <= WATCH_MAX).
//   SPAN_MAX  : total live burst span under owner decision D3 (150 ms, covering
//               bin 4 71.1 ms and upstream's 145 ms putter pattern). Pulses
//               after 28 ms play out unwatched ONLY after the watched first 28 ms
//               passes STROBE_VERDICT_OK; 6 mC burst charge, booking, widths
//               5..100 us, gaps >= 150 us, and pacing still count every pulse.
#define STROBE_LIVE_SAMPLE_US             2u
#define STROBE_LIVE_PRE_US              200u
#define STROBE_LIVE_POST_US             200u
#define STROBE_LIVE_WATCH_MAX_US      28000u
#define STROBE_LIVE_SPAN_MAX_US      150000u
#define STROBE_LIVE_BURST_MAX_US            32000u   // hard upper bound on continuous ADC_MODE_BURST / +5V_IN blackout (us)
#define STROBE_LIVE_BURST_HANDOFF_MARGIN_US   500u   // F4: headroom for SRAM stop/handoff + resumed ch1 conversion <= 32,000 us
#define STROBE_LIVE_BURST_HARD_STOP_US      (STROBE_LIVE_BURST_MAX_US - STROBE_LIVE_BURST_HANDOFF_MARGIN_US)
#define STROBE_LIVE_LAUNCH_MARGIN_US           50u   // F1: conservative launch-to-FIRE PIO/tick margin inside IRQ-masked bracket
#define STROBE_LIVE_TAIL_MIN_SLACK_US        6000u   // min slack between watch freeze and first unwatched tail pulse (covers ~3.46 ms ELF WCET + supply-confirm + margin)
#define STROBE_LIVE_TAIL_MAX_LATE_US           30u   // max Phase B launch lateness (< CAM_HOLD_MARGIN_US = 50 us)
#define STROBE_LIVE_IDLE_PRE_FIRE_US          800u   // slow-ball ADC_MODE_IDLE pre-fire dwell switch margin (us)
#define STROBE_LIVE_WAVE_MAX_SAMPLES        16128u   // 32.256 ms (< 16384 ring): full STROBE_LIVE_BURST_MAX_US (32 ms) + margin

// The BURST ring is not trusted to start on time (board 1, 2026-10-12: ADC0 had
// written 122 samples ~440 us after the switch, and a copy sized by the clock
// returned the previous mode's leftovers as the baseline). So a live firing
// waits until the DMA has actually written PRE's worth of ADC0 -- counted from
// the ring's own write index -- and refuses to fire if that takes longer than
// RING_TIMEOUT. Nothing has fired at that point.
#define STROBE_LIVE_RING_READY_SAMPLES  (STROBE_LIVE_PRE_US / STROBE_LIVE_SAMPLE_US)
#define STROBE_LIVE_RING_TIMEOUT_US    5000u

// A record with less baseline than this is NO USABLE DATA, never a verdict. The
// window gives ~76 samples (160 us before the enable, less the split's margin).
#define STROBE_LIVE_PRE_MIN_SAMPLES      50u

// Coverage (independent review, 2026-10-12): was the firing OBSERVED, with not
// one ADC0 sample missing? Since round 6 the PROOF is the freeze's hardware
// flags (adc_engine.h, "WHY A FREEZE'S RECORD IS COMPLETE"); the SysTick check
// below is a cross-check that can only reject.
//
// Two snapshots, at the enable and after the post window. Each BRACKETS the
// instant a ring transfer is ISSUED -- the DMA write index advancing as the
// transfer enters the address FIFOs, not its SRAM write completing (round 4;
// datasheet 12.6.4) -- between two SysTick readings (adc_ring_snapshot(), run
// from SRAM with interrupts off), so it carries its own measured uncertainty
// instead of an assumed one (round 3: a flash fetch stall between the index
// read and the timestamp could have cancelled a missing sample). ADC samples
// are exactly 96 clk_adc = 2 us = 300 clk_sys cycles at 150 MHz, one crystal,
// so the issues are samples x 300 apart, give or take the spread of the
// conversion-to-issue latency.
//
//   BRACKET_MAX  a snapshot whose bracket is wider is rejected outright: a stall,
//                contention, anything that was not a few SRAM instructions.
//   DMA_SPREAD   the bound on how much the conversion-to-ISSUE latency can differ
//                between the two snapshots: clock-domain crossing (<= 1 cycle),
//                and arbitration -- removed at the first snapshot by waiting for
//                the PIO feed's initial fill (strobe.c). DERIVED, not measured;
//                review round 5 holds the completeness of that derivation (e.g.
//                ADC-FIFO read service time and DMA queue back-pressure) as an
//                OPEN item.
//
// Accept iff the measured interval, widened by DMA_SPREAD, contains exactly
// samples x 300: |centre - N x 300| <= (b1 + b2) / 2 + DMA_SPREAD, at most
// 40/2 + 40/2 + 20 = 60 cycles -- never wider than round 2's +-60. One missing
// sample is 300 out, and 300 > 2 x 60, so it can never be inside the window.
#define STROBE_LIVE_SNAP_BRACKET_MAX     40u    // cycles
#define STROBE_LIVE_DMA_SPREAD_CYCLES    20u

// Pulse detection, in ADC codes (0.806 mV = 6.0 mA at 135 mV/A):
//   - a pulse is a run of samples more than DETECT_MIN above the baseline: an
//     ABSOLUTE floor. Until 2026-10-15 it was max(DETECT_MIN, half the record's
//     peak), and on board 1 (2026-10-13, gate 24 %) a 3.3 A turn-on spike put
//     that line at ~1.5 A: the 0.72 A pulse under it read as "no current". The
//     same rule would have hidden a stuck-on current under any larger spike.
//   - a baseline (the mean of the window before the first edge) above
//     BASELINE_MAX means current was flowing BEFORE the pulse. A constant
//     current through the whole window lifts the baseline with it, so this
//     absolute check is what sees one below ~BASELINE_MAX.
#define STROBE_LIVE_DETECT_MIN_CODES     12u   // ~72 mA
#define STROBE_LIVE_BASELINE_MAX_CODES   40u   // ~0.24 A

// Pulse shape (the other half of the 2026-10-13 finding). A pulse of four or
// more samples has a SETTLED level: the median of its samples less the two
// edge samples. The firing is NOT CLEAN -- live mode ends, no fault latched,
// the staircase does not move -- if any sample of a pulse is above
// settled x (1 + TOL) + MARGIN (an overshoot), or any sample but the two edges
// is below settled x (1 - TOL) - MARGIN (a dip, or a split plateau).
//   TOL     25 %. 6c's pass criterion is "no ringing over ~20 % of the plateau",
//           judged on the scope; the firmware is the backstop, a little wider.
//   MARGIN  2 x DETECT_MIN (~0.14 A), so a pulse near the floor -- a few codes of
//           signal on +-1-2 codes of noise -- cannot trip it.
// Board 1 before its gate-drive rework: gate 21 % sampled a 53-code peak on a
// 17-code settled level (bound 46); 24 % ~510 on ~120 (bound 174). After the
// rework, 24 % peaks at 1.01-1.02x. At 9 A the bound is ~11.4 A, between I_STOP
// and I_PEAK_STOP.
#define STROBE_LIVE_SHAPE_TOL            0.25f
#define STROBE_LIVE_SHAPE_MARGIN_CODES   (2u * STROBE_LIVE_DETECT_MIN_CODES)

// Applied to EVERY live firing: current on for longer than this, still on at
// the end of the window, or flowing before the pulse means the U5 clamp or Q10
// did not end it -> FAULT_STROBE_CLAMP. (U5 measured 135 us.)
#define STROBE_LIVE_MAX_ON_US           200u

// 6d: `strobe clamptest` while live is admitted only at the gate level of the
// most recent live firing, and only if that firing measured 0.5-2.5 A -- "low
// only, ~2 A" (BENCH_P6 6d), and enough current that TP4 shows the pulse.
#define STROBE_6D_MIN_A                 0.5f
#define STROBE_6D_MAX_A                 2.5f

// `strobe cal [A]`: one 20 us pulse per step. Coarse steps while no current is
// detected (Q9 below threshold), fine steps once it is. Abort above 1.2 x the
// target; fail at the ceiling. Both step sizes are under the staircase limit.
#define STROBE_CAL_WIDTH_US              20u
#define STROBE_CAL_COARSE_STEP           20u   // ~2.0 %, <= ~1.2 A
#define STROBE_CAL_FINE_STEP              5u   // ~0.5 %, <= ~0.3 A
#define STROBE_CAL_ABORT_RATIO          1.2f
// 2 A, not lower: below it the first coarse step that shows current could land
// over 1.2 x the target (tests: cal_steps_cannot_overshoot). 6d's ~2 A is in range.
#define STROBE_CAL_MIN_A                2.0f
#define STROBE_CAL_CONFIRM_PULSES         3u
#define STROBE_CAL_CONFIRM_TOL          0.05f  // +-5 % of the target
#define STROBE_CAL_MAX_POINTS           160u

// SESSION CAP (the owner's option c, 2026-10-16; firmware 2026-10-19). Once
// `strobe cal` SOLVES, live gate levels are capped where the current could
// first reach STROBE_LIVE_I_STOP_A, counted from the cal's first point at or
// above its target (level l1, current a1):
//
//     cap = l1 + floor((STROBE_LIVE_I_STOP_A - a1) / STROBE_SESSION_CAP_A_PER_LEVEL)
//
// never below the solved level, never above STROBE_LIVE_GATE_CEILING. It clears
// on re-arm, on leaving live mode and at the start of the next cal. RAM only.
//
// The slope is a BOUND, not a fit. ADC0 reads the voltage across R65||R66 and
// divides by 0.135 R. That voltage can rise by at most what TP3 rises (Q9 is a
// source follower, gain below 1, and Q10's drop is outside the sense), and one
// level is 3.3 V x 3 / 1024 = 9.67 mV at TP3: at most 0.0716 A per level, on any
// board and at any current. 0.075 adds ~5 % for the +3V3 and gain-resistor
// tolerances. The cal's own slope is NOT used: near its target it understates
// the slope higher up (board 1: ~0.040 A/level at 2 A, 0.049 at 9 A), so a cap
// extrapolated from a 2 A cal would sit where board 1 draws ~12 A.
//
// Board 1's 2026-10-16 cal (440 -> 9.071 A): cap 463 (45.2 %), where its own
// slope gives ~10.2 A -- ~0.6 A under the stop.
#define STROBE_SESSION_CAP_A_PER_LEVEL  0.075f

// ===========================================================================
// CAMERA HANDSHAKE (Phase 7; cam_plan.h, camera.c, cam_handshake.pio)
// ===========================================================================
//
// One handshake: D_Cam_Trigger (GPIO10) high, wait for both Cam_Strobe inputs
// (GPIO8/9) high, FIRE the strobe engine at max(first delay, t_cam), hold the
// trigger, drop it. No answer within the timeout: the trigger drops, FAULT_CAM_
// TIMEOUT latches, and nothing fires. All of it runs in PIO1 (cam_handshake.pio).
//
// 🔴 J4 is 3.3 V: a Mira220 (1.8 V I/O) goes on it only through a TXS0108E module
// (CR-09; BENCH_P5_P7_MIC_CAMERA.md 7c).
//
// The timeout is the .md's wait_both(..., 5 ms). t_cam was assumed to be 100-300 us;
// 7c.1 MEASURED it on board 1 (2026-11-18): the Mira220 in slave mode raises its
// strobe ~0.17 us after REQ EXP (0.21-0.24 us as this firmware counts it), so the
// 5 ms timeout is ample. The first delay comes from the beam-to-FOV geometry and the
// ball speed, which nothing computes yet: `cam shot` takes it typed. With t_cam
// this short, FIRE is at the first delay in practice.
#define CAM_TIMEOUT_US            5000u
#define CAM_TIMEOUT_MIN_US          10u
#define CAM_TIMEOUT_MAX_US       50000u
#define CAM_FIRST_DELAY_MAX_US   50000u
// The hold: FIRE -> trigger released. A shot holds for the whole burst plus a
// margin (the burst starts 4-5 us after FIRE and its IRQ0 comes 8 us after the
// last falling edge, so the burst's nominal duration already over-covers it).
// The S15 schedule at 2 m/s is ~0.2 s long, hence the maximum.
#define CAM_HOLD_MIN_US              1u
#define CAM_HOLD_MAX_US         250000u
#define CAM_HOLD_MARGIN_US          50u
#define CAM_TRIG_HOLD_US          1000u   // `cam trig`: the handshake with no burst
// How far past the PIO's own end times the CPU waits before calling the engine
// stuck: FAULT_INTERNAL, everything stopped, the trigger dropped.
#define CAM_ENGINE_MARGIN_US     20000u
// `cam shot` defaults: the first delay, and the speed whose S15 schedule is the
// burst (70 m/s: 14 us pulses, 610 us apart, 10 of them, ~5.5 ms).
#define CAM_SHOT_FIRST_DELAY_US    200u
#define CAM_SHOT_SPEED_MPS        70.0f

// ===========================================================================
// Pi 5 SOFT-SHUTDOWN -- polarity decision
// ===========================================================================
//
// The .md pseudocode says pulse(PIN_RPI5_SHUTDOWN, 200ms), which reads as
// driving the line HIGH. The Linux `gpio-shutdown` overlay defaults to
// ACTIVE-LOW with an internal pull-up (active_low=1, gpio_pull=up), so the
// pseudocode is backwards for the default overlay.
//
// We commit to ACTIVE-LOW here because it matches the overlay default.
//
// This block used to claim active-low was "inherently safe through an RP2354
// reset: the pad reverts to input (high-Z) and the Pi's own pull-up holds the
// line deasserted." THAT IS WRONG and the error cut the safe direction.
// PADS_BANK0_GPIO43_RESET = 0x116 -> PDE=1, PUE=0. The output driver is high-Z,
// but a ~50-80K internal pull-down is ACTIVE from the reset edge until
// safe_state_init() runs. For active-low, that is the ASSERTED level. So the
// reset behaviour is a hazard to be measured, not a safety property to lean on.
//
// Pi side:  dtoverlay=gpio-shutdown,gpio_pin=26
//
// INVARIANT, non-negotiable: an RP2354 reset must never look like a shutdown
// request. Verify by scoping GPIO43 through an SW2 press -- but judge it by
// PULSE WIDTH, not by the presence of an edge. A few ms of low is the pad
// default; 200 ms (PI_SHUTDOWN_PULSE_MS) is a real assertion and a failure.
//
// MEASURED 2026-07-31 (PROGRESS.md Q10): with a Pi seated, that pull-down (~34K,
// stronger than assumed) divides against gpio-shutdown's ~50K pull-up through
// R39's 1K, so a real Pi would see ~1.34 V at J8.37 -- below RP1's VIH. The
// level fails, but it is defence-in-depth, not a gate: every reset also opens
// the +5V latch, so the Pi is losing power in the same instant. Optional: a 10K
// pull-up from J8.37 to the always-on +3V3 (NEXT_BOARD_REV.md CR-04).
//
// THE LINE'S REST STATE (2026-10-19; PROGRESS.md section 9). Until then
// safe_state_init() drove GPIO43 high from boot, so in STANDBY it pushed up to
// ~2.7 mA through R39 into an unpowered Pi's GPIO26 clamp. Now the power FSM
// drives it every step (pi_lines_service() in power_fsm.c):
//   ASSERTED    the 200 ms shutdown request, latch closed;
//   DEASSERTED  latch closed AND the Pi's 3V3 reads up (PIN_PI_3V3_SENSE);
//   RELEASED    otherwise: input, no pulls, input buffer off.
// Released, a powered Pi's own gpio-shutdown pull-up holds the line deasserted,
// so a line the firmware forgot to drive cannot ask for a shutdown either.
#define PI_SHUTDOWN_ACTIVE_LOW  1
#define PI_SHUTDOWN_PULSE_MS   200

// Guard times for the shutdown sequence.
//   MIN_HOLDOFF: never drop the latch sooner than this after the request, even
//     if the down-indicator says the Pi is already gone. A glitch on a 1K sense
//     line must not be able to yank power mid-filesystem-sync. A floor only:
//     past it the latch still waits for the Pi to read down (up to MAX_WAIT).
//     MEASURED 2026-11-09 (BENCH_P8_PI.md 8.1, a Pi 5 on Raspberry Pi OS Lite):
//     RPI5_ON read low <= 2.5 s after the request. 15 s up to image 1.2; 10 s
//     from 1.3 (owner, 2026-11-10): ~4x the measurement, margin for a busier Pi.
//   MAX_WAIT: if the Pi never indicates down, cut power anyway and log a fault.
//   BOOT_TIMEOUT: from the latch closing to RPI5_ON high. MEASURED 2026-11-09:
//     ~16 s on the same Pi (three cold starts, BENCH_P8_PI.md 8.3).
#define PI_SHUTDOWN_MIN_HOLDOFF_MS  10000
#define PI_SHUTDOWN_MAX_WAIT_MS     60000
#define PI_BOOT_TIMEOUT_MS          90000
#define RAIL_SETTLE_MS                250
#define BUTTON_DEBOUNCE_MS             25
#define BUTTON_LONG_PRESS_MS         5000

// How long POWERING_ON keeps LOOKING for a Pi before concluding there is not
// one and dropping into BENCH_RUNNING.
//
// This used to be the same instant as RAIL_SETTLE_MS, which conflated two
// unrelated timings: RAIL_SETTLE_MS sizes the BOOST soft start (~86 ms), and has
// nothing to say about how long a Pi 5 takes to raise its header 3V3 rail after
// +5V is applied. A single sample at 250 ms means a Pi that is merely slow gets
// classified as absent -- and in BENCH_RUNNING a button press is a hard
// FORCE_OFF, so the next press yanks the rail out from under a booting Pi.
// That is the SD-card corruption this whole subsystem exists to prevent.
//
// Note the Phase 1b test matrix cannot catch this: every simulated-Pi test
// asserts the jumpers BEFORE the button press, an ordering a real Pi can never
// produce (it cannot raise 3V3 until after the rail it is powered by comes up).
//
// MEASURED 2026-11-09 (BENCH_P8_PI.md 8.3, two cold starts): the Pi 5's header
// 3V3 crosses 2.54 V (what GPIO24 reads as high) 5.56 ms after the switched +5 V
// edge, the same to one 3.2 us sample both times. 3 s is ~540x that, and is
// kept: the only cost of an over-long window is that a no-Pi bench session
// waits this long before the ring goes solid, which is also what makes
// POWERING_ON visible.
#define PI_DETECT_WINDOW_MS          3000

// Debounce for LATE Pi detection (BENCH_RUNNING -> PI_BOOTING). The promotion is
// a backstop for a Pi slower than PI_DETECT_WINDOW_MS, which is what keeps that
// window's exact value from being critical.
//
// Load-bearing: without it, one glitch on the sense line promotes us to
// PI_BOOTING, and if it then de-asserts we raise FAULT_NO_PI_DETECTED and
// FORCE_OFF -- dropping the rail in the middle of, say, a beam ramp.
#define PI_PRESENT_DEBOUNCE_MS        100

// RUNNING: how long the Pi must read down (power_pi_is_down()) with no request
// from the board before it counts as gone -- BENCH_P8_PI.md 8.6's
// pi_down_unrequested. Long enough that a glitch on a 1K sense line is not a
// halt; a real halt or reboot stays down for seconds. Counted and shown only:
// the rail stays up (8.6, "log it and stay up is the safe default"). Coming
// back up uses PI_PRESENT_DEBOUNCE_MS.
#define PI_DOWN_DEBOUNCE_MS          1000

// Halt telemetry (telemetry.h) goes to flash only after this long in STANDBY
// with something new to save: never with a Pi powered, and at most once per
// quiet spell, so a reset loop cannot wear the flash. A failed write waits
// TELEMETRY_SAVE_RETRY_MS before the next try, and after TELEMETRY_SAVE_MAX_FAILS
// in one boot the automatic writes stop -- a flash that will not verify should
// not be erased every minute. `cfg save` still tries.
#define TELEMETRY_SAVE_QUIET_MS     10000
#define TELEMETRY_SAVE_RETRY_MS     60000
#define TELEMETRY_SAVE_MAX_FAILS        3

#endif // PITRAC_BOARD_H
