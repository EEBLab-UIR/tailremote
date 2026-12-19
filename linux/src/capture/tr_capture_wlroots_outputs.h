#pragma once

#include "tr_capture.h"

/* Enumerate named wl_output v4 outputs on a wlr-screencopy compositor.
 * Returns -1 when the compositor does not expose the capture protocol or the
 * registry cannot be queried. Does not request a screen share. */
int tr_capture_list_wlroots_outputs(tr_display_t *out, int max_out);
