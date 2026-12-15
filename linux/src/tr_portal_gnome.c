#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_portal.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PORTAL_BUS_NAME   "org.freedesktop.portal.Desktop"
#define PORTAL_OBJ_PATH   "/org/freedesktop/portal/desktop"
#define PORTAL_RD_IFACE   "org.freedesktop.portal.RemoteDesktop"
#define PORTAL_SC_IFACE   "org.freedesktop.portal.ScreenCast"
#define PORTAL_REQ_IFACE  "org.freedesktop.portal.Request"
#define PORTAL_SESS_IFACE "org.freedesktop.portal.Session"

#define MUTTER_DC_BUS     "org.gnome.Mutter.DisplayConfig"
#define MUTTER_DC_PATH    "/org/gnome/Mutter/DisplayConfig"
#define MUTTER_DC_IFACE   "org.gnome.Mutter.DisplayConfig"

#define TR_PORTAL_MAX_STREAMS 16
#define TR_PORTAL_MAX_MONS    16

/* Pure stream-to-display matching and coordinate mapping helpers live in tr_portal_helpers.c */

#ifdef TAILREMOTE_HAS_PORTAL

typedef enum {
    PORTAL_IDLE = 0,
    PORTAL_STARTING = 1,
    PORTAL_READY = 2,
} portal_state_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            cond_init;
    atomic_bool     shutting_down;

    portal_state_t  state;
    GDBusConnection *bus;
    GMainContext   *gctx;
    GMainLoop      *gloop;
    pthread_t       glib_thread;
    bool            glib_started;

    pthread_t       warmup_thread;
    bool            warmup_started;

    char            session_handle[256];
    guint           closed_sub_id;
    int             pw_fd;
    bool            cursor_embedded;
    uint32_t        devices_granted;

    tr_portal_stream_t streams[TR_PORTAL_MAX_STREAMS];
    int             stream_count;

    uint64_t        token_seq;
} portal_ctx_t;

static portal_ctx_t g_portal = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .pw_fd = -1,
};

static void ensure_cond_init_locked(void) {
    if (!g_portal.cond_init) {
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&g_portal.cv, &attr);
        pthread_condattr_destroy(&attr);
        g_portal.cond_init = true;
    }
}

typedef struct {
    GMainContext *gctx;
    GMainLoop    *gloop;
} glib_loop_args_t;

static void *glib_loop_main(void *arg) {
    glib_loop_args_t *args = (glib_loop_args_t *)arg;
    g_main_context_push_thread_default(args->gctx);
    g_main_loop_run(args->gloop);
    g_main_context_pop_thread_default(args->gctx);
    g_main_loop_unref(args->gloop);
    g_main_context_unref(args->gctx);
    free(args);
    return NULL;
}

static bool ensure_glib_and_bus_locked(void) {
    if (atomic_load(&g_portal.shutting_down)) {
        return false;
    }
    if (!g_portal.glib_started) {
        g_portal.gctx = g_main_context_new();
        if (!g_portal.gctx) {
            return false;
        }
        g_portal.gloop = g_main_loop_new(g_portal.gctx, FALSE);
        if (!g_portal.gloop) {
            g_main_context_unref(g_portal.gctx);
            g_portal.gctx = NULL;
            return false;
        }
        glib_loop_args_t *args = (glib_loop_args_t *)calloc(1, sizeof(*args));
        if (!args) {
            g_main_loop_unref(g_portal.gloop);
            g_main_context_unref(g_portal.gctx);
            g_portal.gloop = NULL;
            g_portal.gctx = NULL;
            return false;
        }
        args->gctx = g_main_context_ref(g_portal.gctx);
        args->gloop = g_main_loop_ref(g_portal.gloop);
        if (pthread_create(&g_portal.glib_thread, NULL, glib_loop_main, args) != 0) {
            g_main_loop_unref(args->gloop);
            g_main_context_unref(args->gctx);
            free(args);
            g_main_loop_unref(g_portal.gloop);
            g_main_context_unref(g_portal.gctx);
            g_portal.gloop = NULL;
            g_portal.gctx = NULL;
            return false;
        }
        g_portal.glib_started = true;
    }

    if (!g_portal.bus) {
        GError *err = NULL;
        g_portal.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
        if (!g_portal.bus) {
            if (err) {
                g_error_free(err);
            }
            return false;
        }
    }
    return true;
}

bool tr_portal_is_available(void) {
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) {
        if (err) g_error_free(err);
        return false;
    }

    /* Check if portal service is already owned or activatable */
    GVariant *owner = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "NameHasOwner", g_variant_new("(s)", PORTAL_BUS_NAME),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (owner) {
        gboolean has_owner = FALSE;
        g_variant_get(owner, "(b)", &has_owner);
        g_variant_unref(owner);
        if (has_owner) {
            g_object_unref(bus);
            return true;
        }
    }

    GVariant *acts = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ListActivatableNames", NULL,
        G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    bool found = false;
    if (acts) {
        GVariantIter *iter = NULL;
        const char *name = NULL;
        g_variant_get(acts, "(as)", &iter);
        while (g_variant_iter_loop(iter, "&s", &name)) {
            if (strcmp(name, PORTAL_BUS_NAME) == 0) {
                found = true;
                break;
            }
        }
        g_variant_iter_free(iter);
        g_variant_unref(acts);
    }

    g_object_unref(bus);
    return found;
}

typedef struct {
    char   connector[64];
    char   vendor[64];
    char   product[64];
    char   display_name[128];
    int    width;
    int    height;
    double refresh_hz;
} mutter_phys_mon_t;

