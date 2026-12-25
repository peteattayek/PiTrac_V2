cmake_minimum_required(VERSION 3.13)
project(pitrac_host_tests C)

# Native host tests. NOT an RP2350 target: these compile real firmware sources
# (power_fsm.c, strobe_plan.c, strobe_live.c, service.c, telemetry.c,
# config_store.c, link_frame.c, link_proto.c, link_cli.c, sha256.c, fw_update.c,
# cam_plan.c, beam.c)
# against small mocks and never talk to the board. cam_pio_test also runs the
# real PIO programs (cam_handshake, strobe_gate, strobe_burst) in pio_sim.c.
include(CTest)

if(WIN32)
    add_test(NAME bench.evidence_guards COMMAND powershell.exe -NoProfile -NonInteractive
             -ExecutionPolicy Bypass -File ${CMAKE_CURRENT_LIST_DIR}/bench_evidence_test.ps1)
endif()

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
                 lut_test_shim.c ../src/strobe_plan.c ../src/strobe_live.c ../src/cam_plan.c)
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
    v157_f1_busy_strobe_off_dispatches_before_usb_echo
    w1_7_busy_link_status_retry_and_abort
    w1_16_rx_dma_overrun_detection
    f3_armed_and_settling_usb_backpressure_zero_stall
    v174_boot_session_and_disconnect_hook
)
    add_test(NAME pilink.${test} COMMAND pi_link_test ${test})
endforeach()
pitrac_host_test(fw_update_test fw_update_test.c ../src/fw_update.c ../src/sha256.c
                 ../src/link_proto.c ../src/link_frame.c)
