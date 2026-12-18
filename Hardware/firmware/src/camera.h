// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// camera.h -- Phase 7: the camera handshake engine (cam_handshake.pio on PIO1).
//
//   GPIO10  D_Cam_Trigger  out, J4.3/4 via R18 220R   SIO low except during a handshake
//   GPIO8   Cam_Strobe_0   in,  J4.7   via R19 220R
//   GPIO9   Cam_Strobe_1   in,  J4.8   via R24 220R
//
// The arithmetic is cam_plan.h; this file owns the pins and the state machine.
// Everything here is NON-BLOCKING: shot.c starts a handshake and polls it from
// the superloop.
//
// 🔴 J4 is 3.3 V. A Mira220 (1.8 V I/O, not 3.3 V tolerant; NEXT_BOARD_REV.md
// CR-09) goes on it only through a TXS0108E module, as in BENCH_P5_P7_MIC_CAMERA.md
// 7c. Nothing here can tell what is on J4.
// The trigger is driven only with the +5 V rail up (a camera on J4 is powered
// from the Pi, which is on that rail), and it drops on every route to rail-down.
//
// No SDK headers here, on purpose: power_fsm.c includes it for camera_safe_off(),
// and power_fsm.c is compiled into the native host tests.

#ifndef PITRAC_CAMERA_H
#define PITRAC_CAMERA_H

#include <stdbool.h>
#include <stdint.h>

#include "cam_plan.h"

// After pio_alloc_init(). Leaves GPIO10 SIO low and the state machine stopped.
void camera_init(void);

// GPIO10 to SIO low FIRST, then the state machine stopped and cleared. Safe from
// any state, before or after init, and re-entrant. The power FSM calls it on
// every route to rail-down.
void camera_safe_off(void);

typedef enum {
    CAM_START_OK = 0,
    CAM_START_NOT_INIT,
    CAM_START_BUSY,             // a handshake is already running
    CAM_START_RAIL,             // the +5 V rail is not up
    CAM_START_FAULT,            // a fault is latched
    CAM_START_TRIGGER_HIGH,     // GPIO10 is already high ('gpio 10 0' first)
    CAM_START_STROBES_HIGH,     // a strobe input reads high BEFORE the trigger
    CAM_START_DELAY_EXCEEDS_TIMEOUT, // V133-F4: requested first_delay_us > timeout_us or max
    CAM_START_CAPTURE_EXPIRED,  // F1: pre-enable capture-budget gate vetoed launch inside IRQ bracket
} cam_start_t;

// F1: Optional pre-enable gate evaluated INSIDE camera_start_for_deadline()'s
// IRQ-masked bracket immediately before pio_sm_set_enabled(CAM_PIO, ..., true).
// Returning false aborts cleanly with CAM_START_CAPTURE_EXPIRED and SM disabled.
typedef bool (*cam_pre_enable_fn_t)(void *ctx);

// V133-F4: PIO enable-to-trigger-rise pipeline cycles (pull; mov; pull; set = 4 cycles)
// plus conservative launch tolerance in nanoseconds (1000 ns integer-us timer tick
// quantization + 200 ns PIO pipeline & 5-cycle loop rounding at >= 48 MHz).
#define CAM_PIO_ENABLE_TO_TRIG_CYCLES  4u
#define CAM_DEADLINE_TOL_NS            1200ULL

const char *camera_start_text(cam_start_t s);

// Start one handshake with plan `p` (cam_plan_make()). Returns at once: the
// trigger is high and the state machine is polling when this returns OK.
cam_start_t camera_start(const cam_plan_t *p);

// V132-F4 + V133-F4 + V134-N2: Launch a camera handshake targeting an absolute
// fire timestamp `target_fire_us` (in `time_us_64()` units; pass `has_deadline
// = false` for immediate fire with `first_delay_us = 0` and `late = false`,
// e.g. D4 fallback). Performs ALL slow setup (pin/rail checks, PIO reset,
// pin/dir init, trigger mux) BEFORE computing the final delay `D`, then
// computes `D`, loads `D/T/H`, and enables the PIO SM inside a single short
// IRQ-masked critical section right at the PIO trigger-rise boundary.
// After enable, evaluates a conservative launch / early-FIRE projection in ns:
//   fire_max_ns = (t_after + 1) * 1000
//               + ceil((CAM_PIO_ENABLE_TO_TRIG_CYCLES + cam_fire_early_cycles) * 1e9 / sys_hz)
// against `target_fire_us * 1000 + CAM_DEADLINE_TOL_NS` (1200 ns), setting
// `*out_late = true` if exceeded, if `t_before >= target_fire_us`, or on clock
// rollback. This is a launch / early-FIRE projection (upper-bounding FIRE time
// under prompt camera exposure acknowledgement), NOT a guarantee of prompt
// exposure acknowledgement or actual firing by an unready or missing camera.
cam_start_t camera_start_for_deadline(uint32_t timeout_us, uint32_t hold_us,
                                      uint32_t sys_hz,
                                      bool has_deadline, uint64_t target_fire_us,
                                      cam_pre_enable_fn_t pre_enable_ok,
                                      void *pre_enable_ctx,
                                      cam_plan_err_t *out_plan_err,
                                      uint32_t *out_actual_delay_us,
                                      bool *out_late,
                                      uint64_t *out_trig_us);

