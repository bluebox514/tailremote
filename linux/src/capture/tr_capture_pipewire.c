#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture_internal.h"
#include "tr_portal.h"

#if defined(TAILREMOTE_HAS_PIPEWIRE) && defined(TAILREMOTE_HAS_PORTAL)

#include <errno.h>
#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define TR_PW_SETTLE_STEPS 6
static const int k_pw_settle_ms[TR_PW_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

typedef struct {
    uint8_t *data;
    size_t   cap;
    size_t   size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
} pw_frame_slot_t;

typedef struct {
    tr_capture_t         *cap;
    uint32_t              node_id;
    struct pw_thread_loop *loop;
    struct pw_context    *ctx;
    struct pw_core       *core;
    struct pw_stream     *stream;
    struct spa_hook       stream_listener;

    struct spa_video_info_raw video_info;
    uint32_t              drm_format;

    pw_frame_slot_t       slots[TR_BUF_SLOTS];
    pthread_t             worker_thread;
    bool                  worker_started;
    pthread_mutex_t       mb_mu;
    pthread_cond_t        mb_cv;
    bool                  mb_stop;
    bool                  mb_has_frame;
    bool                  mb_has_new;
    bool                  mb_is_settle;
    bool                  mb_settle_req;
    int                   mb_idx;
    int                   worker_idx;
    int64_t               mb_pts_us;
} tr_pw_cap_state_t;

static pthread_once_t g_pw_cap_init_once = PTHREAD_ONCE_INIT;

static void init_pw_cap_once(void) {
    pw_init(NULL, NULL);
}

static int64_t pw_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000LL);
}

static void timespec_from_mono_us(int64_t us, struct timespec *out) {
    out->tv_sec = (time_t)(us / 1000000LL);
    out->tv_nsec = (long)((us % 1000000LL) * 1000LL);
}

static void *pw_encode_worker_main(void *arg) {
    tr_pw_cap_state_t *st = (tr_pw_cap_state_t *)arg;
    tr_capture_t *cap = st->cap;

    const int64_t min_frame_us = (cap->target_fps > 0) ? (1000000LL / (int64_t)cap->target_fps) : 0;
    int64_t last_real_emit_us = 0;
    int settle_remaining = 0;
    int64_t last_emit_us = 0;

    pthread_mutex_lock(&st->mb_mu);
    for (;;) {
        while (!st->mb_stop && !st->mb_has_new) {
            if (st->mb_settle_req && st->mb_has_frame) {
                st->mb_settle_req = false;
                settle_remaining = TR_PW_SETTLE_STEPS;
                last_emit_us = pw_mono_us() - (int64_t)k_pw_settle_ms[0] * 1000LL;
            }
            if (settle_remaining > 0 && st->mb_has_frame) {
                int step = TR_PW_SETTLE_STEPS - settle_remaining;
                if (step < 0) step = 0;
                if (step >= TR_PW_SETTLE_STEPS) step = TR_PW_SETTLE_STEPS - 1;
                int64_t due_us = last_emit_us + (int64_t)k_pw_settle_ms[step] * 1000LL;
                int64_t now_us = pw_mono_us();
                if (now_us >= due_us) {
                    st->mb_is_settle = true;
                    st->mb_pts_us = now_us;
                    st->mb_has_new = true;
                    settle_remaining--;
                    last_emit_us = now_us;
                    break;
                }
                struct timespec ts;
                timespec_from_mono_us(due_us, &ts);
                (void)pthread_cond_timedwait(&st->mb_cv, &st->mb_mu, &ts);
            } else {
                pthread_cond_wait(&st->mb_cv, &st->mb_mu);
            }
        }
        if (st->mb_stop) {
            break;
        }
        if (!st->mb_is_settle && min_frame_us > 0 && last_real_emit_us > 0) {
            int64_t due_us = last_real_emit_us + min_frame_us;
            int64_t now_us = pw_mono_us();
            if (now_us < due_us) {
                struct timespec ts;
                timespec_from_mono_us(due_us, &ts);
                (void)pthread_cond_timedwait(&st->mb_cv, &st->mb_mu, &ts);
                continue;
            }
        }
        int idx = st->mb_idx;
        bool is_settle = st->mb_is_settle;
        int64_t pts_us = st->mb_pts_us;
        st->mb_has_new = false;
        st->worker_idx = idx;
        if (!is_settle) {
            last_real_emit_us = pw_mono_us();
            settle_remaining = TR_PW_SETTLE_STEPS;
            last_emit_us = last_real_emit_us;
        }
        pthread_mutex_unlock(&st->mb_mu);

        if (cap->on_frame && idx >= 0 && idx < TR_BUF_SLOTS) {
            pw_frame_slot_t *slot = &st->slots[idx];
            if (slot->data && slot->size > 0 && slot->width > 0 && slot->height > 0) {
                tr_frame_t f;
                memset(&f, 0, sizeof(f));
                f.width      = slot->width;
                f.height     = slot->height;
                f.stride     = slot->stride;
                f.drm_format = slot->drm_format;
                f.dmabuf_fd  = -1;
                f.shm_data   = slot->data;
                f.shm_size   = slot->size;
                f.pts_us     = pts_us;
                f.is_dmabuf  = false;
                f.is_settle  = is_settle;
                f.y_invert   = false;
                cap->on_frame(&f, cap->userdata);
            }
        }

        pthread_mutex_lock(&st->mb_mu);
        st->worker_idx = -1;
        pthread_cond_broadcast(&st->mb_cv);
    }
    st->worker_idx = -1;
    pthread_mutex_unlock(&st->mb_mu);
    return NULL;
}

