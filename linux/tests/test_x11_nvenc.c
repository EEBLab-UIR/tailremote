#include "../src/capture/tr_capture_internal.h"
#include "tr_encoder.h"

#include <stdio.h>
#include <stdlib.h>

typedef struct { tr_capture_t cap; tr_encoder_t *enc; int encode_rc; } test_state_t;

static void on_packet(const tr_encoded_pkt_t *pkt, void *userdata) {
    (void)userdata;
    if (!pkt || !pkt->data || pkt->size == 0) abort();
}

static void on_frame(const tr_frame_t *frame, void *userdata) {
    test_state_t *s = userdata;
    if (!s->enc) {
        tr_encoder_cfg_t cfg = { .codec = getenv("TAILREMOTE_TEST_HEVC") ? TR_CODEC_HEVC : TR_CODEC_H264, .width = frame->width,
            .height = frame->height, .fps = 30, .bitrate_bps = 5000000,
            .h264_profile_idc = 100 };
        s->enc = tr_encoder_create(&cfg, on_packet, s);
        if (!s->enc) s->encode_rc = -2;
    }
    if (s->enc) s->encode_rc = tr_encoder_encode(s->enc, frame, true);
    atomic_store(&s->cap.stop_req, true);
}

int main(void) {
    if (!getenv("DISPLAY") || !getenv("TAILREMOTE_TEST_NVENC")) return 77;
    test_state_t s = { .encode_rc = -1 };
    const char *display = getenv("TAILREMOTE_TEST_DISPLAY");
    if (display) snprintf(s.cap.display_id, sizeof(s.cap.display_id), "%s", display);
    s.cap.target_fps = 30;
    s.cap.on_frame = on_frame;
    s.cap.userdata = &s;
    atomic_init(&s.cap.stop_req, false);
    tr_capture_x11_run(&s.cap);
    if (!s.enc || s.encode_rc != 0) {
        fprintf(stderr, "X11/NVENC initialization or encode failed (encoder=%p rc=%d)\n", (void *)s.enc, s.encode_rc);
        if (s.enc) tr_encoder_destroy(s.enc);
        return 1;
    }
    printf("X11 frame encoded with %s\n", tr_encoder_backend_name(s.enc));
    tr_encoder_destroy(s.enc);
    return 0;
}
