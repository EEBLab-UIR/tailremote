#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <x264.h>

#define TR_X264_MAX_DIM 8192U
#define TR_X264_MAX_WIDTH 1920U
#define TR_X264_MAX_HEIGHT 1080U
#define TR_X264_MAX_FPS 30U
#define TR_X264_MIN_BITRATE 150000U
#define TR_X264_MAX_BITRATE 50000000U

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

typedef struct {
    pthread_mutex_t lock;
    x264_t *encoder;
    x264_param_t params;
    uint8_t *scale_buf;
    size_t scale_cap;
    uint8_t *packet_buf;
    size_t packet_cap;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t input_fps;
    uint32_t bitrate_bps;
    uint64_t frame_index;
    int64_t last_pts_us;
    bool have_last_pts;
    tr_packet_cb on_pkt;
    void *userdata;
} tr_x264_ctx_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static uint32_t clamp_bitrate(uint32_t bps) {
    if (bps < TR_X264_MIN_BITRATE) return TR_X264_MIN_BITRATE;
    if (bps > TR_X264_MAX_BITRATE) return TR_X264_MAX_BITRATE;
    return bps;
}

static bool x264_set_bitrate(tr_x264_ctx_t *enc, uint32_t bitrate_bps) {
    uint32_t clamped = clamp_bitrate(bitrate_bps);
    x264_param_t updated = enc->params;
    updated.rc.i_bitrate = (int)((clamped + 500U) / 1000U);
    updated.rc.i_vbv_max_bitrate = updated.rc.i_bitrate;
    uint32_t vbv = (uint32_t)updated.rc.i_bitrate * 2U / (enc->fps ? enc->fps : 60U);
    if (vbv < 200U) vbv = 200U;
    if (vbv > 4000U) vbv = 4000U;
    updated.rc.i_vbv_buffer_size = (int)vbv;
    if (x264_encoder_reconfig(enc->encoder, &updated) < 0) return false;
    enc->params = updated;
    enc->bitrate_bps = clamped;
    return true;
}

