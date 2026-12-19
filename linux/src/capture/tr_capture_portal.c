#include "tr_capture_internal.h"
#include "tr_capture_portal.h"
#include "tr_portal_geometry.h"

#include <stdlib.h>
#include <string.h>

bool tr_portal_is_display(const char *display_id) {
    return display_id && strcmp(display_id, TR_PORTAL_DISPLAY_ID) == 0;
}

#ifdef TAILREMOTE_HAS_PORTAL
#include <errno.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <math.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/buffers.h>
#include <spa/pod/builder.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define PORTAL_BUS "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define REMOTE_IFACE "org.freedesktop.portal.RemoteDesktop"
#define CAST_IFACE "org.freedesktop.portal.ScreenCast"
#define REQUEST_IFACE "org.freedesktop.portal.Request"
#define SESSION_IFACE "org.freedesktop.portal.Session"
#define FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define REQUEST_TIMEOUT_MS 5000
#define CONSENT_TIMEOUT_US (120 * G_USEC_PER_SEC)
#define FRAME_TIMEOUT_US (15 * G_USEC_PER_SEC)
#define GUARD_INTERVAL_US 250000
#define MAX_FRAME_AXIS 8192
#define PORTAL_KEYBOARD 1u
#define PORTAL_POINTER 2u
#define PORTAL_MONITOR 1u
#define PORTAL_CURSOR_HIDDEN 1u
#define PORTAL_CURSOR_EMBEDDED 2u

enum portal_state { PORTAL_PENDING, PORTAL_STREAMING, PORTAL_FAILED };

struct tr_portal_session {
    atomic_uint refs;
    atomic_int state;
    pthread_mutex_t lock;
    GDBusConnection *bus;
    GMainContext *context;
    char *handle;
    uint32_t node;
    uint64_t serial;
    uint32_t devices;
    tr_portal_geometry_t authorized;
    tr_portal_geometry_t selected;
    struct tr_portal_outputs *outputs;
    bool geometry_verified;
    bool motion_valid;
};

static GVariant *empty_options(void) {
    return g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0);
}

static GDBusConnection *open_session_bus(void) {
    GError *error = NULL;
    gchar *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!address) { g_clear_error(&error); return NULL; }
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(
        address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                 G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_free(address);
    if (!bus) { g_clear_error(&error); return NULL; }
    g_dbus_connection_set_exit_on_close(bus, FALSE);
    return bus;
}

static uint32_t get_property(GDBusConnection *bus, const char *iface, const char *property) {
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bus, PORTAL_BUS, PORTAL_PATH,
        "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", iface, property),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &error);
    if (!reply) { g_clear_error(&error); return 0; }
    GVariant *wrapped = NULL;
    g_variant_get(reply, "(@v)", &wrapped);
    GVariant *inner = g_variant_get_variant(wrapped);
    uint32_t value = g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(inner) : 0;
    g_variant_unref(inner);
    g_variant_unref(wrapped);
    g_variant_unref(reply);
    return value;
}

int tr_portal_list_display(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    const char *type = getenv("XDG_SESSION_TYPE");
    if ((!type || strcmp(type, "wayland") != 0) && !getenv("WAYLAND_DISPLAY")) return -1;
    GDBusConnection *bus = open_session_bus();
    if (!bus) return -1;
    uint32_t sources = get_property(bus, CAST_IFACE, "AvailableSourceTypes");
    uint32_t devices = get_property(bus, REMOTE_IFACE, "AvailableDeviceTypes");
    g_dbus_connection_close_sync(bus, NULL, NULL);
    g_object_unref(bus);
    if (!(sources & PORTAL_MONITOR) || !(devices & (PORTAL_KEYBOARD | PORTAL_POINTER))) return -1;
    /* Choice is made in the host's consent dialog. Coordinates below are initial
       negotiation hints only; the host uses actual stream and logical geometry. */
    tr_display_t display = { .width = 1920, .height = 1080, .refresh_hz = 60,
                             .scale = 1.0f, .primary = true };
    snprintf(display.id, sizeof display.id, "%s", TR_PORTAL_DISPLAY_ID);
    snprintf(display.name, sizeof display.name, "%s", "Choose monitor on host (desktop consent)");
    out[0] = display;
    return 1;
}

