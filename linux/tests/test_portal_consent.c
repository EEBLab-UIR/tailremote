/* Exercises portal permission lifecycle on a private mock D-Bus, without a display. */
#include "capture/tr_capture_internal.h"
#include "capture/tr_capture_portal.h"

#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>

#define MOCK_BUS "org.freedesktop.portal.Desktop"
#define MOCK_PATH "/org/freedesktop/portal/desktop"
#define MOCK_REMOTE "org.freedesktop.portal.RemoteDesktop"
#define MOCK_CAST "org.freedesktop.portal.ScreenCast"
#define MOCK_REQUEST "org.freedesktop.portal.Request"
#define MOCK_SESSION "org.freedesktop.portal.Session"

static const char introspection_xml[] =
    "<node>"
    "<interface name='" MOCK_REMOTE "'>"
    "<method name='CreateSession'><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
    "<method name='SelectDevices'><arg type='o' direction='in'/><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
    "<method name='Start'><arg type='o' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
    "<method name='NotifyPointerButton'><arg type='o' direction='in'/><arg type='a{sv}' direction='in'/><arg type='i' direction='in'/><arg type='u' direction='in'/></method>"
    "<property name='AvailableDeviceTypes' type='u' access='read'/>"
    "</interface>"
    "<interface name='" MOCK_CAST "'>"
    "<method name='SelectSources'><arg type='o' direction='in'/><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
    "<property name='AvailableSourceTypes' type='u' access='read'/>"
    "<property name='AvailableCursorModes' type='u' access='read'/>"
    "</interface>"
    "<interface name='" MOCK_REQUEST "'>"
    "<method name='Close'/>"
    "<signal name='Response'><arg type='u'/><arg type='a{sv}'/></signal>"
    "</interface>"
    "<interface name='" MOCK_SESSION "'><method name='Close'/></interface>"
    "</node>";

typedef struct {
    GTestDBus *test_bus;
    GDBusConnection *connection;
    GDBusNodeInfo *info;
    GMainContext *context;
    GMainLoop *loop;
    GMutex mutex;
    GCond cond;
    bool ready;
    atomic_uint create_count, select_count, start_count, close_count, request_close_count, input_count;
    atomic_bool hold_start;
} mock_t;

static char *mock_path(const char *sender, const char *kind, const char *token) {
    char *client = g_strdup(sender + 1);
    for (char *p = client; *p; ++p) if (*p == '.') *p = '_';
    char *path = g_strdup_printf(MOCK_PATH "/%s/%s/%s", kind, client, token);
    g_free(client);
    return path;
}

static void method_call(GDBusConnection *connection, const gchar *sender, const gchar *path,
                        const gchar *interface, const gchar *name, GVariant *parameters,
                        GDBusMethodInvocation *invocation, gpointer user_data);
static GVariant *get_property(GDBusConnection *connection, const gchar *sender, const gchar *path,
                              const gchar *interface, const gchar *name, GError **error,
                              gpointer user_data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)error; (void)user_data;
    if (strcmp(name, "AvailableSourceTypes") == 0) return g_variant_new_uint32(1);
    return g_variant_new_uint32(3);
}
static const GDBusInterfaceVTable mock_vtable = {
    .method_call = method_call, .get_property = get_property,
};

