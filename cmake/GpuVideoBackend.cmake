# SPDX-License-Identifier: GPL-3.0-or-later
# #85 PR 4a: the GPU decode backend's core (docs/gpu-video.md §2-§9): frame
# descriptor and its checks, the layout allowlist and per-pool checks, the
# §8 qualified-layout open sequence, frame leases with fence and fd
# ownership, and the §9 fault supervisor. Tests register as consumer_gpu_*.
#
# Route A (§15, decided on #85 2026-12-02): build inputs are public Linux and
# Khronos interfaces only. This library uses the C++ standard library and the
# Linux UAPI (linux/sync_file.h); it includes no NVIDIA, GStreamer, EGL or Qt
# header, and it is built in host and cross builds alike, so CI proves it
# builds without NVIDIA files.
#
# AA_ENABLE_GPU_V4L2 is the route A backend's own build switch (§2). It is OFF
# by default and has no effect yet: the real V4L2/EGL wiring lands in PR 4b,
# validated on the Jetson. With it OFF the zero-copy path reports `not_built`.

option(AA_ENABLE_GPU_V4L2 "Build the route A V4L2 GPU decode backend (docs/gpu-video.md §15)" OFF)

set(AA_GPU_VIDEO_SOURCES
    src/consumer/gpu/VideoPath.cpp
    src/consumer/gpu/FrameDescriptor.cpp
    src/consumer/gpu/LayoutAllowlist.cpp
    src/consumer/gpu/PlatformProbe.cpp
    src/consumer/gpu/FrameLease.cpp
    src/consumer/gpu/QualifiedOpen.cpp
    src/consumer/gpu/Supervisor.cpp
    src/consumer/gpu/sync_file_adapter/SyncFileProbe.cpp)
set(AA_GPU_VIDEO_TEST_SOURCES
    tests/consumer/gpu/descriptor_test.cpp
    tests/consumer/gpu/allowlist_test.cpp
    tests/consumer/gpu/lease_test.cpp
    tests/consumer/gpu/qualified_open_test.cpp
    tests/consumer/gpu/supervisor_test.cpp)
foreach(source IN LISTS AA_GPU_VIDEO_SOURCES AA_GPU_VIDEO_TEST_SOURCES)
    if(NOT EXISTS "${CMAKE_SOURCE_DIR}/${source}")
        message(FATAL_ERROR "AA_GPU_VIDEO_SOURCE_MISSING: ${source} (GPU video source inventory)")
    endif()
endforeach()

find_package(Threads REQUIRED)
add_library(aareceiver-consumer-gpu STATIC ${AA_GPU_VIDEO_SOURCES})
set_target_properties(aareceiver-consumer-gpu PROPERTIES
    CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
    POSITION_INDEPENDENT_CODE ON)
target_include_directories(aareceiver-consumer-gpu PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(aareceiver-consumer-gpu PUBLIC Threads::Threads)
target_compile_definitions(aareceiver-consumer-gpu PRIVATE
    AA_ENABLE_GPU_V4L2=$<IF:$<BOOL:${AA_ENABLE_GPU_V4L2}>,1,0>)
if(TARGET aa_sysroot_hash_gate)
    add_dependencies(aareceiver-consumer-gpu aa_sysroot_hash_gate)
endif()

set(AA_GPU_VIDEO_TARGETS aareceiver-consumer-gpu)
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(aa_consumer_gpu_test ${AA_GPU_VIDEO_TEST_SOURCES})
    target_link_libraries(aa_consumer_gpu_test PRIVATE aareceiver-consumer-gpu GTest::gtest_main)
    set_target_properties(aa_consumer_gpu_test PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    list(APPEND AA_GPU_VIDEO_TARGETS aa_consumer_gpu_test)
    # Pure fake-clock and fake-backend tests; no audio, display or device.
    add_test(NAME consumer_gpu_backend COMMAND aa_consumer_gpu_test)
    set_tests_properties(consumer_gpu_backend PROPERTIES
        ENVIRONMENT "PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent"
        TIMEOUT 60)
    # The Jetson layout probe must keep compiling and its pure parts (AU
    # splitting, colour conversion, PSNR) must keep passing on any host.
    add_test(NAME consumer_gpu_layout_probe_selftest
        COMMAND "${CMAKE_SOURCE_DIR}/tools/gpu-layout-probe/build-probe.sh" --self-test
                "${CMAKE_BINARY_DIR}/gpu-layout-probe")
    set_tests_properties(consumer_gpu_layout_probe_selftest PROPERTIES TIMEOUT 120)
    # The probe runner's shell helpers: package lookups under `set -euo
    # pipefail` and the parameter-set check of the restart clips.
    add_test(NAME consumer_gpu_probe_script
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/consumer/gpu/probe_script_test.py")
    set_tests_properties(consumer_gpu_probe_script PROPERTIES TIMEOUT 180)
    # The full probe (V4L2 + EGL/GLES) must keep compiling where those public
    # headers and libraries exist; skipped (77) where they do not.
    add_test(NAME consumer_gpu_layout_probe_compile
        COMMAND "${CMAKE_SOURCE_DIR}/tools/gpu-layout-probe/build-probe.sh" --compile-only
                "${CMAKE_BINARY_DIR}/gpu-layout-probe")
    set_tests_properties(consumer_gpu_layout_probe_compile PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
endif()

foreach(target IN LISTS AA_GPU_VIDEO_TARGETS)
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    endif()
    if(AA_ENABLE_ASAN)
        target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address)
    endif()
endforeach()
unset(AA_GPU_VIDEO_TARGETS)
