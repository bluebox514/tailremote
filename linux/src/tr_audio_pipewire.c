#include "tr_audio.h"
#include "TailOpus.h"
#include "tr_proc.h"

#include <ctype.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef TAILREMOTE_HAS_PIPEWIRE
#include <pthread.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#endif

enum {
    TR_AUDIO_SAMPLE_RATE = 48000,
    TR_AUDIO_CHANNELS    = 2,
    TR_AUDIO_FRAME_SIZE  = 960, /* 20 ms at 48 kHz */
    TR_AUDIO_BITRATE_BPS = 128000,
    TR_AUDIO_MAX_PACKET  = 1500,
};

/* Minimal PulseAudio C ABI for runtime dlopen("libpulse.so.0") fallback */
enum {
    TR_PA_SAMPLE_FLOAT32LE     = 5,
    TR_PA_CONTEXT_READY        = 4,
    TR_PA_CONTEXT_FAILED       = 5,
    TR_PA_CONTEXT_TERMINATED   = 6,
    TR_PA_STREAM_ADJUST_LATENCY = 0x2000,
};

typedef struct {
    int      format;
    uint32_t rate;
    uint8_t  channels;
} tr_pa_sample_spec_t;

typedef struct {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
} tr_pa_buffer_attr_t;

typedef void (*tr_pa_context_notify_cb_t)(void *c, void *userdata);
typedef void (*tr_pa_stream_request_cb_t)(void *p, size_t nbytes, void *userdata);

typedef struct {
    void *so;
    void *(*threaded_mainloop_new)(void);
    void  (*threaded_mainloop_free)(void *m);
    int   (*threaded_mainloop_start)(void *m);
    void  (*threaded_mainloop_stop)(void *m);
    void  (*threaded_mainloop_lock)(void *m);
    void  (*threaded_mainloop_unlock)(void *m);
    void  (*threaded_mainloop_wait)(void *m);
    void  (*threaded_mainloop_signal)(void *m, int wait_for_accept);
    void *(*threaded_mainloop_get_api)(void *m);

    void *(*context_new)(void *mainloop_api, const char *name);
    void  (*context_unref)(void *c);
    int   (*context_connect)(void *c, const char *server, int flags, const void *api);
    void  (*context_disconnect)(void *c);
    int   (*context_get_state)(void *c);
    void  (*context_set_state_callback)(void *c, tr_pa_context_notify_cb_t cb, void *userdata);

    void *(*stream_new)(void *c, const char *name, const tr_pa_sample_spec_t *ss, const void *map);
    void  (*stream_unref)(void *p);
    int   (*stream_connect_record)(void *s, const char *dev, const tr_pa_buffer_attr_t *attr, int flags);
    int   (*stream_disconnect)(void *s);
    void  (*stream_set_read_callback)(void *p, tr_pa_stream_request_cb_t cb, void *userdata);
    int   (*stream_peek)(void *p, const void **data, size_t *nbytes);
    int   (*stream_drop)(void *p);
} tr_pa_libs_t;

struct tr_audio {
    tr_audio_pkt_cb on_opus_pkt;
    void *userdata;
    TailOpusEncoder *opus;

    float pcm_accum[TR_AUDIO_FRAME_SIZE * TR_AUDIO_CHANNELS];
    size_t accum_frames;
    int64_t next_pts_us;
    bool running;

#ifdef TAILREMOTE_HAS_PIPEWIRE
    struct pw_thread_loop *loop;
    struct pw_stream *stream;
#endif

    bool using_pulse;
    tr_pa_libs_t pa;
    void *pa_loop;
    void *pa_ctx;
    void *pa_stream;
};

static int64_t monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000LL);
}