int tr_portal_list_mutter_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) {
        return -1;
    }

    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) {
        if (err) g_error_free(err);
        return -1;
    }

    GVariant *res = g_dbus_connection_call_sync(
        bus, MUTTER_DC_BUS, MUTTER_DC_PATH, MUTTER_DC_IFACE,
        "GetCurrentState", NULL,
        G_VARIANT_TYPE("(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    g_object_unref(bus);
    if (!res) {
        if (err) g_error_free(err);
        return -1;
    }

    guint32 serial = 0;
    GVariant *monitors_v = NULL;
    GVariant *logical_v = NULL;
    g_variant_get(res, "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})@a{sv})",
                  &serial, &monitors_v, &logical_v, NULL);
    (void)serial;

    mutter_phys_mon_t phys[TR_PORTAL_MAX_MONS];
    int phys_count = 0;

    if (monitors_v) {
        GVariantIter mon_iter;
        GVariant *mon_item = NULL;
        g_variant_iter_init(&mon_iter, monitors_v);
        while ((mon_item = g_variant_iter_next_value(&mon_iter)) != NULL &&
               phys_count < TR_PORTAL_MAX_MONS) {
            const char *conn = NULL;
            const char *vend = NULL;
            const char *prod = NULL;
            const char *ser = NULL;
            GVariant *modes_v = NULL;
            GVariant *mon_props_v = NULL;

            g_variant_get(mon_item, "((&s&s&s&s)@a(siiddada{sv})@a{sv})",
                          &conn, &vend, &prod, &ser, &modes_v, &mon_props_v);
            (void)ser;

            mutter_phys_mon_t *pm = &phys[phys_count];
            memset(pm, 0, sizeof(*pm));
            snprintf(pm->connector, sizeof(pm->connector), "%s", conn ? conn : "");
            snprintf(pm->vendor, sizeof(pm->vendor), "%s", vend ? vend : "");
            snprintf(pm->product, sizeof(pm->product), "%s", prod ? prod : "");

            if (mon_props_v) {
                const char *dname = NULL;
                if (g_variant_lookup(mon_props_v, "display-name", "&s", &dname) && dname) {
                    snprintf(pm->display_name, sizeof(pm->display_name), "%s", dname);
                }
                g_variant_unref(mon_props_v);
            }

            if (modes_v) {
                GVariantIter mode_iter;
                GVariant *mode_item = NULL;
                g_variant_iter_init(&mode_iter, modes_v);
                while ((mode_item = g_variant_iter_next_value(&mode_iter)) != NULL) {
                    const char *mid = NULL;
                    gint32 mw = 0, mh = 0;
                    gdouble mrefresh = 0.0, mscale = 1.0;
                    GVariant *supp_v = NULL;
                    GVariant *mprops_v = NULL;
                    g_variant_get(mode_item, "(&siidd@ad@a{sv})",
                                  &mid, &mw, &mh, &mrefresh, &mscale, &supp_v, &mprops_v);
                    (void)mid; (void)mscale;
                    if (supp_v) g_variant_unref(supp_v);

                    gboolean is_cur = FALSE;
                    if (mprops_v) {
                        if (g_variant_lookup(mprops_v, "is-current", "b", &is_cur) && is_cur) {
                            pm->width = mw;
                            pm->height = mh;
                            pm->refresh_hz = mrefresh;
                        }
                        g_variant_unref(mprops_v);
                    }
                    g_variant_unref(mode_item);
                    if (is_cur) break;
                }
                g_variant_unref(modes_v);
            }

            if (pm->connector[0] && pm->width > 0 && pm->height > 0) {
                phys_count++;
            }
            g_variant_unref(mon_item);
        }
        g_variant_unref(monitors_v);
    }

    int count = 0;
    bool any_primary = false;

    if (logical_v) {
        GVariantIter log_iter;
        GVariant *log_item = NULL;
        g_variant_iter_init(&log_iter, logical_v);
        while ((log_item = g_variant_iter_next_value(&log_iter)) != NULL && count < max_out) {
            gint32 lx = 0, ly = 0;
            gdouble lscale = 1.0;
            guint32 transform = 0;
            gboolean primary = FALSE;
            GVariant *lmons_v = NULL;
            GVariant *lprops_v = NULL;

            g_variant_get(log_item, "(iidub@a(ssss)@a{sv})",
                          &lx, &ly, &lscale, &transform, &primary, &lmons_v, &lprops_v);
            if (lprops_v) g_variant_unref(lprops_v);

            if (lmons_v) {
                GVariantIter lm_iter;
                GVariant *lm_item = NULL;
                g_variant_iter_init(&lm_iter, lmons_v);
                while ((lm_item = g_variant_iter_next_value(&lm_iter)) != NULL && count < max_out) {
                    const char *l_conn = NULL, *l_vend = NULL, *l_prod = NULL, *l_ser = NULL;
                    g_variant_get(lm_item, "(&s&s&s&s)", &l_conn, &l_vend, &l_prod, &l_ser);
                    (void)l_vend; (void)l_prod; (void)l_ser;

                    for (int p = 0; p < phys_count; ++p) {
                        if (strcmp(phys[p].connector, l_conn) == 0) {
                            tr_display_t d;
                            memset(&d, 0, sizeof(d));
                            snprintf(d.id, sizeof(d.id), "%s", phys[p].connector);
                            if (phys[p].display_name[0]) {
                                snprintf(d.name, sizeof(d.name), "%s", phys[p].display_name);
                            } else if (phys[p].vendor[0] && phys[p].product[0]) {
                                snprintf(d.name, sizeof(d.name), "%s %s",
                                         phys[p].vendor, phys[p].product);
                            } else {
                                snprintf(d.name, sizeof(d.name), "%s", phys[p].connector);
                            }
                            d.x = lx;
                            d.y = ly;
                            bool rotated = (transform & 1u) != 0;
                            d.width = rotated ? phys[p].height : phys[p].width;
                            d.height = rotated ? phys[p].width : phys[p].height;
                            d.refresh_hz = (int32_t)lround(phys[p].refresh_hz);
                            d.scale = (lscale > 0.1) ? (float)lscale : 1.0f;
                            d.primary = (primary != FALSE);
                            d.headless = false;
                            if (d.primary) any_primary = true;
                            out[count++] = d;
                            break;
                        }
                    }
                    g_variant_unref(lm_item);
                }
                g_variant_unref(lmons_v);
            }
            g_variant_unref(log_item);
        }
        g_variant_unref(logical_v);
    }

    g_variant_unref(res);

    if (count > 0 && !any_primary) {
        out[0].primary = true;
    }
    return count;
}

typedef struct {
    atomic_int      refcnt;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            done;
    guint32         code;
    GVariant       *results;
} portal_req_wait_t;

static void wait_ctx_unref(gpointer p) {
    portal_req_wait_t *w = (portal_req_wait_t *)p;
    if (!w) return;
    if (atomic_fetch_sub(&w->refcnt, 1) == 1) {
        if (w->results) {
            g_variant_unref(w->results);
            w->results = NULL;
        }
        pthread_cond_destroy(&w->cv);
        pthread_mutex_destroy(&w->mu);
        free(w);
    }
}

static void on_portal_request_response(GDBusConnection *conn,
                                       const gchar *sender_name,
                                       const gchar *object_path,
                                       const gchar *interface_name,
                                       const gchar *signal_name,
                                       GVariant *parameters,
                                       gpointer user_data) {
    (void)conn; (void)sender_name; (void)object_path;
    (void)interface_name; (void)signal_name;
    portal_req_wait_t *w = (portal_req_wait_t *)user_data;
    if (!w) return;

    guint32 code = 2;
    GVariant *results = NULL;
    g_variant_get(parameters, "(u@a{sv})", &code, &results);

    pthread_mutex_lock(&w->mu);
    if (!w->done) {
        w->code = code;
        w->results = results; /* takes ref */
        w->done = true;
        pthread_cond_broadcast(&w->cv);
    } else if (results) {
        g_variant_unref(results);
    }
    pthread_mutex_unlock(&w->mu);
}

static void on_portal_session_closed(GDBusConnection *conn,
                                     const gchar *sender_name,
                                     const gchar *object_path,
                                     const gchar *interface_name,
                                     const gchar *signal_name,
                                     GVariant *parameters,
                                     gpointer user_data) {
    (void)conn; (void)sender_name; (void)object_path;
    (void)interface_name; (void)signal_name; (void)parameters; (void)user_data;

    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.closed_sub_id != 0 && g_portal.bus) {
        g_dbus_connection_signal_unsubscribe(g_portal.bus, g_portal.closed_sub_id);
        g_portal.closed_sub_id = 0;
    }
    if (g_portal.pw_fd >= 0) {
        close(g_portal.pw_fd);
        g_portal.pw_fd = -1;
    }
    g_portal.session_handle[0] = '\0';
    g_portal.stream_count = 0;
    g_portal.devices_granted = 0;
    g_portal.cursor_embedded = false;
    if (g_portal.state == PORTAL_READY) {
        g_portal.state = PORTAL_IDLE;
    }
    if (g_portal.cond_init) {
        pthread_cond_broadcast(&g_portal.cv);
    }
    pthread_mutex_unlock(&g_portal.mu);
}

