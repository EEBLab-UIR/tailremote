#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern void *tr_nvenc_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_nvenc_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_nvenc_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_nvenc_backend_name(const void *ctx);
extern void tr_nvenc_destroy(void *ctx);
extern bool tr_nvenc_supports_hevc(void);
extern bool tr_nvenc_probe(bool *has_h264, bool *has_hevc);

#ifdef TAILREMOTE_HAS_VAAPI
extern void *tr_vaapi_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_vaapi_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_vaapi_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_vaapi_backend_name(const void *ctx);
extern void tr_vaapi_destroy(void *ctx);
extern bool tr_vaapi_supports_hevc(void);
extern bool tr_vaapi_probe(bool *has_h264, bool *has_hevc, char *vendor_out, size_t vendor_cap);
#endif
#ifdef TAILREMOTE_HAS_X264
extern void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_x264_backend_name(const void *ctx);
extern void tr_x264_destroy(void *ctx);
extern bool tr_x264_probe(void);
extern void tr_x264_output_size(const void *ctx, uint32_t *width, uint32_t *height);
#endif

typedef struct tr_encoder_ops {
    void *(*create)(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
    int (*encode)(void *ctx, const tr_frame_t *frame, bool force_idr);
    int (*set_bitrate)(void *ctx, uint32_t bitrate_bps);
    const char *(*backend_name)(const void *ctx);
    void (*destroy)(void *ctx);
    void (*output_size)(const void *ctx, uint32_t *width, uint32_t *height);
    const char *name;
} tr_encoder_ops_t;

static const tr_encoder_ops_t k_nvenc_ops = {
    .create = tr_nvenc_create, .encode = tr_nvenc_encode,
    .set_bitrate = tr_nvenc_set_bitrate, .backend_name = tr_nvenc_backend_name,
    .destroy = tr_nvenc_destroy, .output_size = NULL, .name = "nvenc",
};
#ifdef TAILREMOTE_HAS_VAAPI
static const tr_encoder_ops_t k_vaapi_ops = {
    .create = tr_vaapi_create, .encode = tr_vaapi_encode,
    .set_bitrate = tr_vaapi_set_bitrate, .backend_name = tr_vaapi_backend_name,
    .destroy = tr_vaapi_destroy, .output_size = NULL, .name = "vaapi",
};
#endif
#ifdef TAILREMOTE_HAS_X264
static const tr_encoder_ops_t k_x264_ops = {
    .create = tr_x264_create, .encode = tr_x264_encode,
    .set_bitrate = tr_x264_set_bitrate, .backend_name = tr_x264_backend_name,
    .destroy = tr_x264_destroy, .output_size = tr_x264_output_size, .name = "x264",
};
#endif

struct tr_encoder {
    const tr_encoder_ops_t *ops;
    void *impl;
    uint32_t output_width;
    uint32_t output_height;
};

typedef struct {
    bool nvenc_h264, nvenc_hevc;
    bool vaapi_h264, vaapi_hevc;
    bool x264_h264;
    char vaapi_vendor[64];
} tr_encoder_caps_t;

static tr_encoder_caps_t g_caps;
static pthread_once_t g_caps_once = PTHREAD_ONCE_INIT;

static bool x264_forced_by_env(void) {
    const char *v = getenv("TAILREMOTE_ENCODER");
    return v && strcasecmp(v, "x264") == 0;
}

static void probe_caps_once(void);

bool tr_encoder_cpu_only_selected(void) {
#ifdef TAILREMOTE_HAS_X264
    if (x264_forced_by_env()) return true;
    pthread_once(&g_caps_once, probe_caps_once);
    return g_caps.x264_h264 && !g_caps.nvenc_h264 && !g_caps.vaapi_h264;
#else
    return false;
#endif
}

static void probe_caps_once(void) {
    if (x264_forced_by_env()) {
#ifdef TAILREMOTE_HAS_X264
        g_caps.x264_h264 = tr_x264_probe();
#endif
        return;
    }
    (void)tr_nvenc_probe(&g_caps.nvenc_h264, &g_caps.nvenc_hevc);
#ifdef TAILREMOTE_HAS_VAAPI
    (void)tr_vaapi_probe(&g_caps.vaapi_h264, &g_caps.vaapi_hevc,
                         g_caps.vaapi_vendor, sizeof(g_caps.vaapi_vendor));
#endif
#ifdef TAILREMOTE_HAS_X264
    g_caps.x264_h264 = tr_x264_probe();
#endif
}

static bool vendor_is_intel_or_amd(const char *vendor) {
    if (!vendor) return false;
    return strcasestr(vendor, "intel") || strcasestr(vendor, "amd") ||
           strcasestr(vendor, "radeon") || strcasestr(vendor, "advanced micro devices");
}

static bool caps_support_codec(const char *backend, tr_codec_t codec) {
    if (strcmp(backend, "nvenc") == 0)
        return codec == TR_CODEC_HEVC ? g_caps.nvenc_hevc : g_caps.nvenc_h264;
    if (strcmp(backend, "vaapi") == 0)
        return codec == TR_CODEC_HEVC ? g_caps.vaapi_hevc : g_caps.vaapi_h264;
    if (strcmp(backend, "x264") == 0)
        return codec == TR_CODEC_H264 && g_caps.x264_h264;
    return false;
}

static void append_backend(const tr_encoder_ops_t **list, size_t *count,
                          const tr_encoder_ops_t *ops) {
    for (size_t i = 0; i < *count; ++i) if (list[i] == ops) return;
    if (*count < 3U) list[(*count)++] = ops;
}

static size_t backend_order(const tr_encoder_cfg_t *cfg, const tr_encoder_ops_t **out) {
    const tr_encoder_ops_t *preferred[3] = {0};
    size_t n = 0;
    if (x264_forced_by_env()) {
#ifdef TAILREMOTE_HAS_X264
        if (cfg->codec == TR_CODEC_H264) append_backend(preferred, &n, &k_x264_ops);
#endif
        size_t out_n = 0;
        for (size_t i = 0; i < n; ++i) {
            if (caps_support_codec(preferred[i]->name, cfg->codec)) out[out_n++] = preferred[i];
        }
        return out_n;
    }
#ifdef TAILREMOTE_HAS_VAAPI
    if (cfg->prefer_dmabuf) append_backend(preferred, &n, &k_vaapi_ops);
#endif
    if (vendor_is_intel_or_amd(g_caps.vaapi_vendor)) {
#ifdef TAILREMOTE_HAS_VAAPI
        append_backend(preferred, &n, &k_vaapi_ops);
#endif
        append_backend(preferred, &n, &k_nvenc_ops);
    } else {
        append_backend(preferred, &n, &k_nvenc_ops);
#ifdef TAILREMOTE_HAS_VAAPI
        append_backend(preferred, &n, &k_vaapi_ops);
#endif
    }
#ifdef TAILREMOTE_HAS_X264
    if (cfg->codec == TR_CODEC_H264) append_backend(preferred, &n, &k_x264_ops);
#endif

    size_t out_n = 0;
    for (size_t i = 0; i < n; ++i) {
        if (caps_support_codec(preferred[i]->name, cfg->codec)) out[out_n++] = preferred[i];
    }
    /* A capability probe is advisory; attempt compiled encoders after probe failure or staleness. */
    for (size_t i = 0; i < n; ++i) {
        bool duplicate = false;
        for (size_t j = 0; j < out_n; ++j) if (out[j] == preferred[i]) duplicate = true;
        if (!duplicate && (strcmp(preferred[i]->name, "x264") != 0 || cfg->codec == TR_CODEC_H264))
            out[out_n++] = preferred[i];
    }
    return out_n;
}

tr_encoder_t *tr_encoder_create(const tr_encoder_cfg_t *cfg,
                                tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt) return NULL;
    pthread_once(&g_caps_once, probe_caps_once);
    const tr_encoder_ops_t *order[3] = {0};
    size_t count = backend_order(cfg, order);
    for (size_t i = 0; i < count; ++i) {
        void *impl = order[i]->create(cfg, on_pkt, userdata);
        if (!impl) continue;
        tr_encoder_t *enc = (tr_encoder_t *)calloc(1, sizeof(*enc));
        if (!enc) {
            order[i]->destroy(impl);
            return NULL;
        }
        enc->ops = order[i];
        enc->impl = impl;
        enc->output_width = cfg->width;
        enc->output_height = cfg->height;
        if (enc->ops->output_size) {
            enc->ops->output_size(enc->impl, &enc->output_width, &enc->output_height);
        }
        return enc;
    }
    return NULL;
}

