# SPDX-License-Identifier: GPL-3.0-or-later
# Task-32 wired performance/soak tooling. Host-only fixture tests: schema
# validation, the nominal PASS fixture, the failing-budget fixture, strict
# duration parsing, the plan-mandated contracts, and the on-target collector
# driven against a deterministic fake receiver. The live 30m/2h measurement
# runs on the target under orchestrator control (phase B, see
# docs/qualification/wired-perf-runbook.md) and is NOT a ctest.
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(aa_receiver_timing_test tests/perf/receiver_timing_test.cpp)
    set_target_properties(aa_receiver_timing_test PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    get_target_property(receiver_libraries aa-wired-receiver LINK_LIBRARIES)
    target_link_libraries(aa_receiver_timing_test PRIVATE ${receiver_libraries} GTest::gtest_main)
    add_executable(aa_video_telemetry_probe tests/perf/video_telemetry_probe.cpp)
    set_target_properties(aa_video_telemetry_probe PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_link_libraries(aa_video_telemetry_probe PRIVATE aa_video aareceiver-consumer pthread)
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(aa_video_telemetry_probe PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    endif()
    add_test(NAME wired_perf_receiver_timing COMMAND aa_receiver_timing_test)
    add_test(NAME wired_perf_video_measurements COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_video_measurements.py" "$<TARGET_FILE:aa_video_telemetry_probe>")
    set_tests_properties(wired_perf_video_measurements PROPERTIES TIMEOUT 60)
    add_test(NAME wired_perf_startup_repair COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_startup_repair.py")
    set_tests_properties(wired_perf_startup_repair PROPERTIES TIMEOUT 180)
    add_test(NAME wired_perf_measurement_freeze COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_measurement_freeze.py")
    set_tests_properties(wired_perf_measurement_freeze PROPERTIES TIMEOUT 45)
    add_test(NAME wired_perf_av_sync COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_review_regressions.py" av_sync)
    add_test(NAME wired_perf_display_sources COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_review_regressions.py" display_sources)
    add_test(NAME wired_perf_stall_dropouts COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_review_regressions.py" stall_dropouts)
    add_test(NAME wired_perf_log_integrity_parser COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_review_regressions.py" log_integrity)
    add_test(NAME wired_perf_display_disconnect COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_continuity_regressions.py" disconnected)
    foreach(case frozen active_window collector_frozen display_exit_after_complete)
        add_test(NAME wired_perf_${case} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/perf/test_continuity_regressions.py" ${case})
    endforeach()
    add_test(NAME wired_perf_collector_gaps COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_collector_gaps.py")
    set_tests_properties(wired_perf_collector_gaps PROPERTIES TIMEOUT 120)
    # The qualification build guard: an unoptimized build may not start a stage.
    add_test(NAME wired_perf_build_guard COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/perf/test_build_guard.py")
    set_tests_properties(wired_perf_build_guard PROPERTIES TIMEOUT 120)
    # #137 soak: v3 signed A/V contract and v2 history, the shared moving-map
    # workload (alone and inside the collector), the in-repo soak chain and the
    # remote collector stop, the #154 host audio/maintenance preflight, the
    # informational #154 catch-up loss, the #266 cutoff poll, and the #85 PR 7
    # presentation pacing join (aa_video_pacing).
    foreach(suite v3_av_contract cutoff_poll catch_up_loss moving_map soak_chain host_preflight
                  video_pacing)
        add_test(NAME wired_perf_${suite} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/perf/test_${suite}.py")
        set_tests_properties(wired_perf_${suite} PROPERTIES TIMEOUT 180)
    endforeach()
    # Remote stop tests split into 3 entries; only production_budget runs the full
    # production stop budget (~100 s), while adb-stall regressions use shortened budgets.
    foreach(group launcher fallback production_budget)
        add_test(NAME wired_perf_remote_stop_${group} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/perf/test_remote_stop.py" "${group}")
        set_tests_properties(wired_perf_remote_stop_${group} PROPERTIES TIMEOUT 180)
    endforeach()
    # #137 moving-map drive smoke: split into 4 balanced class groups for parallel CTest.
    add_test(NAME wired_drive_smoke_analyzer COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_drive_smoke.AnalyzerTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wired_qa")
    add_test(NAME wired_drive_smoke_gates COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_drive_smoke.GateTests test_drive_smoke.LauncherGateTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wired_qa")
    add_test(NAME wired_drive_smoke_runner COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_drive_smoke.CollectorPhoneBindingTests test_drive_smoke.RunnerSignalTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wired_qa")
    add_test(NAME wired_drive_smoke_pacing COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_drive_smoke.SameContentTests test_drive_smoke.SendControlTests
        test_drive_smoke.VideoPacingTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wired_qa")
    set_tests_properties(
        wired_drive_smoke_analyzer wired_drive_smoke_gates
        wired_drive_smoke_runner wired_drive_smoke_pacing
        PROPERTIES TIMEOUT 180)
    # Wireless transport of the drive smoke and the soak chain (fakes only):
    # split into 4 balanced class groups for parallel CTest.
    add_test(NAME wireless_qa_transport_core COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_wireless_transport.TransportUnitTests
        test_wireless_transport.AnalyzerWirelessDropTests
        test_wireless_transport.GateTransportTests
        test_wireless_transport.WirelessRunnerTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wireless_qa")
    add_test(NAME wireless_qa_transport_collector COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_wireless_transport.CollectorTransportTests
        test_wireless_transport.CollectorWirelessRunTests
        test_wireless_transport.ReporterTransportTests
        test_wireless_transport.LauncherTransportTests
        test_wireless_transport.SoakChainTransportTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wireless_qa")
    add_test(NAME wireless_qa_transport_startup COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_wireless_transport.Issue171StartupBudgetAndApTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wireless_qa")
    add_test(NAME wireless_qa_transport_regressions COMMAND "${Python3_EXECUTABLE}" -B
        -m unittest -v test_wireless_transport.ReviewPR254RegressionTests
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/tests/wireless_qa")
    set_tests_properties(
        wireless_qa_transport_core wireless_qa_transport_collector
        wireless_qa_transport_startup wireless_qa_transport_regressions
        PROPERTIES TIMEOUT 180)
    foreach(case schema nominal budget_fail duration contract collector media_timing readiness
                 log_integrity)
        add_test(NAME wired_perf_${case} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/perf/test_wired_perf.py" ${case})
        set_tests_properties(wired_perf_${case} PROPERTIES TIMEOUT 180)
    endforeach()
endif()