static bool build_request_path(GDBusConnection *bus, const char *handle_token,
                               char *out, size_t cap) {
    const gchar *uniq = g_dbus_connection_get_unique_name(bus);
    if (!uniq || uniq[0] == '\0') {
        return false;
    }
    const char *p = (uniq[0] == ':') ? (uniq + 1) : uniq;
    char sender_clean[128];
    size_t j = 0;
    for (size_t i = 0; p[i] && j + 1 < sizeof(sender_clean); ++i) {
        sender_clean[j++] = (p[i] == '.') ? '_' : p[i];
    }
    sender_clean[j] = '\0';
    int n = snprintf(out, cap, "/org/freedesktop/portal/desktop/request/%s/%s",
                     sender_clean, handle_token);
    return n > 0 && (size_t)n < cap;
}

typedef struct {
    atomic_int          refcnt;
    pthread_mutex_t     mu;
    pthread_cond_t      cv;
    GDBusConnection    *bus;
    char                sender[128];
    char                iface[128];
    char                member[64];
    char                obj_path[256];
    GDBusSignalFlags    flags;
    GDBusSignalCallback callback;
    gpointer            user_data;
    GDestroyNotify      user_data_free_func;
    bool                done;
    bool                cancelled;
    bool                ownership_transferred;
    guint               sub_id;
} portal_sub_req_t;

static void sub_req_unref(gpointer p) {
    portal_sub_req_t *r = (portal_sub_req_t *)p;
    if (!r) return;
    if (atomic_fetch_sub(&r->refcnt, 1) == 1) {
        if (!r->ownership_transferred && r->user_data_free_func) {
            r->user_data_free_func(r->user_data);
        }
        if (r->bus) {
            g_object_unref(r->bus);
        }
        pthread_cond_destroy(&r->cv);
        pthread_mutex_destroy(&r->mu);
        free(r);
    }
}

static gboolean on_glib_subscribe_idle(gpointer data) {
    portal_sub_req_t *r = (portal_sub_req_t *)data;
    if (!r) return G_SOURCE_REMOVE;

    pthread_mutex_lock(&r->mu);
    if (r->cancelled) {
        r->done = true;
        pthread_cond_broadcast(&r->cv);
        pthread_mutex_unlock(&r->mu);
        return G_SOURCE_REMOVE;
    }
    pthread_mutex_unlock(&r->mu);

    guint id = g_dbus_connection_signal_subscribe(
        r->bus,
        r->sender[0] ? r->sender : NULL,
        r->iface[0] ? r->iface : NULL,
        r->member[0] ? r->member : NULL,
        r->obj_path[0] ? r->obj_path : NULL,
        NULL,
        r->flags,
        r->callback,
        r->user_data,
        r->user_data_free_func);

    pthread_mutex_lock(&r->mu);
    if (id != 0) {
        r->ownership_transferred = true;
        if (r->cancelled) {
            pthread_mutex_unlock(&r->mu);
            g_dbus_connection_signal_unsubscribe(r->bus, id);
            pthread_mutex_lock(&r->mu);
            id = 0;
        }
    }
    r->sub_id = id;
    r->done = true;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return G_SOURCE_REMOVE;
}

