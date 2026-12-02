cmake_minimum_required(VERSION 3.13)
project(pitrac_host_tests C)

# Native host tests. NOT an RP2350 target: these compile real firmware sources
# (power_fsm.c, strobe_plan.c, strobe_live.c, service.c, telemetry.c,
# config_store.c, link_frame.c, link_proto.c, link_cli.c, sha256.c, fw_update.c,
# cam_plan.c, beam.c)
# against small mocks and never talk to the board. cam_pio_test also runs the
# real PIO programs (cam_handshake, strobe_gate, strobe_burst) in pio_sim.c.
include(CTest)

function(pitrac_host_test target)
    add_executable(${target} ${ARGN})
    target_include_directories(${target} PRIVATE mocks ../src)
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
        target_link_libraries(${target} PRIVATE m)
    endif()
endfunction()

pitrac_host_test(power_fsm_test power_fsm_test.c ../src/power_fsm.c ../src/telemetry.c)
pitrac_host_test(telemetry_test telemetry_test.c ../src/telemetry.c)
pitrac_host_test(config_store_test config_store_test.c ../src/config_store.c ../src/telemetry.c)
pitrac_host_test(strobe_plan_test strobe_plan_test.c ../src/strobe_plan.c)
pitrac_host_test(strobe_profile_test strobe_profile_test.c ../src/strobe_profile.c
                 ../src/strobe_lut.c ../src/strobe_plan.c)
pitrac_host_test(detect_shot_test detect_shot_test.c ../src/detect_shot.c)
pitrac_host_test(strobe_live_test strobe_live_test.c ../src/strobe_live.c ../src/strobe_plan.c)
pitrac_host_test(service_test service_test.c ../src/service.c)
pitrac_host_test(adc_ring_test adc_ring_test.c)
pitrac_host_test(link_test link_test.c ../src/link_frame.c ../src/link_cli.c ../src/sha256.c)
# Image 1.15 (V114-F2): the unchanged pi_link.c, with the real decoder, settle rule
# and ticket book, against a clock, UART and DMA-ring stand-in (link_standin/).
pitrac_host_test(pi_link_test pi_link_test.c ../src/link_frame.c ../src/link_cli.c)
target_include_directories(pi_link_test BEFORE PRIVATE link_standin)
foreach(test IN ITEMS
    cancel_in_ram_before_dispatch
    cancel_still_landing
    cancel_across_the_wrap
    runs_without_abort
    session_renewed_before_wrap
)
    add_test(NAME pilink.${test} COMMAND pi_link_test ${test})
endforeach()
pitrac_host_test(fw_update_test fw_update_test.c ../src/fw_update.c ../src/sha256.c
                 ../src/link_proto.c ../src/link_frame.c)
pitrac_host_test(cam_plan_test cam_plan_test.c ../src/cam_plan.c)
pitrac_host_test(cal_math_test cal_math_test.c ../src/cal_math.c)

# Phase 7: the camera handshake's PIO programs, run in a cycle-counting model
# (pio_sim.c). The words come from pioasm -- the SAME program text the firmware
# build assembles -- so the test checks what ships. pioasm is the Pico SDK's,
# installed by the VS Code extension (HANDOFF.md section 4).
find_program(PITRAC_PIOASM pioasm
    HINTS "$ENV{USERPROFILE}/.pico-sdk/tools/2.3.0/pioasm" "$ENV{HOME}/.pico-sdk/tools/2.3.0/pioasm")
