# SPDX-License-Identifier: GPL-3.0-or-later
# TEST-ONLY managed start for the live checks of #269, #455 and #496
# (docs/resource-handoff.md §7). Builds a second copy of the receiver, its
# wired worker, the helper and the reference display with AA_MANAGED_QA
# defined. Those copies run only as described in tools/managed-qa/Admission.hpp.
# Nothing here has an install rule, and a package build cannot turn it on.
option(AA_MANAGED_QA "Build the uninstalled aa-qa-* managed bench programs" OFF)
if(NOT AA_MANAGED_QA)
    return()
endif()
if(AA_ENABLE_DEB_PACKAGE OR CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "AA_MANAGED_QA_DISALLOWED: needs a native build that makes no Debian package")
endif()

# The same sources, libraries, definitions and options as the shipped program.
function(aa_qa_variant name original)
    add_executable(${name} $<TARGET_PROPERTY:${original},SOURCES>)
    target_compile_features(${name} PRIVATE cxx_std_20)
    target_compile_definitions(${name} PRIVATE AA_MANAGED_QA=1
        $<TARGET_PROPERTY:${original},COMPILE_DEFINITIONS>)
    target_compile_options(${name} PRIVATE $<TARGET_PROPERTY:${original},COMPILE_OPTIONS>)
    target_link_options(${name} PRIVATE $<TARGET_PROPERTY:${original},LINK_OPTIONS>)
    get_target_property(libraries ${original} LINK_LIBRARIES)
    target_link_libraries(${name} PRIVATE ${libraries})
endfunction()
aa_qa_variant(aa-qa-receiver aa-wireless-receiver)
aa_qa_variant(aa-qa-worker aa-wired-receiver)
aa_qa_variant(aa-qa-helper aa-system-helper)
aa_qa_variant(aa-qa-display aa-dummy-display)
add_custom_target(managed-qa DEPENDS
    aa-qa-receiver aa-qa-worker aa-qa-helper aa-qa-display aa-test-grantor)

# The bench worker with a scripted phone in place of USB and TLS.
aa_qa_variant(aa_scripted_worker aa-wired-receiver)
target_sources(aa_scripted_worker PRIVATE tests/wired_e2e/scripted_link.cpp)
target_link_options(aa_scripted_worker PRIVATE
    "-Wl,--wrap=_ZN2aa3app15open_wired_linkERKNS_9transport17UsbDeviceSelectorERKNS1_16AoaAccessoryInfoERKNS_5trust10TrustStoreERKNS_4core8DeadlineEPNS8_13WiredIdentityEPNS1_11AoaRecoveryE"
    "-Wl,--wrap=_ZN2aa9transport28make_client_handshake_cipherERKSt8functionIFbvEE")

add_executable(aa_managed_qa_admission tests/managed_qa/admission.cpp)
target_include_directories(aa_managed_qa_admission PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_compile_features(aa_managed_qa_admission PRIVATE cxx_std_20)
foreach(suite Admission Binaries ManagedRun)
    add_test(NAME managed_qa_start_${suite} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/managed_qa/test_managed_start.py" "${CMAKE_BINARY_DIR}" ${suite})
    set_tests_properties(managed_qa_start_${suite} PROPERTIES TIMEOUT 90)
endforeach()
# Managed USB sound through the bench supervisor and the scripted worker. `life` has
# a private PipeWire beside it, to show that AA stays out of it.
foreach(part life kill stall dead absent stuck timing)
    set(quiet_audio)
    if(part STREQUAL life)
        set(quiet_audio "${CMAKE_SOURCE_DIR}/tests/wired_e2e/private_audio.sh")
    endif()
    add_test(NAME managed_qa_wired_audio_${part} COMMAND dbus-run-session --
        ${quiet_audio}
        "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/managed_qa/wired_audio.py" "${CMAKE_BINARY_DIR}" ${part})
    set_tests_properties(managed_qa_wired_audio_${part} PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
endforeach()
# The live-check runner (tools/managed-qa/managed_qa.py). RealPrograms also uses aa-scripted-phone.
foreach(suite Judging Rows ScreenRow Radio Stops RealPrograms)
    add_test(NAME managed_qa_runner_${suite} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/managed_qa/test_runner.py" "${CMAKE_BINARY_DIR}" ${suite})
    set_tests_properties(managed_qa_runner_${suite} PROPERTIES TIMEOUT 300)
endforeach()
