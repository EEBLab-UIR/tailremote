#include "tr_encoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern unsigned tr_test_hw_probe_calls(void);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #x); \
    return 1; \
} } while (0)

static bool has_annexb_nal_type(const uint8_t *data, size_t size, unsigned wanted) {
    for (size_t i = 0; i + 4U < size; ++i) {
        size_t prefix = 0;
        if (i + 3U < size && data[i] == 0 && data[i + 1U] == 0 && data[i + 2U] == 1) prefix = 3;
        else if (data[i] == 0 && data[i + 1U] == 0 && data[i + 2U] == 0 && data[i + 3U] == 1) prefix = 4;
        if (prefix && i + prefix < size && (data[i + prefix] & 0x1fU) == wanted) return true;
    }
    return false;
}

typedef struct {
    uint32_t packets;
    uint32_t keyframes;
    size_t bytes;
    double encode_ms_total;
    bool has_sps;
    bool has_pps;
    bool has_idr;
} pkt_state_t;

static void on_packet(const tr_encoded_pkt_t *pkt, void *userdata) {
    pkt_state_t *state = (pkt_state_t *)userdata;
    if (!pkt || !pkt->data || pkt->size == 0) return;
    state->packets++;
    state->keyframes += pkt->is_keyframe ? 1U : 0U;
    state->has_sps |= has_annexb_nal_type(pkt->data, pkt->size, 7U);
    state->has_pps |= has_annexb_nal_type(pkt->data, pkt->size, 8U);
    state->has_idr |= has_annexb_nal_type(pkt->data, pkt->size, 5U);
    state->bytes += pkt->size;
    state->encode_ms_total += pkt->encode_ms;
}

