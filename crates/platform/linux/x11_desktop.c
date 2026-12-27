// X11 and XWayland: monitors, window placement, global key grabs and the clipboard.
#define _GNU_SOURCE
#include "desktop_linux.h"
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>

static pthread_mutex_t g_held_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_held;
static uint64_t g_held_len;

uint64_t anyshot_hold_bytes(uint8_t *data, uint64_t len) {
    pthread_mutex_lock(&g_held_lock);
    free(g_held);
    g_held = data;
    g_held_len = data ? len : 0;
    pthread_mutex_unlock(&g_held_lock);
    return data ? len : 0;
}

uint64_t anyshot_os_take_bytes(uint8_t *buf, uint64_t len) {
    pthread_mutex_lock(&g_held_lock);
    uint64_t n = buf && g_held && len >= g_held_len ? g_held_len : 0;
    if (n) memcpy(buf, g_held, n);
    free(g_held);
    g_held = NULL;
    g_held_len = 0;
    pthread_mutex_unlock(&g_held_lock);
    return n;
}

static void pause_ms(long ms) {
    nanosleep(&(struct timespec){ .tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000L }, NULL);
}

static xcb_connection_t *x_open(xcb_screen_t **screen) {
    int n = 0;
    xcb_connection_t *c = xcb_connect(NULL, &n);
    if (xcb_connection_has_error(c)) { xcb_disconnect(c); return NULL; }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    while (n-- > 0 && it.rem > 1) xcb_screen_next(&it);
    *screen = it.data;
    return c;
}

static xcb_atom_t atom(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

static xcb_visualid_t argb_visual(const xcb_screen_t *s) {
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(s); d.rem; xcb_depth_next(&d)) {
        if (d.data->depth != 32) continue;
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v)) {
            if (v.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR) return v.data->visual_id;
        }
    }
    return XCB_NONE;
}

// A fully transparent window.
static xcb_window_t clear_window(xcb_connection_t *c, xcb_screen_t *s, uint16_t w, uint16_t h, int unmanaged, uint32_t events) {
    xcb_visualid_t visual = argb_visual(s);
    if (!visual) return XCB_NONE;
    xcb_colormap_t map = xcb_generate_id(c);
    xcb_create_colormap(c, XCB_COLORMAP_ALLOC_NONE, map, s->root, visual);
    xcb_window_t win = xcb_generate_id(c);
    uint32_t values[] = { 0, 0, unmanaged ? 1u : 0u, events, map };
    xcb_create_window(c, 32, win, s->root, 0, 0, w, h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, values);
    return win;
}

// Waits for an event of `type`, up to `ms`.
static int wait_event(xcb_connection_t *c, uint8_t type, int ms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    long long end = t.tv_sec * 1000LL + t.tv_nsec / 1000000 + ms;
    for (;;) {
        xcb_generic_event_t *e;
        while ((e = xcb_poll_for_event(c))) {
            int hit = (e->response_type & 0x7f) == type;
            free(e);
            if (hit) return 1;
        }
        clock_gettime(CLOCK_MONOTONIC, &t);
        long long left = end - (t.tv_sec * 1000LL + t.tv_nsec / 1000000);
        if (left <= 0 || xcb_connection_has_error(c)) return 0;
        struct pollfd p = { .fd = xcb_get_file_descriptor(c), .events = POLLIN };
        poll(&p, 1, (int)left);
    }
}

