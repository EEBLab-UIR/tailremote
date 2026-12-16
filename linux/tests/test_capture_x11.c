#include "../src/capture/tr_capture_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct { tr_capture_t cap; atomic_uint frames; uint32_t width, height; } test_state_t;

#define CHECK_OR_ABORT(cond) do { if (!(cond)) { \
    fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__); abort(); \
} } while (0)

static void on_frame(const tr_frame_t *frame, void *userdata) {
    test_state_t *s = userdata;
    CHECK_OR_ABORT(frame && frame->shm_data && !frame->is_dmabuf);
    CHECK_OR_ABORT(frame->stride >= frame->width * 4u);
    CHECK_OR_ABORT(frame->shm_size >= (size_t)frame->stride * frame->height);
    CHECK_OR_ABORT(frame->drm_format == 0x34325258u);
    s->width = frame->width;
    s->height = frame->height;
    atomic_fetch_add(&s->frames, 1u);
}

static void *stop_after_timeout(void *arg) {
    test_state_t *s = arg;
    struct timespec pause = { .tv_sec = 1, .tv_nsec = 0 };
    nanosleep(&pause, NULL);
    atomic_store(&s->cap.stop_req, true);
    return NULL;
}

int main(void) {
    if (!getenv("DISPLAY")) return 77;
    test_state_t s = {0};
    const char *display = getenv("TAILREMOTE_TEST_DISPLAY");
    if (display) snprintf(s.cap.display_id, sizeof(s.cap.display_id), "%s", display);
    s.cap.target_fps = 30;
    s.cap.on_frame = on_frame;
    s.cap.userdata = &s;
    atomic_init(&s.frames, 0u);
    atomic_init(&s.cap.stop_req, false);
    pthread_t timeout_thread;
    if (pthread_create(&timeout_thread, NULL, stop_after_timeout, &s) != 0) abort();
    tr_capture_x11_run(&s.cap);
    pthread_join(timeout_thread, NULL);
    unsigned frames = atomic_load(&s.frames);
    CHECK_OR_ABORT(frames >= 15);
    CHECK_OR_ABORT(s.width > 0 && s.height > 0);
    printf("X11 capture: %u frames/s approximately at %ux%u\n", frames, s.width, s.height);
    return 0;
}