tr_portal_session_t *tr_portal_create(void) {
    tr_portal_session_t *session = calloc(1, sizeof(*session));
    if (!session) return NULL;
    if (pthread_mutex_init(&session->lock, NULL) != 0) { free(session); return NULL; }
    atomic_init(&session->refs, 1);
    atomic_init(&session->state, PORTAL_PENDING);
    return session;
}

tr_portal_session_t *tr_portal_ref(tr_portal_session_t *session) {
    if (session) atomic_fetch_add(&session->refs, 1);
    return session;
}

void tr_portal_unref(tr_portal_session_t *session) {
    if (!session || atomic_fetch_sub(&session->refs, 1) != 1) return;
    pthread_mutex_destroy(&session->lock);
    free(session);
}

void tr_portal_cancel(tr_portal_session_t *session) {
    if (session) atomic_store(&session->state, PORTAL_FAILED);
}

const char *tr_portal_state(const tr_portal_session_t *session) {
    if (!session) return NULL;
    switch (atomic_load(&session->state)) {
        case PORTAL_PENDING: return "awaiting-consent";
        case PORTAL_STREAMING: return "streaming";
        default: return "closed";
    }
}

static bool stopped(const tr_portal_session_t *session) {
    return atomic_load(&session->state) == PORTAL_FAILED;
}

static void close_object(GDBusConnection *bus, const char *path, const char *iface) {
    if (!bus || !path || g_dbus_connection_is_closed(bus)) return;
    GVariant *reply = g_dbus_connection_call_sync(bus, PORTAL_BUS, path, iface, "Close",
        g_variant_new("()"), G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, 300, NULL, NULL);
    if (reply) g_variant_unref(reply);
}

typedef struct {
    bool done;
    uint32_t code;
    GVariant *results;
} response_t;

static void response_cb(GDBusConnection *bus, const gchar *sender, const gchar *path,
                        const gchar *iface, const gchar *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)signal;
    response_t *response = data;
    if (response->done) return;
    g_variant_get(parameters, "(u@a{sv})", &response->code, &response->results);
    response->done = true;
}

static char *new_token(void) {
    char *token = g_uuid_string_random();
    for (char *p = token; *p; ++p) if (*p == '-') *p = '_';
    char *prefixed = g_strconcat("tailremote_", token, NULL);
    g_free(token);
    return prefixed;
}

static char *expected_path(GDBusConnection *bus, const char *type, const char *token) {
    const char *unique_name = g_dbus_connection_get_unique_name(bus);
    if (!unique_name || unique_name[0] != ':') return NULL;
    char *sender = g_strdup(unique_name + 1);
    for (char *p = sender; *p; ++p) if (*p == '.') *p = '_';
    char *path = g_strdup_printf(PORTAL_PATH "/%s/%s/%s", type, sender, token);
    g_free(sender);
    return path;
}

/* Subscribe before sending the request, on the capture thread's private GLib
   context. Refuse legacy unexpected request paths so no response race is hidden. */
static GVariant *request(tr_portal_session_t *session, const char *iface, const char *method,
                         GVariant *parameters, const char *token) {
    if (stopped(session)) { g_variant_unref(g_variant_ref_sink(parameters)); return NULL; }
    char *path = expected_path(session->bus, "request", token);
    if (!path) { g_variant_unref(g_variant_ref_sink(parameters)); return NULL; }
    response_t response = {0};
    guint sub = g_dbus_connection_signal_subscribe(session->bus, PORTAL_BUS, REQUEST_IFACE,
        "Response", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, response_cb, &response, NULL);
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(session->bus, PORTAL_BUS, PORTAL_PATH,
        iface, method, parameters, G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
        REQUEST_TIMEOUT_MS, NULL, &error);
    bool matched = false;
    if (reply) {
        const char *returned = NULL;
        g_variant_get(reply, "(&o)", &returned);
        matched = returned && strcmp(returned, path) == 0;
        if (!matched) close_object(session->bus, returned, REQUEST_IFACE);
        g_variant_unref(reply);
    } else {
        fprintf(stderr, "[portal] %s failed: %s\n", method, error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    int64_t deadline = g_get_monotonic_time() + CONSENT_TIMEOUT_US;
    while (matched && !response.done && !stopped(session) &&
           !g_dbus_connection_is_closed(session->bus) && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(session->context, FALSE)) {}
        if (!response.done) g_usleep(20000);
    }
    g_dbus_connection_signal_unsubscribe(session->bus, sub);
    if (!matched || !response.done) close_object(session->bus, path, REQUEST_IFACE);
    g_free(path);
    if (!matched || !response.done || response.code != 0 || stopped(session)) {
        if (response.results) g_variant_unref(response.results);
        return NULL;
    }
    return response.results;
}

static void session_closed(GDBusConnection *bus, const gchar *sender, const gchar *path,
                           const gchar *iface, const gchar *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)signal; (void)parameters;
    tr_portal_cancel(data);
}

