#include "tr_portal_geometry.h"

#include <math.h>
#include <stdlib.h>

static bool near(int32_t a, int32_t b) {
    return llabs((long long)a - b) <= 1;
}

bool tr_portal_geometry_equal(const tr_portal_geometry_t *a, const tr_portal_geometry_t *b) {
    return a && b && a->sized && b->sized && a->positioned && b->positioned &&
           a->id == b->id && near(a->width, b->width) && near(a->height, b->height) &&
           near(a->x, b->x) && near(a->y, b->y);
}

bool tr_portal_geometry_choose(const tr_portal_geometry_t *authorized,
                              const tr_portal_geometry_t *outputs, size_t count,
                              tr_portal_geometry_t *selected) {
    if (!authorized || !selected || !outputs || !authorized->sized ||
        authorized->width <= 0 || authorized->height <= 0) return false;
    size_t matches = 0;
    for (size_t i = 0; i < count; ++i) {
        const tr_portal_geometry_t *candidate = &outputs[i];
        if (!candidate->sized || !candidate->positioned ||
            !near(authorized->width, candidate->width) ||
            !near(authorized->height, candidate->height)) continue;
        if (authorized->positioned && (!near(authorized->x, candidate->x) ||
                                      !near(authorized->y, candidate->y))) continue;
        *selected = *candidate;
        ++matches;
    }
    return matches == 1;
}

bool tr_portal_geometry_map(const tr_portal_geometry_t *authorized,
                           double nx, double ny, double *x, double *y) {
    if (!authorized || !authorized->sized || !x || !y ||
        authorized->width <= 0 || authorized->height <= 0 ||
        !isfinite(nx) || !isfinite(ny) || nx < 0.0 || nx > 1.0 || ny < 0.0 || ny > 1.0)
        return false;
    *x = nx * (double)(authorized->width - 1);
    *y = ny * (double)(authorized->height - 1);
    return true;
}
