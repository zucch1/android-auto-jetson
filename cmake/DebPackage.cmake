# SPDX-License-Identifier: GPL-3.0-or-later
# Installed separately from the upstream AASDK install components.
if(AA_ENABLE_DEB_PACKAGE)
    if(CMAKE_CROSSCOMPILING OR NOT CMAKE_BUILD_TYPE STREQUAL "Release"
       OR AA_ENABLE_TEST_HELPER_BUS OR AA_ENABLE_ASAN)
        message(FATAL_ERROR "Debian staging requires the full native Release build with production options")
    endif()

    set(deb_apps aa-wireless-receiver aa-wired-receiver aa-wired-enrol
        aa-dummy-display aa-decode-probe aa-usb-aoa-probe aa-ipc-bench)
    set(deb_libdir lib/android-auto-receiver)
    set_target_properties(aa-wireless-receiver aa-wired-receiver PROPERTIES
        INSTALL_RPATH "$ORIGIN/../${deb_libdir}")
    set_target_properties(aasdk aap_protobuf PROPERTIES INSTALL_RPATH "$ORIGIN")
    install(TARGETS ${deb_apps} RUNTIME DESTINATION bin COMPONENT receiver-deb)
    install(TARGETS aa-system-helper RUNTIME DESTINATION libexec COMPONENT receiver-deb)
    install(TARGETS aasdk aap_protobuf
        LIBRARY DESTINATION "${deb_libdir}" COMPONENT receiver-deb NAMELINK_SKIP)
    install(TARGETS aareceiver-consumer
        ARCHIVE DESTINATION "${deb_libdir}" COMPONENT receiver-deb)
    set(_aa_deb_gpu_v4l2 "false")
    if(AA_ENABLE_GPU_V4L2)
        set(_aa_deb_gpu_v4l2 "true")
    endif()
    file(WRITE "${CMAKE_BINARY_DIR}/receiver-deb-build-options.json"
        "{\n"
        "  \"AA_ENABLE_ASAN\": false,\n"
        "  \"AA_ENABLE_DEB_PACKAGE\": true,\n"
        "  \"AA_ENABLE_GPU_V4L2\": ${_aa_deb_gpu_v4l2},\n"
        "  \"AA_ENABLE_TEST_HELPER_BUS\": false,\n"
        "  \"CMAKE_BUILD_TYPE\": \"${CMAKE_BUILD_TYPE}\"\n"
        "}\n")
    install(FILES "${CMAKE_BINARY_DIR}/receiver-deb-build-options.json"
        DESTINATION "${deb_libdir}" COMPONENT receiver-deb RENAME build-options.json)
    add_custom_target(receiver-deb-binaries DEPENDS ${deb_apps} aa-system-helper
        aasdk aap_protobuf aareceiver-consumer)
endif()

if(NOT CMAKE_CROSSCOMPILING)
    add_executable(aa_mode_admission tests/mode/admission.cpp)
    target_include_directories(aa_mode_admission PRIVATE "${CMAKE_SOURCE_DIR}/include")
    target_compile_features(aa_mode_admission PRIVATE cxx_std_20)
    add_test(NAME installation_mode COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/mode/test_mode.py" "$<TARGET_FILE:aa_mode_admission>")
    set_tests_properties(installation_mode PROPERTIES TIMEOUT 30)
    add_test(NAME deb_package_layout
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/packaging/test_deb.py"
                "${CMAKE_C_COMPILER}" "${CMAKE_AR}")
    add_test(NAME deb_package_lintian
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/packaging/test_deb.py"
                "${CMAKE_C_COMPILER}" "${CMAKE_AR}" --lintian)
    set_tests_properties(deb_package_layout deb_package_lintian PROPERTIES
        TIMEOUT 90 SKIP_RETURN_CODE 77)
    if(AA_ENABLE_DEB_PACKAGE)
        # Skips (77) until the receiver-deb-binaries target is built, unless
        # AA_REQUIRE_STAGED_DEB=1 asks for a failure instead (CI sets it).
        set(deb_built_files)
        foreach(deb_target IN ITEMS ${deb_apps} aa-system-helper aasdk aap_protobuf aareceiver-consumer)
            list(APPEND deb_built_files --built "$<TARGET_FILE:${deb_target}>")
        endforeach()
        add_test(NAME deb_package_staged
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/packaging/test_deb.py"
                    "${CMAKE_C_COMPILER}" "${CMAKE_AR}"
                    --cmake "${CMAKE_COMMAND}" --build-dir "${CMAKE_BINARY_DIR}" ${deb_built_files})
        set_tests_properties(deb_package_staged PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
    endif()
    add_test(NAME deploy_ssh_harness
        COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
                -s "${CMAKE_SOURCE_DIR}/tests/deploy" -v)
    set_tests_properties(deploy_ssh_harness PROPERTIES TIMEOUT 240)
endif()
