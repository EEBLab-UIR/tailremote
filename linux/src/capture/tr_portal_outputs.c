#include "tr_portal_geometry.h"

#ifdef TAILREMOTE_HAS_PORTAL
#include "xdg-output-unstable-v1-client-protocol.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

#define MAX_GUARD_OUTPUTS 64

typedef struct {
    struct wl_output *output;
    uint32_t version;
    struct zxdg_output_v1 *xdg;
    tr_portal_geometry_t geometry;
} output_t;

struct tr_portal_outputs {
    struct wl_display *display;
    struct wl_registry *registry;
    struct zxdg_output_manager_v1 *manager;
    uint32_t manager_id;
    bool failed;
    output_t outputs[MAX_GUARD_OUTPUTS];
};

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sync_done(void *data, struct wl_callback *cb, uint32_t serial) {
    (void)cb;
    (void)serial;
    *(bool *)data = true;
}

static const struct wl_callback_listener sync_listener = { .done = sync_done };

/* Each input checks a fresh compositor snapshot. Never wait unboundedly for a frozen desktop. */
static bool guarded_roundtrip(struct tr_portal_outputs *outputs) {
    if (!outputs || outputs->failed) return false;
    bool done = false;
    struct wl_callback *cb = wl_display_sync(outputs->display);
    if (!cb) return false;
    wl_callback_add_listener(cb, &sync_listener, &done);
    int64_t deadline = monotonic_ms() + 300;
    while (!done) {
        if (wl_display_dispatch_pending(outputs->display) < 0) break;
        if (done) break;
        struct pollfd pollfd = { .fd = wl_display_get_fd(outputs->display), .events = POLLIN };
        if (wl_display_flush(outputs->display) < 0) {
            if (errno != EAGAIN) break;
            pollfd.events |= POLLOUT;
        }
        int64_t left = deadline - monotonic_ms();
        if (left <= 0) break;
        int rc = poll(&pollfd, 1, (int)left);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || (pollfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if ((pollfd.revents & POLLIN) && wl_display_dispatch(outputs->display) < 0) break;
    }
    wl_callback_destroy(cb);
    if (!done) outputs->failed = true;
    return done && !outputs->failed;
}

static void geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                     int32_t physical_width, int32_t physical_height, int32_t subpixel,
                     const char *make, const char *model, int32_t transform) {
    (void)data; (void)output; (void)x; (void)y; (void)physical_width; (void)physical_height;
    (void)subpixel; (void)make; (void)model; (void)transform;
}
static void mode(void *data, struct wl_output *output, uint32_t flags, int32_t w,
                 int32_t h, int32_t refresh) {
    (void)data; (void)output; (void)flags; (void)w; (void)h; (void)refresh;
}
static void done(void *data, struct wl_output *output) { (void)data; (void)output; }
static void scale(void *data, struct wl_output *output, int32_t factor) {
    (void)data; (void)output; (void)factor;
}
static const struct wl_output_listener output_listener = {
    .geometry = geometry, .mode = mode, .done = done, .scale = scale,
};

static void logical_position(void *data, struct zxdg_output_v1 *obj, int32_t x, int32_t y) {
    (void)obj;
    output_t *o = data;
    o->geometry.x = x;
    o->geometry.y = y;
    o->geometry.positioned = true;
}
static void logical_size(void *data, struct zxdg_output_v1 *obj, int32_t w, int32_t h) {
    (void)obj;
    output_t *o = data;
    o->geometry.width = w;
    o->geometry.height = h;
    o->geometry.sized = w > 0 && h > 0;
}
static void logical_done(void *data, struct zxdg_output_v1 *obj) { (void)data; (void)obj; }
static void logical_name(void *data, struct zxdg_output_v1 *obj, const char *name) {
    (void)data; (void)obj; (void)name;
}
static void logical_description(void *data, struct zxdg_output_v1 *obj, const char *description) {
    (void)data; (void)obj; (void)description;
}
static const struct zxdg_output_v1_listener xdg_listener = {
    .logical_position = logical_position, .logical_size = logical_size,
    .done = logical_done, .name = logical_name, .description = logical_description,
};

static void bind_xdg(struct tr_portal_outputs *outputs, output_t *o) {
    if (!outputs->manager || !o->output || o->xdg) return;
    o->xdg = zxdg_output_manager_v1_get_xdg_output(outputs->manager, o->output);
    if (!o->xdg) { outputs->failed = true; return; }
    zxdg_output_v1_add_listener(o->xdg, &xdg_listener, o);
}

