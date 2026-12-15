#pragma once

#include "tr_capture.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t node_id;
    int32_t  pos_x;
    int32_t  pos_y;
    int32_t  logical_w;
    int32_t  logical_h;
    uint32_t pixel_w;
    uint32_t pixel_h;
    char     display_id[64];
} tr_portal_stream_t;

/* Pure geometry/matching helpers (safe to call without D-Bus). */
void tr_portal_match_streams_to_displays(tr_portal_stream_t *streams, int stream_count,
                                         const tr_display_t *displays, int display_count);

void tr_portal_map_norm_to_stream(const tr_portal_stream_t *stream,
                                  double norm_x, double norm_y,
                                  double *out_x, double *out_y);

#ifdef TAILREMOTE_HAS_PORTAL

bool tr_portal_is_available(void);

int tr_portal_list_mutter_displays(tr_display_t *out, int max_out);

void tr_portal_warmup_async(void);

int tr_portal_ensure_ready(int timeout_ms);

int tr_portal_acquire_stream(const char *display_id,
                             int *out_pw_fd_dup,
                             uint32_t *out_node_id,
                             bool *out_cursor_embedded);

void tr_portal_update_stream_size(uint32_t node_id, uint32_t pixel_w, uint32_t pixel_h);

int tr_portal_list_active_streams_as_displays(tr_display_t *out, int max_out);

bool tr_portal_notify_pointer_motion_abs(const char *display_id, double norm_x, double norm_y);
bool tr_portal_notify_pointer_button(uint32_t evdev_button, bool down);
bool tr_portal_notify_pointer_axis(double dx, double dy);
bool tr_portal_notify_keyboard_keycode(uint32_t evdev_keycode, bool down);

void tr_portal_shutdown(void);

#else

static inline bool tr_portal_is_available(void) { return false; }
static inline int tr_portal_list_mutter_displays(tr_display_t *out, int max_out) {
    (void)out; (void)max_out; return -1;
}
static inline void tr_portal_warmup_async(void) {}
static inline int tr_portal_ensure_ready(int timeout_ms) { (void)timeout_ms; return -1; }
static inline int tr_portal_acquire_stream(const char *display_id, int *out_pw_fd_dup,
                                           uint32_t *out_node_id, bool *out_cursor_embedded) {
    (void)display_id; (void)out_pw_fd_dup; (void)out_node_id; (void)out_cursor_embedded;
    return -1;
}
static inline void tr_portal_update_stream_size(uint32_t node_id, uint32_t pixel_w, uint32_t pixel_h) {
    (void)node_id; (void)pixel_w; (void)pixel_h;
}
static inline int tr_portal_list_active_streams_as_displays(tr_display_t *out, int max_out) {
    (void)out; (void)max_out; return 0;
}
static inline bool tr_portal_notify_pointer_motion_abs(const char *display_id, double norm_x, double norm_y) {
    (void)display_id; (void)norm_x; (void)norm_y; return false;
}
static inline bool tr_portal_notify_pointer_button(uint32_t evdev_button, bool down) {
    (void)evdev_button; (void)down; return false;
}
static inline bool tr_portal_notify_pointer_axis(double dx, double dy) {
    (void)dx; (void)dy; return false;
}
static inline bool tr_portal_notify_keyboard_keycode(uint32_t evdev_keycode, bool down) {
    (void)evdev_keycode; (void)down; return false;
}
static inline void tr_portal_shutdown(void) {}

#endif

#ifdef __cplusplus
}
#endif