// The monitor under the pointer, in X coordinates, and the size of the whole desktop.
int32_t anyshot_os_desktop_layout(int32_t *x, int32_t *y, uint32_t *w, uint32_t *h, uint32_t *desk_w, uint32_t *desk_h) {
    xcb_screen_t *s;
    xcb_connection_t *c = x_open(&s);
    if (!c) return 0;
    *x = *y = 0;
    *w = *desk_w = s->width_in_pixels;
    *h = *desk_h = s->height_in_pixels;
    xcb_window_t probe = XCB_NONE;
    if (anyshot_wayland_display()[0]) {
        // XWayland only knows where the pointer is while it is over an X window.
        probe = clear_window(c, s, s->width_in_pixels, s->height_in_pixels, 1, XCB_EVENT_MASK_ENTER_WINDOW);
        if (probe) {
            xcb_map_window(c, probe);
            xcb_flush(c);
            wait_event(c, XCB_ENTER_NOTIFY, 150);
        }
    }
    xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(c, xcb_query_pointer(c, s->root), NULL);
    xcb_randr_get_monitors_reply_t *m = xcb_randr_get_monitors_reply(c, xcb_randr_get_monitors(c, s->root, 1), NULL);
    if (m) {
        int found = 0;
        for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(m); it.rem; xcb_randr_monitor_info_next(&it)) {
            const xcb_randr_monitor_info_t *i = it.data;
            int inside = p && p->root_x >= i->x && p->root_y >= i->y && p->root_x < i->x + i->width && p->root_y < i->y + i->height;
            if (!inside && (found || !i->primary)) continue;
            *x = i->x; *y = i->y; *w = i->width; *h = i->height;
            found = 1;
            if (inside) break;
        }
    }
    free(m);
    free(p);
    if (probe) xcb_destroy_window(c, probe);
    xcb_flush(c);
    xcb_disconnect(c);
    return 1;
}

static int window_is(xcb_connection_t *c, xcb_window_t w, const char *title, xcb_atom_t pid_atom, xcb_atom_t name_atom) {
    xcb_get_property_cookie_t pc = xcb_get_property(c, 0, w, pid_atom, XCB_ATOM_CARDINAL, 0, 1);
    xcb_get_property_cookie_t nc = xcb_get_property(c, 0, w, name_atom, XCB_GET_PROPERTY_TYPE_ANY, 0, 64);
    xcb_get_property_reply_t *p = xcb_get_property_reply(c, pc, NULL), *n = xcb_get_property_reply(c, nc, NULL);
    size_t len = strlen(title);
    int hit = p && n && xcb_get_property_value_length(p) == 4 && *(uint32_t *)xcb_get_property_value(p) == (uint32_t)getpid()
           && (size_t)xcb_get_property_value_length(n) == len && memcmp(xcb_get_property_value(n), title, len) == 0;
    free(p);
    free(n);
    return hit;
}

static xcb_window_t find_window(xcb_connection_t *c, xcb_window_t from, const char *title, xcb_atom_t pid, xcb_atom_t name, int depth) {
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, xcb_query_tree(c, from), NULL);
    xcb_window_t hit = XCB_NONE;
    if (t) {
        xcb_window_t *kids = xcb_query_tree_children(t);
        for (int i = xcb_query_tree_children_length(t) - 1; i >= 0 && !hit; i--) {
            if (window_is(c, kids[i], title, pid, name)) hit = kids[i];
            else if (depth > 0) hit = find_window(c, kids[i], title, pid, name, depth - 1);
        }
        free(t);
    }
    return hit;
}

static xcb_window_t g_overlay;

