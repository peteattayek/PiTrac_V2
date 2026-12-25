# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.0)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
cmake_minimum_required(VERSION 3.13)

# ---------------------------------------------------------------------------
# PiTrac "The one board to rule them all" -- RP2354B firmware
#
# Build:
#   cmake -B build -G Ninja -DPICO_BOARD=pitrac_ltb_v1 -DPICO_PLATFORM=rp2350
#   cmake --build build
#
# See SETUP.md if the toolchain is not installed yet.
# ---------------------------------------------------------------------------

# FORCEd on purpose. There is exactly one board this firmware runs on, and IDE
# wizards (the VS Code Pico extension in particular) like to pass their own
# -DPICO_BOARD=pico2. That would build for an RP2350A: 30 GPIOs instead of 48,
# so GPIO31/33/39/43-47 would silently not exist. Better to ignore the wizard
# than to produce a binary that half-works on real hardware.
set(PICO_PLATFORM rp2350 CACHE STRING "RP2354B is an RP2350 core with stacked flash" FORCE)
set(PICO_BOARD pitrac_ltb_v1 CACHE STRING "Custom board header in boards/" FORCE)

# Let PICO_BOARD find boards/pitrac_ltb_v1.h
list(APPEND PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)

include(pico_sdk_import.cmake)

