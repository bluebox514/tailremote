#include "capture/tr_capture_internal.h"
#include "tr_input_keymap.h"
#include "tr_portal.h"

#ifdef TAILREMOTE_HAS_PIPEWIRE
#include <spa/param/video/raw.h>
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(fabs((a) - (b)) <= (eps))

#define FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

static void test_spa_to_drm_format(void) {
#ifdef TAILREMOTE_HAS_PIPEWIRE
    CHECK(tr_capture_spa_to_drm_format(SPA_VIDEO_FORMAT_BGRx) == FOURCC('X', 'R', '2', '4'));
    CHECK(tr_capture_spa_to_drm_format(SPA_VIDEO_FORMAT_BGRA) == FOURCC('A', 'R', '2', '4'));
    CHECK(tr_capture_spa_to_drm_format(SPA_VIDEO_FORMAT_RGBx) == FOURCC('X', 'B', '2', '4'));
    CHECK(tr_capture_spa_to_drm_format(SPA_VIDEO_FORMAT_RGBA) == FOURCC('A', 'B', '2', '4'));
    CHECK(tr_capture_spa_to_drm_format(SPA_VIDEO_FORMAT_NV12) == 0);
    CHECK(tr_capture_spa_to_drm_format(99999u) == 0);
#endif
}

static void test_stream_display_matching(void) {
    /* Single display */
    {
        tr_display_t disps[1];
        memset(disps, 0, sizeof(disps));
        snprintf(disps[0].id, sizeof(disps[0].id), "eDP-1");
        disps[0].x = 0;
        disps[0].y = 0;
        disps[0].width = 1920;
        disps[0].height = 1080;
        disps[0].scale = 1.0f;

        tr_portal_stream_t streams[1];
        memset(streams, 0, sizeof(streams));
        streams[0].node_id = 42;
        streams[0].pos_x = 0;
        streams[0].pos_y = 0;

        tr_portal_match_streams_to_displays(streams, 1, disps, 1);
        CHECK(strcmp(streams[0].display_id, "eDP-1") == 0);
        CHECK(streams[0].logical_w == 1920);
        CHECK(streams[0].logical_h == 1080);
        CHECK(streams[0].pixel_w == 1920);
        CHECK(streams[0].pixel_h == 1080);
    }

    /* Multi-monitor matched by (pos_x, pos_y) even when stream order is reversed */
    {
        tr_display_t disps[2];
        memset(disps, 0, sizeof(disps));
        snprintf(disps[0].id, sizeof(disps[0].id), "eDP-1");
        disps[0].x = 0;
        disps[0].y = 0;
        disps[0].width = 3840;
        disps[0].height = 2160;
        disps[0].scale = 2.0f;

        snprintf(disps[1].id, sizeof(disps[1].id), "DP-1");
        disps[1].x = 1920;
        disps[1].y = 0;
        disps[1].width = 2560;
        disps[1].height = 1440;
        disps[1].scale = 1.0f;

        tr_portal_stream_t streams[2];
        memset(streams, 0, sizeof(streams));
        streams[0].node_id = 101;
        streams[0].pos_x = 1920;
        streams[0].pos_y = 0;
        streams[0].logical_w = 2560;
        streams[0].logical_h = 1440;

        streams[1].node_id = 102;
        streams[1].pos_x = 0;
        streams[1].pos_y = 0;
        streams[1].logical_w = 1920;
        streams[1].logical_h = 1080;

        tr_portal_match_streams_to_displays(streams, 2, disps, 2);
        CHECK(strcmp(streams[0].display_id, "DP-1") == 0);
        CHECK(strcmp(streams[1].display_id, "eDP-1") == 0);
        CHECK(streams[1].pixel_w == 3840);
        CHECK(streams[1].pixel_h == 2160);
    }

    /* Fallback by index when portal omits position/size */
    {
        tr_display_t disps[2];
        memset(disps, 0, sizeof(disps));
        snprintf(disps[0].id, sizeof(disps[0].id), "HDMI-1");
        disps[0].width = 1920;
        disps[0].height = 1080;
        disps[0].scale = 1.0f;

        snprintf(disps[1].id, sizeof(disps[1].id), "DP-2");
        disps[1].x = 999;
        disps[1].width = 1280;
        disps[1].height = 720;
        disps[1].scale = 1.0f;

        tr_portal_stream_t streams[2];
        memset(streams, 0, sizeof(streams));
        streams[0].node_id = 1;
        streams[0].pos_x = -1;
        streams[1].node_id = 2;
        streams[1].pos_x = -1;

        tr_portal_match_streams_to_displays(streams, 2, disps, 2);
        CHECK(strcmp(streams[0].display_id, "HDMI-1") == 0);
        CHECK(strcmp(streams[1].display_id, "DP-2") == 0);
    }
}

