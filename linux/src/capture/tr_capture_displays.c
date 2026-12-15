#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture_internal.h"
#include "tr_json.h"
#include "tr_portal.h"
#include "tr_proc.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <wayland-client.h>

enum {
    TR_HYPRCTL_TIMEOUT_MS = 2000,
    TR_HYPRCTL_MAX_BYTES  = 1024 * 1024,
};

static bool str_contains_ci(const char *hay, const char *needle) {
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

static bool has_hyprland_session(void) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (sig && sig[0] != '\0') return true;

    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    if (desktop && str_contains_ci(desktop, "hyprland")) return true;

    char hypr_dir[PATH_MAX];
    const char *xdg_rt = getenv("XDG_RUNTIME_DIR");
    int n = (xdg_rt && xdg_rt[0] != '\0')
                ? snprintf(hypr_dir, sizeof(hypr_dir), "%s/hypr", xdg_rt)
                : snprintf(hypr_dir, sizeof(hypr_dir), "/run/user/%u/hypr", (unsigned)geteuid());
    if (n <= 0 || (size_t)n >= sizeof(hypr_dir)) return false;

    DIR *d = opendir(hypr_dir);
    if (!d) return false;
    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' &&
            (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0'))) {
            continue;
        }
        char sock[PATH_MAX];
        int sn = snprintf(sock, sizeof(sock), "%s/%s/.socket.sock", hypr_dir, ent->d_name);
        if (sn > 0 && (size_t)sn < sizeof(sock) && access(sock, F_OK) == 0) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

bool tr_capture_supports_headless(void) {
    return tr_proc_find_in_path("hyprctl") && has_hyprland_session();
}

static int run_hyprctl(const char *const argv[], char **out_buf, size_t *out_len) {
    int exit_code = -1;
    int rc = tr_proc_capture(argv, TR_HYPRCTL_TIMEOUT_MS, TR_HYPRCTL_MAX_BYTES,
                             false, out_buf, out_len, &exit_code);
    return (rc == 0 && exit_code == 0) ? 0 : -1;
}

static int list_hypr_displays(tr_display_t *out, int max_out) {
    if (!tr_proc_find_in_path("hyprctl")) {
        return -1;
    }
    const char *argv[] = {"hyprctl", "-j", "monitors", NULL};
    char *json = NULL;
    size_t json_len = 0;
    if (run_hyprctl(argv, &json, &json_len) != 0 || !json) {
        free(json);
        return -1;
    }

    tr_jv_t *root = tr_json_parse(json, json_len);
    free(json);
    if (!tr_jv_is_arr(root)) {
        tr_json_free(root);
        return -1;
    }

    int count = 0;
    bool any_primary = false;
    size_t n = tr_jv_len(root);
    for (size_t i = 0; i < n && count < max_out; ++i) {
        const tr_jv_t *m = tr_jv_at(root, i);
        if (!tr_jv_is_obj(m)) {
            continue;
        }
        if (tr_jv_bool(tr_jv_get(m, "disabled"), false)) {
            continue;
        }

        const char *mon_name = tr_jv_str(tr_jv_get(m, "name"), "");
        const char *mon_desc = tr_jv_str(tr_jv_get(m, "description"), "");

        tr_display_t disp;
        memset(&disp, 0, sizeof(disp));
        disp.x = (int32_t)tr_jv_i64(tr_jv_get(m, "x"), 0);
        disp.y = (int32_t)tr_jv_i64(tr_jv_get(m, "y"), 0);
        disp.width = (int32_t)tr_jv_i64(tr_jv_get(m, "width"), 0);
        disp.height = (int32_t)tr_jv_i64(tr_jv_get(m, "height"), 0);
        disp.refresh_hz = (int32_t)lround(tr_jv_num(tr_jv_get(m, "refreshRate"), 0.0));
        disp.scale = (float)tr_jv_num(tr_jv_get(m, "scale"), 1.0);
        disp.primary = tr_jv_bool(tr_jv_get(m, "focused"), false);

        if (mon_name[0] != '\0' && disp.width > 0 && disp.height > 0) {
            snprintf(disp.id, sizeof(disp.id), "%s", mon_name);
            snprintf(disp.name, sizeof(disp.name), "%s",
                     mon_desc[0] ? mon_desc : mon_name);
            disp.headless = (strcmp(mon_name, "TAILREMOTE") == 0);
            if (disp.primary) {
                any_primary = true;
            }
            out[count++] = disp;
        }
    }

    if (count > 0 && !any_primary) {
        out[0].primary = true;
    }

    tr_json_free(root);
    return count;
}

typedef struct {
    struct wl_output *output;
    uint32_t          version;
    int32_t           x;
    int32_t           y;
    int32_t           width;
    int32_t           height;
    int32_t           refresh_hz;
    int32_t           scale;
    int32_t           transform;
    char              name[64];
    char              desc[128];
} wl_disp_entry_t;

typedef struct {
    wl_disp_entry_t entries[TR_MAX_OUTPUTS];
    int             count;
} wl_disp_enum_t;

static void disp_wl_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                             int32_t pw, int32_t ph, int32_t subpixel,
                             const char *make, const char *model, int32_t transform) {
    (void)o; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model;
    wl_disp_entry_t *e = (wl_disp_entry_t *)data;
    e->x = x;
    e->y = y;
    e->transform = transform;
}