static int authorize(tr_portal_session_t *session, bool show_cursor, guint *close_subscription) {
    GVariantBuilder options;
    char *token = new_token();
    char *session_token = new_token();
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string(session_token));
    /* Predict the session path too, so if CreateSession is cancelled while in
       flight we can still close it. This private bus connection also closes it. */
    session->handle = expected_path(session->bus, "session", session_token);
    GVariant *result = request(session, REMOTE_IFACE, "CreateSession", g_variant_new("(a{sv})", &options), token);
    g_free(token);
    g_free(session_token);
    if (!result) return -1;
    const char *path = NULL;
    bool has_path = g_variant_lookup(result, "session_handle", "&s", &path) ||
                    g_variant_lookup(result, "session_handle", "&o", &path);
    bool valid_path = has_path && path && g_variant_is_object_path(path) && session->handle &&
                      strcmp(path, session->handle) == 0;
    g_variant_unref(result);
    if (!valid_path) return -1;
    *close_subscription = g_dbus_connection_signal_subscribe(session->bus, PORTAL_BUS, SESSION_IFACE,
        "Closed", session->handle, NULL, G_DBUS_SIGNAL_FLAGS_NONE, session_closed, session, NULL);

    token = new_token();
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    uint32_t available_devices = get_property(session->bus, REMOTE_IFACE, "AvailableDeviceTypes");
    uint32_t requested_devices = available_devices & (PORTAL_POINTER | PORTAL_KEYBOARD);
    if (!requested_devices) { g_free(token); g_variant_builder_clear(&options); return -1; }
    g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(requested_devices));
    result = request(session, REMOTE_IFACE, "SelectDevices",
        g_variant_new("(oa{sv})", session->handle, &options), token);
    g_free(token);
    if (!result) return -1;
    g_variant_unref(result);

    token = new_token();
    uint32_t cursor_modes = get_property(session->bus, CAST_IFACE, "AvailableCursorModes");
    uint32_t cursor = show_cursor && (cursor_modes & PORTAL_CURSOR_EMBEDDED)
        ? PORTAL_CURSOR_EMBEDDED : PORTAL_CURSOR_HIDDEN;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(PORTAL_MONITOR));
    g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    if (cursor_modes & cursor) g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(cursor));
    result = request(session, CAST_IFACE, "SelectSources",
        g_variant_new("(oa{sv})", session->handle, &options), token);
    g_free(token);
    if (!result) return -1;
    g_variant_unref(result);

    token = new_token();
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    result = request(session, REMOTE_IFACE, "Start", g_variant_new("(osa{sv})", session->handle, "", &options), token);
    g_free(token);
    if (!result) return -1;
    (void)g_variant_lookup(result, "devices", "u", &session->devices);
    GVariant *streams = g_variant_lookup_value(result, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (!streams || g_variant_n_children(streams) != 1) {
        if (streams) g_variant_unref(streams);
        g_variant_unref(result);
        return -1;
    }
    GVariant *properties = NULL;
    g_variant_get_child(streams, 0, "(u@a{sv})", &session->node, &properties);
    uint32_t source_type = PORTAL_MONITOR;
    (void)g_variant_lookup(properties, "source_type", "u", &source_type);
    session->authorized.sized = g_variant_lookup(properties, "size", "(ii)",
        &session->authorized.width, &session->authorized.height);
    session->authorized.positioned = g_variant_lookup(properties, "position", "(ii)",
        &session->authorized.x, &session->authorized.y);
    (void)g_variant_lookup(properties, "pipewire-serial", "t", &session->serial);
    g_variant_unref(properties);
    g_variant_unref(streams);
    g_variant_unref(result);
    if (source_type != PORTAL_MONITOR || !session->node) return -1;

    GUnixFDList *fd_list = NULL;
    GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(session->bus, PORTAL_BUS,
        PORTAL_PATH, CAST_IFACE, "OpenPipeWireRemote",
        g_variant_new("(o@a{sv})", session->handle, empty_options()), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, REQUEST_TIMEOUT_MS, NULL, &fd_list, NULL, NULL);
    if (!reply || !fd_list) {
        if (reply) g_variant_unref(reply);
        g_clear_object(&fd_list);
        return -1;
    }
    gint32 index;
    g_variant_get(reply, "(h)", &index);
    int fd = g_unix_fd_list_get(fd_list, index, NULL);
    g_variant_unref(reply);
    g_object_unref(fd_list);
    return fd;
}

