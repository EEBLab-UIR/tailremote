#include "capture/tr_portal_geometry.h"

#include <math.h>
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
    tr_portal_geometry_t authorized = { .x = 0, .y = 0, .width = 1324, .height = 745,
        .sized = true, .positioned = true };
    tr_portal_geometry_t outputs[] = {
        { .id = 4, .x = 0, .y = 0, .width = 1324, .height = 745, .sized = true, .positioned = true },
        { .id = 5, .x = -1324, .y = 0, .width = 1324, .height = 745, .sized = true, .positioned = true }
    };
    tr_portal_geometry_t selected;
    CHECK(tr_portal_geometry_choose(&authorized, outputs, 2, &selected));
    CHECK(selected.id == 4);
    double x, y;
    CHECK(tr_portal_geometry_map(&authorized, 0.5, 0.5, &x, &y));
    CHECK(fabs(x - 661.5) < 0.01 && fabs(y - 372.0) < 0.01);
    CHECK(tr_portal_geometry_map(&authorized, 0.9, 0.1, &x, &y));
    CHECK(fabs(x - 1190.7) < 0.01 && fabs(y - 74.4) < 0.01);
    CHECK(tr_portal_geometry_map(&authorized, 1.0, 1.0, &x, &y));
    CHECK(x < authorized.width && y < authorized.height);
    CHECK(!tr_portal_geometry_map(&authorized, NAN, 0.5, &x, &y));
    CHECK(!tr_portal_geometry_map(&authorized, 1.1, 1.0, &x, &y));
    CHECK(tr_portal_geometry_equal(&selected, &outputs[0]));
    outputs[0].width++;
    CHECK(tr_portal_geometry_equal(&selected, &outputs[0])); /* fractional rounding tolerance */
    outputs[0].width = 1536; outputs[0].height = 864; /* 145% to 125% scaling */
    CHECK(!tr_portal_geometry_equal(&selected, &outputs[0]));
    authorized.width = 1536; authorized.height = 864;
    CHECK(tr_portal_geometry_choose(&authorized, outputs, 2, &selected));
    CHECK(tr_portal_geometry_map(&authorized, 0.9, 0.1, &x, &y));
    CHECK(x > 1324 && fabs(x - 1381.5) < 0.01); /* fresh session reaches new bounds */
    outputs[0].width = 1324; outputs[0].height = 745;
    CHECK(!tr_portal_geometry_equal(&selected, &outputs[0])); /* reverse scale direction */
    authorized.width = 1324; authorized.height = 745; authorized.positioned = false;
    CHECK(!tr_portal_geometry_choose(&authorized, outputs, 2, &selected)); /* ambiguous monitors */
    authorized.positioned = true;
    authorized.sized = false;
    CHECK(!tr_portal_geometry_choose(&authorized, outputs, 2, &selected));
    puts("portal geometry checks passed");
    return 0;
}