project(pitrac C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# V136-F3: Byte-exact reproducible debug ELF (as well as BIN and UF2) across
# arbitrary source and build directory paths/lengths on Windows and POSIX.
# Map SDK, source, and build prefixes in BOTH forward-slash and native backslash
# forms (GCC DW_AT_comp_dir uses native getcwd() backslashes on Windows, and
# GNU as uses -Wa,--debug-prefix-map for .S units). Source is listed before
# build so that in-tree build dirs (e.g. Hardware/firmware/build_v1.37) match
# the more specific build prefix (GCC/GAS last-match precedence) identically to
# out-of-tree %TEMP% rebuilds.
file(TO_NATIVE_PATH "${CMAKE_CURRENT_LIST_DIR}" _pitrac_src_native)
file(TO_NATIVE_PATH "${CMAKE_CURRENT_BINARY_DIR}" _pitrac_bin_native)
file(TO_NATIVE_PATH "${PICO_SDK_PATH}" _pitrac_sdk_native)
foreach(_pitrac_map
    "${PICO_SDK_PATH}=/pico-sdk"
    "${_pitrac_sdk_native}=/pico-sdk"
    "${CMAKE_CURRENT_LIST_DIR}=/pitrac-src"
    "${_pitrac_src_native}=/pitrac-src"
    "${CMAKE_CURRENT_BINARY_DIR}=/pitrac-build"
    "${_pitrac_bin_native}=/pitrac-build"
)
    add_compile_options(
        "-ffile-prefix-map=${_pitrac_map}"
        "-Wa,--debug-prefix-map=${_pitrac_map}"
    )
endforeach()

pico_sdk_init()

add_executable(pitrac
    src/main.c
    src/safe_state.c
    src/adc_engine.c
    src/dma_safe.c
    src/power_fsm.c
    src/panel.c
    src/beam.c
    src/pio_alloc.c
    src/service.c
    src/shot.c
    src/detect.c
    src/detect_shot.c
    src/cal.c
    src/cal_math.c
    src/config_store.c
    src/telemetry.c
    src/strobe_plan.c
    src/strobe_lut.c
    src/strobe_profile.c
    src/strobe_live.c
    src/strobe.c
    src/cam_plan.c
    src/camera.c
    src/sha256.c
    src/fw_update.c
    src/fw_layout.c
    src/link_frame.c
    src/link_proto.c
    src/link_cli.c
    src/pi_link.c
    src/cli.c
)

target_include_directories(pitrac PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src)

# Generated PIO headers land in the build dir, which is already on the include
# path for this target -> #include "detect.pio.h"
pico_generate_pio_header(pitrac ${CMAKE_CURRENT_LIST_DIR}/src/detect.pio)

# Phase 6's burst engine. Loaded by strobe.c since 2026-10-02 (6a/6b dry tests;
# live current 6c/6d since 2026-10-07); before that pioasm only checked it.
pico_generate_pio_header(pitrac ${CMAKE_CURRENT_LIST_DIR}/src/strobe_burst.pio)

# Phase 7 (2026-11-10): the camera handshake on PIO1, and the one-instruction
# gate strobe.c loads just below the burst program so the handshake's FIRE
# starts it. V151-F3 adds strobe_tail.pio (14 instructions, offsets 5..18) for
# hardware-interlocked Phase B tail emission gated directly on GPIO10 via jmp pin.
pico_generate_pio_header(pitrac ${CMAKE_CURRENT_LIST_DIR}/src/cam_handshake.pio)
pico_generate_pio_header(pitrac ${CMAKE_CURRENT_LIST_DIR}/src/strobe_gate.pio)
pico_generate_pio_header(pitrac ${CMAKE_CURRENT_LIST_DIR}/src/strobe_tail.pio)

target_link_libraries(pitrac
    pico_stdlib
    pico_unique_id
    hardware_adc
    hardware_dma
    hardware_pwm
    hardware_gpio
    hardware_watchdog
    hardware_pio
    hardware_flash
    hardware_xip_cache   # adc ringtest: exercise the snapshot with a cold XIP cache
    hardware_uart        # the Pi serial link (pi_link.c)
    pico_rand            # the link's session id, new at every boot (pi_link.c)
    pico_flash
    pico_bootrom         # partitions, explicit buy, update reboot (fw_layout.c)
)

# The image version, in the IMAGE_DEF the boot ROM reads (major.minor). The ROM
# compares it between the A and B partitions on a normal boot, and the Pi tool
# and `id`/`upd` show it. BUMP THE MINOR FOR EVERY IMAGE THAT LEAVES THIS PC:
# an update with a version no higher than the running one still installs (a
# FLASH_UPDATE boot prefers the new partition), but its buy then erases the old
# image whenever the old one would otherwise win the next normal boot (a higher
# version, or an equal one in A: equal versions boot A), and then there is
# nothing to roll back to. 1.1 is the first partition-aware image (2026-10-20).
# 1.2 (2026-11-10) is r5's code with only the version changed, for the update
# from the Pi (BENCH_P8_PI.md 8.9). 1.3 (2026-11-10): the 10 s shutdown holdoff,
# the flash-update `this boot` label and the released-J8.37 label. 1.4
# (2026-11-10): Phase 7, the camera handshake and a dry camera-gated burst
# (`cam`); it failed its independent review and never left this PC. 1.5
# (2026-11-10): 1.4 with the review's three findings fixed (H7-F1/F2/F3). 1.6
# (2026-11-11): `level` at any phase, the `cal demod` floor and phase restore,
# the saved threshold restored at boot, `cfg save` naming its fix; it failed its
# independent review on `level` (V16-F1) and never left this PC. 1.7
# (2026-11-11): 1.6 without the all-phase `level` (back to 1.5's current-phase
# reading) and with the review's comment note (V16-N1); the update for Board 4,
# which shipped on 1.5. 1.8 (2026-11-12): the strobe may fire with a Pi powered;
# live mode then arms no watchdog, and a live session ends if a Pi appears or goes
# away (owner's decision); `level` worded as an aiming aid (1.7 review, V17-N1).
# It failed its independent review (V18-F1: live mode used the power FSM's
# debounced Pi flag) and never left this PC. 1.9 (2026-11-12): 1.8 with the
# strobe's Pi observed fresh -- the 3V3 sensed now and the FSM's classification
# together, UNSETTLED when they disagree -- and V18-N1's comments. Its review
# confirmed that fix but did not pass (V19-F1: `reset`, `bootsel` and `cfg save`
# trusted the FSM's Pi flag, false for 0.1 s with a late Pi powered); it never
# left this PC. 1.10 (2026-11-12): 1.9 with those guards counting a Pi's 3V3
# sensed now as a Pi (power_pi_maybe_present()), and the review's two text notes.
# The minor is a number, not a decimal fraction: 1.10 is above 1.9 (the ROM, the
# board and pitrac-link all compare (major << 16) | minor). Its review did not
# pass (V110-F1: `reset`/`bootsel` checked, then waited 50 ms and rebooted without
# checking again); it never left this PC. 1.11 (2026-11-12): 1.10 with the guard
# checked again after that wait, immediately before the reboot, the watchdog
# disarmed only then, and no plain reset while the board is POWERING_ON. 1.12
# (2026-11-18): text only -- the `J4: NO CAMERA (CR-09)` printouts and comments
# retired after 7c, t_cam's measured ~0.2 us in comments, and the 1.11 review's
# two wording notes (V111-N1 watchdog bound, V111-N2 late-refusal message).
# 1.13 (2026-11-24): link protocol 2 -- the Pi can run any CLI command over the
# link, through the same dispatcher and guards (the owner's decision); a shared
# live strobe session; `forceoff`, `reset force` and `bootsel force` need
# `confirm` from the Pi; exactly-once for a resent command (link_cli.h). It
# failed its independent review (V113-F1..F6: a command could run twice or after
# a cancel, "stopped" could mean finished, a power cut from the Pi in FAULT, lost
# output unnoticed) and never left this PC. 1.14 (2026-11-24): link protocol 3,
# tickets the board issues and runs at most once, cancel by ticket, "stopped"
# only when a command acts on it, output offsets and a CRC; from the Pi `off`
# only as the orderly shutdown, `fault clear` in FAULT and `adc5vcal` need
# `confirm`; the beam held to 25 % effective for USB and the Pi (the owner).
# 1.14 failed its independent review (V114-F1..F8) and never left this PC.
# 1.15 (2026-11-25): its fixes -- a cancel already received is found before a
# ticket runs, the beam checks take U9 at its 200 us bound, a 0 ms wait still
# polls, a stopped `cal model` publishes nothing, the long dumps stop and say
# PARTIAL; and on the Pi's side, pitrac_link.py's stop, I/O-error and ticket fixes.
# 1.15 failed its independent confirm review (V115-F1..F7) and never left this PC.
# 1.16 (2026-11-26): its fixes -- CR LF is one Enter at the USB console, a stop on a
# dump's last line is too late to cut it, the beam's 25 % is on the PWM's high time
# (no U9 width assumed), `cal model` and `scan carrier` put the carrier back
# register for register, and link protocol 4 names the session in every CLI answer.
# On the Pi's and the PC's side: pitrac_link.py takes only its own (session, ticket),
# and a rollback to protocol 1 is UNKNOWN with the ticket; scope.py sends one
# terminator and takes only a whole record.
# 1.16 failed its independent confirm review (V116-F1..F4) and never left this PC.
# 1.17 (2026-11-26): the carrier held to 1-200 kHz on every path, the beam's pin held
# low through any reconfiguration so no pulse is stretched, and `capture ... id=<n>`
# says the id back in its header. On the PC's and the Pi's side: scope.py joins a
# line cut by a read timeout and takes only the record with its own id, and a
# cli-cancel that cannot open the port is UNKNOWN with the ticket. Link protocol 4,
# unchanged.
# 1.17 failed its independent confirm review (V117-F1..F3) and never left this PC.
# 1.18 (2026-11-26): the beam's pin given back after its dark with no counter wait (the
# first pulse may be short, never long), and a saved carrier restored over the beam's
# own 1-200 kHz range. On the PC's and the Pi's side: scope.py takes a record only
# after its command's own echo; cli-cancel is UNKNOWN with the ticket through open,
# tty setup, query, Ctrl-C and close. Link protocol 4, unchanged.
# 1.18 failed its independent confirm review (V118-F1, F2) and never left this PC.
# 1.19 (2026-11-26): 1.18's machine code with only the version changed. Its review's
# findings are all off the board: pitrac_link.py keeps a decided outcome whatever
# its output, a Ctrl-C or a failing close then do (V118-F1), BRINGUP_NEW_BOARD.md
# Step 6.3b takes the pin's high time from the period on the same trace (V118-F2),
# and scope.py words its id's limit (V118-N1). Link protocol 4, unchanged.
# 1.19 failed its independent confirm review (V119-F1..F3) and never left this PC.
# 1.20 (2026-11-27): 1.19's machine code with only the version changed. Its review's
# findings are all off the board again: pitrac_link.py counts Ctrl-C and acts on it only
# while an outcome is pending, with one decision point per exit (V119-F1); a stdout that
# blocks holds nothing up, and the poweroff request after an apply comes first (V119-F2);
# Step 6.3b's records hold the periods they measure (V119-F3). Link protocol 4, unchanged.
# 1.20 failed its independent confirm review (V120-F1..F4) and never left this PC.
# 1.21 (2026-11-27): 1.20's machine code with only the version changed. Its review's
# findings are all in pitrac_link.py: an update asks the board's update state first and
# drops only an image its own BEGIN started (V120-F1); two Ctrl-Cs still send the stop
# before the tool stops waiting (V120-F2); every frame is written in bounded time, a stop
# seen until the port takes its first byte (V120-F3); a writer thread that cannot start
# leaves its stream unavailable, and the exit decided stands (V120-F4). Link protocol 4,
# unchanged.
# 1.21 failed confirm review (V121-F1..F4); do not load it.
# 1.22 (2026-11-27): version bump only on the MCU. Pi client: stoppable CLI retry,
# accepted prefix on I/O errors, one frame deadline, truthful APPLY classification.
# 1.22 failed confirm review (V122-F1): a counted stop was lost on a retry wait I/O error.
# 1.23 (2026-11-27): MCU minor only; the Pi attempts the original ticket's abort
# after a zero-byte failed retry when it observes a pending stop.
# 1.24 (2026-11-30): Checkpoint 1 (SHOT_PATH_PLAN.md WP0 + WP1 + WP2); failed
# independent review (V124-F1..F6, N1..N4) and never left this PC.
# 1.25 (2026-11-30): Checkpoint 1 confirm candidate closing V124-F1..F6 and
# N1..N4; failed confirm review (V125-F1..F3, N1..N2) and never left this PC.
# 1.26 (2026-11-30): Checkpoint 1 confirm candidate closing V125-F1..F3 and
# N1..N2 plus self-audit edge cases; failed confirm review (V126-F1..F4,
# N1..N2) and never left this PC.
# 1.27 (2026-11-30): Checkpoint 1 closure candidate closing V126-F1..F4 and
# N1..N2; failed closure review (V127-F1..F3, N1) and never left this PC.
# 1.28 (2026-11-30): Checkpoint 1 closure candidate closing V127-F1..F3 and N1;
# failed closure review (V128-F1..F2, N1) and never left this PC.
# 1.29 (2026-11-30): Checkpoint 1 (WP0-WP2) PASSED independent offline review
# (0 blocking V129-F; V129-N1..N3 non-blocking deferred to 1.30).
# 1.30 (2026-11-30): Checkpoint 2 Round 1 (DRY ONLY); failed independent review
# (V130-F1..F6, N1..N3) and never left this PC.
# 1.31 (2026-11-30): Checkpoint 2 Round 2 (DRY ONLY); failed independent review
# (V131-F1..F9, N1..N5) and never left this PC.
# 1.32 (2026-11-30): Checkpoint 2 Round 3 (DRY ONLY); failed independent review
# (V132-F1..F7, N1..N4) and never left this PC.
# 1.33 (2026-11-30): Checkpoint 2 Round 4 (DRY ONLY); failed independent review
# (V133-F1..F6, N1..N4) and never left this PC.
# 1.34 (2026-12-01): Checkpoint 2 Round 5 (DRY ONLY); failed independent review
# (V134-F1..F5, N1..N3) and never left this PC.
# 1.35 (2026-12-01): Checkpoint 2 Round 6 (DRY ONLY); failed independent review
# (V135-F1..F4, N1..N2) and never left this PC.
# 1.36 (2026-12-01): Checkpoint 2 Round 7 (DRY ONLY); failed independent review
# (V136-F1..F4, N1..N2) and never left this PC.
# 1.37 (2026-12-01): Checkpoint 2 Round 8 (DRY ONLY); failed independent review
# (V137-F1..F4, N1) and never left this PC (V136-F3 3-artifact ELF/BIN/UF2
# reproduction closed).
# 1.38 (2026-12-01): Checkpoint 2 Round 9 (DRY ONLY); failed independent review
# (V138-F1..F3; V137-F3, V137-F4, V137-N1 closed; 0 non-blocking findings) and
# never left this PC.
# 1.39 (2026-12-01): Checkpoint 2 Round 10 (DRY ONLY); failed independent review
# (V139-F1..F3, N1; all Round 9 counterexamples closed) and never left this PC.
# 1.40 (2026-12-01): Checkpoint 2 Round 11 (DRY ONLY) closing V139-F1..F3 and N1:
# median-peak crossing thresholds + direct half-height crossing-time uncertainty
# bracketing (`[thr_lo, thr_hi]`, rejecting `(w_outer - w_inner) > 0.08*w_inner
# + 1.5`) in detect_shot.c (blocking clean-bin flips from 1-code peak or shelf
# perturbations on half-height shelves in both orders while preserving clean
# quiet/noisy/fast/slow pulses) + exact per-read snap->ch5[] accounting
# (`detect_shot_last_scan_ops() <= 6*N` contract in detect_shot.h/c); executable-
# entry-only target resolution (rejecting data-only symbols such as `rtwopi`)
# and strict 4-instruction canonical allowlist for word-address jump-table
# dispatch (`cmp` -> `bhi/bcs/bhs` -> `add/adr` -> `ldr.w pc`) in
# stack_bound_v140.py; and consistent 1.30-1.39 NOT PASSED / Checkpoint 3 WP5
# 1.41+ active status docs. Preserves byte-exact BIN+UF2+ELF reproduction,
# STROBE_LIVE_SPAN_MAX_US (30 ms), STROBE_REFUSE_GATED_LIVE, locked Option B
# Checkpoint 3 (1.47-1.51 NOT PASSED; 1.52 Round 6 WP5 live detected shot —
# closes V151 F1-F4 & N1):
#   F1: adc_burst_stop_cb() quarantines handoff (s_ring_dma_unsafe=true, OFF) on
#       NOT_READY or NOT_DRAINED so late ADC0 completion can never shift ch1 phase;
#   F2: pre-burst supply-recovery alarm armed BEFORE adc_run(false) stops ch1
#       and bound seamlessly to BURST generation on entry (<= 32,000 us total);
#   F3: true hardware-interlocked strobe_tail.pio (PIO0 offsets 5..18, jmp pin
#       on GPIO10 D_Cam_Trigger) vetoing every Phase B rising edge at 0 CPU
#       latency when exposure ends, plus SRAM PIO1_IRQ_0 defense-in-depth;
#   F4: monotonic committed-prefix tracking + conservative elapsed-time wrap
#       expiry in active_ring_snapshot() / adc_ring_view_valid() / avg / history;
#   N1: programmatic ELF size table in ACCEPTANCE/REVIEW_BRIEF + constant-based
#       STROBE_LIVE_WAVE_MAX_SAMPLES comment in src/strobe_live.c.
# Preserves 4-ch ARMED, PICO_STACK_SIZE=4096, retained RAM addresses, and
# unchanged detect.pio/power_fsm.c/beam.c.
# 1.63 (2026-12-03): Checkpoint 3 (WP5 live detected shot) PASSED independent
# offline confirm review (0 blocking, V163-N1 reporting-only).
# 1.64 (2026-12-03): Release -Os with -O3/-O2 pinned on hot shot/ADC/strobe TUs
# + explicit 4-sample loop in adc_ring_nb_copy() bringing pitrac.bin under
# v1.23's 288 KiB OTA staging limit (294,912 B) with >11 KiB margin and zero
# CLI/help changes; raises FWU_STAGE_BYTES to 312 KiB (319,488 B, >=12 KiB free
# main RAM above .heap); adds canonical SCC loop audit tools/elf_audit.py
# closing V163-N1.
# 1.65 (2026-12-03): WP0.1 SHOT_ARMED superloop latency fix (primed 1-word
# motion-verified adc_5vin_read() during SHOT_ARMED/SHOT_SETTLING with rails up
# + continuous ARMED active-ring tracking + 524-word post-gap reprime witness +
# O(1) cadence extrema cache in adc_ring_poll_wrap(); healthy 4-ch ring reads
# when !power_rails_ready() including PS_STANDBY/PS_POWERING_ON + SHOT_LOGGING
# overlap and SHOT_IDLE take the full 524-word post-request read, while healthy
# deliberate OFF mode runs 256 bounded direct conversions and broken-ring /
# unavailable-ch1 paths fail closed); owner-authorized surgical power_fsm.c
# updates closing r1 F2 (pre-stop button-intent teardown hygiene: discard queued
# short/long press and unsettled bounce edges until debounced release, retire
# carried-hold 5 s deadline without replaying FORCE_OFF, refuse power_request_on
# until carried gesture releases or matures) and r3 F1 (sustained supply_lost()
# supervision in latched PS_FAULT and post-250 ms PS_POWERING_ON via normal
# PS_FORCE_OFF teardown preserving FAULT_PI_BOOT_TIMEOUT in unlatched PS_FAULT,
# with all voltage thresholds, debounce timings, Pi-detection policy, and fresh
# 5 s long-press escape unchanged); r2 F1 latched-rail
# diagnostic supervision guards (refuse manual adcmode burst while latched; cap
# latched adc_capture/adc_capture_triggered via exact 16.8 divider duration at
# ADC_LATCHED_CAPTURE_MAX_MS=200 ms + fresh entry +5V_IN check + bounded capture
# DMA/OFF-mode READY waits + single triggered wall-clock budget; CLI non-busy
# superloop yield between queued commands; honest ringtest/adc5v diagnostics);
# firmware 30 % open-load staircase guard (STROBE_LIVE_OPEN_LOAD_GATE_MAX=307
# staircase cap without detected current, STROBE_RUN_OPEN_LOAD /
# STROBE_LIVE_EXIT_OPEN_LOAD on manual, cal landing on 307, and WP5 detected
# live firings); automatic SIO-only panel Ready LED (SHOT_ARMED solid,
# SHOT_SETTLING 2 Hz blink, fault OFF); print_shot() LIVE/DRY label from
# recorded shot + cmd_id text polish; V164-N2 ELF st_size clip in
# tools/elf_audit.py.
# 1.66 (2026-12-04): Wave 1 (W1-1..W1-16) firmware, Pi link/shutdown hook, and
# bench-tool hardening (Prototype-Ready / Bench-Bring-Up):
#   W1-1: debounced RPI5_ON down detection in PS_SHUTTING_DOWN after holdoff;
#   W1-2: tightened adc5vcal scale envelope [0.95, 1.095] + raw-code > 2833 USB
#         veto on latch admission, sustained supply supervision, and latched
#         capture admission (thresholds 5.05/4.60/4.90 V & Board 5 1.0688 intact);
#   W1-3: schedule-matched load proof for 30 % open-load guard & Phase B tail
#         authorization (unmatched dark-gap transients vetoed as SHAPE/NOISY);
#   W1-4: all GPIO33 (PIN_HPF_TOGGLE) high writes routed through rail-aware
#         detect_hpf_set() (detect_hpf_test aborts safely if rails drop);
#   W1-5: manual run_live charge booking extended conservatively to burst end;
#   W1-6: distinct STROBE_RUN_READBACK_LOST outcome & consistent printouts
#         (never "NOT FIRED" when emission was witnessed);
#   W1-7: exact busy-shot emergency-stop parser + distinct LINK_E_BUSY (0xF8);
#   W1-11: defer ordinary shutdown while late-Pi 100 ms presence settles;
#   W1-12: refuse multi-KB synchronous CLI dumps while shot non-IDLE + wave gen
#          check + 1-line print_live_meas() summary while non-IDLE;
#   W1-13: cfg default + cfg save persistence, detect_coalesce_us u16 clamp,
#          and cfg_telemetry_service() CRC validation before copy;
#   W1-14: beam_duty_stable_ms counts only while PWM active; shared carrier plan
#          (1 kHz DIV=3) & descending-range fix in cal.c;
#   W1-15: strict adc_capture DMA completion & adc_capture_triggered wrap/COUNT0
#          integrity; partial Phase B cut does not stamp 0xFFFF on unfired slots;
#   W1-16: fw_layout boot_info_valid fail-closed normal reboot on unknown trial,
#          UART1 RX DMA overrun/continuity discard + bounded ticketed deferred
#          echo, monotonic detect_wave_for() seq, and Pi/bench tooling fixes.
# 1.67 (2026-12-08): Option B ADC-only software Schmitt trigger & clipped-flank
# FWHM speed recovery (Prototype-Ready / Bench-Bring-Up):
#   - Retires U15 (LM393) / PIO2 SM0 from `shot arm` / `shot arm live`,
#     triggering directly from the running 4-ch ADC_MODE_ARMED DMA ring
#     ({5V_IN, TIA, DETECT, MIC} @ 125 ksps/ch) via a lightweight non-blocking
#     read-only ch5 cursor (`adc_armed_cursor_sync`, `adc_armed_read_ch5_since`,
#     `adc_idle_ch5_baseline`, reusing s_settle_ch5[256], +108 B net .bss) and
#     pure-C11 software Schmitt-trigger FSM (`detect_adc_fsm_t`: pre-arm quiet
#     sync, post-sync monotonicity latch, ns-grid pulse duration, sub-sample
#     interpolated fall estimate + closed physical fall bracket, >28 ms blocked-
#     beam discard staying armed, sustained HPF_HOLD baseline-drift disarm to
#     SHOT_IDLE, runtime-only `shot cfg thr_high|thr_low` with zero flash schema
#     change).
#   - Adds diagnostic-only 4:1 clipped-flank Gaussian FWHM recovery
#     (`FWHM = sqrt((w1^2 - w2^2) / 2)`) in `detect_shot_refine()` when
#     `DQ_SATURATED` triggers (leaving all planning interval endpoints zero),
#     with empirical baseline-scaled limb monotonicity + shelf checks, 2:1
#     midpoint check, slow-shot snapshot copy cap (`3840` groups), and
#     unconditional safe fixed fallback (`STROBE_UPSTREAM_DRIVER`,
#     `interval_rejected=true`, no speed-based deadline) in `shot.c` whenever
#     `DQ_SATURATED` is set (owner-approved Option B closing 1.67 r1 F1).
#   - Preserves Protocol 5 LINK_SHOT_REPORT, pitrac_link.py, config_store, all
#     PIO programs, safe_state.c, power_fsm.c, strobe_live.c, and retained RAM.
# 1.68 (2026-12-08): Three bench-validated upgrades (Prototype-Ready / Bench-Bring-Up):
#   - Upgrade A: runtime-only `shot cfg hpf track|hold` (default HPF_TRACK),
#     eliminating ~15-17 s HPF_HOLD leakage drift disarms while retaining
#     HPF_TRACK settling in SHOT_SETTLING, bound armed HPF integrity monitoring,
#     and DSHOT_ADC_DRIFT_FAULT as a true fault detector.
#   - Upgrade B: export `adc_clip_frac_q8` (sat_span/FWHM in Q8, zero certified
#     bounds on clipped peaks) and runtime-only `shot cfg clip fallback|hybrid|estimate`
#     (default fallback), `clip_max` (0..200%, default 100%), `clip_derate`
#     (0..30%, default 8%) while preserving DQ_SATURATED, LINK_SHOT_F_UNCERTAIN=1,
#     conservative `first_delay_us = 0`, and all live-strobe/safety guards.
#   - Upgrade C: runtime-only `shot cfg mic off|log` (default log) diagnostic-only
#     O(N)/O(1)-stack mic onset scoring on existing s_snap_ch7[4096] printed in
#     `shot last` with zero Protocol 5 wire changes and zero optical veto.
# 1.69 (2026-12-09): Four Board 5 live-session defect fixes + aperiodic schedule:
#   - Item 1: tighten SHOT_SETTLING stability criteria (250 ms min dwell, 100 ms
#     probe spacing, <= 6 codes/100 ms, 3 consecutive flat intervals, 300 ms span
#     <= 12 codes, 5.0 s max timeout) to eliminate premature exit on tau=0.653 s
#     decay & post-strobe bounces; add shot_disarm_reason_t + shot_last_disarm()
#     diagnostic snapshot (printed in `shot`).
#   - Item 2: lower SHOT_CAM_TIMEOUT_DEFAULT 20000 -> 4000 us, widen max_cam
#     margin 200 -> 1000 us (matching dwell pre_fire_us on long bursts), preserve
#     IRQ-masked pre-enable gate, and anchor post-launch check at t_trig_launch
#     via strobe_gated_budget_ok_after_launch().
#   - Item 3: finish non-blocking ARMED->BURST stop + first ADC0 sample before
#     synchronous refine+mic+plan on fast shots (cmp <= 1500 us) while preserving
#     F6 slow-ball dwell (cmp > 1500 us).
#   - Item 4: non-overlapping aperiodic spacing {54,60,96,58,82,64,90,56,76} mm
#     (STROBE_FREEZE_SPACING_UM = 54000), >= 10 us initial/LUT pulse floor,
#     default mixed 2x10 + 3x35 us (5 pulses, 1.125 mC, 268 mm nominal with Phase B
#     tail-slack safety retiming across 2..100 m/s), and exact non-uniform LUT
#     slot_coeff in plan_interval_consistent().
# 1.70 (2026-12-10): Owner-approved HPF_TRACK drift-fault gating, 10.0 s live
# settle timeout, and 1.69 r3 N2 CLI error range fix:
#   - Item 1: add `bool check_drift` to detect_adc_cfg_t (default true in
#     detect_adc_cfg_default()) and gate DSHOT_ADC_DRIFT_FAULT in
#     detect_adc_feed_batch() strictly to HPF_HOLD (`check_drift = (hpf == HPF_HOLD)`
#     in both dry shot_arm() and live SHOT_SETTLING -> SHOT_ARMED), eliminating
#     false HPF_TRACK disarms during golfer-setup reflections and post-BLOCKED_WAIT
#     tau=0.653 s decay tails while keeping HPF_HOLD drift-fault protection intact.
#   - Item 2: raise SHOT_LIVE_SETTLE_MAX_US from 5.0 s to 10.0 s (keeping all 1.69
#     stability criteria unchanged; requires raising Pi-side pitrac-boardd
#     LIVE_SETTLE_GRACE_MS from 5500 to 10500 ms before live deployment).
#   - Item 3: fix `shot cfg tmo` rejected-arg error text to print the actual
#     board.h range `10..50000 us` (1.69 r3 N2).
# 1.71 (2026-12-10): 12-deg rigid-pod rebuilt aperiodic strobe LUT
# (CONTROLLER_FW169_LUT_250US.json, SHA-256 4af46c8b...7de248c1):
#   - Regenerates src/strobe_lut.[ch] from the 12-deg rigid-pod winner LUT
#     (contiguous 4..95 m/s, 92 RH + 92 LH = 184 strict OK bins, exact RH==LH
#     mirror symmetry, 5 active pulses in slots 0..4 with >=10 us active floor,
#     <=2.880 mC @ 9 A, >=553 us gap @ bin+1, <=67.111 ms PIO duration @ bin 4,
#     54,000 um base aperiodic spacing, STROBE_LUT_READINESS_US = 250 us).
#   - Extends tools/lut_from_controller.py to support pitrac-fw169-aperiodic-lut-v1
#     fail-closed (exact duplicate-key rejection, required readiness_us, uint32_t
#     timing bounds, exact C llround() parity, legacy CONTROLLER.json compat).
#   - Zero other src/ changes, zero flash-schema / Protocol 5 / locked-file changes.
# 1.72 (2026-12-11): Four bench-bring-up fixes & dark-garage / driver features
# (Prototype-Ready / Bench-Bring-Up):
#   - 1.72-A: SHOT_SETTLING 4095 rail-flat guard (`detect_adc_thresholds_valid()`
#     check before counting consecutive flat windows so post-strobe railed ch5
#     waits within SHOT_LIVE_SETTLE_MAX_US instead of disarming SETTLE_ADC_INIT).
#   - 1.72-B: Opt-in club-aware U16 (ch7) acoustic backup trigger (`shot mic`
#     off|log|backup|preset|thresh) using O(1) pure-C11 streaming onset tracker
#     (`detect_mic_tracker_t` with DMIC_SYNC_QUIET continuity guard and exact
#     integer variance/SNR floor), shared DMA group-clock optical priority,
#     `DQ_MIC_BACKUP` / `LINK_SHOT_F_MIC_BACKUP` (47-byte Protocol 5 wire length
#     preserved), and additive read-only `LINK_SHOT_MIC` (0x06, 19 B).
#   - 1.72-C: Low-speed putter LUT routing (`1.0 <= v < 4.0 m/s` missing bins
#     1..3 route cleanly to 6-pulse 35 us STROBE_UPSTREAM_PUTTER within D3 150 ms
#     live limits, keeping compiled `src/strobe_lut.[ch]` verbatim and
#     `lut_from_controller.py --check` green).
#   - 1.72-D: Live hardware-synced `shot probe [5..15]` (default 10 us, 1.5 ms
#     slave shutter window, completion-anchored >= 1.5 s firmware rate limit,
#     non-blocking `pi_link_probe_ack()`, full 30 mC / 10 s budget & ADC0 watch,
#     `LINK_SHOT_F_PROBE`) + SHOT_IDLE ch7 tap-to-wake counter (`mic_tap_seq`,
#     `last_tap_ms`, 500 ms debounce, whole-lap guard) exposed in CLI `stat`/`shot`
#     and backward-compatible trailing `<II` bytes of `LINK_STATUS` (14 -> 22 B).
# 1.73 (2026-12-12): Full runtime-only prototyping CLI + slow-putter & geometry
# fixes (zero flash schema / Protocol 5 / locked-perimeter changes):
#   - Updated 1.73 defaults: mic stream min_dev 350->120 (min 64->12, snr min
#     4->3), rise_max 800->1500 (max 5000->20000), club grace presets
#     driver/iron/wedge 4500/6500/8500 us, idle tap min_dev 250->80, and
#     blocked_max_us 28000->80000 us (2000..100000; default ceiling on sampled
#     Schmitt pulse span, not FWHM or ball speed alone).
#   - Custom strobe profile CLI (`shot pat custom [clear|add <g> <w>..|<w0> [g0 w1..]]`)
#     strictly validated through `strobe_validate_live_profile()` and
#     `strobe_live_watch_plan()` (tail-slack dead-zone rejection), plus
#     `SHOT_MIC_PAT_CUSTOM` (`shot mic backup <grace_us> custom`) with empty-custom
#     refusal at CLI, C API, arm, and fire boundaries.
#   - Compact table-driven runtime-only prototyping parameters (`shot_proto_t`
#     `s_proto` 100 B in static BSS, `.data = 0`; 36 `k_param_descs` entries
#     576 B in flash `.rodata`) exposed via `shot param` and `shot pat` (plus
#     runtime aperiodic gap table `shot pat gaps` 4..9 gaps 30..200 mm,
#     `force_uniform` for explicit 54 mm uniform spacing, `tap_reset`,
#     `detect_shot_refine_mic_ex` configurable floor, and `strobe prof` reading
#     configured pattern settings), with paired invariants (`putter_vmin <
#     putter_vmax`, `mix_n_short + mix_n_long <= 16`, `settle_min_ms +
#     settle_consec * 100 < settle_max_ms`, `min_transit_us <= blocked_max_us - 8`),
#     `parse_float()` ERANGE rejection, and legacy 8-word CLI cap preserved for
#     non-pattern commands.
#   - Slow-putter `cmp_transit_us` fallback past 30.72 ms ARMED ring for passes
#     within `blocked_max_us` (unsaturated only; saturated slow passes retain
#     8-pulse driver fallback) + runtime `x_exit_mm` / `lut_delay_us` live flow
#     through `plan_interval_consistent()` and `step_analysing()`, plus compact
#     `k_help` retaining all 34 commands and safety warnings.
# 1.74 (2026-12-12): Scopes A + B + C offline candidate (zero flash schema /
# Protocol 1..5 / locked-safety-perimeter changes):
#   - Zero-loss static BSS hygiene (-980 B in shot.c: shared s_pat_cfg/s_pat_res
#     and eliminated redundant s_settle_ch5[256] via s_snap_ch5 reuse; -784 B net
#     .bss -> 13,188 B free main RAM above .heap, +900 B over 12 KiB floor).
#   - Scope A (Review 06 & 07): event/generation-bound streaming rail saturation
#     history (UNKNOWN/KNOWN_CLEAN/OBSERVED_CLIPPED, 0xFFFF unknown count)
#     surviving 30.72 ms ring wrap/loss; strict optical CUSTOM validation across
#     selection/clear/replace/reboot-restore (`shot_restore_cfg`)/API/arm/final-use
#     with zero silent substitution and distinct profile_requested,
#     profile_executed, and fallback_reason provenance.
#   - Scope B: Firmware-owned supervised single-detected-shot lifecycle via
#     additive opcodes LINK_CAPS (0x07), LINK_SUP_STATUS (0x08), LINK_SUP_CTL
#     (0x09), and LINK_SHOT_EXT (0x0A) (keeping LINK_PING.proto = 5 and Protocol
#     1..5 byte-compatible): distinct calibration vs single-use nonce shot
#     confirmation, owner liveness lease (refreshed only by HEARTBEAT, serviced
#     cooperatively during blocking cal via link_sup_during_cli()), autonomous
#     safe teardown on shot end, cancel, fault/CAM_TIMEOUT, UART disconnect,
#     owner silence, phase expiry, or hard TTL, fresh authoritative
#     SAFE_OFF_PROVEN readback (honoring 20 ms gate RC decay), and preserved
#     legacy clients.
#   - Scope C: Genuine opt-in beam-off SHOT_MIC_ONLY triggering for DRY & LIVE
#     (zero transient beam-on or ch5 optical coupling via ch5_dst==NULL in
#     adc_engine.c, bounded 2.0 s mic warmup with railed-bias guard and LIVE
#     100 ms pacing hold, A9 1024-group ch7 preservation before ARMED->BURST,
#     T1-A 13-pulse 10 us CUSTOM fixture last rise 34,860 us, and observables
#     warmup_ms/trigger_latency_us/analysis_us/recovery_ms), plus pi/pitrac_link.py
#     0x07..0x0A codecs and 'custom' in SHOT_MIC_PATS (closing 1.73 N1).
# 1.75: FW-1 lowers STROBE_LIVE_WATCH_MAX_US 30000 -> 28000 us (28 ms) while
#   preserving every live safety ceiling (31.5 ms BURST_HARD_STOP, 32 ms BURST_MAX,
#   150 ms SPAN_MAX, 2 ms TAIL_MIN_SLACK, 1 ms cam_margin, 6 mC, 10.8 A / 13.0 A),
#   eliminating the two-phase / near-boundary live watch-window budget pinch.
#   FW-2 adds KNOWN_CLEAN slow-putt (window_clip_putt -> UPSTREAM_PUTTER) and
#   non-clipped slow-chip (cmp_transit_us >= 5000 us -> configured SHORT @ 10.0 m/s
#   with truthful fallback provenance) routing in STROBE_PAT_SHORT while preserving
#   Review 06 saturation, strict CUSTOM, and LUT invariants unchanged.
# 1.76: Fixes real-silicon Phase B launch (STROBE_RUN_GATE_CUT / EXIT_RUN) on
#   Board 5's 35-151 us superloop: adds 3-instruction hardware-timed pre_wait:
#   to strobe_tail.pio (offsets 0..18, 32/32 PIO0 slots, CUT_OFFSET=18) with
#   pio_sm_clkdiv_restart() + immediate Phase B launch once supply is healthy;
#   raises STROBE_LIVE_TAIL_MIN_SLACK_US 2000 -> 6000 us (stricter safety margin
#   covering ~3.46 ms ELF WCET + supply confirm); adds uint8_t s_tail_cut_reason
#   (0=none..7=hw_veto) printed as tail_cut=%u on strobe shot CLI report lines.
# 1.77: FW-1 reserves ADC_CAPTURE_TRIG_HEADROOM = 1024 ring slots for CLI
#   `capture trig` (ADC_CAPTURE_TRIG_MAX_SAMPLES = 15360) and tightens the
#   post-stop 0x8000 conversion-error scan in adc_capture_triggered() to the
#   captured [trig - pre, trig + post) window while keeping W1-15 wrap proof
#   and 16384-sample plain `capture` unchanged. FW-2 adds independent post-warmup
#   microphone max_dev diagnostic (detect_mic_tracker_t / shot_mic_diag_t,
#   reset on every arm attempt including SHOT_SETTLING entry, retained across
#   shot completion and disarm, printed as max_dev=%u on `shot mic`).
# 1.78: Trigger-to-launch latency reduction & XIP/stage telemetry:
#   - Task 1: Converts refine_interval() (detect_shot.c) and
#     plan_interval_consistent()/step_analysing() (shot.c) floating-point math
#     from double to Cortex-M33 hardware VFP float while preserving exact
#     uint64_t/int64_t integer boundary and rational cross-product checks,
#     eliminating libm:s_nextafter.o and reclaiming Flash + SRAM headroom.
#   - Task 2: Raises D2(A) fast-shot BURST-overlap threshold 1500 -> 2500 us
#     (SHOT_LIVE_BURST_OVERLAP_MAX_CMP_US) while preserving DWELL_FOR_BUDGET
#     abort + +5V_IN re-entry fallback.
#   - Task 3: Adds live QMI M0 XIP register readout in `id` and compact
#     per-stage trigger-to-launch timing telemetry (`shot last` / `shot`).
#   - Task 4: Adds CMake option PITRAC_XIP_QSPI_EB (default ON) embedding
#     boot2_w25q080 (PICO_EMBED_XIP_SETUP=1, 4-bit 0xEB QSPI XIP @ 75 MHz,
#     RXDELAY=2, copied to BOOTRAM_BASE for hardware_flash/ROM restore).
# 1.79: Bench silicon bugfixes on top of 1.78:
#   - Task 1 (fw_layout.c): Replaces direct rom_explicit_buy() with an SRAM
#     flash_safe_execute() callback (explicit_buy_cb) that cleans XIP cache,
#     saves QSPI pads + QMI M1, copies BOOTRAM_BASE (256 B) to stack, calls
#     connect_internal_flash() + flash_exit_xip() before Boot ROM 'E','B',
#     flushes cache, re-enters XIP via the boot2 copyout, and restores pads/M1
#     (fixes TBYB continuous-read XIP hang with PITRAC_XIP_QSPI_EB ON or OFF).
#   - Task 2 (dma_safe.[ch], adc_engine.c): Preserves pre-abort CHx_TRANS_COUNT
#     in dma_stop_t.remaining after CTRL.EN=0 + bus-settle and before CHAN_ABORT
#     zeroes TRANS_COUNT on RP2354B silicon; stops ADC before dma_stop_safely()
#     and uses st.remaining in adc_capture_triggered() and adc_capture() W1-15.
# 1.80: Unified multi-frame 87 fps PIV + +1 BG frame scheduler & LINK_SHOT_FRAMES (0x0B).
# 1.81: Route non-clipped slow putts in SHORT fallback (v_cmp in [0.4*putter_vmin,
#       putter_vmax)) to putter schedule (keeping SHOT_FB_SPEED_INVALID distinct from
#       WINDOW_CLIP_PUTTER) and trim multi-frame < 4 m/s putter pulse width 25 -> 15 us.
# 1.82: Pre-edge rolling quiet ch5 baseline retention across slow transits (> 25 ms)
#       and ROI-ready piv_period_us floor (4500 us) with dynamic PIV crossovers.
# 1.83: Calibrated Schmitt-speed PIV fallback (750 <= cmp_transit_us < 5000 us),
#       self-diagnosing refine_reject_mask + reject_peak_dev, passive ~224 ms
#       O(1) streaming causal ch7 STA/LTA + peak latch, and LINK_SHOT_FRAMES[35..47].
# 1.84: 2 x 4 KiB Deferred-Sector-0 streaming OTA (unlocks 1,016 KiB A/B slots,
#       frees ~304 KiB SRAM, strict idle safety gate, uncached XIP SHA-256 verify)
#       and near-rail ch7 STA/LTA CLIPPED saturation threshold (<= 16 || >= 4079).
# 1.85: FW-1 mic-triggered beam-off putt mode (live causal STA/LTA trigger +
#       12-frame 15 us slow-movie PIV), FW-2 opt-in dual flash pairs (0.7, pair2) ms
#       in multi-frame PIV, FW-3 fast strobe-cal warm-ramp hint (RAM + v1 cfg),
#       and FW-LED single power-button ring LED (GPIO11) state machine (GPIO12 off).
# 1.86: Indoor / Outdoor Shutter Mode (piv_exposure_mode, piv_outdoor_hold_us,
#       piv_outdoor_max_hold0_us), Outdoor Phase A/B clean period widening with
#       zero dark holes, Outdoor STROBE_PAT_LUT multi-frame guard (D005), and
#       Outdoor shot probe shutter clamp (probe_hold_us min 100 us).
# 1.87: FW-4 Fast-Trigger Path (optical SHORT cmp_transit_us in [350, 3000] us
#       bypasses ARMED snapshot/refinement and starts ADC0 BURST immediately with
#       truthful live ev.sat_history + O(1) speed-binned schedule cache, runtime
#       `shot cfg fast on|off` default on, post-burst deferred optical
#       refine_shot_mic(), ch7 snapshot skip when mic off, integer-grid
#       detect_adc_feed_batch() + bounded fast-poll loop) and
#       STROBE_PIV_PERIOD_MIN_US = 2500 us with capped crossovers for high-FPS
#       Driver Outdoor ROI.
# Images before
# 1.1 carry no version and do not run from a partition: never load one onto a
# converted board.
set(PITRAC_FW_VERSION_MAJOR 1)
set(PITRAC_FW_VERSION_MINOR 87)
pico_set_binary_version(pitrac MAJOR ${PITRAC_FW_VERSION_MAJOR} MINOR ${PITRAC_FW_VERSION_MINOR})

# 4-bit Quad-SPI 0xEB continuous-read XIP on RP2354B internal W25Q16JV flash
# (75 MHz SCK with CLKDIV=2, RXDELAY=2). When ON, crt0 executes boot2_w25q080
# on Core 0 stack and copies the 256 B setup stub to BOOTRAM_BASE (0x400e0000)
# so hardware_flash and boot ROM flash operations restore 0xEB XIP cleanly.
# Set -DPITRAC_XIP_QSPI_EB=OFF for a Boot-ROM-default XIP A/B comparison build.
option(PITRAC_XIP_QSPI_EB "Embed boot2_w25q080 for 4-bit 0xEB QSPI XIP on RP2354B" ON)
if (PITRAC_XIP_QSPI_EB)
    target_compile_definitions(pitrac PRIVATE PICO_EMBED_XIP_SETUP=1)
endif()

# Try before you buy (fw_update.h): the boot ROM runs this image only on a
# FLASH_UPDATE boot until it buys itself, and goes back to the previous image if
# it never does. A UF2 dropped on the BOOTSEL drive, `picotool load -x` and an
# update from the Pi all end in a FLASH_UPDATE boot. An SWD load followed by a
# reset does NOT: such an image is never launched. Turn this off only for SWD
# work, on a board without the partition table; the Pi refuses such an image.
option(PITRAC_TBYB "Flag the image try-before-you-buy (needed for updates from the Pi)" ON)
if (PITRAC_TBYB)
    target_compile_definitions(pitrac PRIVATE PICO_CRT0_IMAGE_TYPE_TBYB=1)
endif()

# TEST ONLY: an image that hangs at the end of init while on trial and never buys
# itself, to check on the bench that the boot ROM's trial watchdog puts the
# previous image back (BENCH_P8_PI.md 8.7). Build it in a directory of its own so
# the bench build never inherits it:
#     cmake -B build_hang -G Ninja -DPITRAC_TEST_TRIAL_HANG=ON
option(PITRAC_TEST_TRIAL_HANG "TEST ONLY: hang before the buy when launched on trial" OFF)
if (PITRAC_TEST_TRIAL_HANG)
    message(WARNING "PITRAC_TEST_TRIAL_HANG is ON: this image never buys itself. Test builds only.")
    target_compile_definitions(pitrac PRIVATE PITRAC_TEST_TRIAL_HANG=1)
endif()

# stdio on USB only. UART1 goes to the Pi and carries a framed binary protocol
# (link_frame.h) -- never let printf() onto it.
pico_enable_stdio_usb(pitrac 1)
pico_enable_stdio_uart(pitrac 0)

# No USB path may reset the RP2354 (PROGRESS.md section 9, found 2026-10-16). The
# SDK turns two on by default: a host opening the CDC port at 1200 baud, and
# picotool's vendor interface (`picotool reboot -f`, `picotool load -f`). Both
# reboot into BOOTSEL past the CLI's reset guard -- and on this board any reset
# opens the +5V latch, a hard power cut to a seated Pi. With them off, reflash
# with `bootsel` at the CLI (guarded) or SW1 + SW2; `picotool info` on a running
# board no longer works (it needs the board in BOOTSEL first).
target_compile_definitions(pitrac PRIVATE
    PICO_ENABLE_USB_RESET_VIA_BAUD_RATE=0
    PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE=0
    # Owner-approved (V132-F5): raise Core 0 stack reservation from 2048 B to
    # 4096 B (0x1000) for verified worst-case call-graph + IRQ nesting margin
    # while keeping retained RAM (s_mirror/s_notes) and cmd_strobe 288 B frame.
    PICO_STACK_SIZE=0x1000
)

pico_add_extra_outputs(pitrac)   # .uf2, .hex, .bin, .dis, .elf.map

# The RAM that outlives a reboot into ANOTHER image -- the update note
# (fw_update.c, s_notes) and the telemetry mirror (telemetry.c, s_mirror) -- is
# read by the next image at its own addresses: a contract between images. The
# build stops if either moves or changes size; tools/check_retained.cmake says
# what to do when a move is deliberate. name:address:size, as placed by r4
# (2026-10-20), the first image to carry the note.
set(PITRAC_RETAINED "s_mirror:0x20000110:0xa0,s_notes:0x200001b0:0x58")
add_custom_command(TARGET pitrac POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DELF=$<TARGET_FILE:pitrac>
            -DEXPECT=${PITRAC_RETAINED}
            -P ${CMAKE_CURRENT_LIST_DIR}/tools/check_retained.cmake
    VERBATIM)

# The A/B partition table (partition_table.json) as build/pitrac_pt.uf2, loaded
# ONCE per board over USB before the first partition-aware image (BENCH_P8_PI.md
# section 8.7). It writes flash sector 0 only; the config sectors are untouched.
pico_init_picotool()
if (TARGET picotool)
    add_custom_command(
        OUTPUT  ${CMAKE_CURRENT_BINARY_DIR}/pitrac_pt.uf2
        # No BTStack on this board, and its silicon is A4 (erratum E10 is A2's):
        # picotool's warning about the last sectors does not apply.
        COMMAND picotool partition create --quiet
                ${CMAKE_CURRENT_LIST_DIR}/partition_table.json
                ${CMAKE_CURRENT_BINARY_DIR}/pitrac_pt.uf2
        DEPENDS ${CMAKE_CURRENT_LIST_DIR}/partition_table.json
        VERBATIM)
    add_custom_target(pitrac_pt ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/pitrac_pt.uf2)
endif()

# Warnings on. This firmware drives 9 A pulses; -Wall is not optional.
# v1.64: Compile Release at -Os so pitrac.bin fits comfortably under v1.23's
# 288 KiB OTA RAM staging limit (294,912 B), while pinning hot shot, ADC, and
# strobe-supervision translation units to -O3/-O2 to keep linked worst-case
# timing proofs strictly inside Phase B launch budgets.
target_compile_options(pitrac PRIVATE
    -Wall -Wextra
    -Wno-unused-parameter
    $<$<CONFIG:Release>:-Os>
)
set_source_files_properties(
    src/strobe_live.c
    src/dma_safe.c
    PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:-O3>"
)
set_source_files_properties(
    src/adc_engine.c
    src/detect_shot.c
    src/strobe.c
    PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:-O2>"
)