static bool verify_geometry_locked(tr_portal_session_t *session) {
    if (!session->geometry_verified) return false;
    if (!tr_portal_outputs_validate(session->outputs, &session->selected)) {
        fprintf(stderr, "[portal] logical output changed; closing remote desktop session\n");
        tr_portal_cancel(session);
        session->motion_valid = false;
        return false;
    }
    return true;
}

static bool input_allowed_locked(tr_portal_session_t *session, uint32_t required) {
    return atomic_load(&session->state) == PORTAL_STREAMING &&
           (session->devices & required) && verify_geometry_locked(session);
}

/* Synchronous portal calls acknowledge input delivery before a subsequent
   button or key event. Any method error tears down this consent session. */
static bool notify_locked(tr_portal_session_t *session, const char *method, GVariant *params) {
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(session->bus, PORTAL_BUS, PORTAL_PATH,
        REMOTE_IFACE, method, params, G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, 250, NULL, &error);
    if (!reply) {
        fprintf(stderr, "[portal] remote input failed (%s); closing session\n", method);
        g_clear_error(&error);
        tr_portal_cancel(session);
        session->motion_valid = false;
        return false;
    }
    g_variant_unref(reply);
    return true;
}

void tr_portal_move(tr_portal_session_t *session, double nx, double ny) {
    if (!session) return;
    pthread_mutex_lock(&session->lock);
    session->motion_valid = false;
    double x, y;
    if (input_allowed_locked(session, PORTAL_POINTER) &&
        tr_portal_geometry_map(&session->authorized, nx, ny, &x, &y)) {
        session->motion_valid = notify_locked(session, "NotifyPointerMotionAbsolute",
            g_variant_new("(o@a{sv}udd)", session->handle, empty_options(), session->node, x, y));
    }
    pthread_mutex_unlock(&session->lock);
}

void tr_portal_button(tr_portal_session_t *session, uint32_t button, bool down) {
    if (!session || !button || button > INT32_MAX) return;
    pthread_mutex_lock(&session->lock);
    if (session->motion_valid && input_allowed_locked(session, PORTAL_POINTER)) {
        notify_locked(session, "NotifyPointerButton", g_variant_new("(o@a{sv}iu)",
            session->handle, empty_options(), (int32_t)button, (uint32_t)down));
    }
    pthread_mutex_unlock(&session->lock);
}

void tr_portal_scroll(tr_portal_session_t *session, double dx, double dy) {
    if (!session || !isfinite(dx) || !isfinite(dy) || (!dx && !dy)) return;
    pthread_mutex_lock(&session->lock);
    if (session->motion_valid && input_allowed_locked(session, PORTAL_POINTER)) {
        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&options, "{sv}", "finish", g_variant_new_boolean(TRUE));
        notify_locked(session, "NotifyPointerAxis", g_variant_new("(oa{sv}dd)", session->handle,
            &options, dx, dy));
    }
    pthread_mutex_unlock(&session->lock);
}