static void on_pw_state_changed(void *userdata,
                                enum pw_stream_state old_state,
                                enum pw_stream_state state,
                                const char *error) {
    (void)old_state;
    tr_pw_cap_state_t *st = (tr_pw_cap_state_t *)userdata;
    if (state == PW_STREAM_STATE_ERROR && error) {
        fprintf(stderr, "[capture/pw] stream error: %s\n", error);
        if (st && st->cap) {
            atomic_store(&st->cap->active, false);
        }
    }
}

static void on_pw_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
    tr_pw_cap_state_t *st = (tr_pw_cap_state_t *)userdata;
    if (!st || !param || id != SPA_PARAM_Format) {
        return;
    }

    struct spa_video_info_raw info;
    memset(&info, 0, sizeof(info));
    if (spa_format_video_raw_parse(param, &info) < 0) {
        return;
    }

    uint32_t drm_fmt = tr_capture_spa_to_drm_format(info.format);
    if (drm_fmt == 0 || info.size.width == 0 || info.size.height == 0) {
        return;
    }

    st->video_info = info;
    st->drm_format = drm_fmt;
    tr_portal_update_stream_size(st->node_id, info.size.width, info.size.height);

    uint8_t pod_buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const struct spa_pod *params[1];
    params[0] = (const struct spa_pod *)spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(8, 4, 16),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(
            (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
    pw_stream_update_params(st->stream, params, 1);
}

static void on_pw_process(void *userdata) {
    tr_pw_cap_state_t *st = (tr_pw_cap_state_t *)userdata;
    if (!st || !st->stream || st->drm_format == 0) {
        return;
    }

    struct pw_buffer *latest = NULL;
    for (;;) {
        struct pw_buffer *b = pw_stream_dequeue_buffer(st->stream);
        if (!b) {
            break;
        }
        struct spa_buffer *sb = b->buffer;
        bool valid = sb && sb->n_datas >= 1 && sb->datas[0].chunk &&
                     !(sb->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) &&
                     sb->datas[0].chunk->size > 0;
        if (valid) {
            if (latest) {
                pw_stream_queue_buffer(st->stream, latest);
            }
            latest = b;
        } else {
            pw_stream_queue_buffer(st->stream, b);
        }
    }

    if (!latest) {
        return;
    }

    struct spa_buffer *sb = latest->buffer;
    struct spa_data *d0 = &sb->datas[0];
    uint32_t w = st->video_info.size.width;
    uint32_t h = st->video_info.size.height;
    uint32_t stride = (d0->chunk->stride > 0) ? (uint32_t)d0->chunk->stride : (w * 4u);
    uint32_t offset = d0->chunk->offset;
    uint32_t chunk_size = d0->chunk->size;
    size_t needed = (size_t)stride * (size_t)h;
    size_t min_bytes = (h > 1u) ? ((size_t)(h - 1u) * stride + (size_t)w * 4u) : ((size_t)w * 4u);

    const uint8_t *src = NULL;
    uint8_t *mapped_tmp = NULL;
    size_t mapped_len = 0;

    if (d0->data != NULL && offset + chunk_size <= d0->maxsize) {
        src = (const uint8_t *)d0->data + offset;
    } else if (d0->type == SPA_DATA_MemFd && d0->fd >= 0) {
        mapped_len = (size_t)d0->mapoffset + (size_t)offset + (size_t)chunk_size;
        void *m = mmap(NULL, mapped_len, PROT_READ, MAP_SHARED, d0->fd, 0);
        if (m != MAP_FAILED) {
            mapped_tmp = (uint8_t *)m;
            src = mapped_tmp + d0->mapoffset + offset;
        }
    }

    if (src && w > 0 && h > 0 && stride >= w * 4u && chunk_size >= min_bytes) {
        pthread_mutex_lock(&st->mb_mu);
        int write_idx = 0;
        for (int i = 0; i < TR_BUF_SLOTS; ++i) {
            if (i != st->mb_idx && i != st->worker_idx) {
                write_idx = i;
                break;
            }
        }
        pw_frame_slot_t *slot = &st->slots[write_idx];
        if (slot->cap < needed) {
            uint8_t *nb = (uint8_t *)realloc(slot->data, needed);
            if (nb) {
                slot->data = nb;
                slot->cap = needed;
            }
        }
        if (slot->data && slot->cap >= needed) {
            size_t copy_bytes = (chunk_size < needed) ? (size_t)chunk_size : needed;
            memcpy(slot->data, src, copy_bytes);
            if (copy_bytes < needed) {
                memset(slot->data + copy_bytes, 0, needed - copy_bytes);
            }
            slot->size = needed;
            slot->width = w;
            slot->height = h;
            slot->stride = stride;
            slot->drm_format = st->drm_format;
            st->mb_idx = write_idx;
            st->mb_pts_us = pw_mono_us();
            st->mb_has_frame = true;
            st->mb_has_new = true;
            st->mb_is_settle = false;
            pthread_cond_signal(&st->mb_cv);
        }
        pthread_mutex_unlock(&st->mb_mu);
    }

    if (mapped_tmp) {
        munmap(mapped_tmp, mapped_len);
    }
    pw_stream_queue_buffer(st->stream, latest);
}

static const struct pw_stream_events k_pw_cap_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_state_changed,
    .param_changed = on_pw_param_changed,
    .process       = on_pw_process,
};