// Prepares our not yet shown window `title` to cover one monitor.
int32_t anyshot_os_cover_monitor(const char *title, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    xcb_screen_t *s;
    xcb_connection_t *c = x_open(&s);
    if (!c) return 0;
    xcb_window_t win = find_window(c, s->root, title, atom(c, "_NET_WM_PID"), atom(c, "_NET_WM_NAME"), 2);
    if (win) {
        uint32_t undecorated[5] = { 2, 0, 0, 0, 0 };
        xcb_atom_t motif = atom(c, "_MOTIF_WM_HINTS");
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, motif, motif, 32, 5, undecorated);
        xcb_atom_t states[] = { atom(c, "_NET_WM_STATE_FULLSCREEN"), atom(c, "_NET_WM_STATE_ABOVE"),
                                atom(c, "_NET_WM_STATE_SKIP_TASKBAR"), atom(c, "_NET_WM_STATE_SKIP_PAGER") };
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, atom(c, "_NET_WM_STATE"), XCB_ATOM_ATOM, 32, 4, states);
        xcb_atom_t normal = atom(c, "_NET_WM_WINDOW_TYPE_NORMAL");
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, atom(c, "_NET_WM_WINDOW_TYPE"), XCB_ATOM_ATOM, 32, 1, &normal);
        // USPosition | USSize | PPosition | PSize
        uint32_t hints[18] = { 1 | 2 | 4 | 8, (uint32_t)x, (uint32_t)y, w, h };
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32, 18, hints);
        uint32_t place[] = { (uint32_t)x, (uint32_t)y, w, h };
        xcb_configure_window(c, win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, place);
        g_overlay = win;
    }
    xcb_get_input_focus_reply_t *sync = xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL);
    free(sync);
    xcb_disconnect(c);
    return win != XCB_NONE;
}

// Makes our not yet shown window `title` a bare panel that stays on top and leaves the focus alone.
int32_t anyshot_os_bare_panel(const char *title) {
    xcb_screen_t *s;
    xcb_connection_t *c = x_open(&s);
    if (!c) return 0;
    xcb_window_t win = find_window(c, s->root, title, atom(c, "_NET_WM_PID"), atom(c, "_NET_WM_NAME"), 2);
    if (win) {
        uint32_t undecorated[5] = { 2, 0, 0, 0, 0 }, never = 0;
        xcb_atom_t motif = atom(c, "_MOTIF_WM_HINTS");
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, motif, motif, 32, 5, undecorated);
        xcb_atom_t states[] = { atom(c, "_NET_WM_STATE_ABOVE"), atom(c, "_NET_WM_STATE_STICKY"),
                                atom(c, "_NET_WM_STATE_SKIP_TASKBAR"), atom(c, "_NET_WM_STATE_SKIP_PAGER") };
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, atom(c, "_NET_WM_STATE"), XCB_ATOM_ATOM, 32, 4, states);
        // A user time of zero asks the window manager not to focus the window when it appears.
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, atom(c, "_NET_WM_USER_TIME"), XCB_ATOM_CARDINAL, 32, 1, &never);
    }
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
    xcb_disconnect(c);
    return win != XCB_NONE;
}

static void activate(xcb_connection_t *c, xcb_screen_t *s, xcb_window_t win) {
    // Source 2 (a pager) is what window managers obey without asking.
    xcb_client_message_event_t e = { .response_type = XCB_CLIENT_MESSAGE, .format = 32, .window = win, .type = atom(c, "_NET_ACTIVE_WINDOW") };
    e.data.data32[0] = 2;
    xcb_send_event(c, 0, s->root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&e);
    xcb_set_input_focus(c, XCB_INPUT_FOCUS_PARENT, win, XCB_CURRENT_TIME);
    xcb_flush(c);
}

static void *focus_when_shown(void *arg) {
    xcb_window_t win = (xcb_window_t)(uintptr_t)arg;
    xcb_screen_t *s;
    xcb_connection_t *c = x_open(&s);
    if (!c) return NULL;
    for (int i = 0; i < 200; i++) {
        xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, win), NULL);
        if (!a) break;
        int shown = a->map_state == XCB_MAP_STATE_VIEWABLE;
        free(a);
        if (shown) {
            xcb_get_input_focus_reply_t *f = xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL);
            int ours = f && f->focus == win;
            free(f);
            if (ours) break;
            activate(c, s, win);
            pause_ms(40);
        }
        pause_ms(10);
    }
    xcb_disconnect(c);
    return NULL;
}

// Gives the overlay the keyboard as soon as it is on screen. On Wayland the compositor does that.
void anyshot_os_focus_overlay(void) {
    pthread_t t;
    if (g_overlay && pthread_create(&t, NULL, focus_when_shown, (void *)(uintptr_t)g_overlay) == 0) pthread_detach(t);
    g_overlay = XCB_NONE;
}

