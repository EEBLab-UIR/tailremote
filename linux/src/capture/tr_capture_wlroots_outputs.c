#include "tr_capture_wlroots_outputs.h"
#include "tr_capture_internal.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <wayland-client.h>

#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

typedef struct {
    uint32_t global;
    struct wl_output *output;
    struct zxdg_output_v1 *xdg_output;
    tr_display_t display;
    int32_t mode_width, mode_height;
    int32_t logical_width, logical_height;
    int32_t transform;
    int32_t scale;
    bool removed;
} output_state_t;

typedef struct {
    struct zxdg_output_manager_v1 *manager;
    output_state_t outputs[TR_MAX_OUTPUTS];
    int output_count;
    uint32_t screencopy_global;
} registry_state_t;

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel, const char *make,
                            const char *model, int32_t transform) {
    (void)output; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model;
    output_state_t *s = data;
    s->display.x = x;
    s->display.y = y;
    s->transform = transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh) {
    (void)output;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    output_state_t *s = data;
    s->mode_width = width;
    s->mode_height = height;
    s->display.refresh_hz = refresh > 0 ? (int32_t)(((int64_t)refresh + 500) / 1000) : 0;
}

static void output_done(void *data, struct wl_output *output) {
    (void)data; (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t scale) {
    (void)output;
    ((output_state_t *)data)->scale = scale > 0 ? scale : 1;
}

static void output_name(void *data, struct wl_output *output, const char *name) {
    (void)output;
    output_state_t *s = data;
    if (strlen(name) < sizeof(s->display.id))
        snprintf(s->display.id, sizeof(s->display.id), "%s", name);
}

static void output_description(void *data, struct wl_output *output, const char *description) {
    (void)output;
    output_state_t *s = data;
    snprintf(s->display.name, sizeof(s->display.name), "%s", description);
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done,
    .scale = output_scale, .name = output_name, .description = output_description,
};

static void xdg_position(void *data, struct zxdg_output_v1 *output, int32_t x, int32_t y) {
    (void)output;
    output_state_t *s = data;
    s->display.x = x;
    s->display.y = y;
}

static void xdg_size(void *data, struct zxdg_output_v1 *output, int32_t width, int32_t height) {
    (void)output;
    output_state_t *s = data;
    s->logical_width = width;
    s->logical_height = height;
}

static void xdg_done(void *data, struct zxdg_output_v1 *output) {
    (void)data; (void)output;
}

static void xdg_name(void *data, struct zxdg_output_v1 *output, const char *name) {
    /* Keep the wl_output v4 name, which the capture and pointer bindings use. */
    (void)data; (void)output; (void)name;
}

static void xdg_description(void *data, struct zxdg_output_v1 *output, const char *description) {
    (void)output;
    output_state_t *s = data;
    if (!s->display.name[0])
        snprintf(s->display.name, sizeof(s->display.name), "%s", description);
}

static const struct zxdg_output_v1_listener xdg_listener = {
    .logical_position = xdg_position, .logical_size = xdg_size, .done = xdg_done,
    .name = xdg_name, .description = xdg_description,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
    registry_state_t *s = data;
    if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        s->screencopy_global = name;
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0 && !s->manager) {
        s->manager = wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface,
                                      version < 3 ? version : 3);
    } else if (strcmp(interface, wl_output_interface.name) == 0 && version >= 4 &&
               s->output_count < TR_MAX_OUTPUTS) {
        output_state_t *o = &s->outputs[s->output_count];
        o->global = name;
        o->scale = 1;
        o->output = wl_registry_bind(registry, name, &wl_output_interface, 4);
        if (o->output) {
            wl_output_add_listener(o->output, &output_listener, o);
            ++s->output_count;
        }
    }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)registry;
    registry_state_t *s = data;
    if (s->screencopy_global == name) s->screencopy_global = 0;
    for (int i = 0; i < s->output_count; i++) {
        if (s->outputs[i].global == name) s->outputs[i].removed = true;
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_remove,
};

int tr_capture_list_wlroots_outputs(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    struct wl_display *connection = wl_display_connect(NULL);
    if (!connection) return -1;
    registry_state_t s = {0};
    struct wl_registry *registry = wl_display_get_registry(connection);
    int count = -1;
    if (!registry) goto done;
    wl_registry_add_listener(registry, &registry_listener, &s);
    if (wl_display_roundtrip(connection) < 0 || !s.screencopy_global) goto done;
    if (s.manager) {
        for (int i = 0; i < s.output_count; i++) {
            output_state_t *o = &s.outputs[i];
            if (o->removed) continue;
            o->xdg_output = zxdg_output_manager_v1_get_xdg_output(s.manager, o->output);
            if (o->xdg_output) zxdg_output_v1_add_listener(o->xdg_output, &xdg_listener, o);
        }
    }
    if (wl_display_roundtrip(connection) < 0 || !s.screencopy_global) goto done;

    count = 0;
    for (int i = 0; i < s.output_count && count < max_out; i++) {
        output_state_t *o = &s.outputs[i];
        if (o->removed || !o->display.id[0] || o->mode_width <= 0 || o->mode_height <= 0) continue;
        bool rotated = (o->transform & 1) != 0;
        o->display.width = rotated ? o->mode_height : o->mode_width;
        o->display.height = rotated ? o->mode_width : o->mode_height;
        o->display.scale = (float)o->scale;
        if (o->logical_width > 0 && o->logical_height > 0) {
            o->display.scale = (float)o->display.width / (float)o->logical_width;
        }
        if (!o->display.name[0])
            snprintf(o->display.name, sizeof(o->display.name), "%s", o->display.id);
        o->display.primary = count == 0;
        out[count++] = o->display;
    }

done:
    for (int i = 0; i < s.output_count; i++) {
        if (s.outputs[i].xdg_output) zxdg_output_v1_destroy(s.outputs[i].xdg_output);
        if (s.outputs[i].output) wl_output_release(s.outputs[i].output);
    }
    if (s.manager) zxdg_output_manager_v1_destroy(s.manager);
    if (registry) wl_registry_destroy(registry);
    wl_display_disconnect(connection);
    return count;
}