pitrac_host_test(cam_plan_test cam_plan_test.c ../src/cam_plan.c)
pitrac_host_test(cal_math_test cal_math_test.c ../src/cal_math.c)
pitrac_host_test(panel_test panel_test.c ../src/panel.c)
target_include_directories(panel_test BEFORE PRIVATE sdk_standin)
add_test(NAME panel.ready_led_states_and_a7 COMMAND panel_test ready_led_states_and_a7)
add_test(NAME panel.post_trigger_ring_led_timeline COMMAND panel_test post_trigger_ring_led_timeline)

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
    foreach(prog IN ITEMS cam_handshake strobe_gate strobe_burst strobe_tail detect)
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
        wp5_hold_150ms_d3_span
        v149_f7_pio_irq1_sticky_emission
        v151_f3_strobe_tail_hw_cam_trigger_veto
        v152_f1_strobe_tail_zero_gap_clock_sweep
        v180_multiframe_2_3_12_segments
        v180_piv_frame_clearance
        v180_multiframe_timeout_and_midgap_failsafe
        v186_outdoor_shutter_pio_clearance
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
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c
                    "reset_guard_ok,reset_still_ok,cmd_reset,cmd_bootsel,pi_power_now,pi_rule_admits,cmd_off,cmd_forceoff,cmd_fault,parse_float,parse_float_in,gate_dac_volts,gate_pct,gate_tp3_volts,coverage_residual,print_coverage,print_live_meas,live_status,$s_live_exit_shown,live_exit_ack,print_live_ended,cal_report,sup_cal_handle_failure,cmd_strobe_cal"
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
            v185_fw3_warm_cal_open_load_and_active
            v185_fw3_cli_solve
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
            "#DUMP_POLL_EVERY,#CAPTURE_WDOG_MAX_MS,#CLI_MAX_LINE,#CLI_MAX_ARGS,$s_line,$s_len,$s_overflow,$s_from_pi,@capture_id_t,parse_u32,parse_u32_in,bad_arg,bad_rate,coverage_residual,print_coverage,cmd_adc_ringtest,cmd_adc,cmd_adc5v,capture_wait_poll,dump_poll_due,dump_stopped,dump_end,capture_take_id,capture_header_end,cmd_capture_trig,cmd_capture,cmd_strobe_wave,cmd_panel,beam_sweep_steps,allowed_while_shot_busy,shot_active_or_busy,allowed_on_usb_while_acquiring,allowed_on_pi_while_supervised,split_line,dispatch,handle_line,cli_prompt_redraw,cli_service")
        set(stop_cal_names
            "wrap_ticks_centered,delay_ns_from_ticks,cal_model_delay_ns,cal_demod_model,cal_model_phase_ticks,cal_model_covers,cal_scan_carrier")
        # Image 1.18 (V117-N2): the boot's carrier restore, with its config record.
        set(stop_cfg_names "$s_cfg,cfg_apply_beam")
        add_custom_command(
            OUTPUT ${pio_gen}/cli_stop_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/cli_stop_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/strobe_live.c strobe_live_coverage_ok
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c ${stop_cli_names}
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cal.c ${stop_cal_names}
                    ${CMAKE_CURRENT_LIST_DIR}/../src/config_store.c ${stop_cfg_names}
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/strobe_live.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c ${CMAKE_CURRENT_LIST_DIR}/../src/cal.c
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
            r3_ringtest_abort_and_cli_fairness
            carrier_put_back
            console_whole_capture
            console_stop_after_the_command
            strobe_wave_dump_stops
            beam_carrier_range
            beam_pin_never_stretched
            capture_says_its_id
            cfg_carrier_comes_back
            capture_refused_while_shot_armed
            v150_f4_cli_busy_defers_split_and_prompt_redraw
            w1_12_armed_blocks_wave_and_gen_race
            w1_14_beam_warmup_and_cal_1khz_descending
            f3_usb_console_armed_settling_backpressure_defer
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
        add_test(NAME lut.from_controller
                 COMMAND ${Python3_EXECUTABLE} -B -m unittest discover
                         -s ${CMAKE_CURRENT_LIST_DIR}/../tools/tests -p test_lut_from_controller.py)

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
            option_b_schmitt_dry_arm_drift_blocked_and_no_pio2
            v168_upgrade_a_dry_armed_hpf_track_and_hold_integrity
            v168_upgrade_c_dry_mic_diag_toggle_and_non_veto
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
                    "#CFG_DEF_CARRIER,#CFG_DEF_PHASE,#CFG_DEF_THRESH,#CFG_DEF_COALESCE,#CFG_DEF_ADC5V,#CFG_DEF_PATH,#CFG_DEF_SHOT,#CFG_DEF_PHASE_MDL,#CFG_DEF_ALL,$s_cfg_default_mask,bad_arg,parse_u32,parse_u32_in,parse_i32,parse_float,parse_float_in,gpio_writable,cmd_gpio,cmd_help,cmd_adc5vcal,cmd_cfg,cmd_threshold,gate_dac_volts,gate_pct,gate_tp3_volts,coverage_residual,print_coverage,print_live_meas,print_strobe_result,cmd_strobe_prof,print_shot,cam_status,run_test_shot,parse_mic_backup_pat,print_mic_mode_field,cmd_shot_mic,cmd_shot_probe,print_shot_param_one,print_shot_params,set_shot_param_cli,print_custom_profile,print_pat_gaps,cmd_shot_param,cmd_shot_pat,run_dry_multiframe,cmd_shot_test,cmd_shot,cmd_cam,phase_carrier_ready,beam_sweep_steps,cmd_beam,allowed_while_live,allowed_while_shot_busy"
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
            wp5_cli_shot_arm_dry_vs_live
            w1_4_gpio33_rail_safe_and_w1_7_busy_parser
            w1_2_w1_6_w1_12_w1_13_cli_guards_and_cfg_default
            f4_post_default_calibration_survives_cfg_save
            option_b_shot_cfg_thresholds_and_guards
            v168_cli_hpf_clip_mic_cfg_and_last
            v169_cli_disarm_reason_tmo_default_and_aperiodic_prof
            v170_cli_shot_cfg_tmo_range_error
            v172_cli_mic_backup_probe_and_live_allowlist
            v173_cli_params_patterns_custom_and_guards
            v173_optical_transit_window
            v173_inspector_uses_selected_train
            v173_custom_tail_admission
            v173_unrepresentable_numeric_tokens
            v174_rev07_custom_cli_and_mic_only_t1a
            v178_cli_stage_timing_and_shot_stat
            v180_cli_dry_frame_args
            v185_cli_mic_stalta_and_piv_pair2
            v185_cli_ready_pin_stays_low
            v186_cli_outdoor_shutter_params_and_guards
            v187_cli_fast_cfg_and_piv_2500
        )
            add_test(NAME cliopt.${test} COMMAND cli_optical_test ${test})
        endforeach()

        # V124-F1/F2/F3, V125-F3/N1/N2, V126-F3/N1/N2, V127-F1 (images 1.25-1.28):
        # test the VERBATIM ring_stop(), ring_start(), ring_slot_in_mask(), ring_hw_bad(),
        # adc_ring_poll_wrap(), adc_armed_snapshot(), adc_engine_set_mode(),
        # adc_read_avg(), adc_read_volts(), v5in_record(), and adc_5vin_read()
        # copied out of src/adc_engine.c, end to end with detect_shot.c and power_fsm.c.
        add_custom_command(
            OUTPUT ${pio_gen}/adc_snap_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/adc_snap_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/adc_engine.c
                    "#ADC_CLK_HZ,#V5IN_FRESH_SAMPLES,#V5IN_FRESH_TIMEOUT_US,#ADC_ARMED_CADENCE_MAX_DEFICIT_SAMPLES,#ADC_ARMED_CADENCE_MAX_PHASE_US,#ADC_ARMED_HISTORY_FLUSH_US,#ADC_CAD_HIST_LEN,#ADC_CAD_HIST_STEP_US,$s_armed_reprime_words,$s_ring_cad_cache_gen,$s_ring_cad_cache_head,$s_ring_cad_cache_count,$s_ring_cad_p_lo_max,$s_ring_cad_p_hi_min,mask_lowest_channel,mask_popcount,rate_of_div,adc_capture_rate_for,adc_fifo_drain_bounded,adc_quiesce,adc_quiesce_sync,adc_read_single_bounded,adc_engine_set_shot_owned,adc_engine_shot_owned,adc_engine_bench_capture_active,ring_stop,ring_start,adc_ring_running,ring_slot_in_mask,active_ring_write_index,active_ring_track_locked,active_ring_snapshot,active_ring_newest_of,active_ring_valid_ch,adc_ring_view,adc_ring_view_valid,ring_hw_bad,ring_cad_seed,ring_cad_recompute_extrema,ring_cad_read_window_locked,adc_ring_poll_wrap,adc_armed_snapshot,shot_stream_running,adc_idle_ch5_baseline,adc_armed_cursor_sync,adc_armed_read_ch5_ch7_since,adc_armed_read_ch5_since,adc_engine_start_mode_stopped,adc_engine_set_mode,adc_engine_mode,adc_read_avg_safe,adc_read_avg,adc_read_volts,$s_5vin_last_code,adc_5vin_latch_ok,adc_5vin_sustained_ok,adc_5vin_sustained_recover_ok,v5in_record,adc_5vin_read,adc_set_5vin_scale,adc_get_5vin_scale,adc_rail_latched,adc_capture_duration_ms,adc_capture_latched_admit,adc_capture,adc_capture_triggered"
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
            v157_n2_adc_capture_proves_ready_before_rephase
            v158_f2_triggered_baseline_bounded_ready
            v165_cadence_o1_cache_parity_and_eviction
            v165_r2_f1_latched_captures_bounded_and_anti_starve
            v165_r3_capture_deadlines_and_off_mode
            w1_2_usb_only_refusal_vs_adc5vcal_scale
            w1_15_capture_integrity_and_count0_wrap
            v177_fw1_trig_headroom_and_window_scan
            f2_usb_2851_and_alternating_boundary_veto
            option_b_ch5_cursor_read_integrity_and_overrun
            v174_ch5_null_mic_only_read_and_snapshot
            v179_dma_abort_zeroes_trans_count
        )
            add_test(NAME adcsnap.${test} COMMAND adc_snap_test ${test})
        endforeach()

        # V131-F8, V131-F3, V132-F2, V132-F6, V134-F1, V135-F1: Single integrated
        # supply & snapshot test linking REAL shot.c + verbatim adc_engine.c + REAL power_fsm.c!
        pitrac_host_test(shot_supply_test shot_supply_test.c ../src/shot.c
                         ../src/power_fsm.c ../src/telemetry.c ../src/detect_shot.c
                         ../src/strobe_profile.c lut_test_shim.c ../src/strobe_plan.c
                         ../src/strobe_live.c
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
            v169_item4_nonuniform_lut_slot_coeff_plan_interval
        )
            add_test(NAME shotsupply.${test} COMMAND shot_supply_test ${test})
        endforeach()

        # WP5 (Checkpoint 3, 1.47-1.51): Integrated live detected-shot test linking
        # REAL shot.c + REAL strobe.c + REAL camera.c + REAL unchanged power_fsm.c +
        # REAL service.c + REAL link_proto.c + pio_sim.c + VERBATIM adc_engine.c
        # (including production adc_burst_stop_cb, adc_ring_view/avg/history/depth,
        # adc_ring_freeze_copy, adc_engine_set_mode, adc_armed_snapshot, adc_5vin_read).
        add_custom_command(
            OUTPUT ${pio_gen}/adc_live_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/adc_live_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/adc_engine.c
                    "#ADC_CLK_HZ,#V5IN_FRESH_SAMPLES,#V5IN_FRESH_TIMEOUT_US,#ADC_PRE_STOP_RECOVERY_US,#ADC_ARMED_CADENCE_MAX_DEFICIT_SAMPLES,#ADC_ARMED_CADENCE_MAX_PHASE_US,#ADC_ARMED_HISTORY_FLUSH_US,#ADC_CAD_HIST_LEN,#ADC_CAD_HIST_STEP_US,$s_armed_reprime_words,$s_ring_cad_cache_gen,$s_ring_cad_cache_head,$s_ring_cad_cache_count,$s_ring_cad_p_lo_max,$s_ring_cad_p_hi_min,mask_lowest_channel,mask_popcount,rate_of_div,adc_capture_rate_for,adc_fifo_drain_bounded,adc_quiesce,adc_quiesce_sync,adc_read_single_bounded,adc_engine_set_shot_owned,adc_engine_shot_owned,adc_engine_bench_capture_active,ring_stop,ring_start,adc_ring_running,ring_slot_in_mask,active_ring_write_index,active_ring_track_locked,active_ring_snapshot,adc_ring_written,adc_retire_stop_alarm_locked,adc_burst_stop_cb,adc_ring_cancel_burst_stop,adc_ring_release_frozen_burst,adc_ring_supply_health,adc_ring_supply_healthy,adc_ring_dma_is_unsafe,adc_ring_on_idle_handoff,adc_ring_request_en_snap,adc_ring_en_snap_ready,adc_ring_arm_burst_stop,adc_ring_arm_pre_burst_stop,adc_ring_convert_stop_to_recovery,adc_ring_bind_burst_stop_gen,adc_ring_retarget_burst_stop,adc_ring_burst_stopped,adc_ring_burst_stop_armed_for,adc_ring_total_samples,active_ring_newest_of,ring_newest_of,active_ring_valid_ch,adc_ring_channel_rate_hz,adc_ring_depth,adc_ring_view,adc_ring_view_valid,adc_ring_avg,adc_ring_history,ring_hw_bad,ring_cad_seed,ring_cad_recompute_extrema,ring_cad_read_window_locked,adc_ring_poll_wrap,adc_armed_snapshot,shot_stream_running,adc_idle_ch5_baseline,adc_armed_cursor_sync,adc_armed_read_ch5_ch7_since,adc_armed_read_ch5_since,adc_engine_start_mode_stopped,adc_engine_set_mode,adc_engine_start_burst_nb,adc_engine_mode,adc_ring_freeze_copy,adc_ring_nb_stop_begin,adc_ring_nb_stop_pending,adc_engine_start_idle_if_stopped,adc_ring_convert_and_begin_nb_stop,adc_engine_ensure_idle_nb,adc_engine_service,adc_ring_nb_stop_poll,adc_ring_nb_copy,adc_read_avg_safe,adc_read_avg,adc_read_volts,$s_5vin_last_code,adc_5vin_latch_ok,adc_5vin_sustained_ok,adc_5vin_sustained_recover_ok,v5in_record,adc_restart_idle_handoff_ring,adc_5vin_read,adc_rail_latched"
                    ${CMAKE_CURRENT_LIST_DIR}/../src/adc_engine.c adc_5vin_reentry_poll
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/adc_engine.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            VERBATIM
            COMMENT "copy production ring, burst-stop callback, active-ring readers, snapshot, freeze-copy, mode-setter, and supply-monitor functions out of src/adc_engine.c (WP5 host test)")
        set_source_files_properties(${pio_gen}/adc_live_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        add_custom_command(
            OUTPUT ${pio_gen}/detect_sweep_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/detect_sweep_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/detect.c
                    "detect_threshold_sweep"
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/detect.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            VERBATIM
            COMMENT "copy production detect_threshold_sweep out of src/detect.c (WP5 host test)")
        set_source_files_properties(${pio_gen}/detect_sweep_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        add_custom_command(
            OUTPUT ${pio_gen}/cli_power_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/cli_power_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c
                    "parse_u32,parse_u32_in,cmd_shot_probe,pi_power_now,pi_rule_admits,cmd_adcmode,cmd_off,cmd_forceoff"
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../src/cli.c
                    ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
            VERBATIM
            COMMENT "copy production Pi power-stop handlers out of src/cli.c (WP5 host test)")
        set_source_files_properties(${pio_gen}/cli_power_extract.c PROPERTIES HEADER_FILE_ONLY TRUE)
        pitrac_host_test(shot_live_test shot_live_test.c pio_sim.c ../src/shot.c ../src/strobe.c
                         ../src/camera.c ../src/power_fsm.c ../src/service.c ../src/telemetry.c
                         ../src/detect_shot.c ../src/strobe_live.c ../src/strobe_profile.c
                         lut_test_shim.c ../src/strobe_plan.c ../src/cam_plan.c
                         ../src/link_proto.c ../src/link_frame.c ../src/link_cli.c
                         ${pio_headers} ${pio_gen}/adc_live_extract.c
                         ${pio_gen}/detect_sweep_extract.c ${pio_gen}/cli_power_extract.c)
        target_include_directories(shot_live_test BEFORE PRIVATE sdk_standin ${pio_gen})
        target_compile_definitions(shot_live_test PRIVATE PICO_NO_HARDWARE=1)
        foreach(test IN ITEMS
            wp5_live_short_burst_e2e
            wp5_live_long_bin4_and_putter_e2e
            wp5_live_early_cut_faults_on_145ms_burst
            wp5_live_boundary_straddling_pulse
            wp5_live_ring_wait_timeout_and_dma_stop_fail_power_fsm
            wp5_live_cam_timeout_proves_gate_closed
            wp5_live_guards_staircase_cap_pacing_pi_gpio27
            wp5_f8_settling_phase_and_unwind
            wp5_f2_f3_delayed_cam_full_30ms_and_hw_stop_vs_37ms_stall
            wp5_f4_inflight_supervision_and_pi_manual_wdog
            wp5_f5_pacing_and_budget_fire_anchored
            wp5_f6_late_ring_recovery_refused
            wp5_f7_missing_pulse0_slot_and_pre_edge_abort
            wp5_v148_f1_phase_a_gate_and_irq_required
            wp5_v148_f2_tail_late_and_cam_end_interlock
            wp5_v148_f3_pre_observation_37ms_stall_preserves_oc
            wp5_v148_f4_aborted_pacing_and_budget_conservatively_extended
            wp5_v148_f5_strict_post_set_witness
            wp5_v148_f6_nonblocking_shot_step_and_32ms_burst_cap
            wp5_v148_f7_monitored_baseline_settling
            wp5_v149_f1_short_capture_and_pre_cam_pause_refused
            wp5_v149_f2_atomic_retarget_preserves_concurrent_stop
            wp5_v149_f3_hw_idle_handoff_resumes_5vin_during_37ms_stall
            wp5_v149_f4_stuck_ready_and_busy_dma_never_hang
            wp5_v149_f5_cancel_mid_idle_to_burst_stop_restores_5vin
            wp5_v149_f6_realtime_cam_end_at_phase_b_and_tail_run_cut
            wp5_v150_f1_pre_enable_irq_bracket_veto
            wp5_v150_f2_pending_due_callback_and_retarget_alloc_fail
            wp5_v150_f3_production_cb_ready_fifo_dma_err_and_5vin
            wp5_v150_f4_ring_wait_hard_stop_32ms_and_cli_defer
            wp5_v150_f5_zero_dma_stop_safely_in_shot_step
            wp5_v150_f6_phase_b_post_push_end_veto_and_hw_irq_tail_cut
            wp5_v150_f7_safe_off_disables_sm0_before_pad_disconnect
            wp5_v150_f8_coherent_active_ring_readers_after_handoff
            wp5_v151_f1_not_ready_late_fifo_never_reports_fresh
            wp5_v151_f2_pre_burst_recovery_alarm_covers_nb_stop
            wp5_v151_f3_hw_tail_interlock_vetoes_with_deferred_isr
            wp5_v151_f4_unprimed_prefix_and_full_wrap_expiry
            wp5_v152_f1_zero_gap_tail_cycle_sweep
            wp5_v152_f2_slow_shot_pre_fire_dwell_5vin_fresh
            wp5_v152_f3_nb_stop_poll_isr_takeover_ownership
            wp5_v152_f4_stall_partial_progress_and_inflight_word
            wp5_v152_f5_post_shot_idle_restore_and_threshold_sweep
            wp5_v153_f1_idle_fcs_over_preserves_frozen_12a_oc
            wp5_v153_f2_quarantined_adc_blocks_phase_b_and_healthy_keeps_idle_ring
            wp5_v153_f3_cancel_preserves_absolute_32ms_ch1_deadline
            wp5_v153_f4_retired_pre_stop_alarm_never_hijacks_new_mode
            wp5_v153_f5_multi_word_inflight_dma_guard_rejects_w4_stale
            wp5_v153_f6_discarded_frozen_shot_restores_main_ring_and_sweep
            wp5_v153_n1_burst_freeze_flags_preserved_after_idle_restore
            wp5_v154_f1_halted_dma_bus_err_stalled_blocks_phase_b
            wp5_v154_f2_handoff_restart_not_ready_quarantines_preserves_12a_oc
            wp5_v154_f3_5vin_read_8_word_inflight_guard_rejects_4v909_stale
            wp5_v154_f4_auto_pi_loss_preserves_recovery_alarm_on_alloc_fail
            wp5_v154_f5_atomic_convert_and_stop_survives_boundary_irq
            wp5_v155_f1_stalled_converter_and_invalid_5vin_block_phase_b
            wp5_v155_f2_primary_ring_restore_not_ready_quarantines
            wp5_v155_f3_5vin_read_closing_bracket_rejects_sum_wrap_and_fcs_over
            wp5_v155_f4_disarm_at_release_unmask_never_recreates_frozen_held
            wp5_v156_f1_post_priming_stall_blocks_and_cuts_phase_b
            wp5_v156_f2_sync_arm_proves_ready_before_rephase_and_protects_pi
            wp5_v157_n1_long_unobserved_gap_stalled_writer_blocks_phase_b
            wp5_v158_f1_power_stops_park_strobe_before_usb_ack
            wp5_v158_f3_healthy_3015us_analysis_confirms_and_launches_tail
            wp5_v159_f1_bin4_and_putter_upper_bound_timing
            wp5_v159_n1_enter_tail_wait_in_window_needs_confirm
            wp5_v160_f2_supply_check_across_tail_launch_window
            wp5_v161_f2_standby_usb_only_and_unobserved_stall_rejected
            wp5_v165_armed_fast_5vin_no_1ms_stall_and_drop_fault
            wp5_v165_open_load_30pct_guard_manual_cal_and_detected
            wp5_v165_f1_standby_logging_overlap_uses_fresh_read
            wp5_v165_r2_f1_adcmode_burst_refused_while_latched
            wp5_v165_r3_f1_real_adc_latched_fault_and_powering_on
            w1_3_dark_gap_transient_vetoes_open_load_and_phase_b
            w1_5_manual_run_live_budget_extended_to_burst_end
            w1_6_and_w1_15_honest_readback_lost_and_partial_tail_marks
            f1_near_edge_40us_transient_vetoes_staircase_and_phase_b
            option_b_live_clipped_ball_and_drift_and_blocked
            option_b_f1_seq24_gain_invariance_sequencer
            option_b_identical_clipped_peaks_fallback
            v168_upgrade_a_live_hpf_track_hold_and_drift_fault
            v168_upgrade_b_clip_fallback_hybrid_estimate_live_and_proto5
            v168_upgrade_c_live_mic_scoring_and_proto5_invariance
            v169_item1_board5_decay_bounce_and_disarm_reasons
            v169_item2_cam_timeout_default_max_cam_and_post_launch_budget
            v169_item3_fast_shot_burst_overlap_before_analysis_and_slow_dwell
            v169_item4_watch_plan_sweep_2_to_100_mps
            v169_f1_skipped_slot_lut_default_4ms_dry_and_live
            v169_f1_prefire_supply_reentry_and_slow_short_timeout
            v169_r2_f1_short_mode_tight_restart_window_and_refusals
            v169_staged_burst_short_camera_windows
            v172_a_settling_4095_rail_flat_guard
            v172_b_mic_backup_live_and_optical_priority
            v172_grace_retired_optical_boundary
            v172_c_putter_3p55_live_e2e
            v172_d_shot_probe_and_idle_tap_to_wake
            v173_slow_putter_1p2mps_custom_backup_geometry_and_tap_live_e2e
            v173_saturated_window_clip_keeps_driver_fallback
            v173_f1_slow_putt_1p0mps_blocked_ceiling_envelope
            v174_rev06_e2e_aged_out_clipped_clean_and_unknown
            v174_rev07_e2e_custom_validation_restore_and_provenance
            v174_scope_b_supervised_oneshot_fault_injection
            v174_owner_boundaries_and_pre_ready_queue
            v174_scope_c_mic_only_beam_off_t1a_and_matrix
            v175_fw1_watch_28ms_500us_switch_latency_live_e2e
            v175_fw2_short_slow_chip_and_slow_putt_fallback
            v176_silicon_realistic_phase_b_pre_wait_and_tail_cut
            v176_tail_feed_deadline
            v176_tail_cancel_witness
            v177_fw2_mic_max_dev_lifecycle
            v178_task1_plan_interval_float_double_parity
            v178_task2_burst_overlap_2500_dwell_and_stage_timing
            v180_multiframe_piv_movie_live_and_wire_0x0b
            v180_tx_pairs_and_stall
            v180_dry_invalid_frames
            v180_piv_interval_and_launch
            v180_mic_backup_fixed
            v181_short_nonclipped_putt_and_15us_width
            v182_roi_piv_period_cli_interval_and_slow_putt
            v183_schmitt_cmp_piv_fallback_and_passive_stalta_wire
            v185_fw1_mic_only_stalta_putter_movie
            v185_fw1_mic_capture_beam_loss
            v185_fw2_piv_pair2_wire_and_interval
            v186_outdoor_lut_guard_probe_clamp_and_wire
            v186_outdoor_lut_putt_interval
            v186_outdoor_lut_width_crossover
            v186_outdoor_lut_out_of_range
            v186_outdoor_mic_backup_fixed
            v186_panel_bench_handshake
            v186_panel_putt_probe
            v187_fw4_fast_path_live_sat_stage_and_safety
            v187_fw4_normal_fallback_deferred_mic_and_lut_invalidation
            v187_fast_poll_deadband_and_glitches
            v187_fast_abort_preserves_clipping
            v187_fast_unbound_generation
            v187_fast_trigger_clock_and_speed_clamp
        )
            add_test(NAME shotlive.${test} COMMAND shot_live_test ${test})
        endforeach()

        # WP3 (image 1.30/1.31) + V134-N3: VERBATIM detect_arm(), detect_arm_shot(),
        # detect_shot_mode_active(), detect_shot_step(), detect_dropped(), and
        # detect_service() copied out of src/detect.c.
        add_custom_command(
            OUTPUT ${pio_gen}/detect_bridge_extract.c
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extract_functions.py
                    ${pio_gen}/detect_bridge_extract.c
                    ${CMAKE_CURRENT_LIST_DIR}/../src/detect.c
                    "#DETECT_SHOT_MAX_WORDS_PER_STEP,$s_pass_seq,detect_arm,detect_arm_shot,detect_shot_mode_active,detect_shot_step,detect_dropped,detect_wave_recent,detect_wave_for,detect_service,detect_hpf_set,detect_hpf_safe_off,sample_baseline,detect_hpf_test"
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
            w1_4_hpf_test_shutdown_leaves_gpio33_low
            w1_16_detect_wave_for_monotonic_seq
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
    multiframe_plan_limits_and_cycles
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
    forceoff_discards_pre_stop_button
    r3_f1_latched_fault_and_powering_on_supply_supervision
    w1_1_shutdown_down_debounced
    w1_11_late_pi_defers_shutdown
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
    w1_16_rom_boot_info_error_never_buys_or_settles
    v184_streaming_large_and_max_image
    v184_midstream_abort_and_bad_sha_keep_s0_erased
    v184_safety_gate_refusals
    v184_duplicate_chunk_retries_across_boundaries
    v184_gate_between_operations
    v184_monitor_during_sha
    v184_stream_cleanup_status
    v184_sector0_retry_only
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
    w1_2_and_w1_13_scale_coalesce_and_tele_crc
    v185_fw3_cal_hint_and_live_guard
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
    live_detected_policy
    v165_open_load_guard_policy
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
    wp5_watch_plan_and_boundary
    v149_n1_budget_25_day_expiry
    v159_f1_4096_code_equivalence_and_2of3_edges
    v161_f1_radix_median_and_descending_plateaus
    w1_3_schedule_matched_load_proof
    f1_near_edge_and_sample_boundary_match
    v185_fw3_cal_warm_ramp_steps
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
    v169_item4_aperiodic_positions_and_10us_defaults
    v171_rigid_pod_12deg_lut_invariants
    v172_c_low_speed_putter_lut_routing
    v173_aperiodic_gaps_force_uniform_and_putter_range
    v180_multiframe_sweep_1_to_80_mps
    v182_roi_piv_period_and_crossovers
    v185_fw1_multiframe_putter_and_deadzone
    v185_fw2_piv_pair2_dual_flash
    v186_indoor_regression_and_outdoor_multiframe
    v186_outdoor_hold0_cap
    v186_outdoor_phase_boundary
    v186_outdoor_minimal_period
    v187_piv_period_2500_crossover_cap_and_outdoor_driver
    v187_mf_lut_build_lookup_and_invalidation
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
    option_b_schmitt_fsm_core_and_adversarial
    option_b_clipped_fwhm_recovery_and_adversarial
    option_b_board5_real_seq24_and_seq28_regression
    v168_clip_frac_q8_and_zero_bounds
    v168_mic_onset_scoring_and_bit15_safety
    v170_adc_check_drift_policy
    v172_b_streaming_mic_tracker_and_rejection
    v174_rev06_streaming_sat_history_and_wrap
    v174_mic_railed_warmup_and_clipped_hit
    v177_fw2_mic_tracker_max_dev
    v178_float_refine_double_parity
    v182_slow_transit_pre_edge_baseline
    v182_post_blocked_quiet
    v182_quiet_ripple
    v182_compact_tail
    v182_retained_half_height
    v183_refine_reject_mask_and_peak_dev
    v183_mic_stalta_click_quiet_and_expiry
    v184_mic_stalta_near_rail_clipped
    v185_fw1_mic_stalta_live_trigger
    v185_fw1_stalta_quiet_boundary
)
    add_test(NAME dshot.${test} COMMAND detect_shot_test ${test})
endforeach()