// GNOME only shows an app's permission prompt over its focused window, and a tray app has none.
// Returns the open connection; closing it closes the window.
void *anyshot_x11_prompt_parent(uint32_t *xid) {
    xcb_screen_t *s;
    xcb_connection_t *c = x_open(&s);
    if (!c) return NULL;
    xcb_window_t win = clear_window(c, s, 2, 2, 0, XCB_EVENT_MASK_FOCUS_CHANGE);
    if (win) {
        uint32_t undecorated[5] = { 2, 0, 0, 0, 0 };
        xcb_atom_t motif = atom(c, "_MOTIF_WM_HINTS");
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, motif, motif, 32, 5, undecorated);
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 7, "Anyshot");
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, 16, "anyshot\0Anyshot\0");
        xcb_map_window(c, win);
        activate(c, s, win);
        if (wait_event(c, XCB_FOCUS_IN, 2000)) {
            *xid = win;
            return c;
        }
    }
    xcb_disconnect(c);
    return NULL;
}

void anyshot_x11_close_parent(void *c) {
    if (c) xcb_disconnect(c);
}

// ---------------------------------------------------------------------------------------------
// Global shortcuts on an X11 desktop
// ---------------------------------------------------------------------------------------------

static const struct { unsigned vk; xcb_keysym_t sym; } kKeysyms[] = {
    {0x08, 0xff08}, {0x09, 0xff09}, {0x0D, 0xff0d}, {0x1B, 0xff1b}, {0x20, 0x20}, {0x21, 0xff55}, {0x22, 0xff56},
    {0x23, 0xff57}, {0x24, 0xff50}, {0x25, 0xff51}, {0x26, 0xff52}, {0x27, 0xff53}, {0x28, 0xff54}, {0x2C, 0xff61},
    {0x2D, 0xff63}, {0x2E, 0xffff}, {0xBA, ';'}, {0xBB, '='}, {0xBC, ','}, {0xBD, '-'}, {0xBE, '.'}, {0xBF, '/'},
    {0xC0, '`'}, {0xDB, '['}, {0xDC, '\\'}, {0xDD, ']'}, {0xDE, '\''},
};

static xcb_keysym_t vk_keysym(unsigned vk) {
    if (vk >= 'A' && vk <= 'Z') return vk + 32;
    if (vk >= '0' && vk <= '9') return vk;
    if (vk >= 0x70 && vk <= 0x87) return 0xffbe + vk - 0x70;
    for (size_t i = 0; i < sizeof(kKeysyms) / sizeof(kKeysyms[0]); i++) if (kKeysyms[i].vk == vk) return kKeysyms[i].sym;
    return 0;
}

static pthread_mutex_t g_grab_lock = PTHREAD_MUTEX_INITIALIZER;
static xcb_connection_t *g_grab_conn;
static xcb_window_t g_grab_root;
static struct { xcb_keycode_t code; uint16_t mods; int id; } g_grabs[HK_COUNT];
static int g_grab_count;
static const uint16_t kLocks[] = { 0, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 };

static void *grab_listen(void *arg) {
    xcb_generic_event_t *e;
    while ((e = xcb_wait_for_event(arg))) {
        if ((e->response_type & 0x7f) == XCB_KEY_PRESS) {
            const xcb_key_press_event_t *k = (const xcb_key_press_event_t *)e;
            uint16_t mods = k->state & (XCB_MOD_MASK_SHIFT | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4);
            pthread_mutex_lock(&g_grab_lock);
            for (int i = 0; i < g_grab_count; i++) {
                if (g_grabs[i].code == k->detail && g_grabs[i].mods == mods) anyshot_emit_cmd(anyshot_hotkey_cmds[g_grabs[i].id]);
            }
            pthread_mutex_unlock(&g_grab_lock);
        }
        free(e);
    }
    return NULL;
}

