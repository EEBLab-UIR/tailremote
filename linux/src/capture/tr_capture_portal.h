#pragma once

#include "tr_capture.h"

#define TR_PORTAL_DISPLAY_ID "PORTAL"

typedef struct tr_portal_session tr_portal_session_t;

bool tr_portal_is_display(const char *display_id);
int tr_portal_list_display(tr_display_t *out, int max_out);
tr_portal_session_t *tr_portal_create(void);
tr_portal_session_t *tr_portal_ref(tr_portal_session_t *session);
void tr_portal_unref(tr_portal_session_t *session);
void tr_portal_cancel(tr_portal_session_t *session);
const char *tr_portal_state(const tr_portal_session_t *session);
void tr_portal_run(tr_capture_t *cap);
void tr_portal_move(tr_portal_session_t *session, double nx, double ny);
void tr_portal_button(tr_portal_session_t *session, uint32_t button, bool down);
void tr_portal_scroll(tr_portal_session_t *session, double dx, double dy);
void tr_portal_key(tr_portal_session_t *session, uint32_t keycode, bool down);