int tr_encoder_encode(tr_encoder_t *enc, const tr_frame_t *frame, bool force_idr) {
    return (!enc || !enc->ops || !enc->impl) ? -1 : enc->ops->encode(enc->impl, frame, force_idr);
}

int tr_encoder_set_bitrate(tr_encoder_t *enc, uint32_t bitrate_bps) {
    return (!enc || !enc->ops || !enc->impl) ? -1 : enc->ops->set_bitrate(enc->impl, bitrate_bps);
}

void tr_encoder_get_output_size(const tr_encoder_t *enc, uint32_t *width, uint32_t *height) {
    if (!enc) return;
    if (width) *width = enc->output_width;
    if (height) *height = enc->output_height;
}

const char *tr_encoder_backend_name(const tr_encoder_t *enc) {
    return (!enc || !enc->ops || !enc->impl) ? "none" : enc->ops->backend_name(enc->impl);
}

bool tr_encoder_supports_hevc(void) {
    pthread_once(&g_caps_once, probe_caps_once);
    return g_caps.nvenc_hevc || g_caps.vaapi_hevc;
}

void tr_encoder_probe(tr_encoder_probe_t *out) {
    if (!out) return;
    pthread_once(&g_caps_once, probe_caps_once);
    memset(out, 0, sizeof(*out));
    out->backend = "none";
    if (x264_forced_by_env()) {
        out->software_h264 = g_caps.x264_h264;
        out->h264 = g_caps.x264_h264;
        out->backend = g_caps.x264_h264 ? "x264" : "none";
        if (g_caps.x264_h264) snprintf(out->vendor, sizeof(out->vendor), "CPU (forced)");
        return;
    }
    out->hardware_h264 = g_caps.nvenc_h264 || g_caps.vaapi_h264;
    out->hardware_hevc = g_caps.nvenc_hevc || g_caps.vaapi_hevc;
    out->software_h264 = g_caps.x264_h264;
    out->h264 = out->hardware_h264 || out->software_h264;
    out->hevc = out->hardware_hevc;

    if (vendor_is_intel_or_amd(g_caps.vaapi_vendor) && (g_caps.vaapi_h264 || g_caps.vaapi_hevc)) {
        out->backend = "vaapi";
        snprintf(out->vendor, sizeof(out->vendor), "%s", g_caps.vaapi_vendor);
    } else if (g_caps.nvenc_h264 || g_caps.nvenc_hevc) {
        out->backend = "nvenc";
        snprintf(out->vendor, sizeof(out->vendor), "NVIDIA");
    } else if (g_caps.vaapi_h264 || g_caps.vaapi_hevc) {
        out->backend = "vaapi";
        snprintf(out->vendor, sizeof(out->vendor), "%s", g_caps.vaapi_vendor);
    } else if (g_caps.x264_h264) {
        out->backend = "x264";
        snprintf(out->vendor, sizeof(out->vendor), "CPU");
    }
}

void tr_encoder_destroy(tr_encoder_t *enc) {
    if (!enc) return;
    if (enc->ops && enc->impl) enc->ops->destroy(enc->impl);
    free(enc);
}
