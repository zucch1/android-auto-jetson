cmake_minimum_required(VERSION 3.20)
project(android_auto_provenance LANGUAGES NONE)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Verify original provenance and stage immutable effective dependency sources.
find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter)
set(AA_GOOGLETEST_ARCHIVE "$ENV{AA_GOOGLETEST_ARCHIVE}" CACHE FILEPATH "Explicit pre-staged GoogleTest v1.15.2 archive")
if(NOT AA_GOOGLETEST_ARCHIVE)
    set(AA_GOOGLETEST_ARCHIVE "${CMAKE_SOURCE_DIR}/.local/dependencies/googletest-v1.15.2.tar.gz")
endif()
if(NOT AA_GOOGLETEST_ARCHIVE OR NOT EXISTS "${AA_GOOGLETEST_ARCHIVE}")
    message(FATAL_ERROR "AA_GOOGLETEST_ARCHIVE must name a pre-staged archive; configure never downloads")
endif()
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/deps/check_manifest.py"
            --lock "${CMAKE_SOURCE_DIR}/deps/manifest.lock" --archive "${AA_GOOGLETEST_ARCHIVE}"
    RESULT_VARIABLE manifest_result OUTPUT_VARIABLE manifest_output ERROR_VARIABLE manifest_error)
if(NOT manifest_result EQUAL 0)
    message(FATAL_ERROR "Dependency lock verification failed: ${manifest_output}${manifest_error}")
endif()
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/deps/stage.py"
            --root "${CMAKE_SOURCE_DIR}" --cache "${CMAKE_BINARY_DIR}/deps"
            --archive "${AA_GOOGLETEST_ARCHIVE}"
    RESULT_VARIABLE stage_result OUTPUT_VARIABLE AA_DEPENDENCY_STAGE
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_VARIABLE stage_error)
if(NOT stage_result EQUAL 0)
    message(FATAL_ERROR "Dependency staging failed: ${stage_error}")
endif()
# Execute the actual dependency block extracted from patched effective AASDK.
include(cmake/SysrootGate.cmake)
option(AA_USE_CCACHE "Use ccache as the C/C++ compiler launcher when available" ON)
if(AA_USE_CCACHE)
    find_program(AA_CCACHE_PROGRAM ccache)
    if(AA_CCACHE_PROGRAM)
        if(NOT CMAKE_C_COMPILER_LAUNCHER)
            set(CMAKE_C_COMPILER_LAUNCHER "${AA_CCACHE_PROGRAM}")
        endif()
        if(NOT CMAKE_CXX_COMPILER_LAUNCHER)
            set(CMAKE_CXX_COMPILER_LAUNCHER "${AA_CCACHE_PROGRAM}")
        endif()
        message(STATUS "Compiler cache enabled: ${AA_CCACHE_PROGRAM}")
    endif()
endif()
enable_language(C CXX)
option(AA_ENABLE_DEB_PACKAGE "Expose the Debian package staging component" OFF)
if(AA_ENABLE_DEB_PACKAGE)
    add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=."
                        "-ffile-prefix-map=${CMAKE_BINARY_DIR}=./build")
    # Header paths from a private dependency prefix (for example the Jetson's
    # ~/aa-build/prefix/usr) survive stripping in __FILE__-style strings such as
    # Boost.Asio source locations; map each prefix to the /usr it stands for.
    # Both the spelled and the resolved path are mapped, since __FILE__ keeps
    # the spelling used on the include path. "/" and "/usr" are never mapped.
    foreach(_aa_prefix IN LISTS CMAKE_PREFIX_PATH)
        get_filename_component(_aa_real "${_aa_prefix}" REALPATH)
        string(REGEX REPLACE "/+$" "" _aa_prefix "${_aa_prefix}")
        string(REGEX REPLACE "/+$" "" _aa_real "${_aa_real}")
        foreach(_aa_spelling IN ITEMS "${_aa_prefix}" "${_aa_real}")
            if(_aa_spelling STREQUAL "" OR _aa_spelling STREQUAL "/usr")
                continue()
            endif()
            add_compile_options("-ffile-prefix-map=${_aa_spelling}=/usr")
        endforeach()
    endforeach()
    unset(_aa_prefix)
    unset(_aa_real)
    unset(_aa_spelling)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
    # Normalize the source root in debug info only. -ffile-prefix-map would
    # also rewrite __FILE__, which test fixture loaders use to find their
    # files from the build directory, so it must not be used here.
    add_compile_options("-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=.")