static void global(void *data, struct wl_registry *reg, uint32_t name, const char *interface,
                   uint32_t version) {
    struct tr_portal_outputs *outputs = data;
    if (strcmp(interface, wl_output_interface.name) == 0) {
        for (size_t i = 0; i < MAX_GUARD_OUTPUTS; ++i) {
            output_t *o = &outputs->outputs[i];
            if (o->output) continue;
            o->geometry.id = name;
            /* v2 has done/scale; xdg-output v3 completion relies on wl_output.done. */
            o->version = version < 2 ? version : 2;
            o->output = wl_registry_bind(reg, name, &wl_output_interface, o->version);
            if (!o->output) { outputs->failed = true; return; }
            wl_output_add_listener(o->output, &output_listener, o);
            bind_xdg(outputs, o);
            return;
        }
        outputs->failed = true;
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        if (outputs->manager) return;
        uint32_t use_version = version < 2 ? version : 2;
        outputs->manager = wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface, use_version);
        outputs->manager_id = name;
        if (!outputs->manager) { outputs->failed = true; return; }
        for (size_t i = 0; i < MAX_GUARD_OUTPUTS; ++i) bind_xdg(outputs, &outputs->outputs[i]);
    }
}

static void drop_output(output_t *o) {
    if (o->xdg) zxdg_output_v1_destroy(o->xdg);
    if (o->output) wl_output_destroy(o->output);
    memset(o, 0, sizeof(*o));
}

static void global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    struct tr_portal_outputs *outputs = data;
    if (name == outputs->manager_id) { outputs->failed = true; return; }
    for (size_t i = 0; i < MAX_GUARD_OUTPUTS; ++i) {
        output_t *o = &outputs->outputs[i];
        if (o->output && o->geometry.id == name) { drop_output(o); break; }
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = global, .global_remove = global_remove,
};

struct tr_portal_outputs *tr_portal_outputs_open(void) {
    struct tr_portal_outputs *outputs = calloc(1, sizeof(*outputs));
    if (!outputs) return NULL;
    outputs->display = wl_display_connect(NULL);
    if (outputs->display) outputs->registry = wl_display_get_registry(outputs->display);
    if (!outputs->registry) goto fail;
    wl_registry_add_listener(outputs->registry, &registry_listener, outputs);
    /* First sync discovers globals; the second collects output events after binding. */
    if (!guarded_roundtrip(outputs) || !outputs->manager || !guarded_roundtrip(outputs)) goto fail;
    return outputs;
fail:
    tr_portal_outputs_close(outputs);
    return NULL;
}

void tr_portal_outputs_close(struct tr_portal_outputs *outputs) {
    if (!outputs) return;
    for (size_t i = 0; i < MAX_GUARD_OUTPUTS; ++i) drop_output(&outputs->outputs[i]);
    if (outputs->manager) zxdg_output_manager_v1_destroy(outputs->manager);
    if (outputs->registry) wl_registry_destroy(outputs->registry);
    if (outputs->display) wl_display_disconnect(outputs->display);
    free(outputs);
}

bool tr_portal_outputs_select(struct tr_portal_outputs *outputs,
                              const tr_portal_geometry_t *authorized,
                              tr_portal_geometry_t *selected) {
    if (!guarded_roundtrip(outputs)) return false;
    tr_portal_geometry_t geometries[MAX_GUARD_OUTPUTS];
    size_t count = 0;
    for (size_t i = 0; i < MAX_GUARD_OUTPUTS; ++i) {
        const output_t *o = &outputs->outputs[i];
        if (!o->output) continue;
        if (!o->geometry.sized || !o->geometry.positioned) return false;
        geometries[count++] = o->geometry;
    }
    return tr_portal_geometry_choose(authorized, geometries, count, selected);
}

bool tr_portal_outputs_validate(struct tr_portal_outputs *outputs,
                                const tr_portal_geometry_t *selected) {
    if (!guarded_roundtrip(outputs)) return false;
    for (size_t i = 0; i < MAX_GUARD_OUTPUTS; ++i) {
        const output_t *o = &outputs->outputs[i];
        if (o->output && o->geometry.id == selected->id)
            return tr_portal_geometry_equal(selected, &o->geometry);
    }
    return false;
}
#endif