static guint portal_subscribe_signal_on_gctx(GDBusConnection *bus,
                                             GMainContext *gctx,
                                             const char *sender,
                                             const char *iface,
                                             const char *member,
                                             const char *obj_path,
                                             GDBusSignalFlags flags,
                                             GDBusSignalCallback cb,
                                             gpointer user_data,
                                             GDestroyNotify free_fn) {
    if (!bus || !gctx) {
        if (free_fn) free_fn(user_data);
        return 0;
    }

    portal_sub_req_t *r = (portal_sub_req_t *)calloc(1, sizeof(*r));
    if (!r) {
        if (free_fn) free_fn(user_data);
        return 0;
    }

    atomic_init(&r->refcnt, 2);
    pthread_mutex_init(&r->mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&r->cv, &attr);
    pthread_condattr_destroy(&attr);

    r->bus = g_object_ref(bus);
    if (sender) snprintf(r->sender, sizeof(r->sender), "%s", sender);
    if (iface) snprintf(r->iface, sizeof(r->iface), "%s", iface);
    if (member) snprintf(r->member, sizeof(r->member), "%s", member);
    if (obj_path) snprintf(r->obj_path, sizeof(r->obj_path), "%s", obj_path);
    r->flags = flags;
    r->callback = cb;
    r->user_data = user_data;
    r->user_data_free_func = free_fn;

    GSource *src = g_idle_source_new();
    g_source_set_priority(src, G_PRIORITY_HIGH);
    g_source_set_callback(src, on_glib_subscribe_idle, r, sub_req_unref);
    g_source_attach(src, gctx);
    g_source_unref(src);

    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += 5;

    pthread_mutex_lock(&r->mu);
    while (!r->done && !atomic_load(&g_portal.shutting_down)) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > dl.tv_sec ||
            (now.tv_sec == dl.tv_sec && now.tv_nsec >= dl.tv_nsec)) {
            break;
        }
        struct timespec slice = now;
        slice.tv_nsec += 200000000L;
        if (slice.tv_nsec >= 1000000000L) {
            slice.tv_sec += 1;
            slice.tv_nsec -= 1000000000L;
        }
        if (slice.tv_sec > dl.tv_sec ||
            (slice.tv_sec == dl.tv_sec && slice.tv_nsec > dl.tv_nsec)) {
            slice = dl;
        }
        (void)pthread_cond_timedwait(&r->cv, &r->mu, &slice);
    }
    guint sub_id = 0;
    if (!r->done) {
        r->cancelled = true;
    } else {
        sub_id = r->sub_id;
    }
    pthread_mutex_unlock(&r->mu);

    sub_req_unref(r);
    return sub_id;
}

static int portal_call_and_wait(GDBusConnection *bus,
                                GMainContext *gctx,
                                const char *iface,
                                const char *method,
                                GVariant *params,
                                const char *handle_token,
                                int timeout_ms,
                                guint32 *out_code,
                                GVariant **out_results) {
    if (out_code) *out_code = 2;
    if (out_results) *out_results = NULL;

    char req_path[256];
    if (!build_request_path(bus, handle_token, req_path, sizeof(req_path))) {
        g_variant_ref_sink(params);
        g_variant_unref(params);
        return -1;
    }

    portal_req_wait_t *wait_ctx = (portal_req_wait_t *)calloc(1, sizeof(*wait_ctx));
    if (!wait_ctx) {
        g_variant_ref_sink(params);
        g_variant_unref(params);
        return -1;
    }
    atomic_init(&wait_ctx->refcnt, 1);
    pthread_mutex_init(&wait_ctx->mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&wait_ctx->cv, &attr);
    pthread_condattr_destroy(&attr);

    atomic_fetch_add(&wait_ctx->refcnt, 1);
    guint sub_id = portal_subscribe_signal_on_gctx(
        bus,
        gctx,
        PORTAL_BUS_NAME,
        PORTAL_REQ_IFACE,
        "Response",
        req_path,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_portal_request_response,
        wait_ctx,
        wait_ctx_unref);
    if (sub_id == 0) {
        g_variant_ref_sink(params);
        g_variant_unref(params);
        wait_ctx_unref(wait_ctx);
        return -1;
    }

    GError *err = NULL;
    GVariant *call_res = g_dbus_connection_call_sync(
        bus, PORTAL_BUS_NAME, PORTAL_OBJ_PATH, iface, method,
        params, G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &err);

    if (!call_res) {
        if (err) {
            fprintf(stderr, "[portal] %s.%s failed: %s\n", iface, method, err->message);
            g_error_free(err);
        }
        if (sub_id != 0) {
            g_dbus_connection_signal_unsubscribe(bus, sub_id);
        }
        wait_ctx_unref(wait_ctx);
        return -1;
    }

    const gchar *returned_path = NULL;
    g_variant_get(call_res, "(&o)", &returned_path);
    guint alt_sub_id = 0;
    if (returned_path && strcmp(returned_path, req_path) != 0) {
        atomic_fetch_add(&wait_ctx->refcnt, 1);
        alt_sub_id = portal_subscribe_signal_on_gctx(
            bus, gctx, PORTAL_BUS_NAME, PORTAL_REQ_IFACE, "Response", returned_path,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_portal_request_response, wait_ctx, wait_ctx_unref);
    }
    g_variant_unref(call_res);

    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec += 1;
        dl.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&wait_ctx->mu);
    while (!wait_ctx->done && !atomic_load(&g_portal.shutting_down)) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > dl.tv_sec ||
            (now.tv_sec == dl.tv_sec && now.tv_nsec >= dl.tv_nsec)) {
            break;
        }
        struct timespec slice = now;
        slice.tv_nsec += 200000000L; /* 200 ms slice for prompt shutdown wakeup */
        if (slice.tv_nsec >= 1000000000L) {
            slice.tv_sec += 1;
            slice.tv_nsec -= 1000000000L;
        }
        if (slice.tv_sec > dl.tv_sec ||
            (slice.tv_sec == dl.tv_sec && slice.tv_nsec > dl.tv_nsec)) {
            slice = dl;
        }
        (void)pthread_cond_timedwait(&wait_ctx->cv, &wait_ctx->mu, &slice);
    }
    bool done = wait_ctx->done;
    guint32 code = wait_ctx->code;
    GVariant *results = wait_ctx->results;
    wait_ctx->results = NULL;
    pthread_mutex_unlock(&wait_ctx->mu);

    if (sub_id != 0) {
        g_dbus_connection_signal_unsubscribe(bus, sub_id);
    }
    if (alt_sub_id != 0) {
        g_dbus_connection_signal_unsubscribe(bus, alt_sub_id);
    }
    wait_ctx_unref(wait_ctx);

    if (!done) {
        fprintf(stderr, "[portal] %s.%s timed out waiting for Response on %s\n",
                iface, method, req_path);
        if (results) g_variant_unref(results);
        return -1;
    }

    if (out_code) *out_code = code;
    if (out_results) *out_results = results;
    else if (results) g_variant_unref(results);
    return 0;
}

static uint32_t query_portal_u32_prop(GDBusConnection *bus, const char *iface, const char *prop, uint32_t fallback) {
    GVariant *res = g_dbus_connection_call_sync(
        bus, PORTAL_BUS_NAME, PORTAL_OBJ_PATH, "org.freedesktop.DBus.Properties",
        "Get", g_variant_new("(ss)", iface, prop),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (!res) {
        return fallback;
    }
    GVariant *inner = NULL;
    g_variant_get(res, "(v)", &inner);
    uint32_t val = fallback;
    if (inner) {
        if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
            val = g_variant_get_uint32(inner);
        }
        g_variant_unref(inner);
    }
    g_variant_unref(res);
    return val;
}

