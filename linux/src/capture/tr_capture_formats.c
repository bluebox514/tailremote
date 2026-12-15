#include "tr_capture_internal.h"

#ifdef TAILREMOTE_HAS_PIPEWIRE
#include <spa/param/video/raw.h>
#endif

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

uint32_t tr_capture_spa_to_drm_format(uint32_t spa_video_format) {
#ifdef TAILREMOTE_HAS_PIPEWIRE
    switch (spa_video_format) {
    case SPA_VIDEO_FORMAT_BGRx:
        return TR_DRM_FORMAT_XRGB8888;
    case SPA_VIDEO_FORMAT_BGRA:
        return TR_DRM_FORMAT_ARGB8888;
    case SPA_VIDEO_FORMAT_RGBx:
        return TR_DRM_FORMAT_XBGR8888;
    case SPA_VIDEO_FORMAT_RGBA:
        return TR_DRM_FORMAT_ABGR8888;
    default:
        return 0;
    }
#else
    (void)spa_video_format;
    return 0;
#endif
}
