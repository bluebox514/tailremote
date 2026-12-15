#include "tr_input_keymap.h"
#include "tr_input_wayland_internal.h"
#include "tr_portal.h"

bool tr_input_key_bitset_get(const uint64_t bits[4], uint32_t keycode) {
    if (keycode >= 256) {
        return false;
    }
    return (bits[keycode >> 6] & (1ULL << (keycode & 63u))) != 0;
}

void tr_input_key_bitset_set(uint64_t bits[4], uint32_t keycode, bool down) {
    if (keycode >= 256) {
        return;
    }
    uint64_t mask = 1ULL << (keycode & 63u);
    if (down) {
        bits[keycode >> 6] |= mask;
    } else {
        bits[keycode >> 6] &= ~mask;
    }
}

static bool is_modifier_keycode(uint32_t keycode) {
    return keycode == TR_KEY_LEFTSHIFT || keycode == TR_KEY_RIGHTSHIFT ||
           keycode == TR_KEY_LEFTCTRL  || keycode == TR_KEY_RIGHTCTRL  ||
           keycode == TR_KEY_LEFTALT   || keycode == TR_KEY_RIGHTALT   ||
           keycode == TR_KEY_LEFTMETA  || keycode == TR_KEY_RIGHTMETA;
}

static uint32_t compute_mods_depressed(const struct tr_input *in, uint8_t hint_mods,
                                       uint32_t event_keycode, bool down) {
    uint32_t m = 0;
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTSHIFT) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTSHIFT)) {
        m |= TR_XKB_MOD_SHIFT;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTCTRL) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTCTRL)) {
        m |= TR_XKB_MOD_CTRL;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTALT) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTALT)) {
        m |= TR_XKB_MOD_MOD1;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTMETA) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTMETA)) {
        m |= TR_XKB_MOD_MOD4;
    }

    /* Merge browser modifier hints for non-modifier key events */
    if (!is_modifier_keycode(event_keycode) || down) {
        if (hint_mods & TR_MOD_SHIFT) m |= TR_XKB_MOD_SHIFT;
        if (hint_mods & TR_MOD_CTRL)  m |= TR_XKB_MOD_CTRL;
        if (hint_mods & TR_MOD_ALT)   m |= TR_XKB_MOD_MOD1;
        if (hint_mods & TR_MOD_META)  m |= TR_XKB_MOD_MOD4;
    }
    return m;
}

int tr_input_upload_xkb_keymap(struct zwp_virtual_keyboard_v1 *vkbd) {
    const size_t size = sizeof(k_us_evdev_keymap); /* includes trailing NUL */
    int fd = memfd_create("tailremote-xkb-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    const char *p = k_us_evdev_keymap;
    size_t remaining = size;
    while (remaining > 0) {
        ssize_t n = write(fd, p, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        p += (size_t)n;
        remaining -= (size_t)n;
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }

    zwp_virtual_keyboard_v1_keymap(vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                   fd, (uint32_t)size);
    close(fd);
    return 0;
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in || !dom_code) {
        return;
    }

    const uint32_t keycode = tr_input_dom_code_to_evdev(dom_code);
    if (keycode == 0) {
        return;
    }

    bool do_portal = false;
    pthread_mutex_lock(&in->lock);
    if (in->vkbd && in->display) {
        const uint32_t ts = tr_input_now_ms();
        tr_input_key_bitset_set(in->pressed_keys, keycode, down);

        if (down && keycode == TR_KEY_CAPSLOCK) {
            in->mods_locked ^= TR_XKB_MOD_LOCK;
        } else if (down && keycode == TR_KEY_NUMLOCK) {
            in->mods_locked ^= TR_XKB_MOD_MOD2;
        }

        const uint32_t new_depressed = compute_mods_depressed(in, mods, keycode, down);
        const bool is_mod = is_modifier_keycode(keycode);

        if (!is_mod && new_depressed != in->mods_depressed) {
            in->mods_depressed = new_depressed;
            zwp_virtual_keyboard_v1_modifiers(in->vkbd, in->mods_depressed, 0u,
                                              in->mods_locked, 0u);
        }

        zwp_virtual_keyboard_v1_key(
            in->vkbd,
            ts,
            keycode,
            down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);

        if (is_mod || keycode == TR_KEY_CAPSLOCK || keycode == TR_KEY_NUMLOCK) {
            in->mods_depressed = new_depressed;
            zwp_virtual_keyboard_v1_modifiers(in->vkbd, in->mods_depressed, 0u,
                                              in->mods_locked, 0u);
        }

        wl_display_flush(in->display);
    } else if (in->use_portal) {
        tr_input_key_bitset_set(in->pressed_keys, keycode, down);
        do_portal = true;
    }
    pthread_mutex_unlock(&in->lock);

    if (do_portal) {
        (void)tr_portal_notify_keyboard_keycode(keycode, down);
    }
}