if(PITRAC_PIOASM)
    set(pio_gen ${CMAKE_CURRENT_BINARY_DIR}/pio_gen)
    file(MAKE_DIRECTORY ${pio_gen})
    set(pio_headers)
    foreach(prog IN ITEMS cam_handshake strobe_gate strobe_burst detect)
        add_custom_command(
            OUTPUT ${pio_gen}/${prog}.pio.h
            COMMAND ${PITRAC_PIOASM} -o c-sdk ${CMAKE_CURRENT_LIST_DIR}/../src/${prog}.pio
                    ${pio_gen}/${prog}.pio.h
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/${prog}.pio
            COMMENT "pioasm ${prog}.pio (host test)")
        list(APPEND pio_headers ${pio_gen}/${prog}.pio.h)
    endforeach()
    pitrac_host_test(cam_pio_test cam_pio_test.c pio_sim.c ../src/cam_plan.c
                     ../src/strobe_plan.c ../src/strobe_profile.c ../src/strobe_lut.c
                     ../src/detect_shot.c ${pio_headers})
    target_include_directories(cam_pio_test PRIVATE ${pio_gen})
    foreach(test IN ITEMS
        encodings
        loopback
        delayed_early
        delayed_late
        boundary_sweep
        staggered
        never_both
        timeout_one_strobe
        exact_small_counts
        first_delay_zero
        back_to_back
        gate_then_burst
        gate_holds_on_timeout
        nonoverlap_handover
        coherent_property
        profile_variable_width_pio
        two_stage_fast_start_pio
        two_stage_fixed_d8_all_strict_lut_pio
        two_stage_late_span_limit_and_abort_pio
        two_stage_one_pulse_span_pio
        detect_pio_waveform_thresholds
        detect_pio_service_gap_and_notches
        detect_pio_notches_during_poll
    )
        add_test(NAME campio.${test} COMMAND cam_pio_test ${test})
    endforeach()

    # Both tests below run firmware functions copied verbatim out of src/, which
    # needs Python.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        # The REAL power_fsm.c, service.c, telemetry.c and strobe.c together (image 1.9,
        # review finding V18-F1): the strobe's Pi observation against the FSM's actual
        # timing -- a Pi's 3V3 lost under RUNNING, a late Pi in BENCH_RUNNING,
        # PI_BOOTING, a halt, an orderly shutdown. The harness is adapted from the 1.8
        # independent review's probe (captures/review_2026-11-12/independent_v18_probes/).
        # Image 1.10 (review finding V19-F1): `reset`, `bootsel` and `cfg save`'s
        # guard, copied verbatim out of cli.c and config_store.c, against the same FSM.
        add_custom_command(
            OUTPUT ${pio_gen}/fsm_guards_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/fsm_guards_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c reset_guard_ok,reset_still_ok,cmd_reset,cmd_bootsel,pi_power_now,pi_rule_admits,cmd_off,cmd_fault
                    ${CMAKE_CURRENT_LIST_DIR}/../src/config_store.c
                    cfg_save_blocked_reason,cfg_save_unblock_hint
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/config_store.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            COMMENT "copy reset, bootsel, off, fault, the Pi power rule and the cfg save guard out of src/ (host test)")
        set_source_files_properties(${pio_gen}/fsm_guards_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        pitrac_host_test(strobe_fsm_test strobe_fsm_test.c ../src/strobe.c ../src/power_fsm.c
                         ../src/service.c ../src/telemetry.c ../src/camera.c ../src/shot.c
                         ../src/strobe_plan.c ../src/strobe_profile.c ../src/strobe_lut.c
                         ../src/strobe_live.c ../src/cam_plan.c ../src/detect_shot.c
                         ../src/link_cli.c ../src/link_frame.c
                         ${pio_headers} ${pio_gen}/fsm_guards_extract.c)
        target_include_directories(strobe_fsm_test BEFORE PRIVATE sdk_standin ${pio_gen})
        target_compile_definitions(strobe_fsm_test PRIVATE PICO_NO_HARDWARE=1)
        foreach(test IN ITEMS
            sense_lost_ends_session
            late_sense_refuses_arm
            late_sense_ends_session
            halt_keeps_session
            settled_sessions
            pi_booting_refuses_arm
            shutdown_ends_live
            operator_watchdog
            reset_late_pi
            reset_powering_on
            reset_settled
            reset_rise_in_wait
            reset_rise_in_message
            pi_power_in_fault
            pi_off_orderly_only
            cal_stop_marked_taken
        )
            add_test(NAME fsm.${test} COMMAND strobe_fsm_test ${test})
        endforeach()

        # Image 1.14 (V113-F3): does a stop stop? The REAL service.c and beam.c, with
        # `panel`, `beam sweep`'s steps and `capture trig`'s wait copied verbatim out
        # of cli.c, against the SDK stand-in. Image 1.15 (V114-F3..F6) adds `capture`,
        # `capture trig` and their dump, and `cal model`'s outer function from cal.c.
        # Image 1.16 (V115-F1, F3, F6, N1) adds the dump's last line, the capture's
        # watchdog refusal, `scan carrier`'s outer function, and the USB line editor
        # with its buffers -- the console end to end, which tools/tests/test_scope.py
        # also drives (`stop_test console`, the scope.e2e test below). Image 1.17
        # (V116-F1, F3) adds the carrier's range, the pin traced through a
        # reconfiguration, and `capture`'s id (its type copied too, as @capture_id_t).
        set(stop_cli_names
            "#DUMP_POLL_EVERY,#CAPTURE_WDOG_MAX_MS,#CLI_MAX_LINE,#CLI_MAX_ARGS,$s_line,$s_len,$s_overflow,@capture_id_t,parse_u32,parse_u32_in,bad_arg,bad_rate,capture_wait_poll,dump_poll_due,dump_stopped,dump_end,capture_take_id,capture_header_end,cmd_capture_trig,cmd_capture,cmd_strobe_wave,cmd_panel,beam_sweep_steps,split_line,dispatch,handle_line,cli_service")
        set(stop_cal_names
            "wrap_ticks_centered,delay_ns_from_ticks,cal_model_delay_ns,cal_demod_model,cal_model_phase_ticks,cal_model_covers,cal_scan_carrier")
        # Image 1.18 (V117-N2): the boot's carrier restore, with its config record.
        set(stop_cfg_names "$s_cfg,cfg_apply_beam")
        add_custom_command(
            OUTPUT ${pio_gen}/cli_stop_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/cli_stop_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c ${stop_cli_names}
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cal.c ${stop_cal_names}
                    ${CMAKE_CURRENT_LIST_DIR}/../src/config_store.c ${stop_cfg_names}
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c ${CMAKE_CURRENT_LIST_DIR}/../src/cal.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/config_store.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            VERBATIM
            COMMENT "copy panel, the beam sweep, capture, cal model, scan carrier and the carrier restore out of cli.c, cal.c and config_store.c (host test)")
        set_source_files_properties(${pio_gen}/cli_stop_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        pitrac_host_test(stop_test stop_test.c ../src/service.c ../src/beam.c ${pio_gen}/cli_stop_extract.c)
        target_include_directories(stop_test BEFORE PRIVATE sdk_standin ${pio_gen})
        target_compile_definitions(stop_test PRIVATE PICO_NO_HARDWARE=1)
        foreach(test IN ITEMS
            ramp_stops
            beam_ceiling_25
            sweep_stops
            panel_demo_stops
            panel_test_stops
            capture_wait_polls
            beam_bound_on_the_pwm
            sweep_zero_dwell
            cal_model_stops
            capture_trig_dump_stops
            capture_dump_stops
            capture_stop_on_the_last_line
            capture_refused_under_watchdog
            carrier_put_back
            console_whole_capture
            console_stop_after_the_command
            strobe_wave_dump_stops
            beam_carrier_range
            beam_pin_never_stretched
            capture_says_its_id
            cfg_carrier_comes_back
            capture_refused_while_shot_armed
        )
            add_test(NAME stop.${test} COMMAND stop_test ${test})
        endforeach()
        # tools/scope.py's reader, end to end through the board's console code above
        # (image 1.16, V115-F1 and F5), and on its own against scripted replies.
        add_test(NAME scope.reader
                 COMMAND ${Python3_EXECUTABLE} -B -m unittest discover
                         -s ${CMAKE_CURRENT_LIST_DIR}/../tools/tests -p test_scope.py)
        set_tests_properties(scope.reader PROPERTIES
                             ENVIRONMENT "PITRAC_STOP_TEST=$<TARGET_FILE:stop_test>")

        # The UNCHANGED strobe.c, camera.c and shot.c -- and the `gpio` command copied
        # verbatim out of cli.c -- against a register model (sdk_standin/), for the
        # independent review's H7-F2 and H7-F3 (2026-11-10).
        add_custom_command(
            OUTPUT ${pio_gen}/cli_gpio_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_cli_gpio.py
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c ${pio_gen}/cli_gpio_extract.c
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c ${CMAKE_CURRENT_LIST_DIR}/extract_cli_gpio.py
            COMMENT "copy the gpio command out of cli.c (host test)")
        set_source_files_properties(${pio_gen}/cli_gpio_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        pitrac_host_test(engine_test engine_test.c ../src/strobe.c ../src/camera.c ../src/shot.c
                         ../src/strobe_plan.c ../src/strobe_profile.c ../src/strobe_lut.c
                         ../src/strobe_live.c ../src/cam_plan.c ../src/detect_shot.c
                         ${pio_headers} ${pio_gen}/cli_gpio_extract.c)
        target_include_directories(engine_test BEFORE PRIVATE sdk_standin ${pio_gen})
        target_compile_definitions(engine_test PRIVATE PICO_NO_HARDWARE=1)
        foreach(test IN ITEMS
            gate_abort_before_fire
            gate_abort_first_pulse
            gate_abort_between_pulses
            gate_after_completion
            gate_cancel_after_poll
            gate_cancel_active
            gate_irq0_counts_as_opened
            gate_unknown_when_never_armed
            shot_timeout_certified
            shot_timeout_contradicted
            shot_power_abort_mid_burst
            shot_power_abort_before_fire
            shot_fired
            manual_trigger_rail_down
            manual_trigger_fault
            manual_trigger_busy
            manual_trigger_rail_up
            live_no_pi_arms_watchdog
            live_with_pi_no_watchdog
            live_pi_goes_away
            live_pi_appears
            live_pi_sense_lost
            live_pi_sense_rises
            live_arm_refused_unsettled
            live_with_pi_keeps_operator_watchdog
            wp3_detected_shot_dry_e2e
            wp3_detected_shot_fallback_and_guards
            v130_f1_pi_pin_guards
            v130_f3_shot_arm_rollback_and_ownership
            v130_f6_decoy_rejection_and_n2_custom_and_sentinel
            v131_f5_optical_controls_and_refused_arm_hpf
            v131_f6_first_delay_subtracts_setup_and_reports_late
            v131_n1_n4_early_abort_sentinel_and_timeout_cap
            v132_f4_camera_deadline_preemption_and_bracket_stall
            v133_f1_camera_trigger_and_dry_gate_ownership
            v133_f4_subtick_pipeline_tolerance_and_timeout_clip
        )
            add_test(NAME engine.${test} COMMAND engine_test ${test})
        endforeach()

        # V132-F1, V132-N1, V132-N2, V132-N4, V133-F1: Common USB/Pi CLI command
        # handler tests linking REAL unchanged beam.c + REAL shot.c + REAL camera.c +
        # REAL strobe.c + VERBATIM extracted cmd_beam, cmd_threshold, cmd_shot,
        # cmd_gpio, print_shot, and cmd_strobe_prof from src/cli.c.
        add_custom_command(
            OUTPUT ${pio_gen}/cli_optical_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/cli_optical_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c
                    "bad_arg,parse_u32,parse_u32_in,parse_i32,parse_float,parse_float_in,gpio_writable,cmd_gpio,cmd_threshold,cmd_strobe_prof,print_shot,cmd_shot,cmd_beam"
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            VERBATIM
            COMMENT "copy optical/shot/gpio/strobe-prof CLI handlers out of src/cli.c (host test)")
        set_source_files_properties(${pio_gen}/cli_optical_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        pitrac_host_test(cli_optical_test cli_optical_test.c ../src/beam.c ../src/service.c
                         ../src/strobe.c ../src/camera.c ../src/shot.c
                         ../src/strobe_plan.c ../src/strobe_profile.c ../src/strobe_lut.c
                         ../src/strobe_live.c ../src/cam_plan.c ../src/detect_shot.c
                         ${pio_headers} ${pio_gen}/cli_optical_extract.c)
        target_include_directories(cli_optical_test BEFORE PRIVATE sdk_standin ${pio_gen})
        target_compile_definitions(cli_optical_test PRIVATE PICO_NO_HARDWARE=1)
        foreach(test IN ITEMS
            v132_f1_zero_duty_and_threshold_guards
            v132_n1_shot_cfg_refused_while_armed
            v132_n2_n4_cam_profile_text_and_strobe_prof_lut
            v133_f1_cli_gpio10_excluded_while_armed
        )
            add_test(NAME cliopt.${test} COMMAND cli_optical_test ${test})
        endforeach()

        # V124-F1/F2/F3, V125-F3/N1/N2, V126-F3/N1/N2, V127-F1 (images 1.25-1.28):
        # test the VERBATIM ring_stop(), ring_start(), ring_slot_of(), ring_hw_bad(),
        # adc_ring_poll_wrap(), adc_armed_snapshot(), adc_engine_set_mode(),
        # adc_read_avg(), adc_read_volts(), v5in_record(), and adc_5vin_read()
        # copied out of src/adc_engine.c, end to end with detect_shot.c and power_fsm.c.
        add_custom_command(
            OUTPUT ${pio_gen}/adc_snap_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/adc_snap_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/adc_engine.c
                    "#ADC_CLK_HZ,#V5IN_FRESH_SAMPLES,#V5IN_FRESH_TIMEOUT_US,#ADC_ARMED_CADENCE_MAX_DEFICIT_SAMPLES,#ADC_ARMED_CADENCE_MAX_PHASE_US,#ADC_ARMED_HISTORY_FLUSH_US,#ADC_CAD_HIST_LEN,#ADC_CAD_HIST_STEP_US,mask_lowest_channel,mask_popcount,rate_of_div,adc_capture_rate_for,adc_engine_set_shot_owned,adc_engine_shot_owned,adc_engine_bench_capture_active,ring_stop,ring_start,adc_ring_running,ring_slot_of,ring_hw_bad,ring_cad_seed,adc_ring_poll_wrap,adc_armed_snapshot,adc_engine_set_mode,adc_engine_mode,adc_read_avg,adc_read_avg_safe,adc_read_volts,v5in_record,adc_5vin_read,adc_capture,adc_capture_triggered"
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/adc_engine.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            VERBATIM
            COMMENT "copy ring, snapshot, mode-setter, supply-monitor, and capture functions out of src/adc_engine.c (host test)")
        set_source_files_properties(${pio_gen}/adc_snap_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        pitrac_host_test(adc_snap_test adc_snap_test.c ../src/detect_shot.c
                         ../src/power_fsm.c ../src/telemetry.c ${pio_gen}/adc_snap_extract.c)
        target_include_directories(adc_snap_test PRIVATE ${pio_gen})
        foreach(test IN ITEMS
            f1_full_revolution_stall_bracketed
            f2_fresh_ring_bounds_and_wrap
            f3_errors_and_phase_loss_fail_closed
            v125_f3_mode_switch_single_gen
            v125_n1_n2_truncated_and_burst_no_poison
            v126_f3_single_owner_wrap_and_metadata
            v127_f1_unsafe_dma_supply_monitor_and_fsm
            v128_f2_capture_vs_unsafe_dma_fsm
            v130_f2_armed_5vin_monitor_with_real_power_fsm
            v130_f3_zero_dma_overlap_and_shot_exclusivity
            v131_f2_plain_capture_dma_en_nonoverlap_and_stop_fail
            v131_f3_stationary_ring_rejected_and_ch5_slot_lag
            v132_f3_fifo_backlog_and_pause_resume_cadence
            v133_f3_deficit_propagation_repeated_pauses_and_fifo_drain
            v134_f2_reanchor_bracket_stalls_both_sides
            v134_f3_exact_phase_odd_even_and_strict_16_budget
            v135_f2_bucketed_phase_envelope_and_boundary_expiry
        )
            add_test(NAME adcsnap.${test} COMMAND adc_snap_test ${test})
        endforeach()

        # V131-F8, V131-F3, V132-F2, V132-F6, V134-F1, V135-F1: Single integrated
        # supply & snapshot test linking REAL shot.c + verbatim adc_engine.c + REAL power_fsm.c!
        pitrac_host_test(shot_supply_test shot_supply_test.c ../src/shot.c
                         ../src/power_fsm.c ../src/telemetry.c ../src/detect_shot.c
                         ../src/strobe_profile.c ../src/strobe_lut.c ../src/strobe_plan.c
                         ../src/cam_plan.c ${pio_gen}/adc_snap_extract.c)
        target_include_directories(shot_supply_test BEFORE PRIVATE sdk_standin ${pio_gen})
        target_compile_definitions(shot_supply_test PRIVATE PICO_NO_HARDWARE=1)
        foreach(test IN ITEMS
            v131_f8_armed_supply_loss_real_shot_adc_fsm
            v131_f3_e2e_moving_vs_stationary_and_decoy
            v132_f2_paired_counterexample_through_planner
            v133_f2_valley_lift_and_shallow_hump_through_planner
            v134_f1_valley_sweep_both_orders_and_clean_controls
            v135_f1_high_shoulder_through_planner
            v136_f1_overlapping_dwell_leader_pair_through_planner
            v137_f1_cutoff_boundary_perturbation_through_planner
            v138_f1_stepped_shelf_and_peak_noise_through_planner
            v139_f1_crossing_ambiguity_through_planner
            v140_f1_plan_interval_equivalence_and_shelf_sweep
            v140_f2_unobserved_newest_edge_through_planner
            v141_f1_fixed_mode_timing_and_n1_flags
            v141_f2_outward_endpoint_rounding_through_planner
            v141_f3_terminal_reentry_through_planner
            v142_f1_translation_invariance_through_planner
            v142_f2_interior_nonmonotonic_launch_timing
        )
            add_test(NAME shotsupply.${test} COMMAND shot_supply_test ${test})
        endforeach()

        # WP3 (image 1.30/1.31) + V134-N3: VERBATIM detect_arm(), detect_arm_shot(),
        # detect_shot_mode_active(), detect_shot_step(), detect_dropped(), and
        # detect_service() copied out of src/detect.c.
        add_custom_command(
            OUTPUT ${pio_gen}/detect_bridge_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/detect_bridge_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/detect.c
                    "#DETECT_SHOT_MAX_WORDS_PER_STEP,detect_arm,detect_arm_shot,detect_shot_mode_active,detect_shot_step,detect_dropped,detect_service"
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/detect.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            VERBATIM
            COMMENT "copy shot-mode detect bridge functions out of src/detect.c (host test)")
        set_source_files_properties(${pio_gen}/detect_bridge_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        pitrac_host_test(detect_bridge_test detect_bridge_test.c ../src/detect_shot.c
                         ${pio_gen}/detect_bridge_extract.c)
        target_include_directories(detect_bridge_test PRIVATE ${pio_gen})
        foreach(test IN ITEMS
            shot_mode_excludes_detect_service
            exact_pc_fifo_rxstall_order
            mid_bracket_word_and_rxstall_retry
            v130_f4_owner_aware_disarm_and_observational_status
            v130_f5_pre_enable_ts_bracket_split_and_drain_rxstall
            v131_f4_closing_quiet_ts_bound
            v134_n3_fifo_drain_budget_preserves_bounds
        )
            add_test(NAME dbridge.${test} COMMAND detect_bridge_test ${test})
        endforeach()
    else()
        message(WARNING "Python not found: strobe_fsm_test (the real FSM under the strobe, "
                        "reset, bootsel and cfg save; V18-F1/V19-F1) and engine_test "
                        "(strobe.c/camera.c/shot.c and the gpio command, H7-F2/H7-F3) "
                        "are NOT built.")
    endif()
else()
    message(WARNING "pioasm not found: the camera handshake's PIO tests (cam_pio_test) "
                    "are NOT built. Install the Pico SDK tools, or set PITRAC_PIOASM.")
endif()

foreach(test IN ITEMS
    request_limits
    counts_round_trip
    conversions
    decode_words
)
    add_test(NAME camplan.${test} COMMAND cam_plan_test ${test})
endforeach()

foreach(test IN ITEMS
    geometry
    judge_board4_runs
    judge_floor_boundary
    judge_quality_terms
)
    add_test(NAME calm.${test} COMMAND cal_math_test ${test})
endforeach()

foreach(test IN ITEMS
    v5in_fresh
    v5in_rejects_hw_flags
    v5in_rejects_conv_error
    v5in_skips_newest_group
    v5in_phase_rotation
    v5in_bad_args
    adc_rate_div
    adc_rate_range
)
    add_test(NAME adc.${test} COMMAND adc_ring_test ${test})
endforeach()

foreach(test IN ITEMS
    redundant_on_shutdown
    redundant_on_forceoff
    on_during_startup
    on_during_shutdown
    on_during_fault
    standby_off
    pending_on_shutdown
    pending_on_forceoff
    fresh_on_after_cancel
    shutdown_during_startup
    shutdown_during_pi_boot
    shutdown_orderly_only
    supply_loss
    rail_collapse
    usb_guard
    button_cycle
    long_press
    stale_fault_ack
    request_on_result
    pi_boot_timeout
    pi_shutdown_timeout
    strobe_teardown
    camera_teardown
    supply_unreadable_latch
    supply_not_sampled_latch
    supply_unreadable_rail
    supply_stall_running
    supply_not_sampled_running
    supply_invalid_latch
    supply_invalid_running
    line_follows_pi
    line_bench_released
    tele_clean_shutdown
    tele_shutdown_timeout
    tele_power_cuts
    tele_boot_timeout_ack
    tele_pi_down_unrequested
    tele_glitch_not_counted
    tele_reset_cuts_pi
    reset_during_force_off
    reset_during_clean_off
    shutdown_unconfirmed_times_out
    uart_follows_pi
    uart_released_before_latch
    uart_bench_released
    maybe_present_power_up
    maybe_present_late_pi
)
    add_test(NAME power.${test} COMMAND power_fsm_test ${test})
endforeach()

foreach(test IN ITEMS
    crc_check_value
    encode_vectors
    encode_limits
    decode_round_trip
    every_bit_flip_rejected
    resync_after_junk
    corrupt_then_next
    gap_drops_partial
    reset_keeps_counters
    rx_settle
    sha_vectors
    sha_million_a_chunked
    sha_padding_boundaries
    cli_valid_line
    cli_ticket_once
    cli_two_clients
    cli_wrap_and_age
    cli_session
    cli_book_never_wraps
    cli_cancel
    cli_power_rule
    cli_answer_names_session
    cli_out_offsets
    cli_scan_ticket
    cli_abort_ahead
)
    add_test(NAME link.${test} COMMAND link_test ${test})
endforeach()

foreach(test IN ITEMS
    parse_image
    begin_checks
    data_sequence
    end_checks
    apply_needs_running
    install_waits_for_quiet
    install_order
    no_bootable_image_until_last_step
    install_verify_fails
    install_verify_fails_sector0
    install_interrupted
    arm_timeout
    arm_timeout_in_standby_repowers
    reboot_refused
    abort_anytime
    begin_refused_while_installing
    final_header_tbyb_fault
    final_header_faults
    final_header_partial_program
    final_program_interrupted
    cleanup_by_erase
    cleanup_fails
    two_faults_reported_honestly
    first_erase_fails
    reboot_refused_cleanup_fails
    rom_oracle_semantics
    boundary_block_cleanup_erases
    boundary_block_cleanup_fails
    linked_block_cleared
    install_then_buy
    trial_unhealthy_rolls_back
    trial_layout_or_buy_fails
    hang_rolls_back
    wrong_version_is_rollback
    usb_trial_no_note
    repower_only_from_standby
    noise_is_no_note
    torn_note_rejected
    repower_after_reset_in_delay
    repower_after_reset_in_delay_installed
    reset_before_settling_a_buy
    repower_around_acceptance
    repower_refused_is_retried
    repower_fault_ends_it
    abort_cancels_repower
    reset_during_shutdown_repowers
    reset_during_install_repowers
    note_commit_resets
    proto_shapes
    proto_cli_requests
    proto_info_fields
    proto_update_flow
    proto5_shot_report
)
    add_test(NAME fwu.${test} COMMAND fw_update_test ${test})
endforeach()

foreach(test IN ITEMS
    first_boot
    from_flash
    old_record_ignored
    warm_reset_keeps_unsaved
    power_on_uses_flash
    corrupt_mirror_rejected
    boot_reasons
    power_cut_at_reset
    saturates
    dirty_and_saved
    fault_recorded
    clear_keeps_boot
    names
    torn_release_counts_once
    torn_count_keeps_history
    release_pi
)
    add_test(NAME telemetry.${test} COMMAND telemetry_test ${test})
endforeach()

foreach(test IN ITEMS
    blank_flash_defaults
    save_and_reload
    slots_alternate
    default_then_save_sticks
    old_record_upgrade
    tele_waits_for_quiet_standby
    tele_saves_flash_record_not_ram
    tele_only_record
    verify_catches_lost_write
    tele_retry_and_give_up
    guard_blocks_writes
    overlap_refuses
    threshold_restored_at_boot
    threshold_default_zero
    threshold_out_of_range_ignored
    unblock_hint_names_the_command
    sensed_pi_blocks_writes
    wp4_shot_cfg_persistence_and_guard
)
    add_test(NAME cfg.${test} COMMAND config_store_test ${test})
endforeach()

foreach(test IN ITEMS
    schedule_table
    shed_keeps_spacing
    schedule_rejects_bad_speed
    validate_limits
    clamptest_bounds
    encode_words
    burst_duration
    policy_basic
    policy_exhaustive
    policy_pi_present
    pi_observe
    refusal_texts
    gate_settling
    live_gate_limit
    live_typed_steps
    live_policy_reasons
    live_policy_exhaustive
    live_pi_rule
    live_validate_span
    live_session_cap
)
    add_test(NAME strobe.${test} COMMAND strobe_plan_test ${test})
endforeach()

foreach(test IN ITEMS
    code_amps
    single_pulse
    plateau_excludes_edges
    nothing_detected
    lone_spikes_ignored
    small_current_detected
    burst_segmentation
    dips_merge
    extra_conduction
    short_run_kept
    stuck_baseline
    stuck_early_run
    stuck_on_at_end
    clamp_width_limit
    overcurrent_plateau
    overcurrent_peak
    stuck_outranks_overcurrent
    noisy
    no_data
    verdict_texts
    baseline_split
    ring_copy_avail
    baseline_by_index
    baseline_checked
    coverage
    snapshot_latency_cancel
    acquisition_stopped
    short_gap_pulse
    short_gap_stuck
    short_baseline
    replay_2026_10_12
    replay_2026_10_13_g21
    replay_2026_10_13_g24
    stuck_under_spike
    held_overcurrent
    shape_bounds
    clean_pulses_2026_10_15
    lone_sample_reported
    floor_is_absolute
    residual_between_pulses
    long_run_beyond_stored
    shape_first_in_burst
    shape_bound_at_design_current
    policy_two_of_three
    policy_low_current_dip
    budget_window
    budget_wrap
    budget_full_table
    budget_rejects_bad
    budget_bookings
    interval
    idle_timeout
    cal_next_steps
    cal_steps_cannot_overshoot
    cal_solve_interp
    cal_converges
    cal_ceiling
    session_cap_math
    session_cap_bounds_current
)
    add_test(NAME live.${test} COMMAND strobe_live_test ${test})
endforeach()

foreach(test IN ITEMS
    final_slice_key
    final_slice_fault
    fault_at_entry_is_not_abort
    same_code_relatched
    cleared_fault_is_not_abort
    no_overshoot
    watchdog_kicks
    strobe_hook_every_pass
    disarm_clears_mark
    abort_source_yield_only
    stoppable_ends_early
    abort_taken_mark
    stoppable_zero_still_polls
    console_crlf_is_one_enter
    loop_nonblocking_stats
    loop_blocking_yield_separated
    loop_reset_clears
)
    add_test(NAME service.${test} COMMAND service_test ${test})
endforeach()

foreach(test IN ITEMS
    uniform_matches_burst
    validator_limits
    slots_absolute_rounding_no_drift
    slots_skipped_keep_positions
    lut_all_134_present_bins
    pattern_modes_all_five
    stage0_and_stage1_encoding
    v125_f1_late_span_and_edge_cases
    v126_f4_one_pulse_span_limit
    first_delay_geometry
    v130_n2_non_lut_sentinel_and_custom_err
)
    add_test(NAME profile.${test} COMMAND strobe_profile_test ${test})
endforeach()

foreach(test IN ITEMS
    clean_pass_fast_trigger
    glitch_below_min_rejected
    chatter_merged_and_pin_high_blocks_close
    f5_missed_poll_glitch_separation
    v125_f2_interval_ambiguity_and_separation
    v126_f2_multiword_chronology_and_oracle
    refine_clean_gaussian_250k
    refine_decim2_slow_pass_125k
    refine_flags_and_errors
    f6_n4_wide_age_and_exact_fit
    v130_f6_decoy_and_n2_chatter_no_adc
    v131_f3_louder_later_bump_and_ambiguity
    v132_f2_per_excursion_association_and_paired_counterexample
    v133_f6_linear_scan_bound_and_valley_split
    v134_f1_unimodality_cutoffs_and_peak_orders
    v135_f1_high_shoulder_and_duration_sweep
    v136_f1_overlapping_dwell_leader_pair_and_staircase
    v137_f1_cutoff_boundary_perturbation_and_lo_cut_symmetry
    v138_f1_stepped_shelf_peak_noise_and_scale_controls
    v139_f1_crossing_ambiguity_and_read_count_contract
    v140_f2_unobserved_newest_edge_and_continuations
    v140_n1_scan_ops_exact_on_every_exit
    v141_f2_outward_rounding_and_f3_terminal_reentry
    v142_f1_translation_invariance_and_rational_enclosure
)
    add_test(NAME dshot.${test} COMMAND detect_shot_test ${test})
endforeach()
