# SPDX-License-Identifier: GPL-3.0-or-later
if(CMAKE_CROSSCOMPILING)
    message(STATUS "System helper qualification unavailable in cross-smoke mode")
    return()
endif()
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(PkgConfig REQUIRED)
pkg_check_modules(AA_GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)
find_package(Protobuf REQUIRED)
protobuf_generate_cpp(AA_AAW_SOURCES AA_AAW_HEADERS src/helper/bluetooth_bootstrap/Bootstrap.proto)
add_library(aa_aaw_proto STATIC ${AA_AAW_SOURCES} ${AA_AAW_HEADERS})
set_target_properties(aa_aaw_proto PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
target_include_directories(aa_aaw_proto PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(aa_aaw_proto PUBLIC protobuf::libprotobuf)
add_library(aa_system_helper STATIC
    src/helper/bluetooth_bootstrap/aaw_adapter/Bootstrap.cpp
    src/helper/bluetooth_bootstrap/AawFrame.cpp
    src/helper/Identity.cpp src/helper/SystemHelper.cpp src/helper/BusService.cpp
    src/helper/Comparison.cpp src/helper/ComparisonClient.cpp
    src/helper/BusClient.cpp src/helper/crypto_adapter/Crypto.cpp
    src/helper/bluez_adapter/Platform.cpp src/helper/bluez_adapter/Peers.cpp
    src/helper/bluez_adapter/Callbacks.cpp src/helper/bluez_adapter/Startup.cpp
    src/helper/bluez_adapter/Continuity.cpp src/helper/bluez_adapter/Comparison.cpp
    src/helper/bluez_adapter/Reconcile.cpp
    src/helper/bluez_adapter/Hfp.cpp
    src/helper/bluez_adapter/ManagedPeers.cpp
    src/helper/nm/Files.cpp src/helper/nm/Commands.cpp src/helper/nm/Connection.cpp src/helper/nm/Backend.cpp)
target_include_directories(aa_system_helper PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(aa_system_helper PUBLIC aa_ipc_dbus aa_trust OpenSSL::Crypto aa_aaw_proto)
target_link_libraries(aa_system_helper PUBLIC PkgConfig::AA_GIO)
add_executable(aa-system-helper src/helper/main.cpp)
target_link_libraries(aa-system-helper PRIVATE aa_system_helper)
foreach(target aa_system_helper aa-system-helper)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
endforeach()
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(system_helper_secret tests/helper/secret_test.cpp)
    target_link_libraries(system_helper_secret PRIVATE aa_system_helper GTest::gtest_main)
    target_link_options(system_helper_secret PRIVATE -Wl,--wrap=explicit_bzero -Wl,--wrap=__explicit_bzero_chk)
    target_compile_definitions(system_helper_secret PRIVATE AA_HELPER_BUILD="${CMAKE_BINARY_DIR}")
    set_target_properties(system_helper_secret PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    target_compile_options(system_helper_secret PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME system_helper_secret COMMAND dbus-run-session -- $<TARGET_FILE:system_helper_secret>)
    set_tests_properties(system_helper_secret PROPERTIES TIMEOUT 20 LABELS "system_helper;wireless_e2e")
    add_executable(system_helper_bootstrap tests/helper/bootstrap_test.cpp tests/helper/handoff_test.cpp)
    target_link_libraries(system_helper_bootstrap PRIVATE aa_system_helper GTest::gtest_main)
    set_target_properties(system_helper_bootstrap PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    target_compile_options(system_helper_bootstrap PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    add_test(NAME system_helper_bootstrap COMMAND system_helper_bootstrap)
    set_tests_properties(system_helper_bootstrap PROPERTIES TIMEOUT 20 LABELS "system_helper;wireless_e2e")
    add_executable(system_helper_aaw_frame tests/helper/aaw_frame_test.cpp)
    target_link_libraries(system_helper_aaw_frame PRIVATE aa_system_helper GTest::gtest_main)
    set_target_properties(system_helper_aaw_frame PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_compile_options(system_helper_aaw_frame PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    add_test(NAME system_helper_aaw_frame COMMAND system_helper_aaw_frame)
    set_tests_properties(system_helper_aaw_frame PROPERTIES TIMEOUT 10 LABELS "system_helper;wireless_e2e")
    add_executable(aa_nm_startup_test tests/helper/nm_startup_test.cpp)
    target_link_libraries(aa_nm_startup_test PRIVATE aa_system_helper GTest::gtest)
    target_compile_definitions(aa_nm_startup_test PRIVATE AA_HELPER_BUILD="${CMAKE_BINARY_DIR}")
    set_target_properties(aa_nm_startup_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    target_compile_options(aa_nm_startup_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    add_test(NAME system_helper_nm_startup_private_bus COMMAND aa_nm_startup_test)
    set_tests_properties(system_helper_nm_startup_private_bus PROPERTIES TIMEOUT 15)
    add_executable(aa_nm_ap_test tests/helper/nm_test.cpp tests/trust/syscall_faults.cpp)
    target_link_options(aa_nm_ap_test PRIVATE -Wl,--wrap=fsync -Wl,--wrap=renameat)
    target_link_libraries(aa_nm_ap_test PRIVATE aa_system_helper GTest::gtest_main PkgConfig::AA_GIO)
    target_compile_definitions(aa_nm_ap_test PRIVATE AA_HELPER_BUILD="${CMAKE_BINARY_DIR}" AA_HELPER_SOURCE="${CMAKE_SOURCE_DIR}")
    set_target_properties(aa_nm_ap_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    target_compile_options(aa_nm_ap_test PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    add_dependencies(aa_nm_ap_test aa-system-helper)
    add_executable(aa_nm_retry_test tests/helper/nm_retry_test.cpp tests/trust/syscall_faults.cpp)
    target_link_libraries(aa_nm_retry_test PRIVATE aa_system_helper GTest::gtest_main PkgConfig::AA_GIO)
    target_link_options(aa_nm_retry_test PRIVATE -Wl,--wrap=fsync -Wl,--wrap=renameat)
    target_compile_definitions(aa_nm_retry_test PRIVATE AA_HELPER_BUILD="${CMAKE_BINARY_DIR}" AA_HELPER_SOURCE="${CMAKE_SOURCE_DIR}")
    set_target_properties(aa_nm_retry_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    add_dependencies(aa_nm_retry_test aa-system-helper)
    add_test(NAME system_helper_nm_retry COMMAND aa_nm_retry_test --gtest_filter=NmRetry.*)
    set_tests_properties(system_helper_nm_retry PROPERTIES TIMEOUT 20)
    add_test(NAME system_helper_nm_ap_private_bus COMMAND aa_nm_ap_test --gtest_filter=-CompletedLifecycle.*:Terminal/*)
    set_tests_properties(system_helper_nm_ap_private_bus PROPERTIES
        TIMEOUT 90 RESOURCE_LOCK aa_wireless_composed LABELS "system_helper;wireless_e2e")
    foreach(suite CompletedLifecycle ConfirmedLoss CompletedLoss CompletedApLoss FailedReplacement)
        add_test(NAME system_helper_lifecycle_${suite} COMMAND aa_nm_ap_test --gtest_filter=*${suite}.*)
        set_tests_properties(system_helper_lifecycle_${suite} PROPERTIES
            TIMEOUT 90 RESOURCE_LOCK aa_wireless_composed LABELS "system_helper;wireless_e2e")
    endforeach()
    add_executable(aa_system_helper_test tests/helper/core_test.cpp tests/helper/identity_test.cpp
        tests/helper/identity_reexec_test.cpp
        tests/helper/confirmation_test.cpp tests/helper/comparison_control_test.cpp
        tests/helper/retirement_test.cpp tests/helper/schema_test.cpp tests/trust/syscall_faults.cpp)
    target_compile_definitions(aa_system_helper_test PRIVATE AA_HELPER_SOURCE="${CMAKE_SOURCE_DIR}")
    add_executable(aa_identity_exec_fixture tests/helper/identity_exec_fixture.cpp)
    target_compile_definitions(aa_system_helper_test PRIVATE AA_IDENTITY_EXEC_FIXTURE="$<TARGET_FILE:aa_identity_exec_fixture>")
    add_dependencies(aa_system_helper_test aa_identity_exec_fixture)
    target_link_options(aa_system_helper_test PRIVATE -Wl,--wrap=fstat)
    target_link_options(aa_system_helper_test PRIVATE -Wl,--wrap=_ZNSt6chrono3_V212steady_clock3nowEv)
    target_link_options(aa_system_helper_test PRIVATE -Wl,--wrap=fsync -Wl,--wrap=renameat)
    target_link_libraries(aa_system_helper_test PRIVATE aa_system_helper GTest::gtest_main)
    set_target_properties(aa_system_helper_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    add_test(NAME system_helper_unit COMMAND aa_system_helper_test)
    set_tests_properties(system_helper_unit PROPERTIES TIMEOUT 60 LABELS "system_helper;wireless_e2e")
    add_executable(aa_system_helper_fixture tests/helper/fixture.cpp tests/trust/syscall_faults.cpp)
    target_link_libraries(aa_system_helper_fixture PRIVATE aa_system_helper)
    target_link_options(aa_system_helper_fixture PRIVATE -Wl,--wrap=fsync -Wl,--wrap=renameat)
    add_executable(aa_bluez_peer_probe tests/helper/peer_probe.cpp)
    target_link_libraries(aa_bluez_peer_probe PRIVATE aa_system_helper)
    add_executable(aa_system_helper_bus_test tests/helper/bus_test.cpp)
    target_link_libraries(aa_system_helper_bus_test PRIVATE aa_system_helper GTest::gtest_main)
    foreach(target aa_system_helper_fixture aa_system_helper_bus_test aa_bluez_peer_probe)
        set_target_properties(${target} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endforeach()
    add_test(NAME system_helper_private_bus COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/private_bus.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_private_bus PROPERTIES TIMEOUT 90)
    add_test(NAME system_helper_delivery_policy COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/policy_bus.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_delivery_policy PROPERTIES TIMEOUT 30)
    add_test(NAME system_helper_bond_restart COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/bond_restart.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_bond_restart PROPERTIES TIMEOUT 20)
    add_test(NAME system_helper_several_bonds COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/several_bonds.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_several_bonds PROPERTIES TIMEOUT 60)
    add_test(NAME system_helper_named_fallback COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/named_fallback.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_named_fallback PROPERTIES TIMEOUT 30)
    add_test(NAME system_helper_bluez_runtime COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/bluez_runtime.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_bluez_runtime PROPERTIES
        TIMEOUT 120 RESOURCE_LOCK aa_wireless_composed LABELS "system_helper;wireless_e2e")
    add_test(NAME system_helper_managed_bluetooth_runtime COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/managed_bluetooth_runtime.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_managed_bluetooth_runtime PROPERTIES
        TIMEOUT 120 RESOURCE_LOCK aa_wireless_composed LABELS "system_helper;wireless_e2e")
    foreach(mode standalone managed)
        add_test(NAME system_helper_stop_${mode} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/helper/helper_stop.py" "${CMAKE_BINARY_DIR}" ${mode})
        set_tests_properties(system_helper_stop_${mode} PROPERTIES TIMEOUT 60)
    endforeach()
    add_test(NAME system_helper_enrolment_retirement COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/enrolment_retirement.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_enrolment_retirement PROPERTIES TIMEOUT 300)
    add_test(NAME system_helper_composed_runtime COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/helper/composition_runtime.py" "${CMAKE_BINARY_DIR}")
    set_tests_properties(system_helper_composed_runtime PROPERTIES
        TIMEOUT 60 RESOURCE_LOCK aa_wireless_composed LABELS "system_helper;wireless_e2e")
    foreach(case durable 703 mutex stderr_full stderr_closed stderr_file stderr_terminal stderr_restart)
        add_test(NAME system_helper_retirement_budget_${case} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/helper/retirement_budget.py" "${CMAKE_BINARY_DIR}" ${case})
        set_tests_properties(system_helper_retirement_budget_${case} PROPERTIES TIMEOUT 20)
        if(case MATCHES "^(durable|703|mutex)$")
            set_tests_properties(system_helper_retirement_budget_${case} PROPERTIES
                RESOURCE_LOCK aa_wireless_composed LABELS "system_helper;wireless_e2e")
        endif()
    endforeach()
    foreach(case unregister auth hello)
        add_test(NAME system_helper_bluez_lifecycle_${case} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/helper/bluez_lifecycle.py" "${CMAKE_BINARY_DIR}" ${case})
        set_tests_properties(system_helper_bluez_lifecycle_${case} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(aa_bluez_startup_test tests/helper/bluez_startup_test.cpp)
    target_link_libraries(aa_bluez_startup_test PRIVATE aa_system_helper PkgConfig::AA_GIO GTest::gtest_main)
    set_target_properties(aa_bluez_startup_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    target_compile_options(aa_bluez_startup_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_options(aa_bluez_startup_test PRIVATE
        -Wl,--wrap=g_get_monotonic_time -Wl,--wrap=g_dbus_address_get_stream_finish
        -Wl,--wrap=g_dbus_connection_new_finish -Wl,--wrap=g_dbus_connection_close_finish
        -Wl,--wrap=g_socket_new_from_fd -Wl,--wrap=g_dbus_connection_call_sync)
    add_test(NAME bluez_startup_contract COMMAND dbus-run-session -- $<TARGET_FILE:aa_bluez_startup_test>)
    set_tests_properties(bluez_startup_contract PROPERTIES TIMEOUT 20)
    add_test(NAME system_helper_cross_smoke_configuration COMMAND "${CMAKE_COMMAND}"
        -DCMAKE_CROSSCOMPILING=TRUE -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE
        -P "${CMAKE_SOURCE_DIR}/cmake/SystemHelper.cmake")
    add_executable(aa_helper_security_test tests/helper/security_test.cpp tests/trust/syscall_faults.cpp)
    target_compile_definitions(aa_helper_security_test PRIVATE AA_HELPER_SOURCE="${CMAKE_SOURCE_DIR}"
        AA_HELPER_BINARY_DIR="${CMAKE_BINARY_DIR}")
    target_link_options(aa_helper_security_test PRIVATE -Wl,--wrap=fsync -Wl,--wrap=renameat)
    target_link_libraries(aa_helper_security_test PRIVATE aa_system_helper GTest::gtest_main)
    set_target_properties(aa_helper_security_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
    target_compile_options(aa_helper_security_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME system_helper_security COMMAND dbus-run-session -- $<TARGET_FILE:aa_helper_security_test>)
    set_tests_properties(system_helper_security PROPERTIES TIMEOUT 90)
endif()
