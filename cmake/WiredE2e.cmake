# SPDX-License-Identifier: GPL-3.0-or-later
# Task 30 wired end-to-end projection integrator: the composition layer that
# wires the qualified modules (USB/AOA transport -> session Lifecycle ->
# frame codec -> channel negotiator -> video producer / audio router / input
# service) into one wired projection path, with task-19 diagnostics along it.
# Tests register as wired_e2e_* for `ctest -R wired_e2e`.
#
# The library compiles in every configuration (project headers only, no external
# include - no *_adapter/ zone needed); only the test executable and its
# registrations are host-side.
#
# Integration contract: include AFTER cmake/CoreArchitecture.cmake (aa_core),
# cmake/ProtocolAdapter.cmake (aa_protocol_adapter), cmake/Channels.cmake,
# cmake/Diagnostics.cmake, cmake/Transport.cmake, cmake/Session.cmake,
# cmake/Replay.cmake, cmake/VideoSocket.cmake (aa_video),
# cmake/InputSocket.cmake (aa_input), cmake/InputSensors.cmake
# (aa_input_service) and cmake/AudioPipeline.cmake (aareceiver-audio, native).

if(NOT TARGET aa_core)
    message(FATAL_ERROR
        "AA_WIRED_E2E_REQUIRES_AA_CORE: include cmake/CoreArchitecture.cmake before cmake/WiredE2e.cmake")
endif()
if(NOT TARGET aa_input_service)
    message(FATAL_ERROR
        "AA_WIRED_E2E_REQUIRES_AA_INPUT_SERVICE: include cmake/InputSensors.cmake before cmake/WiredE2e.cmake")
endif()

set(AA_WIRED_SOURCES
    src/app/WiredEnrolment.cpp
    src/app/WiredPhoneControl.cpp
    src/app/WiredSession.cpp
    src/app/WiredLink.cpp)
set(AA_WIRED_TEST_SOURCES
    tests/trust/syscall_faults.cpp
    tests/wired_e2e/wired_e2e_happy_test.cpp
    tests/wired_e2e/wired_e2e_revoke_test.cpp
    tests/wired_e2e/wired_e2e_failures_test.cpp
    tests/wired_e2e/receiver_test.cpp
    tests/wired_e2e/av_credit_ledger_test.cpp
    tests/wired_e2e/screen_gate_test.cpp
    tests/wired_e2e/video_outlet_test.cpp
    tests/wired_e2e/av_sink_test.cpp
    tests/wired_e2e/microphone_test.cpp
    tests/wired_e2e/idr_io_test.cpp
    tests/wired_e2e/wired_deadline_test.cpp
    tests/wired_e2e/wired_e2e_trust_link_test.cpp
    tests/wired_e2e/wired_e2e_input_wire_test.cpp
    tests/wired_e2e/wired_e2e_auth_test.cpp
    tests/wired_e2e/wired_e2e_control_test.cpp
    tests/wired_e2e/wired_e2e_recovery_test.cpp
    tests/wired_e2e/wired_enrolment_test.cpp
    tests/wired_e2e/managed_wired_approval_test.cpp
    tests/wired_e2e/wired_enrol_flow_test.cpp)
foreach(source IN LISTS AA_WIRED_SOURCES AA_WIRED_TEST_SOURCES)
    if(NOT EXISTS "${CMAKE_SOURCE_DIR}/${source}")
        message(FATAL_ERROR "AA_WIRED_SOURCE_MISSING: ${source} (wired e2e source inventory)")
    endif()
endforeach()

add_library(aa_wired STATIC ${AA_WIRED_SOURCES})
set_target_properties(aa_wired PROPERTIES
    CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
    POSITION_INDEPENDENT_CODE ON)
target_include_directories(aa_wired PUBLIC "${CMAKE_SOURCE_DIR}/include")
# The AASDK-backed protocol codec (protocol::encode/decode) is native-only; the
# archive compiles without it in cross configurations (nothing links aa_wired
# into a cross executable).
set(AA_WIRED_LINK
    aa_core aa_session aa_channels aa_transport aa_transport_usb aa_trust aa_diagnostics
    aa_input aa_input_service)
