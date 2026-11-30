// SPDX-License-Identifier: GPL-3.0-or-later
// Interpose only the display's decoder pipeline. Each test owns the process
// and its private marker file. A wedge remains live until the process exits.
#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fault_is(const char *name) {
    const char *mode = getenv("AA_TEST_DECODE_FAULT");
    return mode != NULL && strcmp(mode, name) == 0;
}

static void wedge(void) {
    for (;;) {
        pause();
    }
}

GstStateChangeReturn gst_element_set_state(GstElement *element, GstState state) {
    typedef GstStateChangeReturn (*SetState)(GstElement *, GstState);
    SetState original = (SetState)dlsym(RTLD_NEXT, "gst_element_set_state");
    const int decoder = GST_IS_PIPELINE(element) &&
        g_strcmp0(GST_OBJECT_NAME(element), "aa_consumer_decode") == 0;
    if (decoder && state == GST_STATE_PLAYING && fault_is("open")) {
        wedge();
    }
    if (decoder && state == GST_STATE_NULL && fault_is("slow")) {
        struct timespec delay = {1, 300000000};
        while (nanosleep(&delay, &delay) == -1 && errno == EINTR) {
        }
        GstStateChangeReturn result = original(element, state);
        const char *marker = getenv("AA_TEST_DECODE_MARKER");
        if (marker != NULL) {
            FILE *ready = fopen(marker, "w");
            if (ready != NULL) {
                fclose(ready);
            }
        }
        return result;
    }
    return original(element, state);
}

GstSample *gst_app_sink_try_pull_sample(GstAppSink *sink, GstClockTime timeout) {
    typedef GstSample *(*Pull)(GstAppSink *, GstClockTime);
    Pull original = (Pull)dlsym(RTLD_NEXT, "gst_app_sink_try_pull_sample");
    const char *marker = getenv("AA_TEST_DECODE_MARKER");
    if (fault_is("warm") && marker != NULL && access(marker, F_OK) == 0) {
        wedge();
    }
    return original(sink, timeout);
}
