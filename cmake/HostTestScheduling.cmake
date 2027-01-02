# SPDX-License-Identifier: GPL-3.0-or-later
# Applied after native test registration. Keep resource ownership visible here;
# private dbus-run-session buses, mkdtemp sockets and port-0 listeners need no lock.
# Composed wireless/recovery registrations retain aa_wireless_composed for the
# host-interface listener on TCP 5277 (WirelessMatrix/E2e/Recovery.cmake).
if(CMAKE_CROSSCOMPILING)
    return()
endif()
# Real elapsed-time bounds, unlike deterministic timestamps in protocol fixtures.
set(idle_host_tests
    input_sensors_memory
    video_socket_bench video_socket_backpressure video_socket_stream video_socket_ownership
    audio_pipeline_route audio_pipeline_decode audio_pipeline_sink
    wired_receiver wired_receiver_stall wired_receiver_real_clock wired_deadline wired_recovery wired_e2e_idr_io
    tls_hardening wireless_e2e_attested wireless_e2e_composed_tls
    wireless_e2e_eligibility wireless_e2e_control_io wireless_e2e_tcp
    system_helper_nm_retry system_helper_nm_startup_private_bus system_helper_bootstrap
    usb_aoa_endpoint session_state_deadline media_decode_probe_suite
    # Sub-2 s wall-clock bounds found in review of 1079736.
    dbus_contract_boundary system_helper_unit dummy_display_contract_render
    dummy_display_startup_readiness wireless_e2e_production wireless_e2e_composed_coordinator
    target_safety_acquire_blockers target_safety_acquire_integrity
    target_safety_ceiling_budget target_safety_ceiling_guard target_safety_ceiling_stdin target_safety_ceiling_window
    target_safety_diag_frames target_safety_diag_heartbeat target_safety_diag_writer
    target_safety_namespace
    target_safety_sizing_collector target_safety_sizing_rss_lifecycle
    target_safety_sizing_admission target_safety_sizing_bundle target_safety_sizing_sqlite_stdin
    # Wired perf suites that assert real-clock wall-time bounds on subprocess stops/timeouts/readiness.
    # Pure schema, contract, build-guard, and mocked-clock wired_perf_* suites run in parallel.
    wired_perf_receiver_timing wired_perf_measurement_freeze wired_perf_soak_chain
    wired_perf_moving_map wired_perf_host_preflight
    wired_perf_remote_stop_launcher wired_perf_remote_stop_fallback wired_perf_remote_stop_production_budget)
get_property(host_tests DIRECTORY PROPERTY TESTS)
# Host-setup preflights (#242): each fixture names an unmet need instead of letting
# its consumers fail obscurely, and CTest adds it even when -R/-L/-I filter it out.
# Consumers are the suites measured to fail under that bad setup on 2026-12-11
# (host-release and host-dev); pure validators such
# as wireless_recovery_qa_gates are deliberately absent. Add a suite here when it
# starts the helper, keeps fixture state under the build dir, or binds under TMPDIR.
#   build: group-writable/foreign/symlinked ancestors and the build-dir socket budget
#   tmpdir: the TMPDIR socket budget
#   xdg-runtime: XDG_RUNTIME_DIR must be a private 0700 directory
set(aa_preflight_build_consumers
    "^system_helper_(bluez_lifecycle_unregister|bluez_runtime|bond_restart|composed_runtime|enrolment_retirement|managed_bluetooth_runtime)$"
    "^system_helper_(lifecycle_[A-Za-z]+|nm_ap_private_bus|nm_startup_private_bus|private_bus|security|several_bonds|stop_managed|stop_standalone)$"
    "^system_helper_retirement_budget_(703|durable|stderr_[a-z]+)$"
    "^wireless_e2e_composed_[a-z_]+$" "^wireless_recovery_(ApOnly|R[0-9]+|ReconnectRetires)$")
set(aa_preflight_tmpdir_consumers
    "^dummy_display_exec_"
    "^system_helper_(composed_runtime|enrolment_retirement|stop_standalone)$" "^system_helper_retirement_budget_(703|durable|stderr_[a-z]+)$")
set(aa_preflight_xdg-runtime_consumers
    "^audio_pipeline_(mic|route|sink)$" "^dummy_display_exec_(replay|worker_replay)$")