if(TARGET aa_protocol_adapter)
    list(APPEND AA_WIRED_LINK aa_protocol_adapter)
endif()
target_link_libraries(aa_wired PUBLIC ${AA_WIRED_LINK})

if(TARGET aa_sysroot_hash_gate)
    # Root hash-gate convention: this library cannot compile after a
    # post-configure sysroot tamper (present for jetson-aarch64 cross builds).
    add_dependencies(aa_wired aa_sysroot_hash_gate)
endif()

set(AA_WIRED_WARN_TARGETS aa_wired)
if(NOT CMAKE_CROSSCOMPILING)
    # The real task-25 audio router is a mandatory host component (the audio
    # pipeline is required natively); the wired test wires it, never a stub.
    if(NOT TARGET aareceiver-audio)
        message(FATAL_ERROR
            "AA_WIRED_E2E_REQUIRES_AUDIO_ROUTER: include cmake/AudioPipeline.cmake before cmake/WiredE2e.cmake")
    endif()
    include("${CMAKE_CURRENT_LIST_DIR}/AudioWorker.cmake")
    add_executable(aa-scripted-phone tests/wired_e2e/scripted_phone.cpp)
    target_compile_features(aa-scripted-phone PRIVATE cxx_std_20)
    target_link_libraries(aa-scripted-phone PRIVATE aa_audio_worker aa_wired aa_protocol_adapter aap_protobuf
        aasdk aa_video aa_input aa_ipc_control aa_ipc_dbus aareceiver-audio pthread)
    target_include_directories(aa-scripted-phone PRIVATE "${CMAKE_BINARY_DIR}/aasdk/protobuf")
    list(APPEND AA_WIRED_WARN_TARGETS aa-scripted-phone)
    add_test(NAME scripted_phone COMMAND
        "${CMAKE_SOURCE_DIR}/tests/wired_e2e/scripted_phone.sh"
        "${Python3_EXECUTABLE}" "$<TARGET_FILE:aa-scripted-phone>"
        "${CMAKE_SOURCE_DIR}/tests/fixtures/media/h264_720p30_baseline_90f.h264")
    set_tests_properties(scripted_phone PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
    foreach(part reset life frames screen grantor)
        add_test(NAME scripted_audio_${part} COMMAND dbus-run-session --
            "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/wired_e2e/scripted_audio.py"
            "$<TARGET_FILE:aa-scripted-phone>"
            "${CMAKE_SOURCE_DIR}/tests/fixtures/media/h264_720p30_baseline_90f.h264"
            "$<TARGET_FILE:aa-test-grantor>" "$<TARGET_FILE:aa-audio-consumer>" ${part})
        set_tests_properties(scripted_audio_${part} PROPERTIES TIMEOUT 90)
    endforeach()

    add_executable(aa_wired_e2e_test ${AA_WIRED_TEST_SOURCES})
    add_test(NAME screen_gate COMMAND aa_wired_e2e_test --gtest_filter=ScreenGate.*:ScreenGateWired.*:BothTransports/ScreenGateReplay.*)
    add_test(NAME wired_e2e_av_credit_ledger COMMAND aa_wired_e2e_test --gtest_filter=AvCreditLedger.*)
    add_test(NAME managed_wired_approval COMMAND aa_wired_e2e_test --gtest_filter=ManagedWiredApproval.*)
    set_target_properties(aa_wired_e2e_test PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_link_libraries(aa_wired_e2e_test PRIVATE
        aa_audio_worker aa_wired aa_protocol_adapter aap_protobuf aasdk
        aa_video aa_input aa_input_service aa_ipc_control aa_ipc_dbus aa_transport_tls
        aareceiver-audio aareceiver-consumer pthread GTest::gtest_main)
    target_include_directories(aa_wired_e2e_test PRIVATE
        "${CMAKE_BINARY_DIR}/aasdk/protobuf"
        "${AA_DEPENDENCY_STAGE}/aasdk/include")
    target_include_directories(aa_wired_e2e_test SYSTEM PRIVATE ${Protobuf_INCLUDE_DIRS})
    if(TARGET PkgConfig::AA_AUDIO_GST)
        target_link_libraries(aa_wired_e2e_test PRIVATE PkgConfig::AA_AUDIO_GST)
    endif()
    add_dependencies(aa_wired_e2e_test aa_fake_libusb)
    target_compile_definitions(aa_wired_e2e_test PRIVATE
        AA_WIRED_HAS_AUDIO_ROUTER=1 AA_FAKE_LIBUSB_PATH="$<TARGET_FILE:aa_fake_libusb>")
    target_link_options(aa_wired_e2e_test PRIVATE
        "-Wl,--wrap=_ZN2aa9transport11usb_adapter24make_libusb_link_factoryEv"
        "-Wl,--wrap=fsync" "-Wl,--wrap=renameat" "-Wl,--wrap=dlopen"
        "-Wl,--wrap=_ZN2aa3app15open_wired_linkERKNS_9transport17UsbDeviceSelectorERKNS1_16AoaAccessoryInfoERKNS_5trust10TrustStoreERKNS_4core8DeadlineEPNS8_13WiredIdentityEPNS1_11AoaRecoveryE"
        "-Wl,--wrap=_ZN2aa9transport28make_client_handshake_cipherERKSt8functionIFbvEE"
        "-Wl,--wrap=_ZN2aa5audio6detail17open_default_sinkERKNS1_15SinkOpenRequestE")
    list(APPEND AA_WIRED_WARN_TARGETS aa_wired_e2e_test)
endif()

foreach(target IN LISTS AA_WIRED_WARN_TARGETS)
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    endif()
endforeach()

if(AA_ENABLE_ASAN)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        message(FATAL_ERROR "AA_WIRED_E2E_ASAN_UNSUPPORTED: requires GNU or Clang")
    endif()
    foreach(_aa_wired_asan_target IN LISTS AA_WIRED_WARN_TARGETS)
        target_compile_options(${_aa_wired_asan_target} PRIVATE
            -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(${_aa_wired_asan_target} PRIVATE -fsanitize=address)
    endforeach()
    unset(_aa_wired_asan_target)
endif()

if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME wired_e2e_happy COMMAND aa_wired_e2e_test --gtest_filter=WiredE2eHappy.*)
    add_test(NAME wired_e2e_revoke COMMAND aa_wired_e2e_test --gtest_filter=WiredE2eRevoke.*)
    add_test(NAME wired_e2e_failures COMMAND aa_wired_e2e_test --gtest_filter=WiredE2eFailures.*)
    add_test(NAME wired_e2e_trust_link COMMAND aa_wired_e2e_test --gtest_filter=WiredE2eTrustLink.*)
    add_test(NAME wired_e2e_input_wire COMMAND aa_wired_e2e_test --gtest_filter=WiredE2eInputWire.*)
    add_test(NAME wired_e2e_auth COMMAND aa_wired_e2e_test --gtest_filter=WiredE2eAuth.*)
    add_test(NAME wired_e2e_av_sink COMMAND aa_wired_e2e_test --gtest_filter=WiredAvSink.*:WiredAvRegistration.*:WiredTouch.*)
    set_tests_properties(wired_e2e_av_sink PROPERTIES TIMEOUT 120)
    add_test(NAME wired_e2e_control COMMAND aa_wired_e2e_test --gtest_filter=WiredControl.*)
    add_test(NAME wired_e2e_microphone COMMAND aa_wired_e2e_test --gtest_filter=WiredMicrophone.*)
    set_tests_properties(wired_e2e_control PROPERTIES TIMEOUT 120)
    add_test(NAME wired_recovery COMMAND aa_wired_e2e_test --gtest_filter=WiredRecovery.*)
    # Deterministic unit tests in WiredReceiver that do not need D-Bus or RUN_SERIAL.
    # Explicit positive names only (no wildcards) so real-clock / stalled-sink wait cases
    # (StdoutLogLosslessSubmitIsBoundedOnceRunningStopsWithAStuckSink,
    # StdoutLogFinishIsBoundedWhenTheSinkNeverReturns,
    # StdoutLogMediaTelemetryNeverBlocksOnAStalledSink,
    # VideoOutletPerAccessUnitObserverNeverBlocksOnAFullStalledStdoutQueue,
    # StdoutLogShutdownWaitStillDeliversOnAHealthySink,
    # StdoutLogShutdownDropFailsFinishAfterSinkRecoversAndDrains,
    # StdoutLogFinishAbandonsStalledSinkWithParkedRecords) and any newly added tests
    # stay in serial wired_receiver by default.
    set(_aa_wired_receiver_unit_cases
        WiredReceiver.StdoutLogByteCapacityIncludesBlockedFront
        WiredReceiver.StdoutLogEntryCapacityIncludesBlockedFront
        WiredReceiver.StdoutLogOversizeRemainsContiguousAcrossCapacityWait
        WiredReceiver.StdoutLogFlushHandlesPartialWritesAndEintrBeforeFinish
        WiredReceiver.StdoutLogFinishWaitsForFrontAndJoinsOnlyOnce
        WiredReceiver.StdoutLogMediaTelemetryIsRateLimitedPerKindAndCounted
        WiredReceiver.LiveUiConfigPeerRecordPreservesAllInsetsAndPresence
        WiredReceiver.StdoutLogRequiresExplicitBinding
        WiredReceiver.StdoutLogTerminalErrorsWakeFullProducerAndFailEveryBarrier
        WiredReceiver.StdoutLogOwnsViewsAndCaptureBarriersSeparateFreshScopes
        WiredReceiver.StdoutLogBrokenPipeFailsWithoutChangingCallerSigpipeMask
        WiredReceiver.VideoOutletNoConsumerDropsAreNotSent
        WiredReceiver.VideoOutletWaitingIdrDropsDoNotCountAsSent
        WiredReceiver.VideoOutletSendErrorsDoNotCountAsSent
        WiredReceiver.ProductionAudioProfilesMatchWireAndRouterInputs)
    string(JOIN ":" _aa_wired_receiver_unit_filter ${_aa_wired_receiver_unit_cases})
    add_test(NAME wired_receiver_unit COMMAND aa_wired_e2e_test
        "--gtest_filter=${_aa_wired_receiver_unit_filter}")
    set_tests_properties(wired_receiver_unit PROPERTIES TIMEOUT 60)
    # #418: the real-clock stall and real-GStreamer cases took ~196 s of wired_receiver's
    # 240 s budget and timed out under load, so each group is its own serial entry. Measured
    # on host-dev -j4 (one case each, ms): the list is every WiredReceiver case over ~4.5 s.
    # Explicit positive names, so a renamed case falls back into serial wired_receiver and a
    # new case lands there by default; the complement below keeps every case in exactly one entry.
    # Sink stalls and bounded shutdowns (~63 s).
    set(_aa_wired_receiver_stall_cases
        WiredReceiver.SinkStallBeyondCreditWindowDropsAudioAndContinues
        WiredReceiver.LosslessWorkerLosesNothingInAnyStallTheSinkRecoversFrom
        WiredReceiver.LosslessShutdownSharesOneDeadlineAcrossWritesAndEndOfStream
        WiredReceiver.WiredVideoHoldStaysInSyncThroughASinkStall
        WiredReceiver.StdoutLogDropSummaryNeverTakesTheSlotAFreedRecordNeeds
        WiredReceiver.ForgetPhoneWhileStdoutStalledCompletesShutdownBounded
        WiredReceiver.ReceiverShutdownIsBoundedWithAFullQueueAndAStalledStdout)
    # Real GStreamer pipelines plus runtime-deadline and reconnect-window expiries (~75 s).
    set(_aa_wired_receiver_real_clock_cases
        WiredReceiver.RealGstMidStreamStallRecoversToRealTime
        WiredReceiver.RealGstSustainedCadenceKeepsPhoneAndSinkRealTime
        WiredReceiver.RealGstReversibleBlockSeparatesPairAdmissionFromMarkerHandoff
        WiredReceiver.ActualMainTransientStallIndependentCadenceAndWorstCaseBurst
        WiredReceiver.ActualMainRealGstIndependentCadenceReversibleHoldControls
        WiredReceiver.RequiredVideoConsumerNaturallyExpiresOriginal15SecondNegotiation
        WiredReceiver.RequiredVideoConsumerDefersUpstreamUntilProducerInstalled
        WiredReceiver.DefaultReconnectWindowSurvivesSlowUsbReenumeration)
    string(JOIN ":" _aa_wired_receiver_stall_filter ${_aa_wired_receiver_stall_cases})
    string(JOIN ":" _aa_wired_receiver_real_clock_filter ${_aa_wired_receiver_real_clock_cases})
    add_test(NAME wired_receiver_stall COMMAND dbus-run-session --
        $<TARGET_FILE:aa_wired_e2e_test> "--gtest_filter=${_aa_wired_receiver_stall_filter}")
    add_test(NAME wired_receiver_real_clock COMMAND dbus-run-session --
        $<TARGET_FILE:aa_wired_e2e_test> "--gtest_filter=${_aa_wired_receiver_real_clock_filter}")
    set_tests_properties(wired_receiver_stall wired_receiver_real_clock PROPERTIES TIMEOUT 240)
    add_test(NAME wired_video_clock_and_stall_replay COMMAND aa_wired_e2e_test
        "--gtest_filter=VideoContentClock.*:StallReplay/LateVideoReplay.*")
    set_tests_properties(wired_video_clock_and_stall_replay PROPERTIES TIMEOUT 60)
    add_test(NAME wired_receiver COMMAND dbus-run-session --
        $<TARGET_FILE:aa_wired_e2e_test>
        "--gtest_filter=WiredReceiver.*:ReceiverAudioDispatch.*-${_aa_wired_receiver_unit_filter}:${_aa_wired_receiver_stall_filter}:${_aa_wired_receiver_real_clock_filter}")
    unset(_aa_wired_receiver_unit_cases)
    unset(_aa_wired_receiver_unit_filter)
    unset(_aa_wired_receiver_stall_cases)
    unset(_aa_wired_receiver_stall_filter)
    unset(_aa_wired_receiver_real_clock_cases)
    unset(_aa_wired_receiver_real_clock_filter)
    # Exercise the receiver retry loop with the production libusb adapter and a fake USB runtime.
    add_test(NAME wired_receiver_usb_recovery COMMAND aa_wired_e2e_test
        --gtest_filter=WiredReceiverUsbRecovery.*)
    set_tests_properties(wired_receiver_usb_recovery PROPERTIES TIMEOUT 60)
    add_test(NAME wired_enrolment COMMAND aa_wired_e2e_test --gtest_filter=WiredEnrolment.*:WiredEnrolFlow.*:WiredEnrolAnswerReader.*)
    set_tests_properties(wired_enrolment PROPERTIES TIMEOUT 60)
    # #133 receiver enrolment end to end over a real session bus (own budget:
    # the serial wired_receiver entries already run for minutes).
    add_test(NAME wired_receiver_enrolment COMMAND dbus-run-session --
        $<TARGET_FILE:aa_wired_e2e_test> --gtest_filter=WiredReceiverEnrolment.*)
    set_tests_properties(wired_receiver_enrolment PROPERTIES TIMEOUT 90)
    add_test(NAME wired_e2e_idr_io COMMAND "${CMAKE_COMMAND}" -E env
        "GTEST_FILTER=WiredIdrIo.*:WiredIdrContext.*:WiredUiConfigIo.*:WiredContentMarginsIo.*" "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/transport/tls_run.py" "${CMAKE_SOURCE_DIR}"
        "$<TARGET_FILE:aa_wired_e2e_test>")
    set_tests_properties(wired_e2e_idr_io PROPERTIES TIMEOUT 30)
    add_test(NAME wired_deadline COMMAND aa_wired_e2e_test --gtest_filter=WiredDeadline.*)
    set_tests_properties(wired_deadline PROPERTIES TIMEOUT 30)
    set_tests_properties(wired_receiver PROPERTIES TIMEOUT 240)
    set_tests_properties(wired_e2e_happy wired_e2e_revoke wired_e2e_failures wired_e2e_trust_link
        wired_e2e_input_wire wired_e2e_auth wired_e2e_microphone wired_recovery PROPERTIES TIMEOUT 120)
    add_test(NAME wired_e2e_live_qa_gates COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/wired_e2e/test_live_qa_gates.py"
        "${CMAKE_SOURCE_DIR}/tools/wired-qa/run-wired-live-qa.sh" "$<TARGET_FILE:aa-dummy-display>")
    set_tests_properties(wired_e2e_live_qa_gates PROPERTIES TIMEOUT 120)
endif()

# Phase-B live receiver: the composed USB/AOA -> WiredSession -> video/input/
# audio/D-Bus entry point the wired-qa harness drives. NATIVE-ONLY today: the
# protocol codec it needs (aa_protocol_adapter) is native-only (the frozen
# cross sysroot has no AASDK development inputs, same boundary as
# cmake/ProtocolAdapter.cmake) - on-target packaging is todo 41.
if(NOT CMAKE_CROSSCOMPILING)
    set(AA_WIRED_RECEIVER_SOURCES tools/wired-receiver/main.cpp)
    foreach(source IN LISTS AA_WIRED_RECEIVER_SOURCES)
        if(NOT EXISTS "${CMAKE_SOURCE_DIR}/${source}")
            message(FATAL_ERROR
                "AA_WIRED_SOURCE_MISSING: ${source} (wired receiver source inventory)")
        endif()
    endforeach()
    # TEST-ONLY LD_PRELOAD shim for the exit-path regression (tests/stdio).
    if(NOT TARGET aa_test_file_lock_holder)
        add_library(aa_test_file_lock_holder MODULE tests/stdio/file_lock_holder.c)
        target_link_libraries(aa_test_file_lock_holder PRIVATE pthread)
        set_target_properties(aa_test_file_lock_holder PROPERTIES PREFIX "")
    endif()
    add_executable(aa-wired-receiver ${AA_WIRED_RECEIVER_SOURCES})
    set_target_properties(aa-wired-receiver PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_link_libraries(aa-wired-receiver PRIVATE
        aa_audio_worker aa_wired aa_protocol_adapter aa_ipc_control aa_ipc_dbus aa_video aa_input
        aareceiver-audio aareceiver-consumer pthread)
    if(TARGET aa_transport_tls)
        target_link_libraries(aa-wired-receiver PRIVATE aa_transport_tls)
    endif()
    if(TARGET aap_protobuf AND TARGET aasdk)
        target_link_libraries(aa-wired-receiver PRIVATE aap_protobuf aasdk)
    endif()
    if(TARGET PkgConfig::AA_AUDIO_GST)
        target_link_libraries(aa-wired-receiver PRIVATE PkgConfig::AA_AUDIO_GST)
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(aa-wired-receiver PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    endif()
    if(AA_ENABLE_ASAN)
        target_compile_options(aa-wired-receiver PRIVATE
            -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(aa-wired-receiver PRIVATE -fsanitize=address)
    endif()
    unset(AA_WIRED_RECEIVER_SOURCES)

    # Reference wired-enrolment consumer (#133): terminal y/N over the contract.
    if(NOT EXISTS "${CMAKE_SOURCE_DIR}/tools/wired-enrol/main.cpp")
        message(FATAL_ERROR "AA_WIRED_SOURCE_MISSING: tools/wired-enrol/main.cpp")
    endif()
    add_executable(aa-wired-enrol tools/wired-enrol/main.cpp)
    set_target_properties(aa-wired-enrol PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_link_libraries(aa-wired-enrol PRIVATE aa_ipc_dbus aa_ipc_control aa_core)
    # The receiver enrolment cases drive the real executable over a pipe (#141 B3).
    if(TARGET aa_wired_e2e_test)
        add_dependencies(aa_wired_e2e_test aa-wired-enrol)
        target_compile_definitions(aa_wired_e2e_test PRIVATE
            AA_WIRED_ENROL_EXE="$<TARGET_FILE:aa-wired-enrol>")
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(aa-wired-enrol PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    endif()
    # Exit stays bounded with a third-party FILE lock held (tools/json_stdout.hpp).
    add_test(NAME wired_receiver_exit_file_lock COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/stdio/exit_lock_test.py"
        --shim "$<TARGET_FILE:aa_test_file_lock_holder>"
        --receiver "$<TARGET_FILE:aa-wired-receiver>")
    set_tests_properties(wired_receiver_exit_file_lock PROPERTIES TIMEOUT 120)
    # Stdout isolation fails closed (fd 1 closed at start).
    add_test(NAME wired_receiver_isolation_failure COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/stdio/isolation_failure_test.py"
        --receiver "$<TARGET_FILE:aa-wired-receiver>")
    set_tests_properties(wired_receiver_isolation_failure PROPERTIES TIMEOUT 120)
endif()

unset(AA_WIRED_SOURCES)
unset(AA_WIRED_TEST_SOURCES)
unset(AA_WIRED_LINK)
unset(AA_WIRED_WARN_TARGETS)

option(AA_TEST_MANAGED_AUDIO "Build the private-bus managed audio replay fixture" OFF)
if(AA_TEST_MANAGED_AUDIO AND NOT CMAKE_CROSSCOMPILING)
    add_executable(aa-managed-audio-replay tests/managed_audio/main.cpp)
    target_compile_features(aa-managed-audio-replay PRIVATE cxx_std_20)
    target_compile_options(aa-managed-audio-replay PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    target_link_libraries(aa-managed-audio-replay PRIVATE aa_wired PkgConfig::AA_GIO)
    foreach(link wired wireless)
        add_test(NAME managed_audio_${link} COMMAND dbus-run-session --
            "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/managed_audio/consumer.py"
            $<TARGET_FILE:aa-managed-audio-replay> ${link})
        set_tests_properties(managed_audio_${link} PROPERTIES TIMEOUT 180)
    endforeach()
    foreach(trace r1 r4 r6 steady)
        add_test(NAME managed_audio_timeline_${trace} COMMAND dbus-run-session --
            "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/managed_audio/consumer.py"
            $<TARGET_FILE:aa-managed-audio-replay> wireless ${trace})
        set_tests_properties(managed_audio_timeline_${trace} PROPERTIES TIMEOUT 600)
    endforeach()
endif()

# Transport bench for docs/resource-handoff.md section 4.3. Never installed.
# The judge's own tests need neither the bench nor PipeWire.
if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME audio_bench_judge COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/audio_bench/test_judge.py")
    set_tests_properties(audio_bench_judge PROPERTIES TIMEOUT 120)
endif()
option(AA_TEST_AUDIO_BENCH "Build the private-PipeWire audio transport bench" OFF)
if(AA_TEST_AUDIO_BENCH AND NOT CMAKE_CROSSCOMPILING)
    pkg_check_modules(AA_BENCH_PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
    add_executable(aa-audio-bench tests/audio_bench/main.cpp tests/audio_bench/source.cpp
        tests/audio_bench/consumer.cpp tests/audio_bench/capture.cpp tests/audio_bench/locate.cpp
        tests/audio_bench/render.cpp)
    target_compile_features(aa-audio-bench PRIVATE cxx_std_20)
    target_compile_options(aa-audio-bench PRIVATE -O2 -Wall -Wextra -Wconversion -Werror)
    target_link_libraries(aa-audio-bench PRIVATE aa_channels aa_protocol_adapter aa_core
        PkgConfig::AA_BENCH_PIPEWIRE)
    foreach(transport socket pipewire)
        add_test(NAME audio_bench_${transport} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/audio_bench/bench.py" $<TARGET_FILE:aa-audio-bench>
            --transport ${transport})
        set_tests_properties(audio_bench_${transport} PROPERTIES TIMEOUT 180)
    endforeach()
    foreach(fault schedule lifetime loss mute delay route)
        add_test(NAME audio_bench_rejects_${fault} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/audio_bench/bench.py" $<TARGET_FILE:aa-audio-bench>
            --transport socket --inject ${fault})
        set_tests_properties(audio_bench_rejects_${fault} PROPERTIES TIMEOUT 120)
    endforeach()
    add_test(NAME audio_bench_capture COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/audio_bench/test_judge.py" $<TARGET_FILE:aa-audio-bench>)
    set_tests_properties(audio_bench_capture PROPERTIES TIMEOUT 120)
endif()