void tr_portal_key(tr_portal_session_t *session, uint32_t keycode, bool down) {
    if (!session || !keycode || keycode > INT32_MAX) return;
    pthread_mutex_lock(&session->lock);
    if (input_allowed_locked(session, PORTAL_KEYBOARD)) {
        notify_locked(session, "NotifyKeyboardKeycode", g_variant_new("(o@a{sv}iu)",
            session->handle, empty_options(), (int32_t)keycode, (uint32_t)down));
    }
    pthread_mutex_unlock(&session->lock);
}

typedef struct {
    tr_capture_t *cap;
    struct pw_main_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook listener;
    uint32_t width, height, format;
    uint8_t *pixels;
    size_t pixel_size;
    int64_t last_emit;
    bool has_frame;
} capture_stream_t;

static void stream_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error) {
    (void)old;
    capture_stream_t *capture = data;
    if (state == PW_STREAM_STATE_ERROR || (state == PW_STREAM_STATE_UNCONNECTED && capture->has_frame)) {
        if (error) fprintf(stderr, "[portal] PipeWire stream error: %s\n", error);
        tr_portal_cancel(capture->cap->portal);
    }
}

static void stream_format(void *data, uint32_t id, const struct spa_pod *param) {
    capture_stream_t *capture = data;
    if (!param || id != SPA_PARAM_Format) return;
    struct spa_video_info_raw info = {0};
    if (spa_format_video_raw_parse(param, &info) < 0) goto fail;
    uint32_t format;
    switch (info.format) {
        case SPA_VIDEO_FORMAT_BGRx: format = FOURCC('X','R','2','4'); break;
        case SPA_VIDEO_FORMAT_BGRA: format = FOURCC('A','R','2','4'); break;
        case SPA_VIDEO_FORMAT_RGBx: format = FOURCC('X','B','2','4'); break;
        case SPA_VIDEO_FORMAT_RGBA: format = FOURCC('A','B','2','4'); break;
        default: goto fail;
    }
    uint32_t w = info.size.width, h = info.size.height;
    if (!w || !h || w > MAX_FRAME_AXIS || h > MAX_FRAME_AXIS) goto fail;
    /* A format size change can invalidate compositor-to-stream coordinate mapping. */
    if (capture->has_frame && (w != capture->width || h != capture->height || format != capture->format)) goto fail;
    size_t bytes = (size_t)w * h * 4u;
    if (bytes != capture->pixel_size || !capture->pixels) {
        uint8_t *new_pixels = realloc(capture->pixels, bytes);
        if (!new_pixels) goto fail;
        capture->pixels = new_pixels;
        capture->pixel_size = bytes;
    }
    capture->width = w;
    capture->height = h;
    capture->format = format;
    uint8_t buffer[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    const struct spa_pod *params[] = {
        spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 16),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_size, SPA_POD_Int((int32_t)bytes),
            SPA_PARAM_BUFFERS_stride, SPA_POD_Int((int32_t)(w * 4u)),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd)))
    };
    if (pw_stream_update_params(capture->stream, params, 1) < 0) goto fail;
    return;
fail:
    fprintf(stderr, "[portal] unsupported or changed capture format; new consent required\n");
    tr_portal_cancel(capture->cap->portal);
}

static void emit_frame(capture_stream_t *capture, bool settle) {
    tr_portal_session_t *session = capture->cap->portal;
    if (!capture->has_frame || stopped(session) || atomic_load(&capture->cap->stop_req)) return;
    int64_t now = g_get_monotonic_time();
    capture->last_emit = now;
    int expected = PORTAL_PENDING;
    atomic_compare_exchange_strong(&session->state, &expected, PORTAL_STREAMING);
    if (stopped(session)) return;
    tr_frame_t frame = { .width = capture->width, .height = capture->height,
        .stride = capture->width * 4u, .drm_format = capture->format,
        .dmabuf_fd = -1, .shm_data = capture->pixels, .shm_size = capture->pixel_size,
        .pts_us = now, .is_settle = settle };
    capture->cap->on_frame(&frame, capture->cap->userdata);
}

