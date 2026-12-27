// Thin Linux native FFI shim for anyshot:
// - X11 screen capture (XCB + RandR) when running on X11/XWayland
// - Unix domain socket single-instance IPC (send & non-blocking poll)
// - Optional D-Bus desktop notification helper
#define _GNU_SOURCE
#include "desktop_linux.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#if __has_include(<xcb/xcb.h>)
#include <xcb/xcb.h>
#define ANYSHOT_HAS_XCB 1
#endif

#if __has_include(<dbus/dbus.h>)
#include <dbus/dbus.h>
#define ANYSHOT_HAS_DBUS 1
#endif

// Probes root/region dimensions and required RGBA byte size without a buffer.
uint64_t anyshot_os_x11_probe(
    int32_t x,
    int32_t y,
    uint32_t req_w,
    uint32_t req_h,
    uint32_t *out_w,
    uint32_t *out_h
);

// Grabs the full X11 root window (or a sub-rectangle if w > 0 && h > 0) into RGBA8.
// Returns total RGBA bytes written, or 0 on failure.
uint64_t anyshot_os_x11_grab(
    int32_t x,
    int32_t y,
    uint32_t req_w,
    uint32_t req_h,
    uint8_t *buf,
    uint64_t buf_len,
    uint32_t *out_w,
    uint32_t *out_h
) {
#ifdef ANYSHOT_HAS_XCB
    int screen_num = 0;
    xcb_connection_t *conn = xcb_connect(NULL, &screen_num);
    if (!conn || xcb_connection_has_error(conn)) {
        if (conn) xcb_disconnect(conn);
        return 0;
    }
    const xcb_setup_t *setup = xcb_get_setup(conn);
    xcb_screen_iterator_t iter = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < screen_num; i++) xcb_screen_next(&iter);
    xcb_screen_t *screen = iter.data;
    if (!screen) {
        xcb_disconnect(conn);
        return 0;
    }
    uint32_t root_w = screen->width_in_pixels;
    uint32_t root_h = screen->height_in_pixels;
    int32_t gx = x < 0 ? 0 : x;
    int32_t gy = y < 0 ? 0 : y;
    uint32_t gw = (req_w == 0 || (uint32_t)gx + req_w > root_w) ? (root_w - (uint32_t)gx) : req_w;
    uint32_t gh = (req_h == 0 || (uint32_t)gy + req_h > root_h) ? (root_h - (uint32_t)gy) : req_h;
    if (out_w) *out_w = gw;
    if (out_h) *out_h = gh;
    uint64_t needed = (uint64_t)gw * (uint64_t)gh * 4ULL;
    if (!buf || buf_len < needed) {
        xcb_disconnect(conn);
        return needed;
    }
    xcb_get_image_cookie_t cookie = xcb_get_image(
        conn,
        XCB_IMAGE_FORMAT_Z_PIXMAP,
        screen->root,
        (int16_t)gx,
        (int16_t)gy,
        (uint16_t)gw,
        (uint16_t)gh,
        ~0u
    );
    xcb_get_image_reply_t *reply = xcb_get_image_reply(conn, cookie, NULL);
    if (!reply) {
        xcb_disconnect(conn);
        return 0;
    }
    uint8_t *src = xcb_get_image_data(reply);
    int src_len = xcb_get_image_data_length(reply);
    uint64_t pixels = (uint64_t)gw * (uint64_t)gh;
    if ((uint64_t)src_len < pixels * 4ULL) {
        free(reply);
        xcb_disconnect(conn);
        return 0;
    }
    // Convert BGRX/BGRA -> opaque RGBA8.
    for (uint64_t i = 0; i < pixels; i++) {
        uint64_t o = i * 4ULL;
        buf[o + 0] = src[o + 2];
        buf[o + 1] = src[o + 1];
        buf[o + 2] = src[o + 0];
        buf[o + 3] = 255;
    }
    free(reply);
    xcb_disconnect(conn);
    return needed;
#else
    (void)x; (void)y; (void)req_w; (void)req_h; (void)buf; (void)buf_len; (void)out_w; (void)out_h;
    return 0;
#endif
}

uint64_t anyshot_os_x11_probe(
    int32_t x,
    int32_t y,
    uint32_t req_w,
    uint32_t req_h,
    uint32_t *out_w,
    uint32_t *out_h
) {
    return anyshot_os_x11_grab(x, y, req_w, req_h, NULL, 0, out_w, out_h);
}

static void anyshot_fill_sun_path(struct sockaddr_un *addr, const char *sock_path, char *out_path, size_t out_cap) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (strlen(sock_path) < sizeof(addr->sun_path)) {
        strncpy(addr->sun_path, sock_path, sizeof(addr->sun_path) - 1);
    } else {
        // Linux AF_UNIX sun_path limit is 108 bytes; hash long paths deterministically into /tmp.
        uint64_t h = 14695981039346656037ULL;
        for (const unsigned char *p = (const unsigned char *)sock_path; *p; p++) {
            h ^= (uint64_t)(*p);
            h *= 1099511628211ULL;
        }
        static const char hex[] = "0123456789abcdef";
        char tmp[64];
        const char *pfx = "/tmp/anyshot-";
        size_t pos = strlen(pfx);
        memcpy(tmp, pfx, pos);
        for (int i = 15; i >= 0; i--) tmp[pos++] = hex[(h >> (i * 4)) & 15];
        memcpy(tmp + pos, ".sock", 6);
        strncpy(addr->sun_path, tmp, sizeof(addr->sun_path) - 1);
    }
    if (out_path && out_cap > 0) {
        strncpy(out_path, addr->sun_path, out_cap - 1);
        out_path[out_cap - 1] = '\0';
    }
}

// Single-instance Unix socket: send a command payload to an existing instance.
// Returns 1 if delivered to a running instance, 0 otherwise.
int32_t anyshot_os_ipc_send(const char *sock_path, const uint8_t *data, uint64_t len) {
    if (!sock_path || !data || len == 0) return 0;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    struct sockaddr_un addr;
    anyshot_fill_sun_path(&addr, sock_path, NULL, 0);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 0;
    }
    uint64_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, data + sent, (size_t)(len - sent));
        if (n <= 0) break;
        sent += (uint64_t)n;
    }
    close(fd);
    return sent == len ? 1 : 0;
}

