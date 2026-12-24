// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// panel.h -- the two off-board panel indicators on J7.
//
//   J7.2  PWR_LED-   GPIO11, Q4 sink via R48 47R   -> the Adafruit 481's LED ring
//   J7.6  RDY_LED-   GPIO12, Q5 sink via R49 220R  -> D7 (BL-BGE1V1) in holder S1
//
// Both LEDs have their anodes on J7.1/J7.5, which are the **switched +5V rail**.
// Consequence, and it is a hardware fact not a firmware choice: NEITHER PANEL LED
// CAN INDICATE STANDBY. With the latch open they are dark no matter what GPIO11/12
// do. Pre-latch feedback has to come from the on-board D5/D6, which live on the
// always-on +3V3. (.md Section 17 item 7: a "soft-off glow" would need a wiring
// change, not firmware.)
//
// The ring LED is driven by PWM so patterns can breathe rather than just blink:
//   GPIO11 -> PWM slice 5 channel B
// The retired ready LED stays SIO low (FW 1.85). GPIO12 is
// PWM slice 6 channel A -- the SAME channel as GPIO28 Gate_PWM, the strobe
// current DAC -- so it gave up PWM on 2026-10-02 (ARCHITECTURE.md A7,
// NEXT_BOARD_REV.md CR-01). Never put it back on PWM: strobe.c owns slice 6 and
// strobe_init() panics if it finds GPIO12 on PWM. Slice 5B is shared with
// GPIO27, which must stay SIO.
// (An older note here said neither slice collided; that used RP2040 numbering.)

#ifndef PITRAC_PANEL_H
#define PITRAC_PANEL_H

#include <stdbool.h>

// The ring-light patterns (GPIO11, PWM slice 5B). Normally driven by the
// single-LED FW-LED state machine (STANDBY=off, FAULT=double-pulse,
// POWERING/BOOTING/SHUTDOWN=fast blink, RUNNING=solid when LIVE or >10% DRY
// armed / 500 ms OFF then phase-aligned slow blink on shot trigger / slow
// blink when settling or strobe-cal / breathe when idle or 5% wake standby),
// and forceable from the CLI for bench testing.
typedef enum {
    PANEL_PAT_OFF = 0,      // dark (STANDBY)
    PANEL_PAT_POWERING,     // fast blink, 300 ms   -- rails coming up
    PANEL_PAT_BOOTING,      // fast blink, 300 ms   -- waiting on the Pi
    PANEL_PAT_RUNNING,      // solid (armed)        -- RUNNING/BENCH_RUNNING
    PANEL_PAT_SHUTDOWN,     // fast blink, 300 ms   -- teardown in progress
    PANEL_PAT_FAULT,        // double-pulse 1200 ms -- distinct at a glance
    PANEL_PAT__COUNT
} panel_pattern_t;

const char *panel_pattern_name(panel_pattern_t p);

// Parse a CLI name ("off", "powering", "booting", "running", "shutdown",
// "fault"). Returns -1 if unrecognised.
int panel_pattern_from_name(const char *s);

void panel_init(void);

// Call from the core 0 superloop. Outside fault-free RUNNING / BENCH_RUNNING
// the power FSM always wins. While running, resolve brightness in this order:
//   1. an explicit brightness override   (panel pwr <pct>)
//   2. a forced pattern                  (panel pattern <name>)
//   3. automatic, from the power FSM
void panel_update(void);

// Brightness override: 0..100 percent, -1 back to automatic, < -1 leave unchanged.
// rdy_pct is ignored; GPIO12 is always off.
void panel_override(int pwr_pct, int rdy_pct);
bool panel_override_active(void);

// Force a specific ring pattern, or -1 to follow the FSM again.
void panel_force_pattern(int pattern);
int  panel_forced_pattern(void);

// Which pattern the FSM state currently maps to (ignores any forcing).
panel_pattern_t panel_pattern_for_state(void);

// Ready LED (GPIO12, plain SIO; A7). Deprecated in FW 1.85 (FW-LED) in favour
// of the single power-button ring LED (GPIO11): kept strictly SIO OFF always.
// Retained as a no-op API for CLI/test source compatibility.
void panel_set_ready(bool ready);

// Post-trigger ring LED confirmation (FW 1.86): latch a 500 ms dark flash
// followed by a phase-aligned 1.25 Hz slow blink bridging SHOT_IDLE into
// SHOT_SETTLING until SHOT_ARMED (4500 ms total cap), or clear early on
// explicit disarm / non-running state.
void panel_notify_shot_triggered(void);
void panel_clear_shot_trigger(void);

// An accepted camera test or resting-ball probe shares the busy states but
// is not a detected pass. Do not start or restart the confirmation for it.
void panel_note_test_or_probe(void);

// The ON-BOARD status LEDs: D6 red (GPIO18) and D5 yellow (GPIO19).
//
// These are a different thing from everything else in this file. The J7 panel
// LEDs run from the SWITCHED +5 V rail and are physically dark in STANDBY;
// D5/D6 are on the always-on +3V3, which is what makes them the only usable
// feedback for phases 0 and 1 and the only indication that a board with an open
// latch is alive at all.
//
//   yellow slow blink   standby, healthy
//   yellow solid        rails up (bench or running)
//   yellow fast blink   shutting down
//   red    fast blink   fault latched (code readable over the CLI)
//
// Lives here rather than in main() so that pitrac_service() can drive it: a
// long command must not freeze the indicators mid-blink, because a frozen LED
// reads as a hung board.
void panel_onboard_update(void);

#endif // PITRAC_PANEL_H