static xcb_keycode_t keycode_of(xcb_connection_t *c, xcb_keysym_t sym) {
    const xcb_setup_t *setup = xcb_get_setup(c);
    int count = setup->max_keycode - setup->min_keycode + 1;
    xcb_get_keyboard_mapping_reply_t *m =
        xcb_get_keyboard_mapping_reply(c, xcb_get_keyboard_mapping(c, setup->min_keycode, (uint8_t)count), NULL);
    xcb_keycode_t code = 0;
    if (m) {
        const xcb_keysym_t *syms = xcb_get_keyboard_mapping_keysyms(m);
        int per = m->keysyms_per_keycode;
        for (int col = 0; col < per && !code; col++) {
            for (int i = 0; i < count && !code; i++) if (syms[i * per + col] == sym) code = (xcb_keycode_t)(setup->min_keycode + i);
        }
        free(m);
    }
    return code;
}

uint32_t anyshot_x11_set_hotkeys(const char *table, int *managed) {
    *managed = 0;
    pthread_mutex_lock(&g_grab_lock);
    if (!g_grab_conn) {
        xcb_screen_t *s;
        pthread_t t;
        g_grab_conn = x_open(&s);
        if (g_grab_conn && pthread_create(&t, NULL, grab_listen, g_grab_conn) == 0) {
            pthread_detach(t);
            g_grab_root = s->root;
        } else if (g_grab_conn) {
            xcb_disconnect(g_grab_conn);
            g_grab_conn = NULL;
        }
    }
    xcb_connection_t *c = g_grab_conn;
    uint32_t refused = 0;
    if (c) {
        *managed = 1;
        for (int i = 0; i < g_grab_count; i++) {
            for (int l = 0; l < 4; l++) xcb_ungrab_key(c, g_grabs[i].code, g_grab_root, g_grabs[i].mods | kLocks[l]);
        }
        g_grab_count = 0;
        for (const char *line = table; *line && strcmp(table, "record") != 0; ) {
            int id = 0;
            unsigned mods = 0, vk = 0;
            if (sscanf(line, "%d %u %u", &id, &mods, &vk) == 3 && id >= 1 && id <= HK_COUNT) {
                uint16_t m = (uint16_t)((mods & 1 ? XCB_MOD_MASK_1 : 0) | (mods & 2 ? XCB_MOD_MASK_CONTROL : 0)
                                      | (mods & 4 ? XCB_MOD_MASK_SHIFT : 0) | (mods & 8 ? XCB_MOD_MASK_4 : 0));
                xcb_keycode_t code = keycode_of(c, vk_keysym(vk));
                int ok = code != 0;
                for (int l = 0; l < 4 && ok; l++) {
                    xcb_generic_error_t *err = xcb_request_check(c, xcb_grab_key_checked(c, 0, g_grab_root, m | kLocks[l], code, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC));
                    if (err) { ok = 0; free(err); }
                }
                if (ok && g_grab_count < HK_COUNT) {
                    g_grabs[g_grab_count].code = code;
                    g_grabs[g_grab_count].mods = m;
                    g_grabs[g_grab_count++].id = id;
                } else {
                    refused |= 1u << (id - 1);
                    for (int l = 0; code && l < 4; l++) xcb_ungrab_key(c, code, g_grab_root, m | kLocks[l]);
                }
            }
            const char *nl = strchr(line, '\n');
            if (!nl) break;
            line = nl + 1;
        }
        xcb_flush(c);
    }
    pthread_mutex_unlock(&g_grab_lock);
    return refused;
}

// ---------------------------------------------------------------------------------------------
// Clipboard. X11 has no store: the owner answers every paste itself, for as long as it runs.
// ---------------------------------------------------------------------------------------------

static pthread_mutex_t g_clip_lock = PTHREAD_MUTEX_INITIALIZER;
static xcb_connection_t *g_clip_conn;
static xcb_window_t g_clip_win;
static uint8_t *g_clip_data;
static uint64_t g_clip_len;
static int g_clip_png;
static struct { xcb_atom_t clipboard, targets, png, utf8, plain, plain_utf8; } g_clip_atoms;