void tr_x264_destroy(void *ctx_ptr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc) return;
    pthread_mutex_lock(&enc->lock);
    if (enc->encoder) {
        x264_encoder_close(enc->encoder);
        enc->encoder = NULL;
    }
    free(enc->scale_buf);
    free(enc->packet_buf);
    enc->scale_buf = NULL;
    enc->packet_buf = NULL;
    pthread_mutex_unlock(&enc->lock);
    pthread_mutex_destroy(&enc->lock);
    free(enc);
}

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->codec != TR_CODEC_H264 || cfg->width < 16U ||
        cfg->height < 16U || cfg->width > TR_X264_MAX_DIM || cfg->height > TR_X264_MAX_DIM ||
        (cfg->width & 1U) || (cfg->height & 1U)) {
        return NULL;
    }

    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) return NULL;
    if (pthread_mutex_init(&enc->lock, NULL) != 0) {
        free(enc);
        return NULL;
    }
    enc->width = cfg->width;
    enc->height = cfg->height;
    if (enc->width > TR_X264_MAX_WIDTH || enc->height > TR_X264_MAX_HEIGHT) {
        double sx = (double)TR_X264_MAX_WIDTH / enc->width;
        double sy = (double)TR_X264_MAX_HEIGHT / enc->height;
        double scale = sx < sy ? sx : sy;
        enc->width = (uint32_t)((double)enc->width * scale) & ~1U;
        enc->height = (uint32_t)((double)enc->height * scale) & ~1U;
        if (enc->width < 16U) enc->width = 16U;
        if (enc->height < 16U) enc->height = 16U;
        fprintf(stderr, "[x264] software H.264 scaled %ux%u to %ux%u (CPU limit)\n",
                cfg->width, cfg->height, enc->width, enc->height);
    }
    enc->input_fps = cfg->fps > 0U ? cfg->fps : 60U;
    enc->fps = enc->input_fps > TR_X264_MAX_FPS ? TR_X264_MAX_FPS : enc->input_fps;
    enc->bitrate_bps = clamp_bitrate(cfg->bitrate_bps ? cfg->bitrate_bps : 8000000U);
    enc->on_pkt = on_pkt;
    enc->userdata = userdata;

    if (x264_param_default_preset(&enc->params, "ultrafast", "zerolatency") < 0) {
        tr_x264_destroy(enc);
        return NULL;
    }
    enc->params.i_csp = X264_CSP_I420;
    enc->params.i_width = (int)enc->width;
    enc->params.i_height = (int)enc->height;
    enc->params.i_fps_num = enc->fps;
    enc->params.i_fps_den = 1;
    enc->params.b_annexb = 1;
    enc->params.b_repeat_headers = 1;
    enc->params.i_timebase_num = 1;
    enc->params.i_timebase_den = 1000000;
    enc->params.b_vfr_input = 0;
    enc->params.i_keyint_max = (int)(enc->fps * 10U);
    if (enc->params.i_keyint_max < 10) enc->params.i_keyint_max = 10;
    enc->params.i_keyint_min = (int)enc->fps;
    enc->params.i_log_level = X264_LOG_WARNING;
    enc->params.rc.i_rc_method = X264_RC_ABR;
    enc->params.rc.i_bitrate = (int)((enc->bitrate_bps + 500U) / 1000U);
    enc->params.rc.i_vbv_max_bitrate = enc->params.rc.i_bitrate;
    uint32_t vbv = (uint32_t)enc->params.rc.i_bitrate * 2U / enc->fps;
    if (vbv < 200U) vbv = 200U;
    if (vbv > 4000U) vbv = 4000U;
    enc->params.rc.i_vbv_buffer_size = (int)vbv;

    const char *profile = cfg->h264_profile_idc == 66 ? "baseline" :
                          cfg->h264_profile_idc == 77 ? "main" : "high";
    if (x264_param_apply_profile(&enc->params, profile) < 0) {
        tr_x264_destroy(enc);
        return NULL;
    }
    if (enc->input_fps > TR_X264_MAX_FPS) {
        fprintf(stderr, "[x264] limiting software H.264 output to %u fps (requested %u)\n",
                TR_X264_MAX_FPS, enc->input_fps);
    }
    enc->encoder = x264_encoder_open(&enc->params);
    if (!enc->encoder) {
        fprintf(stderr, "[x264] failed to initialize %ux%u H.264 encoder\n", enc->width, enc->height);
        tr_x264_destroy(enc);
        return NULL;
    }
    return enc;
}

static bool ensure_scale_buffer(tr_x264_ctx_t *enc) {
    size_t pixels = (size_t)enc->width * (size_t)enc->height;
    if (pixels > SIZE_MAX / 3U) return false;
    size_t need = pixels * 3U / 2U;
    if (enc->scale_cap >= need) return true;
    uint8_t *buf = (uint8_t *)realloc(enc->scale_buf, need);
    if (!buf) return false;
    enc->scale_buf = buf;
    enc->scale_cap = need;
    return true;
}

static void read_rgb(const tr_frame_t *frame, uint32_t x, uint32_t y,
                     bool bgr_bytes, uint8_t *r, uint8_t *g, uint8_t *b) {
    if (frame->y_invert) y = frame->height - 1U - y;
    const uint8_t *p = frame->shm_data + (size_t)y * frame->stride + (size_t)x * 4U;
    if (bgr_bytes) { *b = p[0]; *g = p[1]; *r = p[2]; }
    else { *r = p[0]; *g = p[1]; *b = p[2]; }
}

static int round_shift8(int value) {
    return value >= 0 ? (value + 128) / 256 : -((-value + 128) / 256);
}

static uint8_t clamp_byte(int value) {
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (uint8_t)value;
}

static void rgb_to_y(uint8_t r, uint8_t g, uint8_t b, uint8_t *y) {
    *y = clamp_byte(16 + round_shift8(47 * (int)r + 157 * (int)g + 16 * (int)b));
}

static void rgb_to_uv(int r, int g, int b, uint8_t *u, uint8_t *v) {
    *u = clamp_byte(128 + round_shift8(-26 * r - 87 * g + 112 * b));
    *v = clamp_byte(128 + round_shift8(112 * r - 102 * g - 10 * b));
}