static void push_pcm_frames(struct tr_audio *audio, const float *src, size_t frames_left) {
    const size_t stride = sizeof(float) * TR_AUDIO_CHANNELS;
    (void)stride;
    while (frames_left > 0) {
        const size_t need = (size_t)TR_AUDIO_FRAME_SIZE - audio->accum_frames;
        const size_t take = (frames_left < need) ? frames_left : need;

        memcpy(audio->pcm_accum + audio->accum_frames * TR_AUDIO_CHANNELS,
               src,
               take * sizeof(float) * TR_AUDIO_CHANNELS);
        audio->accum_frames += take;
        src += take * TR_AUDIO_CHANNELS;
        frames_left -= take;

        if (audio->accum_frames == TR_AUDIO_FRAME_SIZE) {
            if (audio->opus && audio->on_opus_pkt) {
                uint8_t pkt[TR_AUDIO_MAX_PACKET];
                int pkt_len = tailopus_encode_float(audio->opus,
                                                    audio->pcm_accum,
                                                    TR_AUDIO_FRAME_SIZE,
                                                    pkt,
                                                    (int)sizeof(pkt));
                if (pkt_len > 0) {
                    if (audio->next_pts_us == 0) {
                        audio->next_pts_us = monotonic_us();
                    }
                    audio->on_opus_pkt(pkt, (size_t)pkt_len, audio->next_pts_us, audio->userdata);
                    audio->next_pts_us += 20000; /* 20 ms */
                }
            }
            audio->accum_frames = 0;
        }
    }
}

static bool str_contains_ci_audio(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool pulse_should_prefer_and_resolve_monitor(char *mon_out, size_t mon_cap) {
    snprintf(mon_out, mon_cap, "%s", "@DEFAULT_MONITOR@");
    if (!tr_proc_find_in_path("pactl")) {
        return false;
    }

    const char *argv[] = {"pactl", "info", NULL};
    char *info = NULL;
    size_t len = 0;
    int exit_code = -1;
    if (tr_proc_capture(argv, 1000, 65536, true, &info, &len, &exit_code) != 0 ||
        exit_code != 0 || !info) {
        free(info);
        return false;
    }

    bool has_server_name = false;
    bool is_pulseaudio = false;
    char *line = info;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "Server Name:", 12) == 0) {
            has_server_name = true;
            const char *val = line + 12;
            while (*val == ' ' || *val == '\t') val++;
            if (str_contains_ci_audio(val, "PulseAudio") &&
                !str_contains_ci_audio(val, "PipeWire")) {
                is_pulseaudio = true;
            }
        } else if (strncmp(line, "Default Sink:", 13) == 0) {
            const char *val = line + 13;
            while (*val == ' ' || *val == '\t') val++;
            size_t vlen = strlen(val);
            while (vlen > 0 && (val[vlen - 1] == '\r' || val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) {
                vlen--;
            }
            if (vlen > 0 && vlen + 9 < mon_cap) {
                memcpy(mon_out, val, vlen);
                memcpy(mon_out + vlen, ".monitor", 9);
            }
        }
        line = nl ? (nl + 1) : NULL;
    }

    free(info);
    return has_server_name && is_pulseaudio;
}

static void pa_unload_libs(tr_pa_libs_t *l) {
    if (l->so) {
        dlclose(l->so);
    }
    memset(l, 0, sizeof(*l));
}

static bool pa_load_libs(tr_pa_libs_t *l) {
    memset(l, 0, sizeof(*l));
    l->so = dlopen("libpulse.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!l->so) {
        return false;
    }
    l->threaded_mainloop_new      = dlsym(l->so, "pa_threaded_mainloop_new");
    l->threaded_mainloop_free     = dlsym(l->so, "pa_threaded_mainloop_free");
    l->threaded_mainloop_start    = dlsym(l->so, "pa_threaded_mainloop_start");
    l->threaded_mainloop_stop     = dlsym(l->so, "pa_threaded_mainloop_stop");
    l->threaded_mainloop_lock     = dlsym(l->so, "pa_threaded_mainloop_lock");
    l->threaded_mainloop_unlock   = dlsym(l->so, "pa_threaded_mainloop_unlock");
    l->threaded_mainloop_wait     = dlsym(l->so, "pa_threaded_mainloop_wait");
    l->threaded_mainloop_signal   = dlsym(l->so, "pa_threaded_mainloop_signal");
    l->threaded_mainloop_get_api  = dlsym(l->so, "pa_threaded_mainloop_get_api");
    l->context_new                = dlsym(l->so, "pa_context_new");
    l->context_unref              = dlsym(l->so, "pa_context_unref");
    l->context_connect            = dlsym(l->so, "pa_context_connect");
    l->context_disconnect         = dlsym(l->so, "pa_context_disconnect");
    l->context_get_state          = dlsym(l->so, "pa_context_get_state");
    l->context_set_state_callback = dlsym(l->so, "pa_context_set_state_callback");
    l->stream_new                 = dlsym(l->so, "pa_stream_new");
    l->stream_unref               = dlsym(l->so, "pa_stream_unref");
    l->stream_connect_record      = dlsym(l->so, "pa_stream_connect_record");
    l->stream_disconnect          = dlsym(l->so, "pa_stream_disconnect");
    l->stream_set_read_callback   = dlsym(l->so, "pa_stream_set_read_callback");
    l->stream_peek                = dlsym(l->so, "pa_stream_peek");
    l->stream_drop                = dlsym(l->so, "pa_stream_drop");

    if (!l->threaded_mainloop_new || !l->threaded_mainloop_free ||
        !l->threaded_mainloop_start || !l->threaded_mainloop_stop ||
        !l->threaded_mainloop_lock || !l->threaded_mainloop_unlock ||
        !l->threaded_mainloop_wait || !l->threaded_mainloop_signal ||
        !l->threaded_mainloop_get_api || !l->context_new || !l->context_unref ||
        !l->context_connect || !l->context_disconnect || !l->context_get_state ||
        !l->context_set_state_callback || !l->stream_new || !l->stream_unref ||
        !l->stream_connect_record || !l->stream_disconnect ||
        !l->stream_set_read_callback || !l->stream_peek || !l->stream_drop) {
        pa_unload_libs(l);
        return false;
    }
    return true;
}