static void put_property(xcb_connection_t *c, xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, const uint8_t *data, uint64_t len) {
    uint64_t step = (uint64_t)xcb_get_maximum_request_length(c) * 4 - 64, at = 0;
    if (step > 1u << 20) step = 1u << 20;
    do {
        uint64_t n = len - at < step ? len - at : step;
        xcb_change_property(c, at ? XCB_PROP_MODE_APPEND : XCB_PROP_MODE_REPLACE, w, prop, type, 8, (uint32_t)n, data + at);
        at += n;
    } while (at < len);
}

static void *clip_serve(void *arg) {
    xcb_connection_t *c = arg;
    xcb_generic_event_t *e;
    while ((e = xcb_wait_for_event(c))) {
        uint8_t type = e->response_type & 0x7f;
        if (type == XCB_SELECTION_REQUEST) {
            const xcb_selection_request_event_t *r = (const xcb_selection_request_event_t *)e;
            xcb_atom_t prop = r->property ? r->property : r->target;
            xcb_selection_notify_event_t out = { .response_type = XCB_SELECTION_NOTIFY, .time = r->time,
                .requestor = r->requestor, .selection = r->selection, .target = r->target, .property = prop };
            pthread_mutex_lock(&g_clip_lock);
            if (!g_clip_data) {
                out.property = XCB_NONE;
            } else if (r->target == g_clip_atoms.targets) {
                xcb_atom_t png[] = { g_clip_atoms.targets, g_clip_atoms.png };
                xcb_atom_t text[] = { g_clip_atoms.targets, g_clip_atoms.utf8, g_clip_atoms.plain_utf8, g_clip_atoms.plain, XCB_ATOM_STRING };
                xcb_change_property(c, XCB_PROP_MODE_REPLACE, r->requestor, prop, XCB_ATOM_ATOM, 32, g_clip_png ? 2 : 5, g_clip_png ? png : text);
            } else if (g_clip_png ? r->target == g_clip_atoms.png
                                  : r->target == g_clip_atoms.utf8 || r->target == g_clip_atoms.plain_utf8 || r->target == g_clip_atoms.plain || r->target == XCB_ATOM_STRING) {
                put_property(c, r->requestor, prop, r->target, g_clip_data, g_clip_len);
            } else {
                out.property = XCB_NONE;
            }
            pthread_mutex_unlock(&g_clip_lock);
            xcb_send_event(c, 0, r->requestor, 0, (const char *)&out);
            xcb_flush(c);
        } else if (type == XCB_SELECTION_CLEAR) {
            xcb_get_selection_owner_reply_t *o =
                xcb_get_selection_owner_reply(c, xcb_get_selection_owner(c, g_clip_atoms.clipboard), NULL);
            if (o && o->owner != g_clip_win) {
                pthread_mutex_lock(&g_clip_lock);
                free(g_clip_data);
                g_clip_data = NULL;
                pthread_mutex_unlock(&g_clip_lock);
            }
            free(o);
        }
        free(e);
    }
    return NULL;
}