endif()
set(FETCHCONTENT_SOURCE_DIR_GOOGLETEST "${AA_DEPENDENCY_STAGE}/googletest" CACHE PATH "Verified source" FORCE)
set(AASDK_TEST ON)
include("${AA_DEPENDENCY_STAGE}/googletest-declaration.cmake")
enable_testing()
include(cmake/Hardening.cmake)
add_test(NAME provenance_check
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/provenance/check.py"
            --root "${CMAKE_SOURCE_DIR}")
foreach(case baseline overlay content header extra generated license gpl inventory listing symlink missing credential sanitized-edit)
    add_test(NAME provenance_isolation_${case}
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/provenance/scenarios.py"
                "${CMAKE_SOURCE_DIR}" "${case}")
    set_tests_properties(provenance_isolation_${case} PROPERTIES
        ENVIRONMENT "PYTHON=${Python3_EXECUTABLE}" TIMEOUT 60)
endforeach()
include(cmake/HostSmoke.cmake)
include(cmake/TlsCredentials.cmake)
include(cmake/AasdkAbi.cmake)
include(cmake/TlsHandshake.cmake)
include(cmake/WirelessProbe.cmake)
include(cmake/UsbAoaProbe.cmake)
include(cmake/CapabilityGate.cmake)
include(cmake/CoreArchitecture.cmake)
include(cmake/ProtocolAdapter.cmake)
include(cmake/Channels.cmake)
include(cmake/Diagnostics.cmake)
include(cmake/Transport.cmake)
include(cmake/Session.cmake)
include(cmake/Replay.cmake)
include(cmake/VideoSocket.cmake)
include(cmake/InputSocket.cmake)
include(cmake/InputSensors.cmake)
include(cmake/Conformance.cmake)
include(cmake/DbusContract.cmake)
include(cmake/TrustStore.cmake)
include(cmake/SystemHelper.cmake)
include(cmake/UsbAoaTransport.cmake)
include(cmake/UsbPolicy.cmake)
if(TARGET aa_sysroot_hash_gate)
    # Build-time hash gate: aa_host_smoke (and staged gtest) cannot compile after a post-configure
    # sysroot tamper. Only present for jetson-aarch64 cross builds that configure a sysroot.
    add_dependencies(aa_host_smoke aa_sysroot_hash_gate)
    foreach(_aa_gtest_target gtest gtest_main gmock gmock_main)
        if(TARGET ${_aa_gtest_target})
            add_dependencies(${_aa_gtest_target} aa_sysroot_hash_gate)
        endif()
    endforeach()
    add_test(NAME cross_contamination
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/build/contamination.py"
                --binary "$<TARGET_FILE:aa_host_smoke>" --sysroot "${CMAKE_SYSROOT}"
                --build "${CMAKE_BINARY_DIR}" --source "${CMAKE_SOURCE_DIR}"
                --compiler "${CMAKE_CXX_COMPILER}" ${AA_SYSROOT_PROVENANCE_ARGS}
                --output "$<TARGET_FILE:aa_host_smoke>.inputs.json")
    target_link_options(aa_host_smoke PRIVATE "-Wl,-Map,$<TARGET_FILE:aa_host_smoke>.map")
    set_tests_properties(cross_contamination PROPERTIES TIMEOUT 60)
    add_test(NAME cross_runtime_regressions
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/build/runtime_provenance.py"
                "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}" "${CMAKE_SYSROOT}")
    set_tests_properties(cross_runtime_regressions PROPERTIES TIMEOUT 120)
    unset(_aa_gtest_target)
endif()
add_test(NAME deps_check COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/deps/check_manifest.py"
    --lock "${CMAKE_SOURCE_DIR}/deps/manifest.lock" --archive "${AA_GOOGLETEST_ARCHIVE}")