static void register_mock(mock_t *mock, const char *path, const char *interface) {
    GError *error = NULL;
    guint id = g_dbus_connection_register_object(mock->connection, path,
        g_dbus_node_info_lookup_interface(mock->info, interface), &mock_vtable, mock, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(id, !=, 0);
}

static void method_call(GDBusConnection *connection, const gchar *sender, const gchar *path,
                        const gchar *interface, const gchar *name, GVariant *parameters,
                        GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)path;
    mock_t *mock = user_data;
    if (strcmp(name, "Close") == 0) {
        if (strcmp(interface, MOCK_REQUEST) == 0) atomic_fetch_add(&mock->request_close_count, 1);
        else atomic_fetch_add(&mock->close_count, 1);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (strcmp(name, "NotifyPointerButton") == 0) {
        atomic_fetch_add(&mock->input_count, 1);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    GVariant *options = g_variant_get_child_value(parameters, g_variant_n_children(parameters) - 1);
    const char *token;
    g_assert_true(g_variant_lookup(options, "handle_token", "&s", &token));
    char *request = mock_path(sender, "request", token);
    GVariantBuilder results;
    g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
    guint response = 0;
    bool hold = false;
    if (strcmp(name, "CreateSession") == 0) {
        atomic_fetch_add(&mock->create_count, 1);
        const char *session_token;
        g_assert_true(g_variant_lookup(options, "session_handle_token", "&s", &session_token));
        char *session = mock_path(sender, "session", session_token);
        register_mock(mock, session, MOCK_SESSION);
        g_variant_builder_add(&results, "{sv}", "session_handle", g_variant_new_string(session));
        g_free(session);
    } else if (strcmp(name, "Start") == 0) {
        atomic_fetch_add(&mock->start_count, 1);
        response = 1; /* User refused. */
        hold = atomic_load(&mock->hold_start);
    } else {
        atomic_fetch_add(&mock->select_count, 1);
        if (strcmp(name, "SelectDevices") == 0) {
            uint32_t devices = 0;
            g_assert_true(g_variant_lookup(options, "types", "u", &devices));
            g_assert_cmpuint(devices, ==, 3);
        }
    }
    if (hold) {
        register_mock(mock, request, MOCK_REQUEST);
        g_variant_builder_clear(&results);
    } else {
        /* Deliberately emit before the method reply to check pre-subscription. */
        GError *error = NULL;
        bool ok = g_dbus_connection_emit_signal(connection, sender, request, MOCK_REQUEST,
            "Response", g_variant_new("(ua{sv})", response, &results), &error);
        g_assert_no_error(error);
        g_assert_true(ok);
    }
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", request));
    g_variant_unref(options);
    g_free(request);
}

static gpointer server_thread(gpointer data) {
    mock_t *mock = data;
    GError *error = NULL;
    mock->context = g_main_context_new();
    g_main_context_push_thread_default(mock->context);
    mock->loop = g_main_loop_new(mock->context, FALSE);
    mock->connection = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(mock->test_bus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(mock->connection);
    mock->info = g_dbus_node_info_new_for_xml(introspection_xml, &error);
    g_assert_no_error(error);
    register_mock(mock, MOCK_PATH, MOCK_REMOTE);
    register_mock(mock, MOCK_PATH, MOCK_CAST);
    GVariant *reply = g_dbus_connection_call_sync(mock->connection, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", MOCK_BUS, 0u), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
        5000, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(reply);
    g_variant_unref(reply);
    g_mutex_lock(&mock->mutex);
    mock->ready = true;
    g_cond_signal(&mock->cond);
    g_mutex_unlock(&mock->mutex);
    g_main_loop_run(mock->loop);
    g_dbus_connection_close_sync(mock->connection, NULL, NULL);
    g_object_unref(mock->connection);
    g_dbus_node_info_unref(mock->info);
    g_main_loop_unref(mock->loop);
    g_main_context_pop_thread_default(mock->context);
    g_main_context_unref(mock->context);
    return NULL;
}

static void no_frame(const tr_frame_t *frame, void *userdata) {
    (void)frame; (void)userdata;
    g_error("A denied portal session must never emit a frame");
}

static gpointer run_capture(gpointer data) { tr_portal_run(data); return NULL; }

static void setup_cap(tr_capture_t *cap) {
    memset(cap, 0, sizeof(*cap));
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->show_cursor, false);
    atomic_init(&cap->settle_req, false);
    cap->portal = tr_portal_create();
    cap->target_fps = 30;
    cap->on_frame = no_frame;
    g_assert_nonnull(cap->portal);
}

int main(void) {
    /* Private session bus prevents any calls to the real desktop. */
    mock_t mock = {0};
    mock.test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(mock.test_bus);
    g_setenv("XDG_SESSION_TYPE", "wayland", TRUE);
    g_mutex_init(&mock.mutex);
    g_cond_init(&mock.cond);
    GThread *server = g_thread_new("mock-portal", server_thread, &mock);
    g_mutex_lock(&mock.mutex);
    while (!mock.ready) g_cond_wait(&mock.cond, &mock.mutex);
    g_mutex_unlock(&mock.mutex);

    tr_display_t display;
    g_assert_cmpint(tr_portal_list_display(&display, 1), ==, 1);
    g_assert_cmpstr(display.id, ==, TR_PORTAL_DISPLAY_ID);
    g_assert_cmpuint(atomic_load(&mock.create_count), ==, 0); /* status must not prompt */
    tr_capture_t cap;
    setup_cap(&cap);
    g_assert_cmpstr(tr_portal_state(cap.portal), ==, "awaiting-consent");
    tr_portal_button(cap.portal, 272, true);
    tr_portal_run(&cap);
    g_assert_cmpstr(tr_portal_state(cap.portal), ==, "closed");
    tr_portal_button(cap.portal, 272, true);
    g_assert_cmpuint(atomic_load(&mock.create_count), ==, 1);
    g_assert_cmpuint(atomic_load(&mock.select_count), ==, 2);
    g_assert_cmpuint(atomic_load(&mock.start_count), ==, 1);
    g_assert_cmpuint(atomic_load(&mock.close_count), ==, 1);
    g_assert_cmpuint(atomic_load(&mock.input_count), ==, 0);
    tr_portal_unref(cap.portal);

    /* Cancelling while Start awaits host consent must close request and session. */
    setup_cap(&cap);
    atomic_store(&mock.hold_start, true);
    GThread *capture_thread = g_thread_new("mock-capture", run_capture, &cap);
    int64_t deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
    while (atomic_load(&mock.start_count) < 2 && g_get_monotonic_time() < deadline) g_usleep(1000);
    g_assert_cmpuint(atomic_load(&mock.start_count), ==, 2);
    tr_portal_cancel(cap.portal);
    g_thread_join(capture_thread);
    g_assert_cmpstr(tr_portal_state(cap.portal), ==, "closed");
    g_assert_cmpuint(atomic_load(&mock.start_count), ==, 2);
    g_assert_cmpuint(atomic_load(&mock.request_close_count), ==, 1);
    g_assert_cmpuint(atomic_load(&mock.close_count), ==, 2);
    tr_portal_unref(cap.portal);

    g_main_loop_quit(mock.loop);
    g_thread_join(server);
    g_test_dbus_down(mock.test_bus);
    g_object_unref(mock.test_bus);
    g_mutex_clear(&mock.mutex);
    g_cond_clear(&mock.cond);
    puts("portal denial, status and cancellation passed on isolated D-Bus");
    return 0;
}
