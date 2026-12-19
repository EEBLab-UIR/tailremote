#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_capture_internal.h"

#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/Xfixes.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    XImage *image;
    XShmSegmentInfo shm;
    bool attached;
} x11_buffer_t;

static int64_t x11_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

static void x11_buffer_destroy(Display *dpy, x11_buffer_t *b) {
    if (!b) return;
    if (b->attached) XShmDetach(dpy, &b->shm);
    if (b->image) {
        b->image->data = NULL;
        XDestroyImage(b->image);
    }
    if (b->shm.shmaddr && b->shm.shmaddr != (char *)-1) shmdt(b->shm.shmaddr);
    if (b->shm.shmid >= 0) shmctl(b->shm.shmid, IPC_RMID, NULL);
    memset(b, 0, sizeof(*b));
    b->shm.shmid = -1;
}

static bool x11_buffer_create(Display *dpy, Drawable root, int width, int height,
                              x11_buffer_t *b) {
    memset(b, 0, sizeof(*b));
    b->shm.shmid = -1;
    b->image = XShmCreateImage(dpy, DefaultVisual(dpy, DefaultScreen(dpy)),
                               (unsigned)DefaultDepth(dpy, DefaultScreen(dpy)),
                               ZPixmap, NULL, &b->shm, (unsigned)width, (unsigned)height);
    if (!b->image) return false;
    size_t bytes = (size_t)b->image->bytes_per_line * (size_t)b->image->height;
    b->shm.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
    if (b->shm.shmid < 0) { x11_buffer_destroy(dpy, b); return false; }
    b->shm.shmaddr = shmat(b->shm.shmid, NULL, 0);
    if (b->shm.shmaddr == (char *)-1) { b->shm.shmaddr = NULL; x11_buffer_destroy(dpy, b); return false; }
    b->image->data = b->shm.shmaddr;
    b->shm.readOnly = False;
    if (!XShmAttach(dpy, &b->shm)) { x11_buffer_destroy(dpy, b); return false; }
    b->attached = true;
    XSync(dpy, False);
    shmctl(b->shm.shmid, IPC_RMID, NULL);
    b->shm.shmid = -1;
    (void)root;
    return true;
}

static bool find_target(Display *dpy, const char *id, int *x, int *y, int *w, int *h) {
    Window root = DefaultRootWindow(dpy);
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(dpy, root);
    if (!res) return false;
    bool found = false;
    for (int i = 0; i < res->noutput; ++i) {
        XRROutputInfo *oi = XRRGetOutputInfo(dpy, res, res->outputs[i]);
        if (!oi) continue;
        bool match = id[0] == '\0' || (strlen(id) == (size_t)oi->nameLen &&
                                       memcmp(id, oi->name, (size_t)oi->nameLen) == 0);
        if (match && oi->connection == RR_Connected && oi->crtc != None) {
            XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, oi->crtc);
            if (ci && ci->width && ci->height) {
                *x = ci->x; *y = ci->y; *w = (int)ci->width; *h = (int)ci->height;
                found = true;
            }
            if (ci) XRRFreeCrtcInfo(ci);
        }
        XRRFreeOutputInfo(oi);
        if (found) break;
    }
    XRRFreeScreenResources(res);
    if (!found && id[0] == '\0') {
        *x = *y = 0;
        *w = DisplayWidth(dpy, DefaultScreen(dpy));
        *h = DisplayHeight(dpy, DefaultScreen(dpy));
        found = *w > 0 && *h > 0;
    }
    if (found) {
        int min_x = 0, min_y = 0;
        res = XRRGetScreenResourcesCurrent(dpy, root);
        if (res) {
            for (int i = 0; i < res->noutput; ++i) {
                XRROutputInfo *oi = XRRGetOutputInfo(dpy, res, res->outputs[i]);
                if (!oi) continue;
                if (oi->connection == RR_Connected && oi->crtc != None) {
                    XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, oi->crtc);
                    if (ci) {
                        if (ci->x < min_x) min_x = ci->x;
                        if (ci->y < min_y) min_y = ci->y;
                        XRRFreeCrtcInfo(ci);
                    }
                }
                XRRFreeOutputInfo(oi);
            }
            XRRFreeScreenResources(res);
        }
        *x -= min_x;
        *y -= min_y;
    }
    return found;
}

