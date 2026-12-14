# SPDX-License-Identifier: GPL-3.0-or-later
# #85 PR 4: the GPU decode backend (docs/gpu-video.md §2-§9). Tests register as
# consumer_gpu_*.
#
# aareceiver-consumer-gpu (PR 4a and the pure parts of 4b): frame descriptor,
# layout allowlist and per-pool checks, the §8 qualified-layout open sequence
# and drain, frame leases with fence and fd ownership, the §9 fault supervisor
# and call watchdog, Annex-B inspection and the built-in known IDRs.
#
# aareceiver-consumer-gpu-v4l2 (PR 4b): the V4L2 stateful decoder and the
# zero-copy session, route A (§15, decided on #85 2026-12-02): public Linux V4L2
# and sync_file UAPI at build time, libv4l2 loaded with dlopen at run time. No
# NVIDIA header, library or derived constant, so host CI builds and tests it
# against a mock decoder.
#
# AA_ENABLE_GPU_V4L2 is the route A backend's switch for the product (§2). OFF by
# default: the zero-copy path then reports `not_built`. ON also builds the
# Jetson hardware tests (they skip without AA_GPU_HW_TESTS=1).

option(AA_ENABLE_GPU_V4L2 "Build the route A V4L2 GPU decode backend (docs/gpu-video.md §15)" OFF)

include(CheckIncludeFileCXX)
include(cmake/EmbedKnownIdr.cmake)
set(AA_KNOWN_IDR_HEADER_DIR "${CMAKE_BINARY_DIR}/generated/gpu_known_idr")
file(MAKE_DIRECTORY "${AA_KNOWN_IDR_HEADER_DIR}")
aa_embed_known_idrs("${AA_KNOWN_IDR_HEADER_DIR}/KnownIdrData.hpp")

set(AA_GPU_VIDEO_SOURCES
    src/consumer/gpu/VideoPath.cpp
    src/consumer/gpu/FrameDescriptor.cpp
    src/consumer/gpu/LayoutAllowlist.cpp
    src/consumer/gpu/QualificationAllowlist.cpp
    src/consumer/gpu/PlatformProbe.cpp
    src/consumer/gpu/FrameLease.cpp
    src/consumer/gpu/QualifiedOpen.cpp
    src/consumer/gpu/Supervisor.cpp
    src/consumer/gpu/Drain.cpp
    src/consumer/gpu/Bitstream.cpp
    src/consumer/gpu/KnownFrame.cpp
    src/consumer/gpu/CallWatchdog.cpp
    src/consumer/gpu/sync_file_adapter/SyncFileProbe.cpp)
set(AA_GPU_VIDEO_TEST_SOURCES
    tests/consumer/gpu/descriptor_test.cpp
    tests/consumer/gpu/allowlist_test.cpp
    tests/consumer/gpu/qualification_allowlist_test.cpp
    tests/consumer/gpu/lease_test.cpp
    tests/consumer/gpu/qualified_open_test.cpp
    tests/consumer/gpu/supervisor_test.cpp
    tests/consumer/gpu/drain_test.cpp
    tests/consumer/gpu/bitstream_test.cpp
    tests/consumer/gpu/known_frame_test.cpp
    tests/consumer/gpu/watchdog_test.cpp)
set(AA_GPU_V4L2_SOURCES
    src/consumer/v4l2_adapter/DecoderPrewarm.cpp
    src/consumer/v4l2_adapter/Libv4l2Device.cpp
    src/consumer/v4l2_adapter/StatefulDecoder.cpp
    src/consumer/v4l2_adapter/GpuPathState.cpp
    src/consumer/v4l2_adapter/ZeroCopySession.cpp)
set(AA_GPU_V4L2_TEST_SOURCES
    tests/consumer/gpu/zero_copy_session_test.cpp
    tests/consumer/gpu/stateful_decoder_test.cpp)
foreach(source IN LISTS AA_GPU_VIDEO_SOURCES AA_GPU_VIDEO_TEST_SOURCES AA_GPU_V4L2_SOURCES AA_GPU_V4L2_TEST_SOURCES)
    if(NOT EXISTS "${CMAKE_SOURCE_DIR}/${source}")
        message(FATAL_ERROR "AA_GPU_VIDEO_SOURCE_MISSING: ${source} (GPU video source inventory)")
    endif()
endforeach()

find_package(Threads REQUIRED)
add_library(aareceiver-consumer-gpu STATIC ${AA_GPU_VIDEO_SOURCES})
set_target_properties(aareceiver-consumer-gpu PROPERTIES
    CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
    POSITION_INDEPENDENT_CODE ON)
target_include_directories(aareceiver-consumer-gpu PUBLIC "${CMAKE_SOURCE_DIR}/include"
    PRIVATE "${AA_KNOWN_IDR_HEADER_DIR}")