// Held for as long as the process lives. The socket alone can't tell a running copy from one that crashed.
static int g_ipc_lock = -1;

// Creates a non-blocking listening Unix socket at sock_path. Returns fd >= 0, -2 when another copy
// of the app is running, or -1.
int32_t anyshot_os_ipc_listen(const char *sock_path) {
    if (!sock_path) return -1;
    struct sockaddr_un addr;
    char resolved[108];
    anyshot_fill_sun_path(&addr, sock_path, resolved, sizeof(resolved));
    if (g_ipc_lock < 0) {
        char lock[128];
        snprintf(lock, sizeof(lock), "%s.lock", resolved);
        int held = open(lock, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (held < 0) return -1;
        if (flock(held, LOCK_EX | LOCK_NB) != 0) {
            int busy = errno == EWOULDBLOCK;
            close(held);
            held = -1;
            if (busy) return -2;
        }
        g_ipc_lock = held;
    }
    unlink(resolved);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 8) != 0) {
        close(fd);
        unlink(resolved);
        return -1;
    }
    return fd;
}

// Non-blocking poll on listening socket: accepts one client and reads its message into buf.
// Returns bytes read (> 0), or 0 if no pending connection.
uint64_t anyshot_os_ipc_poll(int32_t listen_fd, uint8_t *buf, uint64_t buf_len) {
    if (listen_fd < 0 || !buf || buf_len == 0) return 0;
    int client = accept(listen_fd, NULL, NULL);
    if (client < 0) return 0;
    fcntl(client, F_SETFD, FD_CLOEXEC);
    uint64_t total = 0;
    while (total < buf_len) {
        ssize_t n = read(client, buf + total, (size_t)(buf_len - total));
        if (n <= 0) break;
        total += (uint64_t)n;
    }
    close(client);
    return total;
}

void anyshot_os_ipc_close(int32_t listen_fd, const char *sock_path) {
    if (listen_fd >= 0) close(listen_fd);
    if (sock_path) {
        struct sockaddr_un addr;
        char resolved[108];
        anyshot_fill_sun_path(&addr, sock_path, resolved, sizeof(resolved));
        unlink(resolved);
    }
}

// Sends a desktop notification via D-Bus org.freedesktop.Notifications (returns 1 on success).
int32_t anyshot_os_notify(const char *title, const char *body) {
#ifdef ANYSHOT_HAS_DBUS
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get(DBUS_BUS_SESSION, &err);
    if (!conn || dbus_error_is_set(&err)) {
        dbus_error_free(&err);
        return 0;
    }
    DBusMessage *msg = dbus_message_new_method_call(
        "org.freedesktop.Notifications",
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "Notify"
    );
    if (!msg) return 0;
    const char *app_name = "anyshot";
    uint32_t replaces_id = 0;
    const char *app_icon = "anyshot";
    const char *summary = title ? title : "anyshot";
    const char *text = body ? body : "";
    int32_t timeout_ms = 4000;
    DBusMessageIter args, arr, dict;
    dbus_message_iter_init_append(msg, &args);
    dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &app_name);
    dbus_message_iter_append_basic(&args, DBUS_TYPE_UINT32, &replaces_id);
    dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &app_icon);
    dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &summary);
    dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &text);
    dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "s", &arr);
    dbus_message_iter_close_container(&args, &arr);
    dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict);
    dbus_message_iter_close_container(&args, &dict);
    dbus_message_iter_append_basic(&args, DBUS_TYPE_INT32, &timeout_ms);
    dbus_connection_send(conn, msg, NULL);
    dbus_connection_flush(conn);
    dbus_message_unref(msg);
    return 1;
#else
    (void)title; (void)body;
    return 0;
#endif
}

// -----------------------------------------------------------------------------
// Native KDE StatusNotifierItem + com.canonical.dbusmenu tray icon (Omarchy bar)
// -----------------------------------------------------------------------------

#ifdef ANYSHOT_HAS_DBUS

typedef struct {
    int32_t id;
    const char *label;
    const char *cmd;
    int is_sep;
} AnyshotMenuItem;

static const AnyshotMenuItem kMenuItems[] = {
    { 1,  "Capture Area",       "--capture",        0 },
    { 2,  "Capture Screen",     "--capture-screen", 0 },
    { 3,  "Extract Text (OCR)", "--capture-ocr",    0 },
    { 4,  "Record Area (MP4)",  "--record",         0 },
    { 5,  "Record GIF",         "--record-gif",     0 },
    { 11, "Scroll Capture",     "--scroll-capture", 0 },
    { 6,  "",                   "",                 1 },
    { 7,  "History",            "--history",        0 },
    { 8,  "Settings",           "--settings",       0 },
    { 12, "Check for Updates",  "--check-updates",  0 },
    { 9,  "",                   "",                 1 },
    { 10, "Quit Anyshot",       "--quit",           0 },
};

#define ANYSHOT_MENU_COUNT ((int)(sizeof(kMenuItems) / sizeof(kMenuItems[0])))

static int g_tray_pipe[2] = { -1, -1 };
static pthread_t g_tray_thread;
static int g_tray_running = 0;
static volatile int g_tray_stop = 0;
static char g_tray_icon_dir[512] = "";
static char g_tray_bus_name[128] = "";

static void tray_emit_cmd(const char *cmd) {
    if (g_tray_pipe[1] < 0 || !cmd || !cmd[0]) return;
    char line[128];
    int n = snprintf(line, sizeof(line), "%s\n", cmd);
    if (n > 0 && n < (int)sizeof(line)) {
        ssize_t ignored = write(g_tray_pipe[1], line, (size_t)n);
        (void)ignored;
    }
}

void anyshot_emit_cmd(const char *cmd) { tray_emit_cmd(cmd); }