static bool restore_token_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        int n = snprintf(out, cap, "%s/tailremote/portal_restore_token", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s/.config/tailremote/portal_restore_token", home);
    return n > 0 && (size_t)n < cap;
}

static bool load_restore_token(char *out, size_t cap) {
    out[0] = '\0';
    char path[PATH_MAX];
    if (!restore_token_path(path, sizeof(path))) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = false;
    if (fgets(out, (int)cap, f)) {
        size_t len = strlen(out);
        while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
            out[--len] = '\0';
        }
        ok = (len > 0);
    }
    fclose(f);
    return ok;
}

static void save_restore_token(const char *tok) {
    if (!tok || !tok[0]) return;
    char path[PATH_MAX];
    if (!restore_token_path(path, sizeof(path))) return;

    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        (void)mkdir(dir, 0700);
    }

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t len = strlen(tok);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, tok + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
    close(fd);
}

static void delete_restore_token(void) {
    char path[PATH_MAX];
    if (restore_token_path(path, sizeof(path))) {
        (void)unlink(path);
    }
}

static void close_session_handle_dbus(GDBusConnection *bus, const char *session_handle) {
    if (!bus || !session_handle || !session_handle[0]) return;
    GVariant *res = g_dbus_connection_call_sync(
        bus, PORTAL_BUS_NAME, session_handle, PORTAL_SESS_IFACE,
        "Close", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    if (res) g_variant_unref(res);
}

int tr_portal_ensure_ready(int timeout_ms) {
    if (timeout_ms <= 0) timeout_ms = 90000;

    pthread_mutex_lock(&g_portal.mu);
    ensure_cond_init_locked();

    while (g_portal.state == PORTAL_STARTING) {
        if (atomic_load(&g_portal.shutting_down)) {
            pthread_mutex_unlock(&g_portal.mu);
            return -1;
        }
        pthread_cond_wait(&g_portal.cv, &g_portal.mu);
    }

    if (g_portal.state == PORTAL_READY && g_portal.pw_fd >= 0 &&
        g_portal.session_handle[0] && g_portal.stream_count > 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return 0;
    }

    if (atomic_load(&g_portal.shutting_down) || !ensure_glib_and_bus_locked()) {
        pthread_mutex_unlock(&g_portal.mu);
        return -1;
    }

    g_portal.state = PORTAL_STARTING;
    GDBusConnection *bus = g_portal.bus;
    g_object_ref(bus);
    GMainContext *gctx = g_main_context_ref(g_portal.gctx);
    uint64_t seq_base = ++g_portal.token_seq;
    pthread_mutex_unlock(&g_portal.mu);

    char sess_handle[256] = {0};
    guint closed_sub_id = 0;
    int pw_fd = -1;
    bool cursor_embedded = false;
    uint32_t devices_granted = 0;
    tr_portal_stream_t streams[TR_PORTAL_MAX_STREAMS];
    int stream_count = 0;
    memset(streams, 0, sizeof(streams));

    uint32_t rd_ver = query_portal_u32_prop(bus, PORTAL_RD_IFACE, "version", 1u);
    uint32_t avail_cursors = query_portal_u32_prop(bus, PORTAL_SC_IFACE, "AvailableCursorModes", 1u);

    char htok1[64], stok[64];
    snprintf(htok1, sizeof(htok1), "tr_cs_%d_%llu", (int)getpid(), (unsigned long long)seq_base);
    snprintf(stok, sizeof(stok), "tr_sess_%d_%llu", (int)getpid(), (unsigned long long)seq_base);

    /* 1. RemoteDesktop.CreateSession */
    GVariantBuilder b1;
    g_variant_builder_init(&b1, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b1, "{sv}", "handle_token", g_variant_new_string(htok1));
    g_variant_builder_add(&b1, "{sv}", "session_handle_token", g_variant_new_string(stok));

    guint32 code = 2;
    GVariant *res1 = NULL;
    if (portal_call_and_wait(bus, gctx, PORTAL_RD_IFACE, "CreateSession",
                             g_variant_new("(@a{sv})", g_variant_builder_end(&b1)),
                             htok1, 10000, &code, &res1) != 0) {
        if (res1) g_variant_unref(res1);
        goto fail;
    }
    if (code != 0 || !res1) {
        fprintf(stderr, "[portal] CreateSession returned code=%u\n", (unsigned)code);
        if (res1) g_variant_unref(res1);
        goto fail;
    }

    GVariant *sh_var = g_variant_lookup_value(res1, "session_handle", NULL);
    if (sh_var) {
        if (g_variant_is_of_type(sh_var, G_VARIANT_TYPE_STRING) ||
            g_variant_is_of_type(sh_var, G_VARIANT_TYPE_OBJECT_PATH)) {
            snprintf(sess_handle, sizeof(sess_handle), "%s", g_variant_get_string(sh_var, NULL));
        }
        g_variant_unref(sh_var);
    }
    g_variant_unref(res1);
    if (!sess_handle[0]) {
        fprintf(stderr, "[portal] CreateSession missing session_handle\n");
        goto fail;
    }

    closed_sub_id = portal_subscribe_signal_on_gctx(
        bus, gctx, PORTAL_BUS_NAME, PORTAL_SESS_IFACE, "Closed", sess_handle,
        G_DBUS_SIGNAL_FLAGS_NONE, on_portal_session_closed, NULL, NULL);

    char saved_token[256];
    bool have_saved_token = load_restore_token(saved_token, sizeof(saved_token));
    bool sent_restore_token = false;

    /* 2. RemoteDesktop.SelectDevices (Keyboard | Pointer) */
    char htok2[64];
    snprintf(htok2, sizeof(htok2), "tr_sd_%d_%llu", (int)getpid(), (unsigned long long)seq_base);
    GVariantBuilder b2;
    g_variant_builder_init(&b2, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b2, "{sv}", "handle_token", g_variant_new_string(htok2));
    g_variant_builder_add(&b2, "{sv}", "types", g_variant_new_uint32(1u | 2u));
    if (rd_ver >= 2u) {
        g_variant_builder_add(&b2, "{sv}", "persist_mode", g_variant_new_uint32(2u));
        if (have_saved_token) {
            g_variant_builder_add(&b2, "{sv}", "restore_token", g_variant_new_string(saved_token));
            sent_restore_token = true;
        }
    }
    GVariant *res2 = NULL;
    if (portal_call_and_wait(bus, gctx, PORTAL_RD_IFACE, "SelectDevices",
                             g_variant_new("(o@a{sv})", sess_handle, g_variant_builder_end(&b2)),
                             htok2, 10000, &code, &res2) != 0) {
        if (res2) g_variant_unref(res2);
        goto fail;
    }
    if (code != 0) {
        fprintf(stderr, "[portal] SelectDevices returned code=%u\n", (unsigned)code);
        if (res2) g_variant_unref(res2);
        goto fail;
    }
    if (res2) g_variant_unref(res2);

    /* 3. ScreenCast.SelectSources (Monitor, multiple=true, cursor_mode=Embedded if available) */
    char htok3[64];
    snprintf(htok3, sizeof(htok3), "tr_ss_%d_%llu", (int)getpid(), (unsigned long long)seq_base);
    uint32_t want_cursor = (avail_cursors & 2u) ? 2u : 1u;
    cursor_embedded = (want_cursor == 2u);

    GVariantBuilder b3;
    g_variant_builder_init(&b3, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b3, "{sv}", "handle_token", g_variant_new_string(htok3));
    g_variant_builder_add(&b3, "{sv}", "types", g_variant_new_uint32(1u));
    g_variant_builder_add(&b3, "{sv}", "multiple", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&b3, "{sv}", "cursor_mode", g_variant_new_uint32(want_cursor));
    GVariant *res3 = NULL;
    if (portal_call_and_wait(bus, gctx, PORTAL_SC_IFACE, "SelectSources",
                             g_variant_new("(o@a{sv})", sess_handle, g_variant_builder_end(&b3)),
                             htok3, 10000, &code, &res3) != 0) {
        if (res3) g_variant_unref(res3);
        goto fail;
    }
    if (code != 0) {
        fprintf(stderr, "[portal] SelectSources returned code=%u\n", (unsigned)code);
        if (res3) g_variant_unref(res3);
        goto fail;
    }
    if (res3) g_variant_unref(res3);

    /* 4. RemoteDesktop.Start (shows GNOME permission prompt unless restored) */
    char htok4[64];
    snprintf(htok4, sizeof(htok4), "tr_st_%d_%llu", (int)getpid(), (unsigned long long)seq_base);
    GVariantBuilder b4;
    g_variant_builder_init(&b4, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b4, "{sv}", "handle_token", g_variant_new_string(htok4));

    GVariant *res4 = NULL;
    if (portal_call_and_wait(bus, gctx, PORTAL_RD_IFACE, "Start",
                             g_variant_new("(os@a{sv})", sess_handle, "", g_variant_builder_end(&b4)),
                             htok4, timeout_ms, &code, &res4) != 0) {
        if (sent_restore_token) {
            delete_restore_token();
        }
        if (res4) g_variant_unref(res4);
        goto fail;
    }
    if (code != 0 || !res4) {
        fprintf(stderr, "[portal] Start returned code=%u\n", (unsigned)code);
        if (sent_restore_token) {
            delete_restore_token();
        }
        if (res4) g_variant_unref(res4);
        goto fail;
    }

    const char *new_tok = NULL;
    if (g_variant_lookup(res4, "restore_token", "&s", &new_tok) && new_tok && new_tok[0]) {
        save_restore_token(new_tok);
    }
    (void)g_variant_lookup(res4, "devices", "u", &devices_granted);

    GVariant *streams_v = g_variant_lookup_value(res4, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (streams_v) {
        GVariantIter siter;
        guint32 nid = 0;
        GVariant *sprops = NULL;
        g_variant_iter_init(&siter, streams_v);
        while (stream_count < TR_PORTAL_MAX_STREAMS &&
               g_variant_iter_loop(&siter, "(u@a{sv})", &nid, &sprops)) {
            tr_portal_stream_t *st = &streams[stream_count++];
            memset(st, 0, sizeof(*st));
            st->node_id = nid;
            if (sprops) {
                GVariant *pos_v = g_variant_lookup_value(sprops, "position", G_VARIANT_TYPE("(ii)"));
                if (pos_v) {
                    g_variant_get(pos_v, "(ii)", &st->pos_x, &st->pos_y);
                    g_variant_unref(pos_v);
                }
                GVariant *sz_v = g_variant_lookup_value(sprops, "size", G_VARIANT_TYPE("(ii)"));
                if (sz_v) {
                    g_variant_get(sz_v, "(ii)", &st->logical_w, &st->logical_h);
                    g_variant_unref(sz_v);
                }
            }
        }
        g_variant_unref(streams_v);
    }
    g_variant_unref(res4);

    if (stream_count <= 0) {
        fprintf(stderr, "[portal] Start returned 0 ScreenCast streams\n");
        goto fail;
    }

    /* Match streams against Mutter physical connectors for display_id + logical sizes */
    tr_display_t disps[TR_PORTAL_MAX_MONS];
    int disp_n = tr_portal_list_mutter_displays(disps, TR_PORTAL_MAX_MONS);
    if (disp_n > 0) {
        tr_portal_match_streams_to_displays(streams, stream_count, disps, disp_n);
    } else {
        for (int i = 0; i < stream_count; ++i) {
            snprintf(streams[i].display_id, sizeof(streams[i].display_id),
                     "portal-%u", streams[i].node_id);
        }
    }

    /* 5. ScreenCast.OpenPipeWireRemote */
    GVariantBuilder b5;
    g_variant_builder_init(&b5, G_VARIANT_TYPE_VARDICT);
    GUnixFDList *fd_list = NULL;
    GError *err = NULL;
    GVariant *res5 = g_dbus_connection_call_with_unix_fd_list_sync(
        bus, PORTAL_BUS_NAME, PORTAL_OBJ_PATH, PORTAL_SC_IFACE,
        "OpenPipeWireRemote",
        g_variant_new("(o@a{sv})", sess_handle, g_variant_builder_end(&b5)),
        G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &fd_list, NULL, &err);
    if (!res5 || !fd_list) {
        if (err) {
            fprintf(stderr, "[portal] OpenPipeWireRemote failed: %s\n", err->message);
            g_error_free(err);
        }
        if (res5) g_variant_unref(res5);
        if (fd_list) g_object_unref(fd_list);
        goto fail;
    }

    gint32 fd_idx = 0;
    g_variant_get(res5, "(h)", &fd_idx);
    g_variant_unref(res5);

    pw_fd = g_unix_fd_list_get(fd_list, fd_idx, &err);
    g_object_unref(fd_list);
    if (pw_fd < 0) {
        if (err) {
            fprintf(stderr, "[portal] g_unix_fd_list_get failed: %s\n", err->message);
            g_error_free(err);
        }
        goto fail;
    }
    int fd_flags = fcntl(pw_fd, F_GETFD, 0);
    if (fd_flags >= 0) (void)fcntl(pw_fd, F_SETFD, fd_flags | FD_CLOEXEC);

    pthread_mutex_lock(&g_portal.mu);
    if (atomic_load(&g_portal.shutting_down)) {
        pthread_mutex_unlock(&g_portal.mu);
        goto fail;
    }
    if (g_portal.pw_fd >= 0) close(g_portal.pw_fd);
    if (g_portal.closed_sub_id != 0) {
        g_dbus_connection_signal_unsubscribe(bus, g_portal.closed_sub_id);
    }
    snprintf(g_portal.session_handle, sizeof(g_portal.session_handle), "%s", sess_handle);
    g_portal.closed_sub_id = closed_sub_id;
    g_portal.pw_fd = pw_fd;
    g_portal.cursor_embedded = cursor_embedded;
    g_portal.devices_granted = devices_granted;
    g_portal.stream_count = stream_count;
    memcpy(g_portal.streams, streams, (size_t)stream_count * sizeof(streams[0]));
    g_portal.state = PORTAL_READY;
    pthread_cond_broadcast(&g_portal.cv);
    pthread_mutex_unlock(&g_portal.mu);

    g_main_context_unref(gctx);
    g_object_unref(bus);
    return 0;

fail:
    if (pw_fd >= 0) close(pw_fd);
    if (closed_sub_id != 0) {
        g_dbus_connection_signal_unsubscribe(bus, closed_sub_id);
    }
    if (sess_handle[0]) {
        close_session_handle_dbus(bus, sess_handle);
    }
    g_main_context_unref(gctx);
    g_object_unref(bus);

    pthread_mutex_lock(&g_portal.mu);
    g_portal.state = PORTAL_IDLE;
    pthread_cond_broadcast(&g_portal.cv);
    pthread_mutex_unlock(&g_portal.mu);
    return -1;
}

static void *warmup_thread_main(void *arg) {
    (void)arg;
    (void)tr_portal_ensure_ready(120000);
    return NULL;
}

void tr_portal_warmup_async(void) {
    const char *no_eager = getenv("TAILREMOTE_NO_EAGER_PORTAL");
    if (no_eager && no_eager[0] != '\0') {
        return;
    }
    if (!tr_portal_is_available()) {
        return;
    }

    pthread_mutex_lock(&g_portal.mu);
    ensure_cond_init_locked();
    if (!atomic_load(&g_portal.shutting_down) && !g_portal.warmup_started &&
        g_portal.state == PORTAL_IDLE) {
        if (pthread_create(&g_portal.warmup_thread, NULL, warmup_thread_main, NULL) == 0) {
            g_portal.warmup_started = true;
        }
    }
    pthread_mutex_unlock(&g_portal.mu);
}

static const tr_portal_stream_t *find_stream_locked(const char *display_id) {
    if (g_portal.stream_count <= 0) return NULL;
    if (display_id && display_id[0]) {
        for (int i = 0; i < g_portal.stream_count; ++i) {
            if (strcmp(g_portal.streams[i].display_id, display_id) == 0) {
                return &g_portal.streams[i];
            }
        }
    }
    return &g_portal.streams[0];
}

int tr_portal_acquire_stream(const char *display_id,
                             int *out_pw_fd_dup,
                             uint32_t *out_node_id,
                             bool *out_cursor_embedded) {
    if (!out_pw_fd_dup || !out_node_id) {
        return -1;
    }
    *out_pw_fd_dup = -1;
    *out_node_id = 0;
    if (out_cursor_embedded) *out_cursor_embedded = false;

    if (tr_portal_ensure_ready(90000) != 0) {
        return -1;
    }

    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.state != PORTAL_READY || g_portal.pw_fd < 0 || g_portal.stream_count <= 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return -1;
    }

    const tr_portal_stream_t *st = find_stream_locked(display_id);
    int fd_dup = fcntl(g_portal.pw_fd, F_DUPFD_CLOEXEC, 0);
    if (fd_dup < 0 || !st) {
        if (fd_dup >= 0) close(fd_dup);
        pthread_mutex_unlock(&g_portal.mu);
        return -1;
    }

    *out_pw_fd_dup = fd_dup;
    *out_node_id = st->node_id;
    if (out_cursor_embedded) {
        *out_cursor_embedded = g_portal.cursor_embedded;
    }
    pthread_mutex_unlock(&g_portal.mu);
    return 0;
}

void tr_portal_update_stream_size(uint32_t node_id, uint32_t pixel_w, uint32_t pixel_h) {
    if (node_id == 0 || pixel_w == 0 || pixel_h == 0) return;
    pthread_mutex_lock(&g_portal.mu);
    for (int i = 0; i < g_portal.stream_count; ++i) {
        if (g_portal.streams[i].node_id == node_id) {
            g_portal.streams[i].pixel_w = pixel_w;
            g_portal.streams[i].pixel_h = pixel_h;
            break;
        }
    }
    pthread_mutex_unlock(&g_portal.mu);
}

int tr_portal_list_active_streams_as_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return 0;
    pthread_mutex_lock(&g_portal.mu);
    int count = 0;
    for (int i = 0; i < g_portal.stream_count && count < max_out; ++i) {
        const tr_portal_stream_t *st = &g_portal.streams[i];
        tr_display_t d;
        memset(&d, 0, sizeof(d));
        if (st->display_id[0]) {
            snprintf(d.id, sizeof(d.id), "%s", st->display_id);
            snprintf(d.name, sizeof(d.name), "%s", st->display_id);
        } else {
            snprintf(d.id, sizeof(d.id), "portal-%u", st->node_id);
            snprintf(d.name, sizeof(d.name), "Wayland Display %d", i + 1);
        }
        d.x = st->pos_x;
        d.y = st->pos_y;
        d.width = st->pixel_w > 0 ? (int32_t)st->pixel_w
                : (st->logical_w > 0 ? st->logical_w : 1920);
        d.height = st->pixel_h > 0 ? (int32_t)st->pixel_h
                 : (st->logical_h > 0 ? st->logical_h : 1080);
        d.refresh_hz = 60;
        d.scale = (st->logical_w > 0 && st->pixel_w > 0)
                  ? ((float)st->pixel_w / (float)st->logical_w)
                  : 1.0f;
        d.primary = (i == 0);
        d.headless = false;
        out[count++] = d;
    }
    pthread_mutex_unlock(&g_portal.mu);
    return count;
}

