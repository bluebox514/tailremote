#include "tr_portal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

void tr_portal_match_streams_to_displays(tr_portal_stream_t *streams, int stream_count,
                                         const tr_display_t *displays, int display_count) {
    if (!streams || stream_count <= 0 || !displays || display_count <= 0) {
        return;
    }

    bool disp_used[64];
    memset(disp_used, 0, sizeof(disp_used));
    if (display_count > 64) {
        display_count = 64;
    }

    for (int i = 0; i < stream_count; ++i) {
        tr_portal_stream_t *st = &streams[i];
        int matched = -1;

        /* 1. Match by exact logical position */
        for (int j = 0; j < display_count; ++j) {
            if (!disp_used[j] && displays[j].x == st->pos_x && displays[j].y == st->pos_y) {
                if (st->logical_w > 0 && st->logical_h > 0) {
                    float sc = displays[j].scale > 0.1f ? displays[j].scale : 1.0f;
                    int32_t dlw = (int32_t)lroundf((float)displays[j].width / sc);
                    int32_t dlh = (int32_t)lroundf((float)displays[j].height / sc);
                    if (dlw == st->logical_w && dlh == st->logical_h) {
                        matched = j;
                        break;
                    }
                } else {
                    matched = j;
                    break;
                }
            }
        }

        /* 2. Match by position even if logical size differs slightly */
        if (matched < 0) {
            for (int j = 0; j < display_count; ++j) {
                if (!disp_used[j] && displays[j].x == st->pos_x && displays[j].y == st->pos_y) {
                    matched = j;
                    break;
                }
            }
        }

        /* 3. Match by logical size */
        if (matched < 0 && st->logical_w > 0 && st->logical_h > 0) {
            for (int j = 0; j < display_count; ++j) {
                if (disp_used[j]) continue;
                float sc = displays[j].scale > 0.1f ? displays[j].scale : 1.0f;
                int32_t dlw = (int32_t)lroundf((float)displays[j].width / sc);
                int32_t dlh = (int32_t)lroundf((float)displays[j].height / sc);
                if (dlw == st->logical_w && dlh == st->logical_h) {
                    matched = j;
                    break;
                }
            }
        }

        /* 4. Fallback by index order */
        if (matched < 0) {
            if (i < display_count && !disp_used[i]) {
                matched = i;
            } else {
                for (int j = 0; j < display_count; ++j) {
                    if (!disp_used[j]) {
                        matched = j;
                        break;
                    }
                }
                if (matched < 0) {
                    matched = 0;
                }
            }
        }

        disp_used[matched] = true;
        const tr_display_t *d = &displays[matched];
        snprintf(st->display_id, sizeof(st->display_id), "%s", d->id);
        if (st->logical_w <= 0 || st->logical_h <= 0) {
            float sc = d->scale > 0.1f ? d->scale : 1.0f;
            st->logical_w = (int32_t)lroundf((float)d->width / sc);
            st->logical_h = (int32_t)lroundf((float)d->height / sc);
        }
        if (st->pixel_w == 0 || st->pixel_h == 0) {
            if (d->width > 0 && d->height > 0) {
                st->pixel_w = (uint32_t)d->width;
                st->pixel_h = (uint32_t)d->height;
            }
        }
    }
}

void tr_portal_map_norm_to_stream(const tr_portal_stream_t *stream,
                                  double norm_x, double norm_y,
                                  double *out_x, double *out_y) {
    if (!out_x || !out_y) {
        return;
    }
    if (!isfinite(norm_x)) norm_x = 0.0;
    if (!isfinite(norm_y)) norm_y = 0.0;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    double w = 1920.0;
    double h = 1080.0;
    if (stream) {
        if (stream->logical_w > 0 && stream->logical_h > 0) {
            w = (double)stream->logical_w;
            h = (double)stream->logical_h;
        } else if (stream->pixel_w > 0 && stream->pixel_h > 0) {
            w = (double)stream->pixel_w;
            h = (double)stream->pixel_h;
        }
    }

    *out_x = norm_x * w;
    *out_y = norm_y * h;
}