static void on_pa_context_state(void *c, void *userdata) {
    (void)c;
    struct tr_audio *audio = (struct tr_audio *)userdata;
    if (audio && audio->pa_loop) {
        audio->pa.threaded_mainloop_signal(audio->pa_loop, 0);
    }
}

static void on_pa_stream_read(void *p, size_t nbytes, void *userdata) {
    (void)nbytes;
    struct tr_audio *audio = (struct tr_audio *)userdata;
    if (!audio || !p) return;

    for (;;) {
        const void *data = NULL;
        size_t bytes = 0;
        if (audio->pa.stream_peek(p, &data, &bytes) < 0) {
            break;
        }
        if (bytes == 0) {
            break;
        }
        if (data != NULL) {
            size_t frames = bytes / (sizeof(float) * TR_AUDIO_CHANNELS);
            if (frames > 0) {
                push_pcm_frames(audio, (const float *)data, frames);
            }
        }
        audio->pa.stream_drop(p);
    }
}

static void stop_pulse_capture(struct tr_audio *audio) {
    if (!audio->using_pulse) return;
    if (audio->pa_loop) {
        audio->pa.threaded_mainloop_lock(audio->pa_loop);
        if (audio->pa_stream) {
            audio->pa.stream_set_read_callback(audio->pa_stream, NULL, NULL);
            audio->pa.stream_disconnect(audio->pa_stream);
            audio->pa.stream_unref(audio->pa_stream);
            audio->pa_stream = NULL;
        }
        if (audio->pa_ctx) {
            audio->pa.context_set_state_callback(audio->pa_ctx, NULL, NULL);
            audio->pa.context_disconnect(audio->pa_ctx);
            audio->pa.context_unref(audio->pa_ctx);
            audio->pa_ctx = NULL;
        }
        audio->pa.threaded_mainloop_unlock(audio->pa_loop);
        audio->pa.threaded_mainloop_stop(audio->pa_loop);
        audio->pa.threaded_mainloop_free(audio->pa_loop);
        audio->pa_loop = NULL;
    }
    pa_unload_libs(&audio->pa);
    audio->using_pulse = false;
}