foreach(check IN ITEMS build tmpdir xdg-runtime)
    set(arguments "${check}")
    if(check STREQUAL "build")
        list(APPEND arguments "${CMAKE_BINARY_DIR}")
    endif()
    add_test(NAME helper_env_preflight_${check} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/helper/env_preflight.py" ${arguments})
    set_tests_properties(helper_env_preflight_${check} PROPERTIES FIXTURES_SETUP aa_env_${check} TIMEOUT 10)
endforeach()
add_test(NAME helper_env_preflight_unit COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/helper/env_preflight_test.py")
set_tests_properties(helper_env_preflight_unit PROPERTIES TIMEOUT 30)
foreach(test IN LISTS host_tests)
    foreach(check IN ITEMS build tmpdir xdg-runtime)
        foreach(pattern IN LISTS aa_preflight_${check}_consumers)
            if(test MATCHES "${pattern}")
                set_property(TEST "${test}" APPEND PROPERTY FIXTURES_REQUIRED aa_env_${check})
                break()
            endif()
        endforeach()
    endforeach()
    # Tag system_helper and wireless_e2e suites so `ctest -L` replaces duplicate aliases.
    if(test MATCHES "^system_helper_")
        set_property(TEST "${test}" APPEND PROPERTY LABELS system_helper)
    endif()
    if(test MATCHES "^wireless_e2e_")
        set_property(TEST "${test}" APPEND PROPERTY LABELS wireless_e2e)
    endif()
    # These tests contend for the per-UID managed screen socket even on private buses.
    if(test MATCHES "^(wireless_receiver_cli_production|managed_qa_start_ManagedRun|managed_qa_runner_RealPrograms|managed_qa_wired_audio_.*)$")
        set_property(TEST "${test}" APPEND PROPERTY RESOURCE_LOCK aa_managed_screen)
    endif()
    # These routes share the default user-session PipeWire/Pulse runtime.
    if(test MATCHES "^audio_pipeline_")
        set_property(TEST "${test}" APPEND PROPERTY RESOURCE_LOCK aa_session_audio)
    endif()
    # Wall-clock latency/throughput gates and memcheck require an idle test host,
    # not just exclusion against other gates. Pure fake-clock/schema tests remain parallel.
    # Helper suites with 1-1.15 s response bounds or a 59-62 s expiry window. The enrolment
    # retirement suite drives the same ComposedSurface (NM double, mock BlueZ, ~1 s bounds).
    # aa_wireless_composed only excludes other holders of that lock; these need
    # an idle host, so they also run alone.
    # BusClient::confirmed()'s 1000 ms budget also bounds the NM AP private-bus, lifecycle,
    # composed, and helper matrix suites; the security suite asserts the 500 ms / 1 s helper
    # deadlines under slow, failing BlueZ removals (#118); the two-bus acceptance suite drives
    # confirmed() through real dbus-daemons and measures receiver-loss cleanup under a 4 s flood;
    # and wireless_recovery_* (excluding the pure-Python QA gate tests) assert 500-1000 ms
    # wall-clock bounds and R08's [9000,9500)/[10000,11000) windows (#177). Even with #176's
    # split DWARF reducing per-call helper hashing, these suites keep real wall-clock budgets
    # and already serialize against each other via aa_wireless_composed, so RUN_SERIAL protects
    # them from unrelated parallel CPU load at minimal runtime cost.
    # The 14 shared helper/retirement suites live once in SystemHelper.cmake with
    # LABELS "system_helper;wireless_e2e" (no duplicate wireless_e2e_helper_* aliases).
    if(test MATCHES "^(system_helper_retirement_budget_|system_helper_bluez_lifecycle_|system_helper_lifecycle_|system_helper_stop_)" OR
       test MATCHES "^wireless_e2e_composed_" OR
       (test MATCHES "^wireless_recovery_" AND NOT test MATCHES "_qa_gates(_[0-9]+)?$") OR
       test MATCHES "^(system_helper_bluez_runtime|system_helper_composed_runtime|system_helper_enrolment_retirement|system_helper_managed_bluetooth_runtime)$" OR
       test MATCHES "^(system_helper_nm_ap_private_bus|system_helper_security|system_helper_private_bus)$")
        set_tests_properties("${test}" PROPERTIES RUN_SERIAL TRUE)
    endif()
    # host-asan intentionally keeps DWARF inline (not split) so ASan stack traces stay
    # symbolized even without llvm-symbolizer (#177). Serialize the remaining helper-hashing
    # suites under ASan so parallel load cannot push unsplit ASan executable SHA-256 hashing
    # past the 500 ms helper identity deadline.
    if(AA_ENABLE_ASAN AND
       test MATCHES "^(system_helper_delivery_policy|system_helper_bond_restart|system_helper_several_bonds|system_helper_named_fallback|wireless_receiver_helper_startup)$")
        set_tests_properties("${test}" PROPERTIES RUN_SERIAL TRUE)
    endif()
    # The live audio bench plays in real time and judges to the millisecond. Its judge's
    # own tests (audio_bench_judge, audio_bench_capture) use one core and no clock.
    if(test MATCHES "^audio_bench_(socket|pipewire|rejects_[a-z]+)$")
        set_tests_properties("${test}" PROPERTIES RUN_SERIAL TRUE)
    endif()
    # target_safety_* suites each receive an isolated per-test TMPDIR under the build dir
    # so they run in parallel; suites with real elapsed-time bounds or a shared,
    # shallow TMPDIR remain in idle_host_tests above.
    if(test IN_LIST idle_host_tests)
        set_tests_properties("${test}" PROPERTIES RUN_SERIAL TRUE)
    endif()
endforeach()

aa_label_host_tests()