// Puts PNG bytes (`png` 1) or UTF-8 text (0) on the clipboard. Returns 1 on success.
int32_t anyshot_os_clip_own(int32_t png, const uint8_t *data, uint64_t len) {
    if (!data) return 0;
    if (!g_clip_conn) {
        xcb_screen_t *s;
        xcb_connection_t *c = x_open(&s);
        if (!c) return 0;
        xcb_prefetch_maximum_request_length(c);
        g_clip_win = xcb_generate_id(c);
        xcb_create_window(c, XCB_COPY_FROM_PARENT, g_clip_win, s->root, -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual, 0, NULL);
        g_clip_atoms.clipboard = atom(c, "CLIPBOARD");
        g_clip_atoms.targets = atom(c, "TARGETS");
        g_clip_atoms.png = atom(c, "image/png");
        g_clip_atoms.utf8 = atom(c, "UTF8_STRING");
        g_clip_atoms.plain = atom(c, "text/plain");
        g_clip_atoms.plain_utf8 = atom(c, "text/plain;charset=utf-8");
        pthread_t t;
        if (pthread_create(&t, NULL, clip_serve, c) != 0) { xcb_disconnect(c); return 0; }
        pthread_detach(t);
        g_clip_conn = c;
    }
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) return 0;
    memcpy(copy, data, len);
    pthread_mutex_lock(&g_clip_lock);
    free(g_clip_data);
    g_clip_data = copy;
    g_clip_len = len;
    g_clip_png = png;
    pthread_mutex_unlock(&g_clip_lock);
    xcb_set_selection_owner(g_clip_conn, g_clip_win, g_clip_atoms.clipboard, XCB_CURRENT_TIME);
    xcb_get_selection_owner_reply_t *o =
        xcb_get_selection_owner_reply(g_clip_conn, xcb_get_selection_owner(g_clip_conn, g_clip_atoms.clipboard), NULL);
    int ok = o && o->owner == g_clip_win;
    free(o);
    return ok;
}

// Appends the property to *out and deletes it. Returns the bytes added, or -1.
static int64_t drain_property(xcb_connection_t *c, xcb_window_t w, xcb_atom_t prop, uint8_t **out, uint64_t *len, xcb_atom_t *type) {
    int64_t added = 0;
    for (uint32_t at = 0;;) {
        xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 0, w, prop, XCB_GET_PROPERTY_TYPE_ANY, at, 1u << 18), NULL);
        if (!r) return -1;
        int n = xcb_get_property_value_length(r);
        *type = r->type;
        uint8_t *more = realloc(*out, *len + (uint64_t)n + 1);
        if (!more || *len + (uint64_t)n > 512u << 20) { free(r); if (more) *out = more; return -1; }
        *out = more;
        memcpy(*out + *len, xcb_get_property_value(r), (size_t)n);
        *len += (uint64_t)n;
        added += n;
        uint32_t left = r->bytes_after;
        free(r);
        if (!left) break;
        at += (uint32_t)n / 4;
    }
    xcb_delete_property(c, w, prop);
    xcb_flush(c);
    return added;
}

// Reads a PNG from the clipboard for anyshot_os_take_bytes. Returns its size, or 0.
uint64_t anyshot_os_clip_read_png(void) {
    xcb_screen_t *s;
    xcb_connection_t *c = x_open(&s);
    if (!c) return 0;
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_window_t win = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, win, s->root, -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual, XCB_CW_EVENT_MASK, &events);
    xcb_atom_t prop = atom(c, "ANYSHOT_PASTE"), incr = atom(c, "INCR"), type = XCB_NONE;
    xcb_convert_selection(c, win, atom(c, "CLIPBOARD"), atom(c, "image/png"), prop, XCB_CURRENT_TIME);
    xcb_flush(c);
    uint8_t *data = NULL;
    uint64_t len = 0;
    int ok = wait_event(c, XCB_SELECTION_NOTIFY, 3000) && drain_property(c, win, prop, &data, &len, &type) > 0;
    if (ok && type == incr) {
        len = 0;
        for (;;) {
            if (!wait_event(c, XCB_PROPERTY_NOTIFY, 3000)) { ok = 0; break; }
            xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 0, win, prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 0), NULL);
            int there = r && r->type != XCB_NONE;
            free(r);
            if (!there) continue;
            int64_t n = drain_property(c, win, prop, &data, &len, &type);
            if (n < 0) ok = 0;
            if (n <= 0) break;
        }
    }
    xcb_disconnect(c);
    if (!ok || len < 8 || memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0) { free(data); return 0; }
    return anyshot_hold_bytes(data, len);
}
