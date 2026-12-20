// SPDX-License-Identifier: Apache-2.0
// Subset of libnativewindow used by HWUI with an in-process host ANativeWindow.
#include <system/window.h>
#include <android/native_window.h>

namespace {
const char kWindowOwner = 0;

int query(ANativeWindow* w, int what) {
    int value = 0;
    int result = w->query(w, what, &value);
    return result == 0 ? value : result;
}

int64_t timing(ANativeWindow* w, int what) {
    int64_t value = 0;
    int result = w->perform(w, what, &value);
    return result == 0 ? value : result;
}
}  // namespace

extern "C" {
void ANativeWindow_acquire(ANativeWindow* w) { w->incStrong(&kWindowOwner); }
void ANativeWindow_release(ANativeWindow* w) { w->decStrong(&kWindowOwner); }
int32_t ANativeWindow_getWidth(ANativeWindow* w) { return query(w, NATIVE_WINDOW_WIDTH); }
int32_t ANativeWindow_getHeight(ANativeWindow* w) { return query(w, NATIVE_WINDOW_HEIGHT); }
int32_t ANativeWindow_getFormat(ANativeWindow* w) { return query(w, NATIVE_WINDOW_FORMAT); }
int64_t ANativeWindow_getLastDequeueStartTime(ANativeWindow* w) {
    return timing(w, NATIVE_WINDOW_GET_LAST_DEQUEUE_START);
}
int64_t ANativeWindow_getLastDequeueDuration(ANativeWindow* w) {
    return timing(w, NATIVE_WINDOW_GET_LAST_DEQUEUE_DURATION);
}
int64_t ANativeWindow_getLastQueueDuration(ANativeWindow* w) {
    return timing(w, NATIVE_WINDOW_GET_LAST_QUEUE_DURATION);
}
int ANativeWindow_setDequeueTimeout(ANativeWindow* w, int64_t timeout) {
    return w->perform(w, NATIVE_WINDOW_SET_DEQUEUE_TIMEOUT, timeout);
}
void ANativeWindow_tryAllocateBuffers(ANativeWindow* w) {
    if (w && query(w, NATIVE_WINDOW_IS_VALID) == 1) {
        w->perform(w, NATIVE_WINDOW_ALLOCATE_BUFFERS);
    }
}
}  // extern "C"