static void disp_wl_mode(void *data, struct wl_output *o, uint32_t flags,
                         int32_t w, int32_t h, int32_t refresh) {
    (void)o;
    wl_disp_entry_t *e = (wl_disp_entry_t *)data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        e->width = w;
        e->height = h;
        if (refresh > 0) {
            e->refresh_hz = (refresh + 500) / 1000;
        }
    }
}

static void disp_wl_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}

static void disp_wl_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    wl_disp_entry_t *e = (wl_disp_entry_t *)data;
    if (factor > 0) {
        e->scale = factor;
    }
}

static void disp_wl_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    wl_disp_entry_t *e = (wl_disp_entry_t *)data;
    if (name && name[0]) {
        snprintf(e->name, sizeof(e->name), "%s", name);
    }
}

static void disp_wl_description(void *data, struct wl_output *o, const char *desc) {
    (void)o;
    wl_disp_entry_t *e = (wl_disp_entry_t *)data;
    if (desc && desc[0]) {
        snprintf(e->desc, sizeof(e->desc), "%s", desc);
    }
}

static const struct wl_output_listener k_disp_output_listener = {
    .geometry    = disp_wl_geometry,
    .mode        = disp_wl_mode,
    .done        = disp_wl_done,
    .scale       = disp_wl_scale,
    .name        = disp_wl_name,
    .description = disp_wl_description,
};

static void disp_reg_global(void *data, struct wl_registry *reg,
                            uint32_t name, const char *iface, uint32_t version) {
    wl_disp_enum_t *en = (wl_disp_enum_t *)data;
    if (strcmp(iface, wl_output_interface.name) == 0 && en->count < TR_MAX_OUTPUTS) {
        uint32_t v = version < 4u ? version : 4u;
        wl_disp_entry_t *e = &en->entries[en->count++];
        memset(e, 0, sizeof(*e));
        e->version = v;
        e->scale = 1;
        e->output = (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, v);
        if (e->output) {
            wl_output_add_listener(e->output, &k_disp_output_listener, e);
        }
    }
}

static void disp_reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_disp_reg_listener = {
    .global        = disp_reg_global,
    .global_remove = disp_reg_remove,
};

static int list_wayland_displays(tr_display_t *out, int max_out) {
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) {
        return -1;
    }

    wl_disp_enum_t en;
    memset(&en, 0, sizeof(en));
    struct wl_registry *reg = wl_display_get_registry(dpy);
    if (!reg) {
        wl_display_disconnect(dpy);
        return -1;
    }

    wl_registry_add_listener(reg, &k_disp_reg_listener, &en);
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);

    int count = 0;
    for (int i = 0; i < en.count && count < max_out; ++i) {
        wl_disp_entry_t *e = &en.entries[i];
        if (e->width > 0 && e->height > 0) {
            tr_display_t d;
            memset(&d, 0, sizeof(d));
            if (e->name[0]) {
                snprintf(d.id, sizeof(d.id), "%s", e->name);
            } else {
                snprintf(d.id, sizeof(d.id), "wayland-%d", i);
            }
            if (e->desc[0]) {
                snprintf(d.name, sizeof(d.name), "%s", e->desc);
            } else {
                snprintf(d.name, sizeof(d.name), "%s", d.id);
            }
            d.x = e->x;
            d.y = e->y;
            bool rot = (e->transform & 1) != 0;
            d.width = rot ? e->height : e->width;
            d.height = rot ? e->width : e->height;
            d.refresh_hz = e->refresh_hz > 0 ? e->refresh_hz : 60;
            d.scale = e->scale > 0 ? (float)e->scale : 1.0f;
            d.primary = (count == 0);
            d.headless = false;
            out[count++] = d;
        }
        if (e->output) {
            if (e->version >= 3u) {
                wl_output_release(e->output);
            } else {
                wl_output_destroy(e->output);
            }
        }
    }

    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    return count;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) {
        return -1;
    }

    int n = list_hypr_displays(out, max_out);
    if (n > 0) {
        return n;
    }