static void stream_process(void *data) {
    capture_stream_t *capture = data;
    struct pw_buffer *buffer, *latest = NULL;
    /* Drain queued frames to newest to avoid building latency under load. */
    for (int i = 0; i < 32 && (buffer = pw_stream_dequeue_buffer(capture->stream)); ++i) {
        if (latest) pw_stream_queue_buffer(capture->stream, latest);
        latest = buffer;
    }
    if (!latest) return;
    struct spa_buffer *buf = latest->buffer;
    if (!buf || !capture->pixels || stopped(capture->cap->portal) || buf->n_datas != 1) goto done;
    struct spa_data *plane = &buf->datas[0];
    struct spa_chunk *chunk = plane->chunk;
    uint32_t row_bytes = capture->width * 4u;
    if (!chunk || !plane->data || (plane->type != SPA_DATA_MemPtr && plane->type != SPA_DATA_MemFd) ||
        (chunk->flags & (SPA_CHUNK_FLAG_CORRUPTED | SPA_CHUNK_FLAG_EMPTY)) || chunk->stride < (int32_t)row_bytes ||
        chunk->offset > plane->maxsize || chunk->size > plane->maxsize - chunk->offset) goto done;
    size_t needed = (size_t)(capture->height - 1u) * (uint32_t)chunk->stride + row_bytes;
    if (needed > chunk->size) goto done;
    const uint8_t *src = (const uint8_t *)plane->data + chunk->offset;
    for (uint32_t y = 0; y < capture->height; ++y)
        memcpy(capture->pixels + (size_t)y * row_bytes, src + (size_t)y * (uint32_t)chunk->stride, row_bytes);
    capture->has_frame = true;
    int fps = capture->cap->target_fps > 0 ? capture->cap->target_fps : 60;
    if (g_get_monotonic_time() - capture->last_emit >= G_USEC_PER_SEC / fps) emit_frame(capture, false);
done:
    pw_stream_queue_buffer(capture->stream, latest);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = stream_state, .param_changed = stream_format, .process = stream_process,
};

static bool stream_open(capture_stream_t *capture, int fd) {
    pw_init(NULL, NULL);
    capture->loop = pw_main_loop_new(NULL);
    if (!capture->loop) { close(fd); return false; }
    struct pw_loop *loop = pw_main_loop_get_loop(capture->loop);
    capture->context = pw_context_new(loop, NULL, 0);
    if (!capture->context) { close(fd); return false; }
    capture->core = pw_context_connect_fd(capture->context, fd, NULL, 0);
    if (!capture->core) return false; /* connect_fd owns fd even on error */
    struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL);
    if (!props) return false;
    tr_portal_session_t *session = capture->cap->portal;
    if (session->serial) pw_properties_setf(props, PW_KEY_TARGET_OBJECT, "%llu", (unsigned long long)session->serial);
    capture->stream = pw_stream_new(capture->core, "TailRemote portal capture", props);
    if (!capture->stream) return false;
    pw_stream_add_listener(capture->stream, &capture->listener, &stream_events, capture);
    uint8_t bytes[1024];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof bytes);
    struct spa_rectangle def_size = SPA_RECTANGLE(1920, 1080), min_size = SPA_RECTANGLE(1, 1);
    struct spa_rectangle max_size = SPA_RECTANGLE(MAX_FRAME_AXIS, MAX_FRAME_AXIS);
    int fps = capture->cap->target_fps > 0 ? capture->cap->target_fps : 60;
    if (fps > 120) fps = 120;
    struct spa_fraction def_fps = SPA_FRACTION((uint32_t)fps, 1), min_fps = SPA_FRACTION(0, 1);
    const struct spa_pod *params[] = {
        spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx,
                SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &def_fps))
    };
    return pw_stream_connect(capture->stream, PW_DIRECTION_INPUT, session->serial ? PW_ID_ANY : session->node,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_DONT_RECONNECT,
        params, 1) >= 0;
}

static void stream_close(capture_stream_t *capture) {
    if (capture->stream) { spa_hook_remove(&capture->listener); pw_stream_destroy(capture->stream); }
    if (capture->core) pw_core_disconnect(capture->core);
    if (capture->context) pw_context_destroy(capture->context);
    if (capture->loop) pw_main_loop_destroy(capture->loop);
    free(capture->pixels);
}