static bool prepare_i420(tr_x264_ctx_t *enc, const tr_frame_t *frame, x264_picture_t *pic) {
    if (!frame || frame->is_dmabuf || !frame->shm_data || frame->width == 0 || frame->height == 0 ||
        frame->width > TR_X264_MAX_DIM || frame->height > TR_X264_MAX_DIM ||
        frame->width > UINT32_MAX / 4U || frame->stride < frame->width * 4U) return false;
    size_t min_size = (size_t)frame->stride * (size_t)(frame->height - 1U) +
                      (size_t)frame->width * 4U;
    if (frame->shm_size > 0 && frame->shm_size < min_size) return false;

    uint32_t format = frame->drm_format ? frame->drm_format : TR_DRM_FORMAT_XRGB8888;
    bool bgr_bytes = format == TR_DRM_FORMAT_XRGB8888 || format == TR_DRM_FORMAT_ARGB8888;
    bool rgb_bytes = format == TR_DRM_FORMAT_XBGR8888 || format == TR_DRM_FORMAT_ABGR8888;
    if (!bgr_bytes && !rgb_bytes) return false;
    if (!ensure_scale_buffer(enc)) return false;

    size_t y_size = (size_t)enc->width * enc->height;
    size_t c_size = y_size / 4U;
    uint8_t *y_plane = enc->scale_buf;
    uint8_t *u_plane = y_plane + y_size;
    uint8_t *v_plane = u_plane + c_size;

    for (uint32_t y = 0; y < enc->height; ++y) {
        uint32_t sy = (uint32_t)(((uint64_t)y * frame->height) / enc->height);
        for (uint32_t x = 0; x < enc->width; ++x) {
            uint32_t sx = (uint32_t)(((uint64_t)x * frame->width) / enc->width);
            uint8_t r, g, b;
            read_rgb(frame, sx, sy, bgr_bytes, &r, &g, &b);
            rgb_to_y(r, g, b, &y_plane[(size_t)y * enc->width + x]);
        }
    }

    for (uint32_t y = 0; y < enc->height; y += 2U) {
        uint32_t sy0 = (uint32_t)(((uint64_t)y * frame->height) / enc->height);
        uint32_t sy1 = (uint32_t)(((uint64_t)(y + 1U) * frame->height) / enc->height);
        for (uint32_t x = 0; x < enc->width; x += 2U) {
            uint32_t sx0 = (uint32_t)(((uint64_t)x * frame->width) / enc->width);
            uint32_t sx1 = (uint32_t)(((uint64_t)(x + 1U) * frame->width) / enc->width);
            uint8_t r, g, b;
            int rs = 0, gs = 0, bs = 0;
            read_rgb(frame, sx0, sy0, bgr_bytes, &r, &g, &b); rs += r; gs += g; bs += b;
            read_rgb(frame, sx1, sy0, bgr_bytes, &r, &g, &b); rs += r; gs += g; bs += b;
            read_rgb(frame, sx0, sy1, bgr_bytes, &r, &g, &b); rs += r; gs += g; bs += b;
            read_rgb(frame, sx1, sy1, bgr_bytes, &r, &g, &b); rs += r; gs += g; bs += b;
            uint8_t u, v;
            rgb_to_uv((rs + 2) / 4, (gs + 2) / 4, (bs + 2) / 4, &u, &v);
            size_t ci = (size_t)(y / 2U) * (enc->width / 2U) + x / 2U;
            u_plane[ci] = u;
            v_plane[ci] = v;
        }
    }

    pic->img.i_csp = X264_CSP_I420;
    pic->img.i_plane = 3;
    pic->img.plane[0] = y_plane;
    pic->img.plane[1] = u_plane;
    pic->img.plane[2] = v_plane;
    pic->img.i_stride[0] = (int)enc->width;
    pic->img.i_stride[1] = (int)(enc->width / 2U);
    pic->img.i_stride[2] = (int)(enc->width / 2U);
    return true;
}