#ifdef TAILREMOTE_HAS_PORTAL
    n = tr_portal_list_mutter_displays(out, max_out);
    if (n > 0) {
        return n;
    }
#endif

    n = list_wayland_displays(out, max_out);
    if (n > 0) {
        return n;
    }

#ifdef TAILREMOTE_HAS_PORTAL
    n = tr_portal_list_active_streams_as_displays(out, max_out);
    if (n > 0) {
        return n;
    }
#endif

    return 0;
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap) {
    if (width <= 0)  width = 1920;
    if (height <= 0) height = 1080;
    if (fps <= 0)    fps = 60;
    if (scale <= 0.0f) scale = 1.0f;

    const char *mon_name = "TAILREMOTE";
    tr_display_t list[TR_MAX_OUTPUTS];
    int n = tr_capture_list_displays(list, TR_MAX_OUTPUTS);
    bool exists = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i].id, mon_name) == 0) {
            exists = true;
            break;
        }
    }

    if (!exists) {
        const char *create_argv[] = {"hyprctl", "output", "create", "headless", "TAILREMOTE", NULL};
        if (run_hyprctl(create_argv, NULL, NULL) != 0) {
            fprintf(stderr, "[capture] hyprctl output create headless TAILREMOTE failed\n");
            return -1;
        }
    }

    char rule[128];
    snprintf(rule, sizeof(rule), "%s,%dx%d@%d,auto,%.2f",
             mon_name, width, height, fps, (double)scale);
    const char *mode_argv[] = {"hyprctl", "keyword", "monitor", rule, NULL};
    char *mode_out = NULL;
    size_t mode_out_len = 0;
    int mode_rc = run_hyprctl(mode_argv, &mode_out, &mode_out_len);
    bool need_lua = (mode_rc != 0) ||
                    (mode_out && strstr(mode_out, "unknown request") != NULL);
    free(mode_out);

    if (need_lua) {
        char lua_expr[256];
        snprintf(lua_expr, sizeof(lua_expr),
                 "hl.monitor({output = \"%s\", mode = \"%dx%d@%d\", position = \"auto\", scale = %.2f})",
                 mon_name, width, height, fps, (double)scale);
        const char *eval_argv[] = {"hyprctl", "eval", lua_expr, NULL};
        if (run_hyprctl(eval_argv, NULL, NULL) != 0) {
            fprintf(stderr, "[capture] hyprctl eval '%s' failed\n", lua_expr);
            return -1;
        }
    }

    /* Wait up to 1s for Hyprland to publish the headless output with the requested mode */
    for (int attempt = 0; attempt < 20; attempt++) {
        n = tr_capture_list_displays(list, TR_MAX_OUTPUTS);
        for (int i = 0; i < n; i++) {
            float ds = list[i].scale - scale;
            if (strcmp(list[i].id, mon_name) == 0 &&
                list[i].width == width && list[i].height == height &&
                ds > -0.05f && ds < 0.05f) {
                if (out_name && out_cap > 0) {
                    snprintf(out_name, out_cap, "%s", mon_name);
                }
                return 0;
            }
        }
        usleep(50000);
    }

    fprintf(stderr, "[capture] timed out waiting for %s %dx%d@%.2f\n",
            mon_name, width, height, (double)scale);
    return -1;
}

int tr_capture_remove_headless(const char *name) {
    const char *target = (name && name[0]) ? name : "TAILREMOTE";
    const char *argv[] = {"hyprctl", "output", "remove", target, NULL};
    return run_hyprctl(argv, NULL, NULL);
}