int tr_capture_pipewire_start(tr_capture_t *cap) {
    if (!cap) return -1;

    int pw_fd = -1;
    uint32_t node_id = 0;
    bool cursor_embedded = false;
    if (tr_portal_acquire_stream(cap->display_id, &pw_fd, &node_id, &cursor_embedded) != 0) {
        return -1;
    }
    cap->cursor_embedded = cursor_embedded;

    pthread_once(&g_pw_cap_init_once, init_pw_cap_once);

    tr_pw_cap_state_t *st = (tr_pw_cap_state_t *)calloc(1, sizeof(*st));
    if (!st) {
        close(pw_fd);
        return -1;
    }
    st->cap = cap;
    st->node_id = node_id;
    st->mb_idx = -1;
    st->worker_idx = -1;
    pthread_mutex_init(&st->mb_mu, NULL);
    pthread_condattr_t cv_attr;
    pthread_condattr_init(&cv_attr);
    pthread_condattr_setclock(&cv_attr, CLOCK_MONOTONIC);
    pthread_cond_init(&st->mb_cv, &cv_attr);
    pthread_condattr_destroy(&cv_attr);

    if (pthread_create(&st->worker_thread, NULL, pw_encode_worker_main, st) != 0) {
        close(pw_fd);
        pthread_cond_destroy(&st->mb_cv);
        pthread_mutex_destroy(&st->mb_mu);
        free(st);
        return -1;
    }
    st->worker_started = true;

    st->loop = pw_thread_loop_new("tailremote-screencast", NULL);
    if (!st->loop) {
        close(pw_fd);
        goto fail;
    }

    pw_thread_loop_lock(st->loop);

    st->ctx = pw_context_new(pw_thread_loop_get_loop(st->loop), NULL, 0);
    if (!st->ctx) {
        close(pw_fd);
        pw_thread_loop_unlock(st->loop);
        goto fail;
    }

    st->core = pw_context_connect_fd(st->ctx, pw_fd, NULL, 0);
    if (!st->core) {
        /* On failure pw_context_connect_fd may not have taken ownership; avoid double-close by checking */
        pw_thread_loop_unlock(st->loop);
        goto fail;
    }

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Screen",
        NULL);
    st->stream = pw_stream_new(st->core, "tailremote-screencast", props);
    if (!st->stream) {
        pw_thread_loop_unlock(st->loop);
        goto fail;
    }

    pw_stream_add_listener(st->stream, &st->stream_listener, &k_pw_cap_events, st);

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_rectangle def_rect = SPA_RECTANGLE(1920, 1080);
    struct spa_rectangle min_rect = SPA_RECTANGLE(1, 1);
    struct spa_rectangle max_rect = SPA_RECTANGLE(8192, 8192);
    uint32_t max_fps = (cap->target_fps > 0 && cap->target_fps <= 120)
                       ? (uint32_t)cap->target_fps : 60u;
    struct spa_fraction def_fps = SPA_FRACTION(max_fps, 1);
    struct spa_fraction min_fps = SPA_FRACTION(0, 1); /* Damage-driven VFR */
    struct spa_fraction max_fps_frac = SPA_FRACTION(360, 1);

    const struct spa_pod *params[1];
    params[0] = (const struct spa_pod *)spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(
            5,
            SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRA,
            SPA_VIDEO_FORMAT_RGBx,
            SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_rect, &min_rect, &max_rect),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps_frac));

    enum pw_stream_flags flags = (enum pw_stream_flags)(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);
    if (pw_stream_connect(st->stream, PW_DIRECTION_INPUT, node_id, flags, params, 1) < 0) {
        pw_thread_loop_unlock(st->loop);
        goto fail;
    }

    if (pw_thread_loop_start(st->loop) < 0) {
        pw_thread_loop_unlock(st->loop);
        goto fail;
    }

    pw_thread_loop_unlock(st->loop);
    cap->pw_state = st;
    return 0;