static bool start_pulse_capture(struct tr_audio *audio, const char *monitor_dev) {
    if (!pa_load_libs(&audio->pa)) {
        return false;
    }

    audio->pa_loop = audio->pa.threaded_mainloop_new();
    if (!audio->pa_loop) {
        pa_unload_libs(&audio->pa);
        return false;
    }

    void *api = audio->pa.threaded_mainloop_get_api(audio->pa_loop);
    audio->pa_ctx = audio->pa.context_new(api, "TailRemote");
    if (!audio->pa_ctx) {
        audio->pa.threaded_mainloop_free(audio->pa_loop);
        audio->pa_loop = NULL;
        pa_unload_libs(&audio->pa);
        return false;
    }

    audio->pa.context_set_state_callback(audio->pa_ctx, on_pa_context_state, audio);
    audio->pa.threaded_mainloop_lock(audio->pa_loop);

    if (audio->pa.context_connect(audio->pa_ctx, NULL, 0, NULL) < 0 ||
        audio->pa.threaded_mainloop_start(audio->pa_loop) < 0) {
        audio->pa.context_unref(audio->pa_ctx);
        audio->pa_ctx = NULL;
        audio->pa.threaded_mainloop_unlock(audio->pa_loop);
        audio->pa.threaded_mainloop_free(audio->pa_loop);
        audio->pa_loop = NULL;
        pa_unload_libs(&audio->pa);
        return false;
    }

    for (;;) {
        int st = audio->pa.context_get_state(audio->pa_ctx);
        if (st == TR_PA_CONTEXT_READY) {
            break;
        }
        if (st == TR_PA_CONTEXT_FAILED || st == TR_PA_CONTEXT_TERMINATED) {
            audio->pa.threaded_mainloop_unlock(audio->pa_loop);
            audio->using_pulse = true;
            stop_pulse_capture(audio);
            return false;
        }
        audio->pa.threaded_mainloop_wait(audio->pa_loop);
    }

    tr_pa_sample_spec_t ss;
    ss.format = TR_PA_SAMPLE_FLOAT32LE;
    ss.rate = TR_AUDIO_SAMPLE_RATE;
    ss.channels = TR_AUDIO_CHANNELS;

    tr_pa_buffer_attr_t attr;
    attr.maxlength = (uint32_t)-1;
    attr.tlength   = (uint32_t)-1;
    attr.prebuf    = (uint32_t)-1;
    attr.minreq    = (uint32_t)-1;
    attr.fragsize  = (uint32_t)(TR_AUDIO_FRAME_SIZE * TR_AUDIO_CHANNELS * sizeof(float));

    audio->pa_stream = audio->pa.stream_new(audio->pa_ctx, "tailremote-loopback", &ss, NULL);
    if (!audio->pa_stream) {
        audio->pa.threaded_mainloop_unlock(audio->pa_loop);
        audio->using_pulse = true;
        stop_pulse_capture(audio);
        return false;
    }

    audio->pa.stream_set_read_callback(audio->pa_stream, on_pa_stream_read, audio);
    if (audio->pa.stream_connect_record(audio->pa_stream, monitor_dev, &attr,
                                        TR_PA_STREAM_ADJUST_LATENCY) < 0) {
        audio->pa.threaded_mainloop_unlock(audio->pa_loop);
        audio->using_pulse = true;
        stop_pulse_capture(audio);
        return false;
    }

    audio->pa.threaded_mainloop_unlock(audio->pa_loop);
    audio->using_pulse = true;
    return true;
}

#ifdef TAILREMOTE_HAS_PIPEWIRE

static pthread_once_t g_pw_init_once = PTHREAD_ONCE_INIT;

static void init_pipewire_once(void) {
    pw_init(NULL, NULL);
}

static void on_stream_state_changed(void *userdata,
                                    enum pw_stream_state old_state,
                                    enum pw_stream_state state,
                                    const char *error) {
    (void)userdata;
    (void)old_state;
    (void)state;
    (void)error;
}

static void on_stream_process(void *userdata) {
    struct tr_audio *audio = (struct tr_audio *)userdata;
    if (!audio || !audio->stream) {
        return;
    }

    struct pw_buffer *b = pw_stream_dequeue_buffer(audio->stream);
    if (!b) {
        return;
    }

    struct spa_buffer *buf = b->buffer;
    if (!buf || buf->n_datas < 1 || !buf->datas[0].data || !buf->datas[0].chunk) {
        pw_stream_queue_buffer(audio->stream, b);
        return;
    }

    const uint32_t offset = buf->datas[0].chunk->offset;
    const uint32_t size = buf->datas[0].chunk->size;
    const size_t stride = sizeof(float) * TR_AUDIO_CHANNELS;
    if (size < stride) {
        pw_stream_queue_buffer(audio->stream, b);
        return;
    }

    const float *src = (const float *)((const uint8_t *)buf->datas[0].data + offset);
    push_pcm_frames(audio, src, size / stride);

    pw_stream_queue_buffer(audio->stream, b);
}

static const struct pw_stream_events k_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_stream_state_changed,
    .process = on_stream_process,
};

#endif /* TAILREMOTE_HAS_PIPEWIRE */

