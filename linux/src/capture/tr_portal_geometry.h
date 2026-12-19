#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t id;
    int32_t x, y, width, height;
    bool positioned, sized;
} tr_portal_geometry_t;

/* Portal stream coordinates and compositor geometry use logical pixels. */
bool tr_portal_geometry_equal(const tr_portal_geometry_t *a, const tr_portal_geometry_t *b);
bool tr_portal_geometry_choose(const tr_portal_geometry_t *authorized,
                              const tr_portal_geometry_t *outputs, size_t count,
                              tr_portal_geometry_t *selected);
bool tr_portal_geometry_map(const tr_portal_geometry_t *authorized,
                           double nx, double ny, double *x, double *y);

#ifdef TAILREMOTE_HAS_PORTAL
struct tr_portal_outputs;
struct tr_portal_outputs *tr_portal_outputs_open(void);
void tr_portal_outputs_close(struct tr_portal_outputs *outputs);
bool tr_portal_outputs_select(struct tr_portal_outputs *outputs,
                              const tr_portal_geometry_t *authorized,
                              tr_portal_geometry_t *selected);
bool tr_portal_outputs_validate(struct tr_portal_outputs *outputs,
                                const tr_portal_geometry_t *selected);
#endif