static void append_dict_str(DBusMessageIter *dict, const char *k, const char *v) {
    DBusMessageIter ent, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k);
    dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "s", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
    dbus_message_iter_close_container(&ent, &var);
    dbus_message_iter_close_container(dict, &ent);
}

static void append_dict_bool(DBusMessageIter *dict, const char *k, dbus_bool_t v) {
    DBusMessageIter ent, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k);
    dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "b", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &v);
    dbus_message_iter_close_container(&ent, &var);
    dbus_message_iter_close_container(dict, &ent);
}

static void append_dict_u32(DBusMessageIter *dict, const char *k, uint32_t v) {
    DBusMessageIter ent, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k);
    dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "u", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &v);
    dbus_message_iter_close_container(&ent, &var);
    dbus_message_iter_close_container(dict, &ent);
}

static void append_dict_obj(DBusMessageIter *dict, const char *k, const char *path) {
    DBusMessageIter ent, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k);
    dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "o", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_OBJECT_PATH, &path);
    dbus_message_iter_close_container(&ent, &var);
    dbus_message_iter_close_container(dict, &ent);
}

static void append_tooltip_value(DBusMessageIter *parent) {
    DBusMessageIter st, pix;
    const char *icon = "anyshot";
    const char *title = "Anyshot";
    const char *body = "Screenshots, annotation & screen recording";
    dbus_message_iter_open_container(parent, DBUS_TYPE_STRUCT, NULL, &st);
    dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &icon);
    dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "(iiay)", &pix);
    dbus_message_iter_close_container(&st, &pix);
    dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &title);
    dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &body);
    dbus_message_iter_close_container(parent, &st);
}

static int sni_append_prop_variant(DBusMessageIter *iter, const char *prop) {
    DBusMessageIter var;
    if (strcmp(prop, "Category") == 0) {
        const char *v = "ApplicationStatus";
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "Id") == 0) {
        const char *v = "anyshot";
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "Title") == 0) {
        const char *v = "Anyshot";
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "Status") == 0) {
        const char *v = "Active";
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "IconName") == 0) {
        const char *v = "anyshot";
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "IconThemePath") == 0) {
        const char *v = g_tray_icon_dir;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "AttentionIconName") == 0 || strcmp(prop, "OverlayIconName") == 0) {
        const char *v = "";
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "ItemIsMenu") == 0) {
        dbus_bool_t v = TRUE;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "b", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "WindowId") == 0) {
        uint32_t v = 0;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "u", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "Menu") == 0) {
        const char *v = "/MenuBar";
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "o", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_OBJECT_PATH, &v);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "ToolTip") == 0) {
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "(sa(iiay)ss)", &var);
        append_tooltip_value(&var);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    if (strcmp(prop, "IconPixmap") == 0 || strcmp(prop, "AttentionIconPixmap") == 0 || strcmp(prop, "OverlayIconPixmap") == 0) {
        DBusMessageIter arr;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "a(iiay)", &var);
        dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "(iiay)", &arr);
        dbus_message_iter_close_container(&var, &arr);
        dbus_message_iter_close_container(iter, &var);
        return 1;
    }
    return 0;
}