static bool portal_async_call(const char *method, GVariant *params) {
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.state != PORTAL_READY || !g_portal.bus || !g_portal.session_handle[0]) {
        pthread_mutex_unlock(&g_portal.mu);
        g_variant_ref_sink(params);
        g_variant_unref(params);
        return false;
    }
    GDBusConnection *bus = g_portal.bus;
    g_object_ref(bus);
    pthread_mutex_unlock(&g_portal.mu);

    g_dbus_connection_call(
        bus, PORTAL_BUS_NAME, PORTAL_OBJ_PATH, PORTAL_RD_IFACE,
        method, params, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
    g_object_unref(bus);
    return true;
}

bool tr_portal_notify_pointer_motion_abs(const char *display_id, double norm_x, double norm_y) {
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.state != PORTAL_READY || !g_portal.bus || !g_portal.session_handle[0] ||
        g_portal.stream_count <= 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return false;
    }
    const tr_portal_stream_t *st = find_stream_locked(display_id);
    if (!st) {
        pthread_mutex_unlock(&g_portal.mu);
        return false;
    }
    tr_portal_stream_t snap = *st;
    char sess[256];
    snprintf(sess, sizeof(sess), "%s", g_portal.session_handle);
    pthread_mutex_unlock(&g_portal.mu);

    double x = 0.0, y = 0.0;
    tr_portal_map_norm_to_stream(&snap, norm_x, norm_y, &x, &y);

    GVariantBuilder opt;
    g_variant_builder_init(&opt, G_VARIANT_TYPE_VARDICT);
    return portal_async_call(
        "NotifyPointerMotionAbsolute",
        g_variant_new("(o@a{sv}udd)", sess, g_variant_builder_end(&opt),
                      snap.node_id, x, y));
}

