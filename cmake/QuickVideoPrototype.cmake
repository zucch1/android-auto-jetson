# SPDX-License-Identifier: GPL-3.0-or-later
# Qt Quick presentation is built for the host reference display.
if(CMAKE_CROSSCOMPILING)
    return()
endif()

find_package(Qt6 6.4 REQUIRED COMPONENTS Quick Widgets)
find_package(PkgConfig REQUIRED)
pkg_check_modules(AA_EGL REQUIRED IMPORTED_TARGET egl)
find_package(Threads REQUIRED)
add_library(aa_quick_video STATIC
    src/display/quick_video/MockFrameLease.cpp
    src/display/quick_video/qt_adapter/VideoItem.cpp
    src/display/quick_video/qt_adapter/UploadNode.cpp)
target_include_directories(aa_quick_video PUBLIC src/display/quick_video include)
target_link_libraries(aa_quick_video PUBLIC Qt6::Quick Threads::Threads PRIVATE PkgConfig::AA_EGL)

add_executable(aa_quick_video_prototype_test
    tests/quick_video/video_item_test.cpp tests/quick_video/upload_test.cpp)
target_link_libraries(aa_quick_video_prototype_test PRIVATE
    aa_quick_video Qt6::Widgets GTest::gtest ${CMAKE_DL_LIBS})

# Route A's zero-copy node (docs/gpu-video.md §5), where the EGL import builds.
if(TARGET aa_gpu_import)
    target_sources(aa_quick_video PRIVATE
        src/display/quick_video/qt_adapter/PassGate.cpp
        src/display/quick_video/qt_adapter/ZeroCopyNode.cpp)
    target_link_libraries(aa_quick_video PUBLIC aa_gpu_import)
    target_compile_definitions(aa_quick_video PUBLIC AA_QUICK_VIDEO_ZERO_COPY=1)
endif()

foreach(target aa_quick_video aa_quick_video_prototype_test)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror)
    endif()
    if(AA_ENABLE_ASAN)
        target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address)
    endif()
endforeach()

add_test(NAME display_quick_video_prototype COMMAND aa_quick_video_prototype_test --gtest_filter=-UploadPixels.*)
set_tests_properties(display_quick_video_prototype PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent"
    TIMEOUT 30)

find_program(AA_XVFB_RUN xvfb-run)
find_program(AA_XAUTH xauth)
if(AA_XVFB_RUN AND AA_XAUTH)
    add_test(NAME display_quick_video_upload_pixels COMMAND "${AA_XVFB_RUN}" -a
        "$<TARGET_FILE:aa_quick_video_prototype_test>" --gtest_filter=UploadPixels.*)
    set_tests_properties(display_quick_video_upload_pixels PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=xcb;QT_QUICK_BACKEND=rhi;QSG_RHI_BACKEND=opengl;QSG_RENDER_LOOP=basic;LIBGL_ALWAYS_SOFTWARE=1;PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent"
        TIMEOUT 30)
endif()
