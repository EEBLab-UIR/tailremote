#include "capture/tr_capture_wlroots_outputs.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <wayland-server.h>

extern const struct wl_interface zwlr_screencopy_manager_v1_interface;
extern const struct wl_interface zxdg_output_manager_v1_interface;
extern const struct wl_interface zxdg_output_v1_interface;

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed: %s\n", #expr); abort(); } } while (0)

static void destroy_resource(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_output_interface output_implementation = { .release = destroy_resource };

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *resource = wl_resource_create(client, &wl_output_interface, version, id);
    CHECK(resource);
    wl_resource_set_implementation(resource, &output_implementation, data, NULL);
    int index = *(int *)data;
    wl_output_send_geometry(resource, index ? -900 : 0, 0, 500, 300,
                            WL_OUTPUT_SUBPIXEL_UNKNOWN, "test", "monitor",
                            index ? WL_OUTPUT_TRANSFORM_90 : WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT, 2880, 1800, 59940);
    wl_output_send_scale(resource, 2);
    wl_output_send_name(resource, index ? "DP-2" : "DP-1");
    wl_output_send_description(resource, index ? "Rotated test monitor" : "Test monitor");
    wl_output_send_done(resource);
}

static void bind_screencopy(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)client; (void)data; (void)version; (void)id;
    /* Discovery only observes the global. It must never bind/start a share. */
    abort();
}

static void get_xdg_output(struct wl_client *client, struct wl_resource *manager,
                           uint32_t id, struct wl_resource *output) {
    int index = *(int *)wl_resource_get_user_data(output);
    struct wl_resource *resource = wl_resource_create(client, &zxdg_output_v1_interface,
                                                       wl_resource_get_version(manager), id);
    CHECK(resource);
    static const struct { void (*destroy)(struct wl_client *, struct wl_resource *); }
        implementation = { destroy_resource };
    wl_resource_set_implementation(resource, &implementation, NULL, NULL);
    /* xdg-output opcodes: logical_position=0, logical_size=1. */
    wl_resource_post_event(resource, 0, index ? -1200 : 0, 0);
    wl_resource_post_event(resource, 1, index ? 1200 : 1920, index ? 1920 : 1200);
    wl_output_send_done(output);
}

static void bind_xdg_output_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *manager = wl_resource_create(client, &zxdg_output_manager_v1_interface, version, id);
    CHECK(manager);
    static const struct {
        void (*destroy)(struct wl_client *, struct wl_resource *);
        void (*get_xdg_output)(struct wl_client *, struct wl_resource *, uint32_t, struct wl_resource *);
    } implementation = { destroy_resource, get_xdg_output };
    wl_resource_set_implementation(manager, &implementation, NULL, NULL);
}

static void *run_server(void *data) {
    wl_display_run(data);
    return NULL;
}

static void check_registry(bool supports_capture) {
    struct wl_display *server = wl_display_create();
    CHECK(server);
    int first = 0, second = 1;
    CHECK(wl_global_create(server, &wl_output_interface, 4, &first, bind_output));
    CHECK(wl_global_create(server, &wl_output_interface, 4, &second, bind_output));
    CHECK(wl_global_create(server, &zxdg_output_manager_v1_interface, 3, NULL, bind_xdg_output_manager));
    if (supports_capture)
        CHECK(wl_global_create(server, &zwlr_screencopy_manager_v1_interface, 3, NULL, bind_screencopy));
    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    CHECK(wl_client_create(server, sockets[0]));
    char fd[32];
    snprintf(fd, sizeof(fd), "%d", sockets[1]);
    CHECK(setenv("WAYLAND_SOCKET", fd, 1) == 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, run_server, server) == 0);

    tr_display_t displays[2] = {0};
    int count = tr_capture_list_wlroots_outputs(displays, 2);
    if (!supports_capture) {
        CHECK(count == -1);
    } else {
        CHECK(count == 2);
        CHECK(displays[0].primary && !displays[1].primary);
        CHECK(!strcmp(displays[0].id, "DP-1") && !strcmp(displays[1].id, "DP-2"));
        CHECK(displays[0].width == 2880 && displays[0].height == 1800);
        CHECK(displays[1].width == 1800 && displays[1].height == 2880);
        CHECK(displays[1].x == -1200 && displays[1].y == 0);
        CHECK(fabsf(displays[1].scale - 1.5f) < 0.01f);
        CHECK(displays[0].refresh_hz == 60);
    }
    wl_display_terminate(server);
    pthread_join(thread, NULL);
    wl_display_destroy_clients(server);
    wl_display_destroy(server);
}

int main(void) {
    check_registry(true);
    check_registry(false);
    puts("generic wlroots discovery: named outputs, fractional scale, rotation, and missing protocol passed");
    return 0;
}