static void paint_xfixes_cursor(Display *dpy, XImage *dst, int origin_x, int origin_y) {
    XFixesCursorImage *cursor = XFixesGetCursorImage(dpy);
    if (!cursor || !dst || dst->bits_per_pixel != 32) {
        if (cursor) XFree(cursor);
        return;
    }
    int left = (int)cursor->x - (int)cursor->xhot - origin_x;
    int top = (int)cursor->y - (int)cursor->yhot - origin_y;
    for (unsigned cy = 0; cy < cursor->height; ++cy) {
        int dy = top + (int)cy;
        if (dy < 0 || dy >= dst->height) continue;
        for (unsigned cx = 0; cx < cursor->width; ++cx) {
            int dx = left + (int)cx;
            if (dx < 0 || dx >= dst->width) continue;
            uint32_t src = (uint32_t)cursor->pixels[(size_t)cy * cursor->width + cx];
            unsigned a = src >> 24;
            if (!a) continue;
            uint8_t *p = (uint8_t *)dst->data + (size_t)dy * dst->bytes_per_line + (size_t)dx * 4;
            unsigned inv = 255u - a;
            unsigned sb = src & 0xffu, sg = (src >> 8) & 0xffu, sr = (src >> 16) & 0xffu;
            p[0] = (uint8_t)((sb * a + p[0] * inv + 127u) / 255u);
            p[1] = (uint8_t)((sg * a + p[1] * inv + 127u) / 255u);
            p[2] = (uint8_t)((sr * a + p[2] * inv + 127u) / 255u);
        }
    }
    XFree(cursor);
}

void tr_capture_x11_run(tr_capture_t *cap) {
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "[capture] cannot open X11 display\n"); return; }
    bool have_shm = XShmQueryExtension(dpy) != 0;
    if (!have_shm) fprintf(stderr, "[capture] MIT-SHM unavailable; using XGetImage fallback\n");
    Window root = DefaultRootWindow(dpy);
    int randr_event_base = 0, randr_error_base = 0;
    bool have_randr = XRRQueryExtension(dpy, &randr_event_base, &randr_error_base) != 0;
    if (have_randr)
        XRRSelectInput(dpy, root, RRScreenChangeNotifyMask | RROutputChangeNotifyMask | RRCrtcChangeNotifyMask);
    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    int64_t interval = 1000000LL / fps;
    int64_t next = 0;
    int x = 0, y = 0, width = 0, height = 0;
    x11_buffer_t buf = { .shm.shmid = -1 };
    while (!atomic_load(&cap->stop_req)) {
        while (XPending(dpy)) {
            XEvent ev; XNextEvent(dpy, &ev);
            if (have_randr && ev.type == randr_event_base + RRScreenChangeNotify)
                XRRUpdateConfiguration(&ev);
        }
        int nx = x, ny = y, nw = width, nh = height;
        bool available = find_target(dpy, cap->display_id, &nx, &ny, &nw, &nh);
        if (!available || nw <= 0 || nh <= 0) {
            x11_buffer_destroy(dpy, &buf);
            width = height = 0;
            usleep(100000);
            continue;
        }
        if (nw != width || nh != height || nx != x || ny != y || (have_shm && !buf.image)) {
            x11_buffer_destroy(dpy, &buf);
            x = nx; y = ny; width = nw; height = nh;
            if (have_shm && !x11_buffer_create(dpy, root, width, height, &buf)) {
                fprintf(stderr, "[capture] XShm allocation failed for %dx%d\n", width, height);
                have_shm = false;
            }
            next = 0;
        }
        int64_t now = x11_now_us();
        if (now < next) { usleep((useconds_t)((next - now) > 5000 ? 5000 : next - now)); continue; }
        XImage *fallback = NULL;
        bool got_frame = have_shm
            ? XShmGetImage(dpy, root, buf.image, x, y, AllPlanes) != 0
            : ((fallback = XGetImage(dpy, root, x, y, (unsigned)width, (unsigned)height,
                                     AllPlanes, ZPixmap)) != NULL);
        if (got_frame) {
            XImage *image = have_shm ? buf.image : fallback;
            paint_xfixes_cursor(dpy, image, x, y);
            tr_frame_t frame = {0};
            frame.width = (uint32_t)width;
            frame.height = (uint32_t)height;
            frame.stride = (uint32_t)image->bytes_per_line;
            frame.drm_format = 0x34325258u; /* DRM_FORMAT_XRGB8888 */
            frame.dmabuf_fd = -1;
            frame.shm_data = (const uint8_t *)image->data;
            frame.shm_size = (size_t)frame.stride * frame.height;
            frame.pts_us = now;
            atomic_store(&cap->active, true);
            cap->on_frame(&frame, cap->userdata);
            if (fallback) XDestroyImage(fallback);
        } else {
            width = height = 0; /* retry after a topology change */
        }
        next = now + interval;
    }
    x11_buffer_destroy(dpy, &buf);
    XCloseDisplay(dpy);
}