static bool json_has_dpms_off(const char *json, size_t json_len) {
    tr_jv_t *root = tr_json_parse(json, json_len);
    if (!tr_jv_is_arr(root)) {
        tr_json_free(root);
        return false;
    }

    bool any_off = false;
    size_t n = tr_jv_len(root);
    for (size_t i = 0; i < n; ++i) {
        const tr_jv_t *m = tr_jv_at(root, i);
        if (!tr_jv_is_obj(m)) {
            continue;
        }
        const tr_jv_t *dpms = tr_jv_get(m, "dpmsStatus");
        if ((tr_jv_is_bool(dpms) && !tr_jv_bool(dpms, true)) ||
            (tr_jv_is_num(dpms) && tr_jv_i64(dpms, 1) == 0)) {
            any_off = true;
            break;
        }
    }
    tr_json_free(root);
    return any_off;
}

void tr_capture_wake_dpms(void) {
    if (!tr_capture_supports_headless()) {
        return;
    }
    const char *argv_mon[] = {"hyprctl", "-j", "monitors", NULL};
    char *json = NULL;
    size_t json_len = 0;
    if (run_hyprctl(argv_mon, &json, &json_len) == 0 && json) {
        bool any_off = json_has_dpms_off(json, json_len);
        free(json);
        if (!any_off) {
            return;
        }
    } else {
        free(json);
    }

    const char *argv_lua[] = {"hyprctl", "dispatch", "hl.dsp.dpms(\"on\")", NULL};
    if (run_hyprctl(argv_lua, NULL, NULL) == 0) {
        return;
    }
    const char *argv_legacy[] = {"hyprctl", "dispatch", "dpms", "on", NULL};
    (void)run_hyprctl(argv_legacy, NULL, NULL);
}

static pthread_mutex_t g_cursor_hide_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_cursor_hide_refs = 0;

static void hypr_set_cursor_invisible(bool invisible) {
    if (!tr_capture_supports_headless()) {
        return;
    }
    const char *kw_argv[] = {"hyprctl", "keyword", "cursor:invisible",
                             invisible ? "true" : "false", NULL};
    char *kw_out = NULL;
    size_t kw_out_len = 0;
    int kw_rc = run_hyprctl(kw_argv, &kw_out, &kw_out_len);
    bool need_lua = (kw_rc != 0) ||
                    (kw_out && strstr(kw_out, "unknown request") != NULL);
    free(kw_out);

    if (need_lua) {
        const char *eval_argv[] = {
            "hyprctl", "eval",
            invisible ? "hl.config({cursor = {invisible = true}})"
                      : "hl.config({cursor = {invisible = false}})",
            NULL
        };
        (void)run_hyprctl(eval_argv, NULL, NULL);
    }
}

static void tr_hypr_headless_cursor_hide_acquire_locked(tr_capture_t *cap) {
    if (!cap->cursor_hidden_acquired) {
        cap->cursor_hidden_acquired = true;
        if (g_cursor_hide_refs++ == 0) {
            hypr_set_cursor_invisible(true);
        }
    }
}

static void tr_hypr_headless_cursor_hide_release_locked(tr_capture_t *cap) {
    if (cap->cursor_hidden_acquired) {
        cap->cursor_hidden_acquired = false;
        if (g_cursor_hide_refs > 0 && --g_cursor_hide_refs == 0) {
            hypr_set_cursor_invisible(false);
        }
    }
}

void tr_capture_release_cursor_hide(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    pthread_mutex_lock(&g_cursor_hide_mu);
    tr_hypr_headless_cursor_hide_release_locked(cap);
    pthread_mutex_unlock(&g_cursor_hide_mu);
}

void tr_capture_sync_cursor_hide(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    pthread_mutex_lock(&g_cursor_hide_mu);
    bool want_hide = atomic_load(&cap->active) &&
                     atomic_load(&cap->is_headless) &&
                     !atomic_load(&cap->show_cursor);
    if (want_hide) {
        tr_hypr_headless_cursor_hide_acquire_locked(cap);
    } else {
        tr_hypr_headless_cursor_hide_release_locked(cap);
    }
    pthread_mutex_unlock(&g_cursor_hide_mu);
}