static DBusHandlerResult sni_handler(DBusConnection *conn, DBusMessage *msg, void *user_data) {
    (void)user_data;
    const char *iface = dbus_message_get_interface(msg);
    const char *member = dbus_message_get_member(msg);
    if (!iface || !member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if (strcmp(iface, "org.freedesktop.DBus.Introspectable") == 0 && strcmp(member, "Introspect") == 0) {
        static const char *xml =
            "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
            "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
            "<node>\n"
            "  <interface name=\"org.kde.StatusNotifierItem\">\n"
            "    <property name=\"Category\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"Id\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"Title\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"Status\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"WindowId\" type=\"u\" access=\"read\"/>\n"
            "    <property name=\"IconName\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"IconThemePath\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"ItemIsMenu\" type=\"b\" access=\"read\"/>\n"
            "    <property name=\"Menu\" type=\"o\" access=\"read\"/>\n"
            "    <property name=\"ToolTip\" type=\"(sa(iiay)ss)\" access=\"read\"/>\n"
            "    <method name=\"Activate\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/></method>\n"
            "    <method name=\"SecondaryActivate\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/></method>\n"
            "    <method name=\"ContextMenu\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/></method>\n"
            "  </interface>\n"
            "  <interface name=\"org.freedesktop.DBus.Properties\">\n"
            "    <method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"out\"/></method>\n"
            "    <method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>\n"
            "  </interface>\n"
            "</node>\n";
        DBusMessage *reply = dbus_message_new_method_return(msg);
        if (reply) {
            dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if (strcmp(iface, "org.freedesktop.DBus.Properties") == 0) {
        if (strcmp(member, "Get") == 0) {
            const char *req_iface = NULL;
            const char *prop = NULL;
            if (!dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &req_iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID))
                return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (!reply) return DBUS_HANDLER_RESULT_NEED_MEMORY;
            DBusMessageIter it;
            dbus_message_iter_init_append(reply, &it);
            if (!sni_append_prop_variant(&it, prop)) {
                dbus_message_unref(reply);
                DBusMessage *err = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_PROPERTY, prop);
                if (err) { dbus_connection_send(conn, err, NULL); dbus_message_unref(err); }
                return DBUS_HANDLER_RESULT_HANDLED;
            }
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (strcmp(member, "GetAll") == 0) {
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (!reply) return DBUS_HANDLER_RESULT_NEED_MEMORY;
            DBusMessageIter it, dict, ent, var;
            dbus_message_iter_init_append(reply, &it);
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
            append_dict_str(&dict, "Category", "ApplicationStatus");
            append_dict_str(&dict, "Id", "anyshot");
            append_dict_str(&dict, "Title", "Anyshot");
            append_dict_str(&dict, "Status", "Active");
            append_dict_str(&dict, "IconName", "anyshot");
            append_dict_str(&dict, "IconThemePath", g_tray_icon_dir);
            append_dict_bool(&dict, "ItemIsMenu", TRUE);
            append_dict_u32(&dict, "WindowId", 0);
            append_dict_obj(&dict, "Menu", "/MenuBar");
            const char *tk = "ToolTip";
            dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
            dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &tk);
            dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "(sa(iiay)ss)", &var);
            append_tooltip_value(&var);
            dbus_message_iter_close_container(&ent, &var);
            dbus_message_iter_close_container(&dict, &ent);
            dbus_message_iter_close_container(&it, &dict);
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
            return DBUS_HANDLER_RESULT_HANDLED;
        }
    }

    if (strcmp(iface, "org.kde.StatusNotifierItem") == 0) {
        if (strcmp(member, "Activate") == 0) {
            tray_emit_cmd("--capture");
        } else if (strcmp(member, "SecondaryActivate") == 0) {
            tray_emit_cmd("--settings");
        }
        DBusMessage *reply = dbus_message_new_method_return(msg);
        if (reply) {
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void append_menu_item_props(DBusMessageIter *dict, const AnyshotMenuItem *item) {
    if (item->is_sep) {
        append_dict_str(dict, "type", "separator");
        append_dict_bool(dict, "visible", TRUE);
    } else {
        append_dict_str(dict, "label", item->label);
        append_dict_bool(dict, "enabled", TRUE);
        append_dict_bool(dict, "visible", TRUE);
    }
}

static DBusHandlerResult menu_handler(DBusConnection *conn, DBusMessage *msg, void *user_data) {
    (void)user_data;
    const char *iface = dbus_message_get_interface(msg);
    const char *member = dbus_message_get_member(msg);
    if (!iface || !member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if (strcmp(iface, "org.freedesktop.DBus.Introspectable") == 0 && strcmp(member, "Introspect") == 0) {
        static const char *xml =
            "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
            "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
            "<node>\n"
            "  <interface name=\"com.canonical.dbusmenu\">\n"
            "    <property name=\"Version\" type=\"u\" access=\"read\"/>\n"
            "    <property name=\"TextDirection\" type=\"s\" access=\"read\"/>\n"
            "    <property name=\"Status\" type=\"s\" access=\"read\"/>\n"
            "    <method name=\"GetLayout\">\n"
            "      <arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/><arg type=\"as\" direction=\"in\"/>\n"
            "      <arg type=\"u\" direction=\"out\"/><arg type=\"(ia{sv}av)\" direction=\"out\"/>\n"
            "    </method>\n"
            "    <method name=\"GetGroupProperties\">\n"
            "      <arg type=\"ai\" direction=\"in\"/><arg type=\"as\" direction=\"in\"/>\n"
            "      <arg type=\"a(ia{sv})\" direction=\"out\"/>\n"
            "    </method>\n"
            "    <method name=\"Event\">\n"
            "      <arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/>\n"
            "    </method>\n"
            "    <method name=\"AboutToShow\"><arg type=\"i\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>\n"
            "  </interface>\n"
            "  <interface name=\"org.freedesktop.DBus.Properties\">\n"
            "    <method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"out\"/></method>\n"
            "    <method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>\n"
            "  </interface>\n"
            "</node>\n";
        DBusMessage *reply = dbus_message_new_method_return(msg);
        if (reply) {
            dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if (strcmp(iface, "org.freedesktop.DBus.Properties") == 0) {
        if (strcmp(member, "Get") == 0) {
            const char *req_iface = NULL;
            const char *prop = NULL;
            if (!dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &req_iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID))
                return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (!reply) return DBUS_HANDLER_RESULT_NEED_MEMORY;
            DBusMessageIter it, var;
            dbus_message_iter_init_append(reply, &it);
            if (strcmp(prop, "Version") == 0) {
                uint32_t v = 3;
                dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "u", &var);
                dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &v);
                dbus_message_iter_close_container(&it, &var);
            } else if (strcmp(prop, "TextDirection") == 0) {
                const char *v = "ltr";
                dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "s", &var);
                dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
                dbus_message_iter_close_container(&it, &var);
            } else if (strcmp(prop, "Status") == 0) {
                const char *v = "normal";
                dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "s", &var);
                dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &v);
                dbus_message_iter_close_container(&it, &var);
            } else if (strcmp(prop, "IconThemePath") == 0) {
                DBusMessageIter arr;
                const char *p = g_tray_icon_dir;
                dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "as", &var);
                dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "s", &arr);
                if (p[0]) dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &p);
                dbus_message_iter_close_container(&var, &arr);
                dbus_message_iter_close_container(&it, &var);
            } else {
                dbus_message_unref(reply);
                DBusMessage *err = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_PROPERTY, prop);
                if (err) { dbus_connection_send(conn, err, NULL); dbus_message_unref(err); }
                return DBUS_HANDLER_RESULT_HANDLED;
            }
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (strcmp(member, "GetAll") == 0) {
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (!reply) return DBUS_HANDLER_RESULT_NEED_MEMORY;
            DBusMessageIter it, dict;
            dbus_message_iter_init_append(reply, &it);
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
            append_dict_u32(&dict, "Version", 3);
            append_dict_str(&dict, "TextDirection", "ltr");
            append_dict_str(&dict, "Status", "normal");
            dbus_message_iter_close_container(&it, &dict);
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
            return DBUS_HANDLER_RESULT_HANDLED;
        }
    }

    if (strcmp(iface, "com.canonical.dbusmenu") == 0) {
        if (strcmp(member, "GetLayout") == 0) {
            int32_t parent_id = 0;
            int32_t depth = -1;
            DBusMessageIter in_it;
            if (dbus_message_iter_init(msg, &in_it)) {
                if (dbus_message_iter_get_arg_type(&in_it) == DBUS_TYPE_INT32) {
                    dbus_message_iter_get_basic(&in_it, &parent_id);
                    if (dbus_message_iter_next(&in_it) && dbus_message_iter_get_arg_type(&in_it) == DBUS_TYPE_INT32) {
                        dbus_message_iter_get_basic(&in_it, &depth);
                    }
                }
            }
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (!reply) return DBUS_HANDLER_RESULT_NEED_MEMORY;
            DBusMessageIter it, root_st, root_props, children;
            uint32_t rev = 1;
            dbus_message_iter_init_append(reply, &it);
            dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &rev);
            dbus_message_iter_open_container(&it, DBUS_TYPE_STRUCT, NULL, &root_st);
            dbus_message_iter_append_basic(&root_st, DBUS_TYPE_INT32, &parent_id);
            dbus_message_iter_open_container(&root_st, DBUS_TYPE_ARRAY, "{sv}", &root_props);
            if (parent_id == 0) {
                append_dict_str(&root_props, "children-display", "submenu");
            } else {
                for (int i = 0; i < ANYSHOT_MENU_COUNT; i++) {
                    if (kMenuItems[i].id == parent_id) {
                        append_menu_item_props(&root_props, &kMenuItems[i]);
                        break;
                    }
                }
            }
            dbus_message_iter_close_container(&root_st, &root_props);
            dbus_message_iter_open_container(&root_st, DBUS_TYPE_ARRAY, "v", &children);
            if (parent_id == 0 && depth != 0) {
                for (int i = 0; i < ANYSHOT_MENU_COUNT; i++) {
                    DBusMessageIter cvar, cst, cprops, cempty;
                    int32_t cid = kMenuItems[i].id;
                    dbus_message_iter_open_container(&children, DBUS_TYPE_VARIANT, "(ia{sv}av)", &cvar);
                    dbus_message_iter_open_container(&cvar, DBUS_TYPE_STRUCT, NULL, &cst);
                    dbus_message_iter_append_basic(&cst, DBUS_TYPE_INT32, &cid);
                    dbus_message_iter_open_container(&cst, DBUS_TYPE_ARRAY, "{sv}", &cprops);
                    append_menu_item_props(&cprops, &kMenuItems[i]);
                    dbus_message_iter_close_container(&cst, &cprops);
                    dbus_message_iter_open_container(&cst, DBUS_TYPE_ARRAY, "v", &cempty);
                    dbus_message_iter_close_container(&cst, &cempty);
                    dbus_message_iter_close_container(&cvar, &cst);
                    dbus_message_iter_close_container(&children, &cvar);
                }
            }
            dbus_message_iter_close_container(&root_st, &children);
            dbus_message_iter_close_container(&it, &root_st);
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (strcmp(member, "GetGroupProperties") == 0) {
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (!reply) return DBUS_HANDLER_RESULT_NEED_MEMORY;
            DBusMessageIter it, arr;
            dbus_message_iter_init_append(reply, &it);
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "(ia{sv})", &arr);
            for (int i = 0; i < ANYSHOT_MENU_COUNT; i++) {
                DBusMessageIter st, props;
                int32_t cid = kMenuItems[i].id;
                dbus_message_iter_open_container(&arr, DBUS_TYPE_STRUCT, NULL, &st);
                dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &cid);
                dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "{sv}", &props);
                append_menu_item_props(&props, &kMenuItems[i]);
                dbus_message_iter_close_container(&st, &props);
                dbus_message_iter_close_container(&arr, &st);
            }
            dbus_message_iter_close_container(&it, &arr);
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (strcmp(member, "Event") == 0) {
            int32_t id = 0;
            const char *ev = NULL;
            DBusMessageIter in_it;
            if (dbus_message_iter_init(msg, &in_it) && dbus_message_iter_get_arg_type(&in_it) == DBUS_TYPE_INT32) {
                dbus_message_iter_get_basic(&in_it, &id);
                if (dbus_message_iter_next(&in_it) && dbus_message_iter_get_arg_type(&in_it) == DBUS_TYPE_STRING) {
                    dbus_message_iter_get_basic(&in_it, &ev);
                }
            }
            if (ev && strcmp(ev, "clicked") == 0) {
                for (int i = 0; i < ANYSHOT_MENU_COUNT; i++) {
                    if (kMenuItems[i].id == id && !kMenuItems[i].is_sep) {
                        tray_emit_cmd(kMenuItems[i].cmd);
                        break;
                    }
                }
            }
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (reply) {
                dbus_connection_send(conn, reply, NULL);
                dbus_message_unref(reply);
            }
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        if (strcmp(member, "AboutToShow") == 0) {
            DBusMessage *reply = dbus_message_new_method_return(msg);
            if (reply) {
                dbus_bool_t need_update = FALSE;
                dbus_message_append_args(reply, DBUS_TYPE_BOOLEAN, &need_update, DBUS_TYPE_INVALID);
                dbus_connection_send(conn, reply, NULL);
                dbus_message_unref(reply);
            }
            return DBUS_HANDLER_RESULT_HANDLED;
        }
    }

    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void register_with_watcher(DBusConnection *conn) {
    DBusMessage *call = dbus_message_new_method_call(
        "org.kde.StatusNotifierWatcher",
        "/StatusNotifierWatcher",
        "org.kde.StatusNotifierWatcher",
        "RegisterStatusNotifierItem"
    );
    if (!call) return;
    const char *service = g_tray_bus_name;
    dbus_message_append_args(call, DBUS_TYPE_STRING, &service, DBUS_TYPE_INVALID);
    dbus_connection_send(conn, call, NULL);
    dbus_connection_flush(conn);
    dbus_message_unref(call);
}