static void test_norm_to_stream_mapping(void) {
    /* 1x scale */
    tr_portal_stream_t s1;
    memset(&s1, 0, sizeof(s1));
    s1.logical_w = 1920;
    s1.logical_h = 1080;
    s1.pixel_w = 1920;
    s1.pixel_h = 1080;

    double x = 0.0, y = 0.0;
    tr_portal_map_norm_to_stream(&s1, 0.5, 0.25, &x, &y);
    CHECK_NEAR(x, 960.0, 1e-6);
    CHECK_NEAR(y, 270.0, 1e-6);

    /* Clamping out-of-range and NaN */
    tr_portal_map_norm_to_stream(&s1, -0.5, 2.0, &x, &y);
    CHECK_NEAR(x, 0.0, 1e-6);
    CHECK_NEAR(y, 1080.0, 1e-6);
    tr_portal_map_norm_to_stream(&s1, NAN, INFINITY, &x, &y);
    CHECK_NEAR(x, 0.0, 1e-6);
    CHECK_NEAR(y, 0.0, 1e-6);

    /* HiDPI prefers logical dimensions over physical pixel dimensions */
    tr_portal_stream_t s2;
    memset(&s2, 0, sizeof(s2));
    s2.logical_w = 1920;
    s2.logical_h = 1080;
    s2.pixel_w = 3840;
    s2.pixel_h = 2160;
    tr_portal_map_norm_to_stream(&s2, 0.5, 0.5, &x, &y);
    CHECK_NEAR(x, 960.0, 1e-6);
    CHECK_NEAR(y, 540.0, 1e-6);

    /* Fallback to pixel dimensions if logical is 0 */
    tr_portal_stream_t s3;
    memset(&s3, 0, sizeof(s3));
    s3.pixel_w = 2560;
    s3.pixel_h = 1440;
    tr_portal_map_norm_to_stream(&s3, 0.5, 0.5, &x, &y);
    CHECK_NEAR(x, 1280.0, 1e-6);
    CHECK_NEAR(y, 720.0, 1e-6);
}

static void test_dom_code_to_evdev(void) {
    CHECK(tr_input_dom_code_to_evdev("KeyA") == 30u);
    CHECK(tr_input_dom_code_to_evdev("KeyZ") == 44u);
    CHECK(tr_input_dom_code_to_evdev("Digit1") == 2u);
    CHECK(tr_input_dom_code_to_evdev("Digit0") == 11u);
    CHECK(tr_input_dom_code_to_evdev("ControlLeft") == 29u);
    CHECK(tr_input_dom_code_to_evdev("ShiftLeft") == 42u);
    CHECK(tr_input_dom_code_to_evdev("MetaLeft") == 125u);
    CHECK(tr_input_dom_code_to_evdev("ArrowUp") == 103u);
    CHECK(tr_input_dom_code_to_evdev("Enter") == 28u);
    CHECK(tr_input_dom_code_to_evdev("Escape") == 1u);
    CHECK(tr_input_dom_code_to_evdev("F12") == 88u);
    CHECK(tr_input_dom_code_to_evdev("UnknownKeyXYZ") == 0u);
    CHECK(tr_input_dom_code_to_evdev("") == 0u);
    CHECK(tr_input_dom_code_to_evdev(NULL) == 0u);
}

int main(void) {
    test_spa_to_drm_format();
    test_stream_display_matching();
    test_norm_to_stream_mapping();
    test_dom_code_to_evdev();
    printf("test_ubuntu_compat (linux): %d checks passed\n", g_checks);
    return 0;
}