bool tr_portal_notify_pointer_button(uint32_t evdev_button, bool down) {
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.state != PORTAL_READY || !g_portal.session_handle[0]) {
        pthread_mutex_unlock(&g_portal.mu);
        return false;
    }
    char sess[256];
    snprintf(sess, sizeof(sess), "%s", g_portal.session_handle);
    pthread_mutex_unlock(&g_portal.mu);

    GVariantBuilder opt;
    g_variant_builder_init(&opt, G_VARIANT_TYPE_VARDICT);
    return portal_async_call(
        "NotifyPointerButton",
        g_variant_new("(o@a{sv}iu)", sess, g_variant_builder_end(&opt),
                      (gint32)evdev_button, (guint32)(down ? 1u : 0u)));
}

bool tr_portal_notify_pointer_axis(double dx, double dy) {
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.state != PORTAL_READY || !g_portal.session_handle[0]) {
        pthread_mutex_unlock(&g_portal.mu);
        return false;
    }
    char sess[256];
    snprintf(sess, sizeof(sess), "%s", g_portal.session_handle);
    pthread_mutex_unlock(&g_portal.mu);

    GVariantBuilder opt;
    g_variant_builder_init(&opt, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opt, "{sv}", "finish", g_variant_new_boolean(FALSE));
    return portal_async_call(
        "NotifyPointerAxis",
        g_variant_new("(o@a{sv}dd)", sess, g_variant_builder_end(&opt), dx, dy));
}

