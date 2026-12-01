# SPDX-License-Identifier: GPL-3.0-or-later
# Host-only prototype. No display executable links this target.
if(CMAKE_CROSSCOMPILING)
    return()
endif()

find_package(Qt6 6.4 QUIET COMPONENTS Quick)
if(NOT TARGET Qt6::Quick)
    message(STATUS "Qt Quick unavailable. Skipping the mock video prototype.")
    return()
endif()
find_package(Threads REQUIRED)
add_library(aa_quick_video_prototype STATIC
    src/display/quick_video/MockFrameLease.cpp
    src/display/quick_video/qt_adapter/VideoItem.cpp)
target_include_directories(aa_quick_video_prototype PUBLIC src/display/quick_video)
target_link_libraries(aa_quick_video_prototype PUBLIC Qt6::Quick Threads::Threads)

add_executable(aa_quick_video_prototype_test tests/quick_video/video_item_test.cpp)
target_link_libraries(aa_quick_video_prototype_test PRIVATE aa_quick_video_prototype GTest::gtest)

foreach(target aa_quick_video_prototype aa_quick_video_prototype_test)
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

add_test(NAME display_quick_video_prototype COMMAND aa_quick_video_prototype_test)
set_tests_properties(display_quick_video_prototype PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;PULSE_SERVER=/nonexistent;PIPEWIRE_REMOTE=/nonexistent"
    TIMEOUT 30)