static int encode_case(uint32_t src_w, uint32_t src_h, uint32_t enc_w, uint32_t enc_h,
                       uint32_t input_fps, uint32_t count, uint32_t expected_packets,
                       bool measure) {
    size_t bytes = (size_t)src_w * src_h * 4U;
    uint8_t *pixels = (uint8_t *)malloc(bytes);
    CHECK(pixels != NULL);
    for (uint32_t y = 0; y < src_h; ++y) {
        for (uint32_t x = 0; x < src_w; ++x) {
            size_t i = ((size_t)y * src_w + x) * 4U;
            pixels[i + 0U] = (uint8_t)(x ^ y);
            pixels[i + 1U] = (uint8_t)(x + y);
            pixels[i + 2U] = (uint8_t)(y * 3U);
            pixels[i + 3U] = 255;
        }
    }

    pkt_state_t state = {0};
    tr_encoder_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = TR_CODEC_H264;
    cfg.width = enc_w;
    cfg.height = enc_h;
    cfg.fps = input_fps;
    cfg.bitrate_bps = 4000000;
    cfg.h264_profile_idc = 100;
    tr_encoder_t *enc = tr_encoder_create(&cfg, on_packet, &state);
    CHECK(enc != NULL);
    CHECK(strcmp(tr_encoder_backend_name(enc), "x264_h264_1080p30") == 0);
    uint32_t output_w = 0, output_h = 0;
    tr_encoder_get_output_size(enc, &output_w, &output_h);
    CHECK(output_w <= enc_w && output_h <= enc_h);

    tr_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.width = src_w;
    frame.height = src_h;
    frame.stride = src_w * 4U;
    frame.drm_format = 0x34325258U; /* XRGB8888 */
    frame.shm_data = pixels;
    frame.shm_size = bytes;
    frame.dmabuf_fd = -1;
    frame.pts_us = 0;

    for (uint32_t i = 0; i < count; ++i) {
        frame.pts_us = (int64_t)i * 1000000LL / input_fps;
        CHECK(tr_encoder_encode(enc, &frame, i == 0) == 0);
    }
    CHECK(state.packets == expected_packets);
    CHECK(state.keyframes >= 1U);
    CHECK(state.has_sps && state.has_pps && state.has_idr);
    CHECK(state.bytes > 0U);
    CHECK(tr_encoder_set_bitrate(enc, 150000000U) == 0); /* clamped by x264 */

    tr_encoder_destroy(enc);
    free(pixels);
    if (measure && count > 0) {
        printf("x264 1080p30: %.2f ms/frame average over %u frames\n",
               state.encode_ms_total / (double)state.packets, state.packets);
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "auto";
    if (strcmp(mode, "hw-intel") == 0 || strcmp(mode, "hw-nvidia") == 0 ||
        strcmp(mode, "hw-fallback") == 0 || strcmp(mode, "dma-priority") == 0) {
        CHECK(setenv("TR_TEST_NVENC", "1", 1) == 0);
        CHECK(setenv("TR_TEST_VAAPI", "1", 1) == 0);
        CHECK(setenv("TR_TEST_VAAPI_VENDOR",
                     strcmp(mode, "hw-intel") == 0 ? "Intel UHD" : "NVIDIA VA-API",
                     1) == 0);
        if (strcmp(mode, "hw-fallback") == 0) CHECK(setenv("TR_TEST_NVENC_FAIL", "1", 1) == 0);
    }
    bool forced = strcmp(mode, "forced") == 0;
    if (forced) CHECK(setenv("TAILREMOTE_ENCODER", "x264", 1) == 0);
    else CHECK(unsetenv("TAILREMOTE_ENCODER") == 0);
    tr_encoder_probe_t probe;
    tr_encoder_probe(&probe);
    if (strcmp(mode, "hw-intel") == 0 || strcmp(mode, "hw-nvidia") == 0 ||
        strcmp(mode, "hw-fallback") == 0 || strcmp(mode, "dma-priority") == 0) {
        CHECK(probe.hardware_h264 && probe.hardware_hevc);
        CHECK(probe.software_h264);
        tr_encoder_cfg_t hw_cfg;
        memset(&hw_cfg, 0, sizeof(hw_cfg));
        hw_cfg.codec = TR_CODEC_H264;
        hw_cfg.width = 1280; hw_cfg.height = 720; hw_cfg.fps = 30;
        hw_cfg.prefer_dmabuf = strcmp(mode, "dma-priority") == 0;
        pkt_state_t hw_state = {0};
        tr_encoder_t *hw = tr_encoder_create(&hw_cfg, on_packet, &hw_state);
        CHECK(hw != NULL);
        const char *expected = (strcmp(mode, "hw-intel") == 0 ||
                                strcmp(mode, "hw-fallback") == 0 ||
                                strcmp(mode, "dma-priority") == 0) ? "vaapi_h264" : "nvenc_h264";
        CHECK(strcmp(tr_encoder_backend_name(hw), expected) == 0);
        CHECK(!tr_encoder_cpu_only_selected());
        tr_encoder_destroy(hw);
        puts("test_encoder_x264 hardware-selection: ok");
        return 0;
    }
    CHECK(probe.backend && strcmp(probe.backend, "x264") == 0);
    CHECK(probe.h264 && probe.software_h264);
    CHECK(!probe.hevc && !probe.hardware_h264 && !probe.hardware_hevc);
    CHECK(!tr_encoder_supports_hevc());

    CHECK(tr_encoder_cpu_only_selected());
    CHECK(tr_test_hw_probe_calls() == (forced ? 0U : 2U));
    CHECK(encode_case(640, 360, 320, 180, 30, 3, 3, false) == 0);
    CHECK(encode_case(1920, 1080, 1920, 1080, 30, 3, 3, true) == 0);
    CHECK(encode_case(640, 360, 320, 180, 60, 6, 3, false) == 0);

    tr_encoder_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = TR_CODEC_HEVC;
    cfg.width = 320;
    cfg.height = 180;
    cfg.fps = 30;
    pkt_state_t state = {0};
    CHECK(tr_encoder_create(&cfg, on_packet, &state) == NULL);

    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = TR_CODEC_H264;
    cfg.width = 3840;
    cfg.height = 2160;
    cfg.fps = 30;
    pkt_state_t downscaled_state = {0};
    tr_encoder_t *downscaled = tr_encoder_create(&cfg, on_packet, &downscaled_state);
    CHECK(downscaled != NULL);
    uint32_t actual_w = 0, actual_h = 0;
    tr_encoder_get_output_size(downscaled, &actual_w, &actual_h);
    CHECK(actual_w == 1920 && actual_h == 1080);
    size_t source_bytes = (size_t)3840U * 2160U * 4U;
    uint8_t *source = (uint8_t *)malloc(source_bytes);
    CHECK(source != NULL);
    memset(source, 128, source_bytes);
    tr_frame_t down_frame;
    memset(&down_frame, 0, sizeof(down_frame));
    down_frame.width = 3840;
    down_frame.height = 2160;
    down_frame.stride = 3840U * 4U;
    down_frame.drm_format = 0x34325258U;
    down_frame.shm_data = source;
    down_frame.shm_size = source_bytes;
    down_frame.dmabuf_fd = -1;
    down_frame.pts_us = 0;
    CHECK(tr_encoder_encode(downscaled, &down_frame, true) == 0);
    CHECK(downscaled_state.packets == 1U);
    CHECK(downscaled_state.has_sps && downscaled_state.has_pps && downscaled_state.has_idr);
    free(source);
    tr_encoder_destroy(downscaled);

    puts(forced ? "test_encoder_x264 forced: ok" : "test_encoder_x264 auto: ok");
    return 0;
}