bool tr_portal_notify_keyboard_keycode(uint32_t evdev_keycode, bool down) {
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.state != PORTAL_READY || !g_portal.session_handle[0]) {
        pthread_mutex_unlock(&g_portal.mu);
        return false;
    }
    char sess[256];
    snprintf(sess, sizeof(sess), "%s", g_portal.session_handle);
    pthread_mutex_unlock(&g_portal.mu);

    GVariantBuilder opt;
    g_variant_builder_init(&opt, G_VARIANT_TYPE_VARDICT);
    return portal_async_call(
        "NotifyKeyboardKeycode",
        g_variant_new("(o@a{sv}iu)", sess, g_variant_builder_end(&opt),
                      (gint32)evdev_keycode, (guint32)(down ? 1u : 0u)));
}

void tr_portal_shutdown(void) {
    pthread_mutex_lock(&g_portal.mu);
    atomic_store(&g_portal.shutting_down, true);
    ensure_cond_init_locked();
    pthread_cond_broadcast(&g_portal.cv);

    bool wait_warmup = g_portal.warmup_started;
    pthread_t warmup_tid = g_portal.warmup_thread;
    g_portal.warmup_started = false;
    pthread_mutex_unlock(&g_portal.mu);

    if (wait_warmup) {
        pthread_join(warmup_tid, NULL);
    }

    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.closed_sub_id != 0 && g_portal.bus) {
        g_dbus_connection_signal_unsubscribe(g_portal.bus, g_portal.closed_sub_id);
        g_portal.closed_sub_id = 0;
    }
    char sess[256];
    snprintf(sess, sizeof(sess), "%s", g_portal.session_handle);
    g_portal.session_handle[0] = '\0';
    if (g_portal.pw_fd >= 0) {
        close(g_portal.pw_fd);
        g_portal.pw_fd = -1;
    }
    g_portal.stream_count = 0;
    g_portal.state = PORTAL_IDLE;

    GDBusConnection *bus = g_portal.bus;
    g_portal.bus = NULL;
    GMainLoop *gloop = g_portal.gloop;
    GMainContext *gctx = g_portal.gctx;
    bool glib_started = g_portal.glib_started;
    pthread_t glib_tid = g_portal.glib_thread;
    g_portal.glib_started = false;
    g_portal.gloop = NULL;
    g_portal.gctx = NULL;
    pthread_mutex_unlock(&g_portal.mu);

    if (bus) {
        if (sess[0]) {
            close_session_handle_dbus(bus, sess);
        }
        g_object_unref(bus);
    }
    if (glib_started) {
        if (gloop) g_main_loop_quit(gloop);
        pthread_join(glib_tid, NULL);
        if (gloop) g_main_loop_unref(gloop);
        if (gctx) g_main_context_unref(gctx);
    }

    pthread_mutex_lock(&g_portal.mu);
    atomic_store(&g_portal.shutting_down, false);
    pthread_mutex_unlock(&g_portal.mu);
}

#endif /* TAILREMOTE_HAS_PORTAL */