target_link_libraries(aareceiver-consumer-gpu PUBLIC Threads::Threads)
target_compile_definitions(aareceiver-consumer-gpu PRIVATE
    AA_ENABLE_GPU_V4L2=$<IF:$<BOOL:${AA_ENABLE_GPU_V4L2}>,1,0>)
if(TARGET aa_sysroot_hash_gate)
    add_dependencies(aareceiver-consumer-gpu aa_sysroot_hash_gate)
endif()

set(AA_GPU_VIDEO_TARGETS aareceiver-consumer-gpu)
check_include_file_cxx("linux/videodev2.h" AA_HAVE_V4L2_UAPI)
if(AA_HAVE_V4L2_UAPI)
    add_library(aareceiver-consumer-gpu-v4l2 STATIC ${AA_GPU_V4L2_SOURCES})
    set_target_properties(aareceiver-consumer-gpu-v4l2 PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
        POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(aareceiver-consumer-gpu-v4l2 PUBLIC aareceiver-consumer-gpu aa_core
        PRIVATE ${CMAKE_DL_LIBS})
    list(APPEND AA_GPU_VIDEO_TARGETS aareceiver-consumer-gpu-v4l2)
elseif(AA_ENABLE_GPU_V4L2)
    message(FATAL_ERROR "AA_GPU_V4L2_UAPI_MISSING: AA_ENABLE_GPU_V4L2 needs linux/videodev2.h")
endif()
# The presentation library's EGL side of route A (dma-buf import and the §8
# known-frame checker): Khronos EGL and GL headers, linked to libEGL only, no Qt.
if(NOT CMAKE_CROSSCOMPILING)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(AA_GPU_IMPORT QUIET IMPORTED_TARGET egl)
    endif()
    check_include_file_cxx("GL/glcorearb.h" AA_HAVE_GLCOREARB)
    if(AA_GPU_IMPORT_FOUND AND AA_HAVE_GLCOREARB)
        add_library(aa_gpu_import STATIC
            src/display/gpu_import/DmabufImport.cpp
            src/display/gpu_import/EglKnownFrameChecker.cpp
            src/display/gpu_import/ZeroCopyPresenter.cpp)
        set_target_properties(aa_gpu_import PROPERTIES
            CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO
            POSITION_INDEPENDENT_CODE ON)
        target_include_directories(aa_gpu_import PUBLIC src/display/gpu_import include)
        target_link_libraries(aa_gpu_import PUBLIC aareceiver-consumer-gpu PkgConfig::AA_GPU_IMPORT)
        list(APPEND AA_GPU_VIDEO_TARGETS aa_gpu_import)
    elseif(AA_ENABLE_GPU_V4L2)
        message(FATAL_ERROR "AA_GPU_IMPORT_MISSING: AA_ENABLE_GPU_V4L2 needs the egl development files and GL/glcorearb.h")
    endif()
endif()
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(aa_consumer_gpu_test ${AA_GPU_VIDEO_TEST_SOURCES})
    target_link_libraries(aa_consumer_gpu_test PRIVATE aareceiver-consumer-gpu GTest::gtest_main ${CMAKE_DL_LIBS})
    # Two builds of one tiny library: the decoder library replaced after load.
    foreach(build IN ITEMS 1 2)
        add_library(aa_gpu_digest_test_library_${build} MODULE tests/consumer/gpu/digest_test_library.cpp)
        target_compile_definitions(aa_gpu_digest_test_library_${build} PRIVATE AA_DIGEST_TEST_BUILD=${build})
        add_dependencies(aa_consumer_gpu_test aa_gpu_digest_test_library_${build})
    endforeach()
    target_compile_definitions(aa_consumer_gpu_test PRIVATE
        AA_GPU_TEST_DIGEST_LIBRARY_1="$<TARGET_FILE:aa_gpu_digest_test_library_1>"
        AA_GPU_TEST_DIGEST_LIBRARY_2="$<TARGET_FILE:aa_gpu_digest_test_library_2>"
        AA_ENABLE_GPU_V4L2=$<IF:$<BOOL:${AA_ENABLE_GPU_V4L2}>,1,0>
        AA_GPU_TEST_MEDIA_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/media"
        AA_GPU_TEST_QUALIFICATION_FILE="${CMAKE_SOURCE_DIR}/tests/fixtures/gpu/route-a-qualification-allowlist.txt")
    set_target_properties(aa_consumer_gpu_test PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    list(APPEND AA_GPU_VIDEO_TARGETS aa_consumer_gpu_test)
    if(TARGET aareceiver-consumer-gpu-v4l2)
        add_executable(aa_consumer_gpu_v4l2_test ${AA_GPU_V4L2_TEST_SOURCES})
        target_link_libraries(aa_consumer_gpu_v4l2_test PRIVATE aareceiver-consumer-gpu-v4l2 GTest::gtest_main)
        target_include_directories(aa_consumer_gpu_v4l2_test PRIVATE src/consumer/v4l2_adapter)
        target_compile_definitions(aa_consumer_gpu_v4l2_test PRIVATE
            AA_GPU_TEST_FIXTURE_720P="${CMAKE_SOURCE_DIR}/tests/fixtures/media/h264_720p30_baseline_90f.h264")
        set_target_properties(aa_consumer_gpu_v4l2_test PROPERTIES
            CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
        list(APPEND AA_GPU_VIDEO_TARGETS aa_consumer_gpu_v4l2_test)
        # The zero-copy session against a mock stateful decoder; no device.
        add_test(NAME consumer_gpu_zero_copy_session COMMAND aa_consumer_gpu_v4l2_test)
        set_tests_properties(consumer_gpu_zero_copy_session PROPERTIES
            ENVIRONMENT "PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent"
            TIMEOUT 120)
    endif()
    if(TARGET aa_gpu_import)
        add_executable(aa_gpu_import_test tests/consumer/gpu/dmabuf_attributes_test.cpp
            tests/display/zero_copy_presenter_test.cpp)
        target_link_libraries(aa_gpu_import_test PRIVATE aa_gpu_import GTest::gtest_main)
        set_target_properties(aa_gpu_import_test PROPERTIES
            CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
        list(APPEND AA_GPU_VIDEO_TARGETS aa_gpu_import_test)
        add_test(NAME consumer_gpu_import_and_presenter COMMAND aa_gpu_import_test)
        set_tests_properties(consumer_gpu_import_and_presenter PROPERTIES
            ENVIRONMENT "PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent" TIMEOUT 60)
    endif()
    # Jetson hardware tests of the real backend; every case skips without
    # AA_GPU_HW_TESTS=1. Not registered with ctest: they need the decoder, the
    # desktop session's EGL (DISPLAY) and nothing else using the machine.
    if(AA_ENABLE_GPU_V4L2 AND TARGET aa_gpu_import AND TARGET aareceiver-consumer-gpu-v4l2)
        add_executable(aa_gpu_hw_test tests/consumer/gpu/hardware/zero_copy_hw_test.cpp)
        target_link_libraries(aa_gpu_hw_test PRIVATE aareceiver-consumer-gpu-v4l2 aa_gpu_import GTest::gtest_main)
        # #354: the nvdec_cpu path (DecodeHelper) after zero copy, in one process.
        if(TARGET aareceiver-consumer)
            target_link_libraries(aa_gpu_hw_test PRIVATE aareceiver-consumer)
            target_compile_definitions(aa_gpu_hw_test PRIVATE AA_GPU_HW_NVDEC_CPU=1)
        endif()
        target_include_directories(aa_gpu_hw_test PRIVATE tools/gpu-layout-probe src/consumer/v4l2_adapter)
        target_compile_definitions(aa_gpu_hw_test PRIVATE
            AA_GPU_TEST_FIXTURE_720P="${CMAKE_SOURCE_DIR}/tests/fixtures/media/h264_720p30_baseline_90f.h264")
        set_target_properties(aa_gpu_hw_test PROPERTIES
            CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
        list(APPEND AA_GPU_VIDEO_TARGETS aa_gpu_hw_test)
    endif()
    # The committed known IDRs decode (in software) to the C++ pattern; skipped
    # (77) without GStreamer software decoders.
    add_test(NAME consumer_gpu_known_idr
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/gpu-known-idr/generate.py"
                --verify "${CMAKE_SOURCE_DIR}/src/consumer/gpu/known_idr")
    set_tests_properties(consumer_gpu_known_idr PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77
        ENVIRONMENT "PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent")
    # Pure fake-clock and fake-backend tests; no audio, display or device.
    add_test(NAME consumer_gpu_backend COMMAND aa_consumer_gpu_test)
    set_tests_properties(consumer_gpu_backend PROPERTIES
        ENVIRONMENT "PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent"
        TIMEOUT 60)
    add_executable(aa_hardware_clips_test tests/consumer/gpu/hardware/hardware_clips_test.cpp)
    target_link_libraries(aa_hardware_clips_test PRIVATE GTest::gtest_main)
    target_include_directories(aa_hardware_clips_test PRIVATE include tools/gpu-layout-probe)
    target_compile_definitions(aa_hardware_clips_test PRIVATE
        AA_GPU_TEST_FIXTURE_720P="${CMAKE_SOURCE_DIR}/tests/fixtures/media/h264_720p30_baseline_90f.h264")
    set_target_properties(aa_hardware_clips_test PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    list(APPEND AA_GPU_VIDEO_TARGETS aa_hardware_clips_test)
    add_test(NAME consumer_gpu_hardware_clips COMMAND aa_hardware_clips_test)
    set_tests_properties(consumer_gpu_hardware_clips PROPERTIES
        ENVIRONMENT "PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent"
        TIMEOUT 120)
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