static bool ensure_packet_buffer(tr_x264_ctx_t *enc, size_t need) {
    if (enc->packet_cap >= need) return true;
    size_t cap = enc->packet_cap ? enc->packet_cap : 65536U;
    while (cap < need) {
        if (cap > SIZE_MAX / 2U) return false;
        cap *= 2U;
    }
    uint8_t *buf = (uint8_t *)realloc(enc->packet_buf, cap);
    if (!buf) return false;
    enc->packet_buf = buf;
    enc->packet_cap = cap;
    return true;
}

int tr_x264_encode(void *ctx_ptr, const tr_frame_t *frame, bool force_idr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || !frame) return -1;
    pthread_mutex_lock(&enc->lock);

    if (!force_idr && frame->pts_us >= 0 && enc->have_last_pts &&
        frame->pts_us - enc->last_pts_us < (int64_t)(1000000U / enc->fps)) {
        pthread_mutex_unlock(&enc->lock);
        return 0;
    }
    if (frame->pts_us >= 0) {
        enc->last_pts_us = frame->pts_us;
        enc->have_last_pts = true;
    }

    x264_picture_t pic_in, pic_out;
    x264_picture_init(&pic_in);
    if (!prepare_i420(enc, frame, &pic_in)) {
        pthread_mutex_unlock(&enc->lock);
        return -1;
    }
    pic_in.i_pts = frame->pts_us >= 0
        ? frame->pts_us
        : (int64_t)((enc->frame_index * 1000000ULL) / (enc->fps ? enc->fps : 60U));
    enc->frame_index++;
    pic_in.i_type = force_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;
    x264_picture_init(&pic_out);

    x264_nal_t *nals = NULL;
    int nal_count = 0;
    double t0 = mono_ms();
    int payload_size = x264_encoder_encode(enc->encoder, &nals, &nal_count, &pic_in, &pic_out);
    double encode_ms = mono_ms() - t0;
    if (payload_size < 0) {
        pthread_mutex_unlock(&enc->lock);
        return -1;
    }
    if (payload_size == 0 || nal_count <= 0) {
        pthread_mutex_unlock(&enc->lock);
        return 0;
    }

    size_t total = 0;
    for (int i = 0; i < nal_count; ++i) {
        if (nals[i].i_payload <= 0 || (size_t)nals[i].i_payload > SIZE_MAX - total) {
            pthread_mutex_unlock(&enc->lock);
            return -1;
        }
        total += (size_t)nals[i].i_payload;
    }
    if (!ensure_packet_buffer(enc, total)) {
        pthread_mutex_unlock(&enc->lock);
        return -1;
    }
    size_t off = 0;
    bool keyframe = false;
    for (int i = 0; i < nal_count; ++i) {
        memcpy(enc->packet_buf + off, nals[i].p_payload, (size_t)nals[i].i_payload);
        off += (size_t)nals[i].i_payload;
        if (nals[i].i_type == NAL_SLICE_IDR) keyframe = true;
    }

    tr_encoded_pkt_t pkt;
    pkt.data = enc->packet_buf;
    pkt.size = total;
    pkt.pts_us = frame->pts_us >= 0 ? frame->pts_us : pic_out.i_pts;
    pkt.is_keyframe = keyframe;
    pkt.encode_ms = encode_ms;
    enc->on_pkt(&pkt, enc->userdata);
    pthread_mutex_unlock(&enc->lock);
    return 0;
}

int tr_x264_set_bitrate(void *ctx_ptr, uint32_t bitrate_bps) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || bitrate_bps == 0U) return -1;
    pthread_mutex_lock(&enc->lock);
    bool ok = x264_set_bitrate(enc, bitrate_bps);
    pthread_mutex_unlock(&enc->lock);
    return ok ? 0 : -1;
}

const char *tr_x264_backend_name(const void *ctx_ptr) {
    (void)ctx_ptr;
    return "x264_h264_1080p30";
}

void tr_x264_output_size(const void *ctx_ptr, uint32_t *width, uint32_t *height) {
    const tr_x264_ctx_t *enc = (const tr_x264_ctx_t *)ctx_ptr;
    if (!enc) return;
    if (width) *width = enc->width;
    if (height) *height = enc->height;
}

bool tr_x264_supports_hevc(void) {
    return false;
}

bool tr_x264_probe(void) {
    return true;
}