// 1.80: Multi-frame variant of camera_start_for_deadline(). When `multi` is
// NULL or `multi->frame_count <= 1`, behaves identically to 1-frame. Otherwise
// leave at least 80 us trigger-to-FIRE before the first gated PIV pulse.
#define CAM_PIV_MIN_FIRST_US 80u
cam_start_t camera_start_multi_for_deadline(uint32_t timeout_us, uint32_t hold_us,
                                            const cam_multi_t *multi,
                                            uint32_t sys_hz,
                                            bool has_deadline, uint64_t target_fire_us,
                                            cam_pre_enable_fn_t pre_enable_ok,
                                            void *pre_enable_ctx,
                                            cam_plan_err_t *out_plan_err,
                                            uint32_t *out_actual_delay_us,
                                            bool *out_late,
                                            uint64_t *out_trig_us);

// Top up PIO1 SM0 TX FIFO with queued multi-frame segment words while active.
// Called automatically by camera_poll() and explicitly around Phase A->B handoff.
void camera_service_tx(void);

// The trigger driven by hand (`gpio 10 <0|1>`; the 7a static loopback check).
// LOW is always admitted: it stops any handshake and leaves GPIO10 SIO low
// (camera_safe_off()). HIGH is admitted by the same rules as a handshake -- the
// rail up, no fault, initialised, no handshake running -- and leaves GPIO10 SIO
// high until a low (`gpio 10 0`, camera_safe_off()) or the next rail-down. A
// handshake does NOT end it: camera_start() refuses while the trigger is
// already high (CAM_START_TRIGGER_HIGH) and leaves it high. (Corrected in 1.6;
// the 1.5 confirm review's note.)
// Until 2026-11-10 `gpio 10 1` wrote the pad with no check at all, rail down
// included (independent review H7-F3). Refused: GPIO10 unchanged.
cam_start_t camera_manual_trigger(bool high);

typedef enum {
    CAM_RUN_NONE = 0,       // never started
    CAM_RUN_WAITING,        // trigger high, strobes not seen yet
    CAM_RUN_READY,          // both seen; FIRE at res.fire_cycles; trigger still high
    CAM_RUN_DONE,           // the trigger dropped after the hold (END)
    CAM_RUN_TIMEOUT,        // no strobes within the timeout: the trigger dropped, no FIRE
    CAM_RUN_BAD_WORD,       // the engine sent a word it cannot produce: stopped
    CAM_RUN_NO_REPORT,      // the engine did not report by its own end time: stopped
    CAM_RUN_ABORTED,        // camera_safe_off() ran mid-handshake
} cam_run_state_t;

typedef struct {
    bool            valid;           // a handshake has been started since boot
    cam_run_state_t state;
    cam_plan_t      plan;
    cam_decoded_t   res;             // the first word, decoded (valid from READY / TIMEOUT)
    uint32_t        words;           // words received
    uint32_t        word0, word1;
    uint64_t        t_start_us;      // when the state machine was enabled
    uint32_t        cpu_ready_us;    // start -> the CPU saw the first word (coarse, polled)
    uint32_t        cpu_end_us;      // start -> the CPU saw the end (coarse, polled)
    bool            trigger_low_after;   // GPIO10's pad read low once it was over
} cam_run_t;

const char *camera_run_text(cam_run_state_t s);

// Poll: drain the state machine's words and advance the run. Non-blocking.
// Returns the current state; *out (may be NULL) gets the whole record.
cam_run_state_t camera_poll(cam_run_t *out);

bool camera_busy(void);

// V133-F1: True if GPIO10 (D_Cam_Trigger) reads high or its SIO output latch is high
// (e.g. manually asserted via `gpio 10 1`). Used by shot_arm() / shot_step().
bool camera_trigger_is_high(void);

// F6: Real-time hardware check (not just cached poll state): true iff the camera
// handshake has already ended or a post-READY END word is already queued in the
// camera PIO RX FIFO.
bool camera_exposure_ended_now(void);

// The most recent run (valid == false before the first).
const cam_run_t *camera_last(void);

// For `cam`: read back from the hardware (ARCHITECTURE.md A8), not mirrored.
typedef struct {
    bool     inited;
    bool     busy;
    unsigned pio_index;         // 1: PIO1
    unsigned sm;
    unsigned offset;            // where the program was loaded
    unsigned length;
    bool     sm_enabled;        // CTRL.SM_ENABLE
    unsigned pc;                // ADDR, absolute
    unsigned tx_level, rx_level;
    bool     trigger_pio;       // GPIO10 function is this PIO
    bool     trigger_pad;       // GPIO10 pad level
    bool     trigger_out_sio;   // GPIO10's SIO output level (what 'gpio 10' drives)
    bool     strobe0_pad, strobe1_pad;
    bool     fire_flag;         // PIO0 flag 4 right now (set and not yet taken by the gate)
    uint32_t sys_hz;
} camera_info_t;

void camera_info(camera_info_t *out);

// A label for an absolute PC value of the handshake program (poll, delay, ...).
const char *camera_pc_label(unsigned pc);

#endif // PITRAC_CAMERA_H