static DBusHandlerResult watcher_filter(DBusConnection *conn, DBusMessage *msg, void *user_data) {
    (void)user_data;
    if (dbus_message_is_signal(msg, "org.freedesktop.DBus", "NameOwnerChanged")) {
        const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
        if (dbus_message_get_args(msg, NULL,
                DBUS_TYPE_STRING, &name,
                DBUS_TYPE_STRING, &old_owner,
                DBUS_TYPE_STRING, &new_owner,
                DBUS_TYPE_INVALID)) {
            if (name && strcmp(name, "org.kde.StatusNotifierWatcher") == 0 && new_owner && new_owner[0]) {
                register_with_watcher(conn);
            }
        }
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void *tray_thread_main(void *arg) {
    (void)arg;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!conn || dbus_error_is_set(&err)) {
        dbus_error_free(&err);
        return NULL;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    snprintf(g_tray_bus_name, sizeof(g_tray_bus_name), "org.kde.StatusNotifierItem-%d-1", (int)getpid());
    dbus_bus_request_name(conn, g_tray_bus_name, DBUS_NAME_FLAG_REPLACE_EXISTING, &err);
    dbus_error_free(&err);

    DBusObjectPathVTable sni_vt = { NULL, sni_handler, NULL, NULL, NULL, NULL };
    DBusObjectPathVTable menu_vt = { NULL, menu_handler, NULL, NULL, NULL, NULL };
    dbus_connection_register_object_path(conn, "/StatusNotifierItem", &sni_vt, NULL);
    dbus_connection_register_object_path(conn, "/MenuBar", &menu_vt, NULL);
    dbus_bus_add_match(conn, "type='signal',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.kde.StatusNotifierWatcher'", NULL);
    dbus_connection_add_filter(conn, watcher_filter, NULL, NULL);

    register_with_watcher(conn);

    while (!g_tray_stop) {
        if (!dbus_connection_read_write_dispatch(conn, 100)) {
            break;
        }
    }
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    return NULL;
}
#endif

// Starts the StatusNotifierItem tray icon thread and returns a non-blocking wake pipe fd (>= 0), or -1.
int32_t anyshot_os_tray_start(const char *icon_dir) {
#ifdef ANYSHOT_HAS_DBUS
    if (g_tray_running) return g_tray_pipe[0];
    if (pipe(g_tray_pipe) != 0) return -1;
    fcntl(g_tray_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(g_tray_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(g_tray_pipe[1], F_SETFL, O_NONBLOCK);
    fcntl(g_tray_pipe[1], F_SETFD, FD_CLOEXEC);
    if (icon_dir) {
        strncpy(g_tray_icon_dir, icon_dir, sizeof(g_tray_icon_dir) - 1);
        g_tray_icon_dir[sizeof(g_tray_icon_dir) - 1] = '\0';
    }
    g_tray_stop = 0;
    if (pthread_create(&g_tray_thread, NULL, tray_thread_main, NULL) != 0) {
        close(g_tray_pipe[0]); close(g_tray_pipe[1]);
        g_tray_pipe[0] = g_tray_pipe[1] = -1;
        return -1;
    }
    g_tray_running = 1;
    return g_tray_pipe[0];
#else
    (void)icon_dir;
    return -1;
#endif
}

// Global shortcuts. Wayland has no way for an app to take a key itself, so on Hyprland (0.55 or
// later, with a Lua config) anyshot adds its own binds over Hyprland's socket while it runs. A bind
// raises an event that the thread below turns into a command. The handles live in the Lua table
// `_anyshot`, so removing them never touches a bind the user made. X11 lets an app grab keys, and
// GNOME and Plasma have a portal for it. Elsewhere people bind anyshot's commands themselves.
const char *const anyshot_hotkey_cmds[HK_COUNT + 1] = {
    NULL, "--capture", "--capture-screen", "--capture-ocr", "--quick-capture", "--capture-last",
    "--scroll-capture", "--record", "--record-gif", "--history", "--pin-clipboard",
};
static const struct { unsigned vk; const char *key; const char *alias; } kHyprKeys[] = {
    {0x08, "BackSpace", NULL}, {0x09, "Tab", NULL}, {0x0D, "Return", "Enter"}, {0x1B, "Escape", NULL},
    {0x20, "space", NULL}, {0x21, "Prior", "Page_Up"}, {0x22, "Next", "Page_Down"}, {0x23, "End", NULL},
    {0x24, "Home", NULL}, {0x25, "Left", NULL}, {0x26, "Up", NULL}, {0x27, "Right", NULL},
    {0x28, "Down", NULL}, {0x2C, "Print", NULL}, {0x2D, "Insert", NULL}, {0x2E, "Delete", NULL},
    {0xBA, "semicolon", NULL}, {0xBB, "equal", NULL}, {0xBC, "comma", NULL}, {0xBD, "minus", NULL},
    {0xBE, "period", NULL}, {0xBF, "slash", NULL}, {0xC0, "grave", NULL}, {0xDB, "bracketleft", NULL},
    {0xDC, "backslash", NULL}, {0xDD, "bracketright", NULL}, {0xDE, "apostrophe", NULL},
};
static pthread_mutex_t g_hk_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_hk_table[2048];
static int g_hk_managed = 0;
static int g_hk_listening = 0;

static int hypr_connect(const char *name) {
    const char *run = getenv("XDG_RUNTIME_DIR"), *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!run || !sig || !run[0] || !sig[0]) return -1;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/hypr/%s/%s", run, sig, name);
    if (n < 0 || (size_t)n >= sizeof(addr.sun_path)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); return -1; }
    return fd;
}

// Sends one request and returns the whole reply (the caller frees it), or NULL.
static char *hypr_request(const char *msg) {
    int fd = hypr_connect(".socket.sock");
    if (fd < 0) return NULL;
    struct timeval limit = { .tv_sec = 1 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    size_t len = strlen(msg), cap = 65536, got = 0;
    char *out = NULL;
    if (send(fd, msg, len, MSG_NOSIGNAL) == (ssize_t)len && (out = malloc(cap))) {
        ssize_t n;
        while ((n = recv(fd, out + got, cap - got - 1, 0)) > 0) {
            got += (size_t)n;
            if (cap - got < 4096) {
                char *more = realloc(out, cap * 2);
                if (!more) break;
                out = more;
                cap *= 2;
            }
        }
        out[got] = '\0';
    }
    close(fd);
    return out;
}

static int hypr_eval(const char *lua) {
    size_t cap = strlen(lua) + 8;
    char *msg = malloc(cap);
    if (!msg) return 0;
    snprintf(msg, cap, "/eval %s", lua);
    char *reply = hypr_request(msg);
    int ok = reply && strncmp(reply, "ok", 2) == 0;
    free(msg);
    free(reply);
    return ok;
}

// The value after `"name":` between `from` and `end`, or NULL.
static const char *bind_field(const char *from, const char *end, const char *name) {
    const char *p = strstr(from, name);
    if (!p || p >= end) return NULL;
    p += strlen(name);
    while (*p == ' ') p++;
    return p;
}

static int bind_key_is(const char *value, const char *key) {
    size_t n = key ? strlen(key) : 0;
    return n && value[0] == '"' && strncasecmp(value + 1, key, n) == 0 && value[1 + n] == '"';
}

// Whether `binds` (the reply to `j/binds`) already has this key outside a submap.
static int hypr_key_taken(const char *binds, unsigned mask, const char *key, const char *alias) {
    // Layout-independent binds name number keys by keycode: 1 is 10, and 0 is 19.
    int code = key[1] == '\0' && key[0] >= '0' && key[0] <= '9' ? (key[0] == '0' ? 19 : key[0] - '0' + 9) : -1;
    static const char head[] = "\"modmask\":";
    for (const char *p = strstr(binds, head); p; ) {
        const char *next = strstr(p + 1, head);
        const char *end = next ? next : p + strlen(p);
        const char *submap = bind_field(p, end, "\"submap\":");
        const char *name = bind_field(p, end, "\"key\":");
        const char *number = bind_field(p, end, "\"keycode\":");
        if ((unsigned)strtoul(p + sizeof(head) - 1, NULL, 10) == mask && !(submap && strncmp(submap, "\"\"", 2) != 0)) {
            if (name && (bind_key_is(name, key) || bind_key_is(name, alias))) return 1;
            if (number && code >= 0 && atoi(number) == code) return 1;
        }
        p = next;
    }
    return 0;
}

// Replaces anyshot's binds with g_hk_table. Returns a bit per action whose keys are taken.
static uint32_t hypr_apply_locked(void) {
    g_hk_managed = hypr_eval("for _, b in pairs(_anyshot or {}) do b:unbind() end _anyshot = {}");
    if (!g_hk_managed || !g_hk_table[0] || strcmp(g_hk_table, "record") == 0) return 0;
    char *binds = hypr_request("j/binds");
    uint32_t refused = 0;
    for (const char *line = g_hk_table; *line; ) {
        int id = 0;
        unsigned mods = 0, vk = 0;
        if (sscanf(line, "%d %u %u", &id, &mods, &vk) == 3 && id >= 1 && id <= HK_COUNT) {
            char key[16] = "";
            const char *alias = NULL;
            if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) snprintf(key, sizeof(key), "%c", (char)vk);
            else if (vk >= 0x70 && vk <= 0x87) snprintf(key, sizeof(key), "F%u", vk - 0x6F);
            for (size_t i = 0; !key[0] && i < sizeof(kHyprKeys) / sizeof(kHyprKeys[0]); i++) {
                if (kHyprKeys[i].vk == vk) { snprintf(key, sizeof(key), "%s", kHyprKeys[i].key); alias = kHyprKeys[i].alias; }
            }
            // The table has Win32 modifier bits: 1 Alt, 2 Ctrl, 4 Shift, 8 Super.
            unsigned mask = (mods & 4 ? 1u : 0) | (mods & 2 ? 4u : 0) | (mods & 1 ? 8u : 0) | (mods & 8 ? 64u : 0);
            char lua[256];
            snprintf(lua, sizeof(lua), "table.insert(_anyshot, hl.bind(\"%s%s%s%s%s\", hl.dsp.event(\"anyshot:%d\"), { description = \"anyshot\" }))",
                     mods & 8 ? "SUPER + " : "", mods & 2 ? "CTRL + " : "", mods & 1 ? "ALT + " : "", mods & 4 ? "SHIFT + " : "", key, id);
            if (!key[0] || (binds && hypr_key_taken(binds, mask, key, alias)) || !hypr_eval(lua)) refused |= 1u << (id - 1);
        }
        const char *nl = strchr(line, '\n');
        if (!nl) break;
        line = nl + 1;
    }
    free(binds);
    return refused;
}

static void hypr_event(const char *line) {
    if (strncmp(line, "custom>>anyshot:", 16) == 0) {
        int id = atoi(line + 16);
#ifdef ANYSHOT_HAS_DBUS
        if (id >= 1 && id <= HK_COUNT) tray_emit_cmd(anyshot_hotkey_cmds[id]);
#else
        (void)id;
#endif
    } else if (strncmp(line, "configreloaded>>", 16) == 0) {
        // Every reload starts from the config files alone, so add the binds again.
        pthread_mutex_lock(&g_hk_lock);
        hypr_apply_locked();
        pthread_mutex_unlock(&g_hk_lock);
    }
}

static void *hypr_listen(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[4096];
    size_t len = 0;
    ssize_t n;
    while ((n = recv(fd, buf + len, sizeof(buf) - 1 - len, 0)) > 0) {
        len += (size_t)n;
        buf[len] = '\0';
        char *line = buf, *nl;
        while ((nl = strchr(line, '\n'))) {
            *nl = '\0';
            hypr_event(line);
            line = nl + 1;
        }
        len = strlen(line);
        memmove(buf, line, len + 1);
        if (len == sizeof(buf) - 1) len = 0; // a line longer than the buffer is never ours
    }
    close(fd);
    return NULL;
}

static void hypr_release(void) {
    if (g_hk_managed) hypr_eval("for _, b in pairs(_anyshot or {}) do b:unbind() end _anyshot = nil");
}

static uint32_t hypr_set_hotkeys(const char *table) {
    pthread_mutex_lock(&g_hk_lock);
    snprintf(g_hk_table, sizeof(g_hk_table), "%s", table);
    if (!g_hk_listening) {
        int fd = hypr_connect(".socket2.sock");
        pthread_t thread;
        if (fd >= 0 && pthread_create(&thread, NULL, hypr_listen, (void *)(intptr_t)fd) == 0) {
            pthread_detach(thread);
            g_hk_listening = 1;
            atexit(hypr_release);
        } else if (fd >= 0) {
            close(fd);
        }
    }
    uint32_t refused = g_hk_listening ? hypr_apply_locked() : 0;
    pthread_mutex_unlock(&g_hk_lock);
    return refused;
}

// See anyshot.platform.set_hotkeys.
uint32_t anyshot_os_set_hotkeys(const char *table) {
    if (!table) return 0;
    if (getenv("HYPRLAND_INSTANCE_SIGNATURE")) return hypr_set_hotkeys(table);
    if (anyshot_uses_portal()) return anyshot_portal_set_hotkeys(table, &g_hk_managed);
    if (!anyshot_wayland_display()[0]) return anyshot_x11_set_hotkeys(table, &g_hk_managed);
    return 0;
}

int32_t anyshot_os_hotkeys_managed(void) { return g_hk_managed; }

// Recording runs an installed Wayland or X11 recorder here (see start_mp4_recording_async).
int32_t anyshot_os_record_start(const char *path, int32_t x, int32_t y, uint32_t w, uint32_t h,
                                uint32_t out_w, uint32_t out_h, uint32_t fps, uint32_t bitrate, uint32_t audio) {
    (void)audio; (void)path; (void)x; (void)y; (void)w; (void)h; (void)out_w; (void)out_h; (void)fps; (void)bitrate;
    return -1;
}

int32_t anyshot_os_record_stop(void) { return 0; }

// -1: unknown. A Wayland client only learns the pointer position over its own surfaces.
int32_t anyshot_os_pointer_over_app(void) {
    return -1;
}

// Reads pending menu action commands from the tray wake pipe into buf. Returns bytes read.
uint64_t anyshot_os_tray_poll(uint8_t *buf, uint64_t buf_len) {
#ifdef ANYSHOT_HAS_DBUS
    if (g_tray_pipe[0] < 0 || !buf || buf_len == 0) return 0;
    ssize_t n = read(g_tray_pipe[0], buf, (size_t)buf_len);
    return n > 0 ? (uint64_t)n : 0;
#else
    (void)buf; (void)buf_len;
    return 0;
#endif
}

void anyshot_os_tray_stop(void) {
#ifdef ANYSHOT_HAS_DBUS
    if (!g_tray_running) return;
    g_tray_stop = 1;
    pthread_join(g_tray_thread, NULL);
    g_tray_running = 0;
    if (g_tray_pipe[0] >= 0) close(g_tray_pipe[0]);
    if (g_tray_pipe[1] >= 0) close(g_tray_pipe[1]);
    g_tray_pipe[0] = g_tray_pipe[1] = -1;
#endif
}

// Blocks with 0% CPU until fd1 or fd2 is readable (or timeout_ms elapses). Returns bitmask (1|2).
int32_t anyshot_os_wait_fds(int32_t fd1, int32_t fd2, int32_t timeout_ms) {
    struct pollfd pfds[2];
    nfds_t n = 0;
    int map[2] = { 0, 0 };
    if (fd1 >= 0) { pfds[n].fd = fd1; pfds[n].events = POLLIN; pfds[n].revents = 0; map[n] = 1; n++; }
    if (fd2 >= 0) { pfds[n].fd = fd2; pfds[n].events = POLLIN; pfds[n].revents = 0; map[n] = 2; n++; }
    if (n == 0) {
        poll(NULL, 0, timeout_ms > 0 ? timeout_ms : 50);
        return 0;
    }
    int r = poll(pfds, n, timeout_ms);
    if (r <= 0) return 0;
    int mask = 0;
    for (nfds_t i = 0; i < n; i++) {
        if (pfds[i].revents & POLLIN) mask |= map[i];
    }
    return mask;
}

// Windows only; see anyshot_os_desktop_layout.
int32_t anyshot_os_focused_monitor(int32_t *x, int32_t *y, uint32_t *w, uint32_t *h, uint32_t *dpi_x100) {
    (void)x; (void)y; (void)w; (void)h; (void)dpi_x100;
    return 0;
}

// Writes or removes the XDG autostart entry, the same file the Electron version used.
int32_t anyshot_os_set_autostart(int32_t enabled) {
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME"), *image = anyshot_own_appimage();
    char dir[3072], file[3200], exe[4096];
    if (config && config[0] == '/') snprintf(dir, sizeof(dir), "%s/autostart", config);
    else if (home && home[0]) snprintf(dir, sizeof(dir), "%s/.config/autostart", home);
    else return 0;
    snprintf(file, sizeof(file), "%s/anyshot.desktop", dir);
    if (!enabled) return unlink(file) == 0 || errno == ENOENT;
    if (image) {
        snprintf(exe, sizeof(exe), "%s", image);
    } else {
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n <= 0) return 0;
        exe[n] = '\0';
    }
    char quoted[8300];
    size_t n = 0;
    for (const char *p = exe; *p; p++) {
        if (strchr("\"`$\\", *p)) quoted[n++] = '\\';
        if (*p == '%') quoted[n++] = '%';
        quoted[n++] = *p;
    }
    quoted[n] = '\0';
    char *slash = strrchr(dir, '/');
    *slash = '\0';
    mkdir(dir, 0700);
    *slash = '/';
    mkdir(dir, 0755);
    FILE *f = fopen(file, "w");
    if (!f) return 0;
    fprintf(f, "[Desktop Entry]\nType=Application\nName=Anyshot\nIcon=anyshot\nExec=\"%s\" --tray\nX-GNOME-Autostart-enabled=true\nNoDisplay=true\n", quoted);
    return fclose(f) == 0;
}

// Windows only; see anyshot_os_clip_own.
int32_t anyshot_os_clip_copy_rgba(const uint8_t *rgba, uint32_t w, uint32_t h) {
    (void)rgba; (void)w; (void)h;
    return 0;
}

int32_t anyshot_os_clip_copy_text(const char *utf8) {
    (void)utf8;
    return 0;
}