tr_audio_t *tr_audio_create(tr_audio_pkt_cb on_opus_pkt, void *userdata) {
    struct tr_audio *audio = (struct tr_audio *)calloc(1, sizeof(*audio));
    if (!audio) {
        return NULL;
    }

    audio->on_opus_pkt = on_opus_pkt;
    audio->userdata = userdata;
    audio->opus = tailopus_create(TR_AUDIO_SAMPLE_RATE, TR_AUDIO_CHANNELS, TR_AUDIO_BITRATE_BPS);
    if (!audio->opus) {
        free(audio);
        return NULL;
    }

    return audio;
}

int tr_audio_start(tr_audio_t *audio) {
    if (!audio) {
        return -1;
    }
    if (audio->running) {
        return 0;
    }

    audio->accum_frames = 0;
    audio->next_pts_us = 0;

    char mon_dev[256];
    bool prefer_pulse = pulse_should_prefer_and_resolve_monitor(mon_dev, sizeof(mon_dev));
    if (prefer_pulse && start_pulse_capture(audio, mon_dev)) {
        audio->running = true;
        return 0;
    }

#ifdef TAILREMOTE_HAS_PIPEWIRE
    pthread_once(&g_pw_init_once, init_pipewire_once);

    audio->loop = pw_thread_loop_new("tailremote-audio", NULL);
    if (audio->loop) {
        pw_thread_loop_lock(audio->loop);

        struct pw_properties *props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Music",
            PW_KEY_STREAM_CAPTURE_SINK, "true",
            PW_KEY_NODE_LATENCY, "960/48000",
            NULL);

        audio->stream = pw_stream_new_simple(
            pw_thread_loop_get_loop(audio->loop),
            "tailremote-loopback",
            props,
            &k_stream_events,
            audio);

        if (audio->stream) {
            uint8_t pod_buf[1024];
            struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
            struct spa_audio_info_raw info;
            memset(&info, 0, sizeof(info));
            info.format = SPA_AUDIO_FORMAT_F32;
            info.channels = TR_AUDIO_CHANNELS;
            info.rate = TR_AUDIO_SAMPLE_RATE;
            info.position[0] = SPA_AUDIO_CHANNEL_FL;
            info.position[1] = SPA_AUDIO_CHANNEL_FR;

            const struct spa_pod *params[1];
            params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

            const enum pw_stream_flags flags =
                (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT |
                                       PW_STREAM_FLAG_MAP_BUFFERS |
                                       PW_STREAM_FLAG_RT_PROCESS);

            int rc = pw_stream_connect(audio->stream,
                                       PW_DIRECTION_INPUT,
                                       PW_ID_ANY,
                                       flags,
                                       params,
                                       1);
            if (rc >= 0 && pw_thread_loop_start(audio->loop) >= 0) {
                pw_thread_loop_unlock(audio->loop);
                audio->running = true;
                return 0;
            }
            if (rc >= 0) {
                pw_stream_disconnect(audio->stream);
            }
            pw_stream_destroy(audio->stream);
            audio->stream = NULL;
        }
        pw_thread_loop_unlock(audio->loop);
        pw_thread_loop_destroy(audio->loop);
        audio->loop = NULL;
    }
#endif

    if (start_pulse_capture(audio, mon_dev)) {
        audio->running = true;
        return 0;
    }

    audio->running = true;
    return 0;
}

void tr_audio_stop(tr_audio_t *audio) {
    if (!audio || !audio->running) {
        return;
    }

    if (audio->using_pulse) {
        stop_pulse_capture(audio);
    }

#ifdef TAILREMOTE_HAS_PIPEWIRE
    if (audio->loop) {
        pw_thread_loop_lock(audio->loop);
        if (audio->stream) {
            pw_stream_disconnect(audio->stream);
            pw_stream_destroy(audio->stream);
            audio->stream = NULL;
        }
        pw_thread_loop_unlock(audio->loop);
        pw_thread_loop_stop(audio->loop);
        pw_thread_loop_destroy(audio->loop);
        audio->loop = NULL;
    }
#endif

    audio->accum_frames = 0;
    audio->next_pts_us = 0;
    audio->running = false;
}

void tr_audio_destroy(tr_audio_t *audio) {
    if (!audio) {
        return;
    }
    tr_audio_stop(audio);
    if (audio->opus) {
        tailopus_destroy(audio->opus);
        audio->opus = NULL;
    }
    free(audio);
}
