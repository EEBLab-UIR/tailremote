#include "tr_encoder.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static unsigned g_probe_calls;
static int g_nvenc_ctx;
static int g_vaapi_ctx;

static bool env_on(const char *name) {
    const char *v = getenv(name);
    return v && strcmp(v, "1") == 0;
}

unsigned tr_test_hw_probe_calls(void) { return g_probe_calls; }

void *tr_nvenc_create(const tr_encoder_cfg_t *cfg, tr_packet_cb cb, void *userdata) {
    (void)cfg; (void)cb; (void)userdata;
    return env_on("TR_TEST_NVENC") && !env_on("TR_TEST_NVENC_FAIL") ? &g_nvenc_ctx : NULL;
}
int tr_nvenc_encode(void *ctx, const tr_frame_t *frame, bool force_idr) {
    (void)ctx; (void)frame; (void)force_idr; return -1;
}
int tr_nvenc_set_bitrate(void *ctx, uint32_t bitrate_bps) {
    (void)ctx; (void)bitrate_bps; return -1;
}
const char *tr_nvenc_backend_name(const void *ctx) {
    return ctx == &g_nvenc_ctx ? "nvenc_h264" : "nvenc";
}
void tr_nvenc_destroy(void *ctx) { (void)ctx; }
bool tr_nvenc_supports_hevc(void) { return env_on("TR_TEST_NVENC"); }
bool tr_nvenc_probe(bool *h264, bool *hevc) {
    g_probe_calls++;
    bool present = env_on("TR_TEST_NVENC");
    if (h264) *h264 = present;
    if (hevc) *hevc = present;
    return present;
}

void *tr_vaapi_create(const tr_encoder_cfg_t *cfg, tr_packet_cb cb, void *userdata) {
    (void)cfg; (void)cb; (void)userdata;
    return env_on("TR_TEST_VAAPI") ? &g_vaapi_ctx : NULL;
}
int tr_vaapi_encode(void *ctx, const tr_frame_t *frame, bool force_idr) {
    (void)ctx; (void)frame; (void)force_idr; return -1;
}
int tr_vaapi_set_bitrate(void *ctx, uint32_t bitrate_bps) {
    (void)ctx; (void)bitrate_bps; return -1;
}
const char *tr_vaapi_backend_name(const void *ctx) {
    return ctx == &g_vaapi_ctx ? "vaapi_h264" : "vaapi";
}
void tr_vaapi_destroy(void *ctx) { (void)ctx; }
bool tr_vaapi_supports_hevc(void) { return env_on("TR_TEST_VAAPI"); }
bool tr_vaapi_probe(bool *h264, bool *hevc, char *vendor, size_t cap) {
    g_probe_calls++;
    bool present = env_on("TR_TEST_VAAPI");
    if (h264) *h264 = present;
    if (hevc) *hevc = present;
    if (vendor && cap) {
        const char *v = getenv("TR_TEST_VAAPI_VENDOR");
        snprintf(vendor, cap, "%s", v ? v : "");
    }
    return present;
}
