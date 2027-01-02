# SPDX-License-Identifier: GPL-3.0-or-later
# Classify host tests as `slow` (>~15 s or RUN_SERIAL integration/soak) or `fast`
# so `ctest --preset host-quick` can give a fast local edit-test loop while the
# full suite stays the pre-merge and CI gate.
#
# Called from each CMakeLists directory that registers host tests (CMake 3.20
# compatible: avoids the CMake 3.28 `TEST <name> DIRECTORY <dir>` form).
function(aa_label_host_tests)
    if(CMAKE_CROSSCOMPILING)
        return()
    endif()
    set(_aa_slow_parallel_tests
        ipc-bench-happy-600
        ipc-bench-slow-consumer
        wired_drive_smoke
        wireless_qa_transport
        wired_recovery_qa_gates
        wired_qualification
        wired_e2e_live_qa_gates
        ci_relay_sandbox
        wireless_e2e_audio_worker
        wireless_e2e_managed_audio
        wireless_e2e_managed_audiod
        managed_audio_wireless
        audio_pipeline_wireless_arrivals
        audio_pipeline_wireless_live_depths
        audio_pipeline_wireless_ceiling
        decode-cross-root-overlay
        deploy_ssh_harness
        usb_policy_rollback
        dummy_display_exec_worker_open-wedge
        wired_receiver_enrolment
        wireless_hfp_link_tool)
    get_property(_aa_dir_tests DIRECTORY PROPERTY TESTS)
    foreach(_aa_test IN LISTS _aa_dir_tests)
        get_property(_aa_is_serial TEST "${_aa_test}" PROPERTY RUN_SERIAL)
        if(_aa_is_serial OR
           _aa_test IN_LIST _aa_slow_parallel_tests OR
           _aa_test MATCHES "^(managed_audio_timeline|wired_drive_smoke|wireless_qa_transport|wired_qualification)(_|$)" OR
           _aa_test MATCHES "_qa_gates(_|$)")
            set_property(TEST "${_aa_test}" APPEND PROPERTY LABELS slow)
        else()
            set_property(TEST "${_aa_test}" APPEND PROPERTY LABELS fast)
        endif()
    endforeach()
endfunction()