void tr_portal_run(tr_capture_t *cap) {
    tr_portal_session_t *session = cap->portal;
    if (!session) return;
    session->context = g_main_context_new();
    g_main_context_push_thread_default(session->context);
    guint close_subscription = 0;
    capture_stream_t capture = { .cap = cap };
    session->bus = open_session_bus();
    if (!session->bus || stopped(session)) goto done;
    int fd = authorize(session, atomic_load(&cap->show_cursor), &close_subscription);
    if (fd < 0) {
        fprintf(stderr, "[portal] desktop authorization declined or unavailable\n");
        goto done;
    }
    if (stopped(session)) { close(fd); goto done; }
    session->outputs = tr_portal_outputs_open();
    session->geometry_verified = tr_portal_outputs_select(session->outputs, &session->authorized, &session->selected);
    if (!session->geometry_verified)
        fprintf(stderr, "[portal] monitor geometry cannot be proved; remote input is disabled for this session\n");
    if (!stream_open(&capture, fd)) goto done;
    struct pw_loop *loop = pw_main_loop_get_loop(capture.loop);
    pw_loop_enter(loop);
    int64_t started = g_get_monotonic_time();
    int64_t last_guard = started;
    while (!stopped(session) && !atomic_load(&cap->stop_req) &&
           !g_dbus_connection_is_closed(session->bus)) {
        while (g_main_context_iteration(session->context, FALSE)) {}
        if (pw_loop_iterate(loop, 20) < 0) break;
        int64_t now = g_get_monotonic_time();
        if (!capture.has_frame && now - started > FRAME_TIMEOUT_US) break;
        if (now - last_guard >= GUARD_INTERVAL_US) {
            pthread_mutex_lock(&session->lock);
            if (session->geometry_verified) (void)verify_geometry_locked(session);
            pthread_mutex_unlock(&session->lock);
            last_guard = now;
        }
        /* The compositor may only emit on desktop damage. Reuse the last frame for
           keyframes, initial RTC connection and periodic static-screen keepalive. */
        bool settle = atomic_exchange(&cap->settle_req, false);
        if (capture.has_frame && (settle || now - capture.last_emit > G_USEC_PER_SEC)) emit_frame(&capture, settle);
    }
    pw_loop_leave(loop);
done:
    tr_portal_cancel(session);
    stream_close(&capture);
    pthread_mutex_lock(&session->lock);
    /* This releases held input devices as well as the screen recording session. */
    close_object(session->bus, session->handle, SESSION_IFACE);
    if (close_subscription) g_dbus_connection_signal_unsubscribe(session->bus, close_subscription);
    tr_portal_outputs_close(session->outputs);
    session->outputs = NULL;
    if (session->bus) {
        g_dbus_connection_close_sync(session->bus, NULL, NULL);
        g_clear_object(&session->bus);
    }
    g_clear_pointer(&session->handle, g_free);
    pthread_mutex_unlock(&session->lock);
    g_main_context_pop_thread_default(session->context);
    g_main_context_unref(session->context);
    session->context = NULL;
}

#else
int tr_portal_list_display(tr_display_t *out, int max_out) { (void)out; (void)max_out; return -1; }
tr_portal_session_t *tr_portal_create(void) { return NULL; }
tr_portal_session_t *tr_portal_ref(tr_portal_session_t *session) { return session; }
void tr_portal_unref(tr_portal_session_t *session) { (void)session; }
void tr_portal_cancel(tr_portal_session_t *session) { (void)session; }
const char *tr_portal_state(const tr_portal_session_t *session) { (void)session; return NULL; }
void tr_portal_run(tr_capture_t *cap) { (void)cap; }
void tr_portal_move(tr_portal_session_t *session, double nx, double ny) { (void)session; (void)nx; (void)ny; }
void tr_portal_button(tr_portal_session_t *session, uint32_t button, bool down) { (void)session; (void)button; (void)down; }
void tr_portal_scroll(tr_portal_session_t *session, double dx, double dy) { (void)session; (void)dx; (void)dy; }
void tr_portal_key(tr_portal_session_t *session, uint32_t keycode, bool down) { (void)session; (void)keycode; (void)down; }
#endif