foreach(case valid missing-source source-sha malformed-sha lock-digest version missing-package archive patch manifest-digest target-digest target-packages target-status)
    add_test(NAME deps_manifest_${case} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/deps/scenarios.py" "${CMAKE_SOURCE_DIR}" "${case}" "${AA_GOOGLETEST_ARCHIVE}")
endforeach()
foreach(case reuse effective-tamper gtest-tamper extra missing-staging)
    add_test(NAME deps_stage_${case} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/deps/staging.py" "${CMAKE_SOURCE_DIR}" "${case}" "${AA_GOOGLETEST_ARCHIVE}")
endforeach()

# Pure-python sysroot/cache tooling regressions; the two contamination cases need a cross
# compiler and stay out of the host preset (cross_contamination covers that gate).
foreach(case validate-happy validate-tamper drift-none drift-package-version
        drift-package-identity drift-package-architecture drift-same-version-content
        cache-bind cache-reuse cache-drift-same-version cache-publish cache-publish-idempotent
        cache-publish-deterministic cache-publish-tamper cache-publish-drift
        cache-publish-verify-binding-mismatch cache-publish-verify-provenance-tamper
        cache-publish-verify-version-tamper cache-bind-current-field-mismatch
        cache-bind-rebound-prior-mismatch)
    add_test(NAME build_scenario_${case} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/build/scenarios.py" "${CMAKE_SOURCE_DIR}" "${case}")
    set_tests_properties(build_scenario_${case} PROPERTIES TIMEOUT 120)
endforeach()

# Bounded, host-only target-safety suites that retain temporary fixtures.
# Excluded suites are enumerated in tests/target_safety/assert_coverage.py with per-suite reasons;
# that coverage test fails if a suite is neither registered here nor explicitly excluded there.
set(AA_TARGET_SAFETY_SUITES
    acquire_blockers acquire_failures acquire_integrity acquire_manifest acquire_owner acquire_proc
    acquire_route acquire_transport capacity ceiling ceiling_budget ceiling_bundle
    ceiling_guard ceiling_main ceiling_production ceiling_stdin ceiling_window diag_frames
    diag_heartbeat diag_stream diag_writer envelope namespace sizing_admission
    sizing_bundle sizing_callback_timing sizing_collector sizing_completion_integrity sizing_failure_paths sizing_outcomes
    sizing_reading_validation sizing_resources sizing_rss_lifecycle sizing_selector_failures sizing_sqlite_absence sizing_sqlite_inotify
    sizing_sqlite_stdin sizing_sqlite_wire snapshot_changes snapshot_cli snapshot_diff_compare snapshot_diff_fixtures
    snapshot_diff_receipt snapshot_diff_validate snapshot_fixtures snapshot_gate_e2e snapshot_gate_fixtures snapshot_gate_review_fixes
    snapshot_git snapshot_inventory snapshot_limits snapshot_links snapshot_manifest snapshot_races
    window)
foreach(suite IN LISTS AA_TARGET_SAFETY_SUITES)
    add_test(NAME target_safety_${suite} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/target_safety/${suite}.py")
    # sizing_admission, sizing_bundle, and sizing_sqlite_stdin enforce the
    # production ancestor-watch ceiling (discovered + 7 in sizing_validation.py),
    # which deep checkout paths exceed; they keep the default shallow TMPDIR and
    # stay RUN_SERIAL in HostTestScheduling.cmake.
    # namespace checks real ancestor metadata during watch setup, so keep the
    # mutable build directory out of its ancestry as well.
    if(suite MATCHES "^(namespace|sizing_admission|sizing_bundle|sizing_sqlite_stdin)$")
        set_tests_properties(target_safety_${suite} PROPERTIES TIMEOUT 130)
    else()
        set(_aa_ts_tmp "${CMAKE_BINARY_DIR}/tmp/target_safety_${suite}")
        file(MAKE_DIRECTORY "${_aa_ts_tmp}")
        set_tests_properties(target_safety_${suite} PROPERTIES
            TIMEOUT 130
            ENVIRONMENT "TMPDIR=${_aa_ts_tmp}")
    endif()
endforeach()
unset(_aa_ts_tmp)
add_test(NAME target_safety_coverage COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tests/target_safety/assert_coverage.py" "${CMAKE_BINARY_DIR}")

include(cmake/HostTestLabels.cmake)
add_subdirectory(tools/aa-ipc-bench)
# Regression test for the CI classifier that defers ipc-bench-happy-600 on PRs
# whose build of the benchmark is identical to the PR base.
add_test(NAME ci_ipc_bench_gate COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tests/ci/ipc_bench_gate_test.py")
set_tests_properties(ci_ipc_bench_gate PROPERTIES TIMEOUT 60)
# H1: the ARM64 relay builds the untrusted PR tree only inside a sandbox and posts its status
# outside it. Skips (exit 77) with a reason where no sandbox backend works (e.g. no usable
# unprivileged user namespaces).
add_test(NAME ci_relay_sandbox COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tests/ci/relay_sandbox_test.py")
set_tests_properties(ci_relay_sandbox PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
# Review fixes: the PR head is exported as raw blobs (no .gitattributes filters / export-subst),
# and the trusted base-revision validators live in their own job that poisoned shell state cannot reach.
add_test(NAME ci_relay_export COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tests/ci/relay_export_test.py")
set_tests_properties(ci_relay_export PROPERTIES TIMEOUT 60)
add_test(NAME ci_workflow_trust COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tests/ci/ci_workflow_trust_test.py")
set_tests_properties(ci_workflow_trust PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
add_test(NAME ci_check_fast COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tests/ci/check_fast_test.py")
set_tests_properties(ci_check_fast PROPERTIES TIMEOUT 60)
add_test(NAME ci_apt_fallback COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tests/ci/apt_fallback_test.py")
set_tests_properties(ci_apt_fallback PROPERTIES TIMEOUT 30)

# Task 9 is mandatory: missing development inputs must not turn CI green by omission.
add_subdirectory(tools/aa-decode-probe)
# Task 23 consumer decode comes AFTER the decode-probe subproject:
# cmake/DecodeDependencies.cmake (loaded there) owns the sanctioned target
# GStreamer metadata binding that aareceiver-consumer consumes in cross builds.
include(cmake/ConsumerDecode.cmake)
# #85 PR 4a: GPU decode backend core (no GStreamer, NVIDIA, EGL or Qt input;
# built in host and cross builds).
include(cmake/GpuVideoBackend.cmake)
# Task 24 dummy display follows the consumer: its host chain requires
# TARGET aareceiver-consumer (see the integration contract in the module).
include(cmake/QuickVideoPrototype.cmake)
include(cmake/DummyDisplay.cmake)
# Task 25 audio pipeline loads cmake/DecodeDependencies.cmake itself (the
# sanctioned target GStreamer metadata binding) and is placed after the
# decode-probe subproject, per its integration contract.
include(cmake/AudioPipeline.cmake)
# Task 30 wired end-to-end projection integrator follows the audio pipeline:
# it composes transport/session/channels/video/audio/input/diagnostics into one
# wired path and its test wires the real aa_video channel and aareceiver-audio.
include(cmake/WiredE2e.cmake)
include(cmake/WirelessE2e.cmake)
include(cmake/WirelessReceiverApp.cmake)
include(cmake/WirelessRecovery.cmake)
# Task 31 wired reconnect/recovery matrix follows the integrator: it exercises
# link loss/replug, restarts, malformed input and unknown-phone attempts against
# aa_wired and asserts the task-19 recovery/retry telemetry.
include(cmake/WiredRecovery.cmake)
# Task 32 wired performance/soak measurement tooling (host-side fixtures).
include(cmake/WiredPerf.cmake)
# All targets created by the project-owned modules above live in this directory;
# staged GoogleTest/AASDK targets live in their own directories and are excluded.
include(cmake/ManagedQA.cmake)
aa_harden_project_targets()
if(NOT CMAKE_CROSSCOMPILING)
    foreach(suite coverage capture thermal_policy)
        add_test(NAME wired_perf_v2_${suite} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/perf/test_v2_${suite}.py")
        set_tests_properties(wired_perf_v2_${suite} PROPERTIES TIMEOUT 120)
    endforeach()
    foreach(shard RANGE 1 6)
        add_test(NAME wired_qualification_${shard} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/common/run_unittest_shard.py"
            --start-dir "${CMAKE_SOURCE_DIR}/tests/qualification"
            --pattern "test*.py"
            --shard "${shard}/6")
        set_tests_properties(wired_qualification_${shard} PROPERTIES TIMEOUT 180)
    endforeach()
    add_test(NAME unittest_shard_coverage COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/common/assert_shard_coverage.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(unittest_shard_coverage PROPERTIES TIMEOUT 30)
    if(NOT BUILD_TESTING)
        message(FATAL_ERROR "AA_DECODE_COVERAGE: native builds require BUILD_TESTING=ON")
    endif()
    add_test(NAME media_decode_probe_suite
        COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_SOURCE_DIR}/tests/media/test_decode_probe.py"
                "$<TARGET_FILE:aa-decode-probe>"
                "${CMAKE_SOURCE_DIR}/tests/fixtures/media/h264_720p30_baseline_90f.h264")
    set_tests_properties(media_decode_probe_suite PROPERTIES TIMEOUT 120)
endif()

include(cmake/TlsHardening.cmake)

get_property(_aa_hardened_executables GLOBAL PROPERTY AA_HARDENED_EXECUTABLES)
if(_aa_hardened_executables)
    list(REMOVE_DUPLICATES _aa_hardened_executables)
    add_test(NAME build_hardening COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tools/build/hardening.py" ${_aa_hardened_executables})
    set_tests_properties(build_hardening PROPERTIES TIMEOUT 120)
endif()
if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME integration_contract_check COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tools/contract/check_integration.py"
        --root "${CMAKE_SOURCE_DIR}")
    set_tests_properties(integration_contract_check PROPERTIES TIMEOUT 60)
    add_test(NAME integration_contract_negative COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/contract/test_integration_contract.py")
    set_tests_properties(integration_contract_negative PROPERTIES TIMEOUT 60)
    add_test(NAME build_hardening_checker COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/build/hardening.py")
    set_tests_properties(build_hardening_checker PROPERTIES TIMEOUT 120)
    add_test(NAME release_workflow_tests COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
        -s "${CMAKE_SOURCE_DIR}/tests/release" -v)
    set_tests_properties(release_workflow_tests PROPERTIES TIMEOUT 120)
    add_test(NAME readiness_checker_tests COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
        -s "${CMAKE_SOURCE_DIR}/tests/readiness" -v)
    set_tests_properties(readiness_checker_tests PROPERTIES TIMEOUT 120)
endif()

# Last, after every module has created its executables (TlsHardening is after
# aa_harden_project_targets()).
include(cmake/DebugInfoSplit.cmake)
aa_split_debug_info_project_targets()
if(NOT CMAKE_CROSSCOMPILING)
    set(_aa_expect_split 0)
    set(_aa_expect_inline_dwarf 0)
    if(CMAKE_BUILD_TYPE MATCHES "^(Debug|RelWithDebInfo)$")
        if(AA_ENABLE_ASAN OR NOT AA_SPLIT_DEBUG_INFO)
            # ASan and explicit -DAA_SPLIT_DEBUG_INFO=OFF opt-outs keep DWARF
            # inline. The fixture matrix still proves the module default is ON.
            set(_aa_expect_inline_dwarf 1)
        else()
            # Split requested (the default): require it, so a missing objcopy
            # fails loudly instead of silently leaving the binary unsplit.
            set(_aa_expect_split 1)
        endif()
    endif()
    add_test(NAME build_debug_info_split COMMAND "${Python3_EXECUTABLE}" -B -E
        "${CMAKE_SOURCE_DIR}/tests/build/debug_info_split.py"
        --cmake-module "${CMAKE_SOURCE_DIR}/cmake/DebugInfoSplit.cmake"
        --binary "$<TARGET_FILE:aa_host_smoke>"
        --expect-split "${_aa_expect_split}"
        --expect-inline-dwarf "${_aa_expect_inline_dwarf}"
        --objcopy "${CMAKE_OBJCOPY}"
        --cmake "${CMAKE_COMMAND}"
        --generator "${CMAKE_GENERATOR}")
    set_tests_properties(build_debug_info_split PROPERTIES TIMEOUT 120)
    unset(_aa_expect_split)
    unset(_aa_expect_inline_dwarf)
endif()
include(cmake/DebPackage.cmake)
include(cmake/SecurityHardening.cmake)
include(cmake/HostTestScheduling.cmake)