fail:
    cap->pw_state = st;
    tr_capture_pipewire_stop(cap);
    return -1;
}

void tr_capture_pipewire_stop(tr_capture_t *cap) {
    if (!cap || !cap->pw_state) return;
    tr_pw_cap_state_t *st = (tr_pw_cap_state_t *)cap->pw_state;
    cap->pw_state = NULL;

    if (st->worker_started) {
        pthread_mutex_lock(&st->mb_mu);
        st->mb_stop = true;
        pthread_cond_broadcast(&st->mb_cv);
        pthread_mutex_unlock(&st->mb_mu);
        pthread_join(st->worker_thread, NULL);
        st->worker_started = false;
    }

    if (st->loop) {
        pw_thread_loop_lock(st->loop);
        if (st->stream) {
            pw_stream_disconnect(st->stream);
            pw_stream_destroy(st->stream);
            st->stream = NULL;
        }
        if (st->core) {
            pw_core_disconnect(st->core);
            st->core = NULL;
        }
        if (st->ctx) {
            pw_context_destroy(st->ctx);
            st->ctx = NULL;
        }
        pw_thread_loop_unlock(st->loop);
        pw_thread_loop_stop(st->loop);
        pw_thread_loop_destroy(st->loop);
        st->loop = NULL;
    }

    for (int i = 0; i < TR_BUF_SLOTS; ++i) {
        free(st->slots[i].data);
        st->slots[i].data = NULL;
        st->slots[i].cap = 0;
    }
    pthread_cond_destroy(&st->mb_cv);
    pthread_mutex_destroy(&st->mb_mu);
    free(st);
}

void tr_capture_pipewire_request_settle(tr_capture_t *cap) {
    if (!cap || !cap->pw_state) return;
    tr_pw_cap_state_t *st = (tr_pw_cap_state_t *)cap->pw_state;
    pthread_mutex_lock(&st->mb_mu);
    st->mb_settle_req = true;
    pthread_cond_signal(&st->mb_cv);
    pthread_mutex_unlock(&st->mb_mu);
}

#endif /* TAILREMOTE_HAS_PIPEWIRE && TAILREMOTE_HAS_PORTAL */
