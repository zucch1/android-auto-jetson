// SPDX-License-Identifier: GPL-3.0-or-later
// Test-only LD_PRELOAD shim that mimics a decoder writing directly to stdout.
#include <cstdio>
#include <dlfcn.h>
#include <gst/gst.h>
#include <unistd.h>

extern "C" GstStateChangeReturn gst_element_set_state(GstElement* element, GstState state) {
    const auto set_state = reinterpret_cast<decltype(&gst_element_set_state)>(
        dlsym(RTLD_NEXT, "gst_element_set_state"));
    if (!set_state) return GST_STATE_CHANGE_FAILURE;

    if (state == GST_STATE_READY) {
        constexpr char message[] = "Test decoder: opening on stdout\n";
        if (write(STDOUT_FILENO, message, sizeof(message) - 1) != sizeof(message) - 1)
            return GST_STATE_CHANGE_FAILURE;
    }

    const auto result = set_state(element, state);
    if (state == GST_STATE_NULL && GST_IS_PIPELINE(element)) {
        std::fputs("Test decoder: closing on stdout\n", stdout);
    }
    return result;
}
