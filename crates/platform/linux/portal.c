// xdg-desktop-portal: screenshots and global shortcuts on GNOME, KDE Plasma and other desktops
// that keep both to themselves on Wayland.
#define _GNU_SOURCE
#include "portal.h"
#include "desktop_linux.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void *anyshot_x11_prompt_parent(uint32_t *xid);
void anyshot_x11_close_parent(void *c);

const char *anyshot_wayland_display(void) {
    const char *kept = getenv("ANYSHOT_WAYLAND_DISPLAY"), *now = getenv("WAYLAND_DISPLAY");
    if (kept && kept[0]) return kept;
    if (now && now[0]) return now;
    const char *type = getenv("XDG_SESSION_TYPE");
    return type && strcmp(type, "wayland") == 0 ? "wayland-0" : "";
}

static int desktop_has(const char *name) {
    const char *d = getenv("XDG_CURRENT_DESKTOP");
    return d && strcasestr(d, name) != NULL;
}

static int gnome(void) { return desktop_has("gnome"); }

static int gnome_or_plasma(void) {
    const char *niri = getenv("NIRI_SOCKET");
    return !(niri && niri[0]) && (gnome() || desktop_has("kde") || desktop_has("plasma"));
}

int anyshot_uses_portal(void) { return anyshot_wayland_display()[0] && gnome_or_plasma(); }

// Wayland windows can't choose where they appear, which the preview, pins and the recording
// controls need. GNOME has no layer shell either, so the app runs through XWayland there.
void anyshot_os_prepare_display(void) {
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 16);
    if (n > 0) {
        self[n] = '\0';
        char *slash = strrchr(self, '/');
        *slash = '\0';
        setenv("ANYSHOT_HOME", self, 1);
        strcpy(slash, "/ffmpeg");
        if (access(self, X_OK) == 0) setenv("ANYSHOT_FFMPEG", self, 0);
    }
    const char *wl = getenv("WAYLAND_DISPLAY"), *x = getenv("DISPLAY");
    if (!wl || !wl[0] || !x || !x[0] || !gnome_or_plasma()) return;
    setenv("ANYSHOT_WAYLAND_DISPLAY", wl, 1);
    unsetenv("WAYLAND_DISPLAY");
}

static pid_t detach(void) {
    // A second fork leaves the program to init, so nobody has to collect it.
    pid_t pid = fork();
    if (pid > 0) { waitpid(pid, NULL, 0); return pid; }
    if (pid < 0) return pid;
    if (fork() != 0) _exit(0);
    setsid();
    const char *wl = getenv("ANYSHOT_WAYLAND_DISPLAY"), *home = getenv("ANYSHOT_HOME"), *ff = getenv("ANYSHOT_FFMPEG");
    if (wl && wl[0]) setenv("WAYLAND_DISPLAY", wl, 1);
    if (home && ff && strncmp(ff, home, strlen(home)) == 0) unsetenv("ANYSHOT_FFMPEG");
    int null = open("/dev/null", O_RDWR);
    if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); }
    syscall(SYS_close_range, 3u, ~0u, 0u);
    return 0;
}

// The AppImage this process runs from. Another AppImage that started us leaves the same variables.
const char *anyshot_own_appimage(void) {
    const char *image = getenv("APPIMAGE"), *mount = getenv("APPDIR");
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0 || !image || !image[0] || !mount || !mount[0]) return NULL;
    self[n] = '\0';
    size_t m = strlen(mount);
    return strncmp(self, mount, m) == 0 && (self[m] == '/' || mount[m - 1] == '/') ? image : NULL;
}

// How this copy was installed: 0 by hand, 2 AppImage, 3 the .deb. The Windows file has 1.
int32_t anyshot_os_install_kind(void) {
    if (anyshot_own_appimage()) return 2;
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) return 0;
    self[n] = '\0';
    return strncmp(self, "/opt/anyshot/", 13) == 0 && access("/var/lib/dpkg/info/anyshot.list", F_OK) == 0 ? 3 : 0;
}

int32_t anyshot_os_start_self(const char *arg) {
    pid_t pid = detach();
    if (pid == 0) {
        execl("/proc/self/exe", "anyshot", arg, (char *)NULL);
        _exit(127);
    }
    return pid > 0;
}

// Starts the installed update in the tray as soon as this process has ended.
int32_t anyshot_os_finish_update(const char *file) {
    (void)file;
    const char *image = anyshot_own_appimage();
    char script[128];
    snprintf(script, sizeof(script), "while kill -0 %d 2>/dev/null; do sleep 0.1; done; exec \"$1\" --tray", (int)getpid());
    pid_t pid = detach();
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", script, "sh", image ? image : "/opt/anyshot/anyshot", (char *)NULL);
        _exit(127);
    }
    return pid > 0;
}

// Opens a file or address with the desktop's app for it, or shows the file in its folder.
int32_t anyshot_os_open_path(const char *path, int32_t reveal) {
    if (reveal) {
        DBusConnection *c = dbus_bus_get(DBUS_BUS_SESSION, NULL);
        DBusMessage *m = c ? dbus_message_new_method_call("org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems") : NULL;
        if (m) {
            char *uri = malloc(strlen(path) * 3 + 8), *o = uri;
            o += sprintf(o, "file://");
            for (const char *p = path; *p; p++) o += isalnum((unsigned char)*p) || strchr("/-_.~", *p) ? sprintf(o, "%c", *p) : sprintf(o, "%%%02X", (unsigned char)*p);
            const char **list = (const char **)&uri, *startup = "";
            dbus_message_append_args(m, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &list, 1, DBUS_TYPE_STRING, &startup, DBUS_TYPE_INVALID);
            DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, 5000, NULL);
            dbus_message_unref(m);
            free(uri);
            if (r) { dbus_message_unref(r); return 1; }
        }
    }
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (reveal && slash && slash != dir) *slash = '\0';
    pid_t pid = detach();
    if (pid == 0) {
        execlp("xdg-open", "xdg-open", dir, (char *)NULL);
        _exit(127);
    }
    return pid > 0;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int is_missing(const DBusError *e) {
    return dbus_error_has_name(e, DBUS_ERROR_SERVICE_UNKNOWN) || dbus_error_has_name(e, DBUS_ERROR_UNKNOWN_INTERFACE)
        || dbus_error_has_name(e, DBUS_ERROR_UNKNOWN_METHOD) || dbus_error_has_name(e, DBUS_ERROR_NAME_HAS_NO_OWNER);
}

static int in_app_unit(void) {
    FILE *f = fopen("/proc/self/cgroup", "r");
    if (!f) return 1;
    char line[1024];
    regex_t re;
    int hit = 0;
    if (regcomp(&re, "/app-[^/]+\\.(scope|service|slice)(/|$)", REG_EXTENDED | REG_NOSUB) == 0) {
        while (!hit && fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\n")] = '\0';
            hit = regexec(&re, line, 0, NULL, 0) == 0;
        }
        regfree(&re);
    }
    fclose(f);
    return hit;
}

int portal_open(Portal *p) {
    memset(p, 0, sizeof(*p));
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, (void (*)(void))dbus_threads_init_default);
    DBusError err;
    dbus_error_init(&err);
    p->conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    dbus_error_free(&err);
    if (!p->conn) return 0;
    dbus_connection_set_exit_on_disconnect(p->conn, FALSE);
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, "org.freedesktop.host.portal.Registry", "Register");
    const char *id = "anyshot";
    DBusMessageIter it, d;
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &id);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &d);
    dbus_message_iter_close_container(&it, &d);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(p->conn, m, 5000, &err);
    dbus_message_unref(m);
    // Portals without the registry infer the app from its systemd unit. An AppImage without a menu
    // entry is refused and stays anonymous.
    p->named = r ? 1 : is_missing(&err) ? in_app_unit() : 0;
    if (r) dbus_message_unref(r);
    dbus_error_free(&err);
    return 1;
}

void portal_close(Portal *p) {
    if (!p->conn) return;
    dbus_connection_flush(p->conn);
    dbus_connection_close(p->conn);
    dbus_connection_unref(p->conn);
    p->conn = NULL;
}

void portal_close_object(Portal *p, const char *path, const char *iface) {
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, path, iface, "Close");
    if (!m) return;
    dbus_message_set_no_reply(m, TRUE);
    dbus_connection_send(p->conn, m, NULL);
    dbus_message_unref(m);
}

void portal_dict(DBusMessageIter *d, const char *key, const char *sig, const void *value) {
    DBusMessageIter e, v;
    dbus_message_iter_open_container(d, DBUS_TYPE_DICT_ENTRY, NULL, &e);
    dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, sig, &v);
    dbus_message_iter_append_basic(&v, sig[0], value);
    dbus_message_iter_close_container(&e, &v);
    dbus_message_iter_close_container(d, &e);
}

void portal_options(DBusMessageIter *args, DBusMessageIter *d) {
    static _Atomic unsigned serial;
    char token[64];
    snprintf(token, sizeof(token), "anyshot_%d_%u_%lld", (int)getpid(), ++serial, (long long)now_ms());
    const char *t = token;
    dbus_message_iter_open_container(args, DBUS_TYPE_ARRAY, "{sv}", d);
    portal_dict(d, "handle_token", "s", &t);
}

DBusMessage *portal_request(Portal *p, DBusMessage *call, int timeout_ms, int stop_fd, int *status) {
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(p->conn, call, 25000, &err);
    dbus_message_unref(call);
    if (!r) {
        *status = is_missing(&err) ? PORTAL_MISSING : PORTAL_FAILED;
        dbus_error_free(&err);
        return NULL;
    }
    const char *path = NULL;
    char handle[256] = "", owner[128] = "";
    if (dbus_message_get_args(r, NULL, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID)) snprintf(handle, sizeof(handle), "%s", path);
    if (dbus_message_get_sender(r)) snprintf(owner, sizeof(owner), "%s", dbus_message_get_sender(r));
    dbus_message_unref(r);
    *status = PORTAL_FAILED;
    if (strncmp(handle, PORTAL_PATH "/request/", strlen(PORTAL_PATH "/request/")) != 0) return NULL;
    int64_t end = now_ms() + timeout_ms;
    for (;;) {
        DBusMessage *m;
        while ((m = dbus_connection_pop_message(p->conn))) {
            if (dbus_message_is_signal(m, "org.freedesktop.portal.Request", "Response") && dbus_message_has_path(m, handle)
                && dbus_message_has_sender(m, owner)) {
                DBusMessageIter it;
                uint32_t code = 2;
                if (dbus_message_iter_init(m, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&it, &code);
                if (code == 0) { *status = PORTAL_OK; return m; }
                *status = code == 1 ? PORTAL_CANCELLED : PORTAL_FAILED;
                dbus_message_unref(m);
                return NULL;
            }
            dbus_message_unref(m);
        }
        int64_t left = end - now_ms();
        int fd = -1;
        dbus_connection_get_unix_fd(p->conn, &fd);
        struct pollfd fds[2] = { { .fd = fd, .events = POLLIN }, { .fd = stop_fd, .events = POLLIN } };
        if (left > 0) poll(fds, 2, (int)left);
        if (left <= 0 || (fds[1].revents & POLLIN)) {
            *status = left <= 0 ? PORTAL_TIMEOUT : PORTAL_CANCELLED;
            portal_close_object(p, handle, "org.freedesktop.portal.Request");
            return NULL;
        }
        if (!dbus_connection_read_write(p->conn, 0)) return NULL;
    }
}

int portal_result(DBusMessage *m, const char *key, DBusMessageIter *value) {
    DBusMessageIter it, d;
    if (!m || !dbus_message_iter_init(m, &it) || !dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) return 0;
    dbus_message_iter_recurse(&it, &d);
    return portal_find(&d, key, value);
}

int portal_find(DBusMessageIter *d, const char *key, DBusMessageIter *value) {
    for (; dbus_message_iter_get_arg_type(d) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(d)) {
        DBusMessageIter e;
        const char *k = NULL;
        dbus_message_iter_recurse(d, &e);
        if (dbus_message_iter_get_arg_type(&e) != DBUS_TYPE_STRING) continue;
        dbus_message_iter_get_basic(&e, &k);
        if (strcmp(k, key) != 0 || !dbus_message_iter_next(&e) || dbus_message_iter_get_arg_type(&e) != DBUS_TYPE_VARIANT) continue;
        dbus_message_iter_recurse(&e, value);
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Screenshots
// ---------------------------------------------------------------------------------------------

static int g_shot_status = PORTAL_OK;

// GNOME's stored answer for this app: 'y', 'n', or 0 when it will ask.
static char screenshot_permission(Portal *p) {
    static const char store[] = "org.freedesktop.impl.portal.PermissionStore";
    DBusMessage *m = dbus_message_new_method_call(store, "/org/freedesktop/impl/portal/PermissionStore", store, "Lookup");
    const char *table = "screenshot", *me = p->named ? "anyshot" : "";
    dbus_message_append_args(m, DBUS_TYPE_STRING, &table, DBUS_TYPE_STRING, &table, DBUS_TYPE_INVALID);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(p->conn, m, 5000, NULL);
    dbus_message_unref(m);
    if (!r) return 0;
    char answer = 0;
    DBusMessageIter it, d;
    if (dbus_message_iter_init(r, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        for (dbus_message_iter_recurse(&it, &d); dbus_message_iter_get_arg_type(&d) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(&d)) {
            DBusMessageIter e, a;
            const char *id = "", *value = "";
            dbus_message_iter_recurse(&d, &e);
            dbus_message_iter_get_basic(&e, &id);
            if (strcmp(id, me) != 0 || !dbus_message_iter_next(&e)) continue;
            dbus_message_iter_recurse(&e, &a);
            if (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&a, &value);
            if (strcmp(value, "yes") == 0) answer = 'y';
            if (strcmp(value, "no") == 0) answer = 'n';
        }
    }
    dbus_message_unref(r);
    return answer;
}

int portal_decode_uri(const char *uri, char *out, size_t cap) {
    if (strncmp(uri, "file:///", 8) != 0) return 0;
    size_t n = 0;
    for (const char *p = uri + 7; *p; p++) {
        if (n + 1 >= cap) return 0;
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            out[n] = (char)strtol(hex, NULL, 16);
            if (!out[n++]) return 0;
            p += 2;
        } else {
            out[n++] = *p;
        }
    }
    out[n] = '\0';
    return 1;
}

static int take_screenshot(Portal *p, const char *parent, char *path, size_t cap) {
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, "org.freedesktop.portal.Screenshot", "Screenshot");
    DBusMessageIter it, d, v;
    dbus_bool_t interactive = FALSE;
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
    portal_options(&it, &d);
    portal_dict(&d, "interactive", "b", &interactive);
    dbus_message_iter_close_container(&it, &d);
    int status;
    DBusMessage *r = portal_request(p, m, 60000, -1, &status);
    if (!r) return status;
    const char *uri = NULL;
    if (portal_result(r, "uri", &v) && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&v, &uri);
    status = uri && portal_decode_uri(uri, path, cap) ? PORTAL_OK : PORTAL_FAILED;
    dbus_message_unref(r);
    return status;
}

// Reads the desktop's picture and removes the file, which GNOME leaves in Pictures. Only a file the
// portal made for this very request is removed: never an older one, a link, or a replacement.
static uint8_t *read_and_remove(const char *path, const struct timespec *started, uint64_t *len) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct statx st, now;
    uint8_t *data = NULL;
    size_t got = 0;
    if (statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_BTIME, &st) == 0 && S_ISREG(st.stx_mode) && st.stx_size > 8 && st.stx_size <= 512u << 20
        && (data = malloc(st.stx_size))) {
        ssize_t n;
        while (got < st.stx_size && (n = read(fd, data + got, st.stx_size - got)) > 0) got += (size_t)n;
    }
    close(fd);
    if (!data) return NULL;
    if (got != st.stx_size || memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0) { free(data); return NULL; }
    const struct statx_timestamp *born = st.stx_mask & STATX_BTIME ? &st.stx_btime : &st.stx_ctime;
    int fresh = born->tv_sec > started->tv_sec || (born->tv_sec == started->tv_sec && born->tv_nsec >= started->tv_nsec);
    if (fresh && st.stx_uid == getuid() && st.stx_nlink == 1
        && statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, &now) == 0
        && now.stx_ino == st.stx_ino && now.stx_dev_major == st.stx_dev_major && now.stx_dev_minor == st.stx_dev_minor
        && now.stx_ctime.tv_sec == st.stx_ctime.tv_sec && now.stx_ctime.tv_nsec == st.stx_ctime.tv_nsec) {
        unlink(path);
    }
    *len = got;
    return data;
}

// Takes a picture of the whole desktop. Returns the size of the PNG held for anyshot_os_take_bytes,
// or 0 (see anyshot_os_portal_status).
uint64_t anyshot_os_portal_shot(void) {
    Portal p;
    char path[4096];
    uint64_t len = 0;
    uint8_t *png = NULL;
    struct timespec started;
    if (!portal_open(&p)) { g_shot_status = PORTAL_MISSING; return 0; }
    char known = gnome() ? screenshot_permission(&p) : 'y';
    void *parent = NULL;
    char window[32] = "";
    uint32_t xid = 0;
    if (!known && p.named && (parent = anyshot_x11_prompt_parent(&xid))) snprintf(window, sizeof(window), "x11:%x", xid);
    clock_gettime(CLOCK_REALTIME_COARSE, &started);
    int status = take_screenshot(&p, window, path, sizeof(path));
    if (status == PORTAL_OK && !(png = read_and_remove(path, &started, &len))) status = PORTAL_FAILED;
    anyshot_x11_close_parent(parent);
    if (status == PORTAL_OK && !known && screenshot_permission(&p) == 'y') {
        // The first picture can show the permission dialog fading out.
        nanosleep(&(struct timespec){ .tv_nsec = 350000000L }, NULL);
        clock_gettime(CLOCK_REALTIME_COARSE, &started);
        uint64_t len2 = 0;
        uint8_t *again = take_screenshot(&p, "", path, sizeof(path)) == PORTAL_OK ? read_and_remove(path, &started, &len2) : NULL;
        if (again) { free(png); png = again; len = len2; }
    }
    portal_close(&p);
    g_shot_status = status;
    return status == PORTAL_OK ? anyshot_hold_bytes(png, len) : 0;
}

int32_t anyshot_os_portal_status(void) { return g_shot_status; }

// ---------------------------------------------------------------------------------------------
// Global shortcuts
// ---------------------------------------------------------------------------------------------

#define SHORTCUTS "org.freedesktop.portal.GlobalShortcuts"

// The names and ids of the Electron version, so shortcuts people approved there keep working.
static const char *const kActions[HK_COUNT + 1] = {
    NULL, "captureArea", "captureScreen", "captureOcr", "quickCapture", "captureLastArea",
    "scrollCapture", "recordArea", "recordGif", "history", "pinClipboard",
};
static const char *const kLabels[HK_COUNT + 1] = {
    NULL, "Capture area", "Capture screen", "Capture text (OCR)", "Quick capture", "Capture last area",
    "Scroll capture", "Record area (again to stop)", "Record GIF", "History", "Pin from clipboard",
};
static const char *const kXdgKeys[][2] = {
    {"Ctrl", "CTRL"}, {"Control", "CTRL"}, {"Alt", "ALT"}, {"Shift", "SHIFT"}, {"Super", "LOGO"}, {"Win", "LOGO"}, {"Meta", "LOGO"},
    {"Space", "space"}, {"Backspace", "BackSpace"}, {"Enter", "Return"}, {"PageUp", "Page_Up"}, {"PageDown", "Page_Down"},
    {"PrintScreen", "Print"}, {"Plus", "plus"}, {"Minus", "minus"}, {"-", "minus"}, {"=", "equal"}, {",", "comma"}, {".", "period"},
    {"/", "slash"}, {";", "semicolon"}, {"'", "apostrophe"}, {"[", "bracketleft"}, {"]", "bracketright"}, {"\\", "backslash"}, {"`", "grave"},
};

typedef struct { char id[96]; char trigger[64]; int action; int active; } Shortcut;
typedef struct { Shortcut list[HK_COUNT]; int count; int stop[2]; pthread_t thread; } ShortcutRun;

static pthread_mutex_t g_run_lock = PTHREAD_MUTEX_INITIALIZER;
static ShortcutRun *g_run;

static void xdg_trigger(const char *chord, size_t len, char *out, size_t cap) {
    size_t n = 0;
    out[0] = '\0';
    for (size_t at = 0; at < len; ) {
        size_t end = at + 1;
        while (end < len && chord[end] != '+') end++;
        char part[24], low[2] = "";
        snprintf(part, sizeof(part), "%.*s", (int)(end - at), chord + at);
        const char *name = part;
        for (size_t i = 0; i < sizeof(kXdgKeys) / sizeof(kXdgKeys[0]); i++) if (strcasecmp(part, kXdgKeys[i][0]) == 0) { name = kXdgKeys[i][1]; break; }
        if (name == part && !part[1]) { low[0] = (char)tolower((unsigned char)part[0]); name = low; }
        int w = snprintf(out + n, cap - n, "%s%s", n ? "+" : "", name);
        if (w < 0 || (size_t)w >= cap - n) return;
        n += (size_t)w;
        at = end + 1;
    }
}

// Reads an a(sa{sv}) list. Returns whether it holds exactly our shortcuts.
static int read_shortcuts(ShortcutRun *run, DBusMessageIter *list) {
    int known = 0, total = 0;
    for (int i = 0; i < run->count; i++) run->list[i].active = 0;
    if (dbus_message_iter_get_arg_type(list) != DBUS_TYPE_ARRAY) return 0;
    DBusMessageIter a;
    for (dbus_message_iter_recurse(list, &a); dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRUCT; dbus_message_iter_next(&a), total++) {
        DBusMessageIter s, d, v;
        const char *id = "", *trigger = "";
        dbus_message_iter_recurse(&a, &s);
        dbus_message_iter_get_basic(&s, &id);
        // Plasma returns an empty trigger, and GNOME none, for a shortcut the user turned off.
        if (dbus_message_iter_next(&s) && dbus_message_iter_get_arg_type(&s) == DBUS_TYPE_ARRAY) {
            dbus_message_iter_recurse(&s, &d);
            if (portal_find(&d, "trigger_description", &v) && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&v, &trigger);
        }
        for (int i = 0; i < run->count; i++) {
            if (strcmp(run->list[i].id, id) == 0) { known++; run->list[i].active = trigger[0] != '\0'; }
        }
    }
    return known == run->count && total == run->count;
}

static void bind_shortcuts(Portal *p, ShortcutRun *run, const char *session) {
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, SHORTCUTS, "BindShortcuts");
    DBusMessageIter it, a, d, v;
    const char *none = "";
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &session);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "(sa{sv})", &a);
    for (int i = 0; i < run->count; i++) {
        DBusMessageIter s;
        const char *id = run->list[i].id, *trigger = run->list[i].trigger;
        dbus_message_iter_open_container(&a, DBUS_TYPE_STRUCT, NULL, &s);
        dbus_message_iter_append_basic(&s, DBUS_TYPE_STRING, &id);
        dbus_message_iter_open_container(&s, DBUS_TYPE_ARRAY, "{sv}", &d);
        portal_dict(&d, "description", "s", &kLabels[run->list[i].action]);
        portal_dict(&d, "preferred_trigger", "s", &trigger);
        dbus_message_iter_close_container(&s, &d);
        dbus_message_iter_close_container(&a, &s);
    }
    dbus_message_iter_close_container(&it, &a);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &none);
    portal_options(&it, &d);
    dbus_message_iter_close_container(&it, &d);
    int status;
    DBusMessage *r = portal_request(p, m, 600000, run->stop[0], &status);
    if (r && portal_result(r, "shortcuts", &v)) read_shortcuts(run, &v);
    if (r) dbus_message_unref(r);
}

static void *shortcuts_main(void *arg) {
    ShortcutRun *run = arg;
    Portal p;
    DBusMessageIter it, d, v;
    char session[256] = "";
    int status;
    if (!portal_open(&p)) return NULL;
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, SHORTCUTS, "CreateSession");
    const char *token = "anyshot_global_shortcuts";
    dbus_message_iter_init_append(m, &it);
    portal_options(&it, &d);
    portal_dict(&d, "session_handle_token", "s", &token);
    dbus_message_iter_close_container(&it, &d);
    DBusMessage *r = portal_request(&p, m, 30000, run->stop[0], &status);
    if (r && portal_result(r, "session_handle", &v)) {
        const char *h = "";
        int t = dbus_message_iter_get_arg_type(&v);
        if (t == DBUS_TYPE_STRING || t == DBUS_TYPE_OBJECT_PATH) dbus_message_iter_get_basic(&v, &h);
        snprintf(session, sizeof(session), "%s", h);
    }
    if (r) dbus_message_unref(r);
    if (session[0] == '/') {
        const char *s = session;
        m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, SHORTCUTS, "ListShortcuts");
        dbus_message_iter_init_append(m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &s);
        portal_options(&it, &d);
        dbus_message_iter_close_container(&it, &d);
        r = portal_request(&p, m, 30000, run->stop[0], &status);
        int same = r && portal_result(r, "shortcuts", &v) && read_shortcuts(run, &v);
        if (r) dbus_message_unref(r);
        if (!same && status != PORTAL_CANCELLED) bind_shortcuts(&p, run, session);
        for (int open = 1; open; ) {
            while (open && (m = dbus_connection_pop_message(p.conn))) {
                const char *from = NULL, *id = NULL;
                if (dbus_message_is_signal(m, "org.freedesktop.portal.Session", "Closed") && dbus_message_has_path(m, session)) {
                    open = 0;
                } else if (dbus_message_is_signal(m, SHORTCUTS, "Activated")
                           && dbus_message_get_args(m, NULL, DBUS_TYPE_OBJECT_PATH, &from, DBUS_TYPE_STRING, &id, DBUS_TYPE_INVALID)
                           && strcmp(from, session) == 0) {
                    for (int i = 0; i < run->count; i++) if (strcmp(run->list[i].id, id) == 0) anyshot_emit_cmd(anyshot_hotkey_cmds[run->list[i].action]);
                }
                dbus_message_unref(m);
            }
            int fd = -1;
            dbus_connection_get_unix_fd(p.conn, &fd);
            struct pollfd fds[2] = { { .fd = fd, .events = POLLIN }, { .fd = run->stop[0], .events = POLLIN } };
            if (open) poll(fds, 2, -1);
            if ((fds[1].revents & POLLIN) || !dbus_connection_read_write(p.conn, 0)) open = 0;
        }
        portal_close_object(&p, session, "org.freedesktop.portal.Session");
    }
    portal_close(&p);
    return NULL;
}

static int shortcuts_available(void) {
    static int known = -1;
    if (known >= 0) return known;
    Portal p;
    if (!portal_open(&p)) return known = 0;
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, "org.freedesktop.DBus.Properties", "Get");
    const char *iface = SHORTCUTS, *prop = "version";
    dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(p.conn, m, 10000, NULL);
    dbus_message_unref(m);
    known = r != NULL;
    if (r) dbus_message_unref(r);
    portal_close(&p);
    return known;
}

static void stop_run_locked(void) {
    if (!g_run) return;
    ssize_t ignored = write(g_run->stop[1], "x", 1);
    (void)ignored;
    pthread_join(g_run->thread, NULL);
    close(g_run->stop[0]);
    close(g_run->stop[1]);
    free(g_run);
    g_run = NULL;
}

uint32_t anyshot_portal_set_hotkeys(const char *table, int *managed) {
    *managed = shortcuts_available();
    if (!*managed) return 0;
    pthread_mutex_lock(&g_run_lock);
    stop_run_locked();
    ShortcutRun *run = strcmp(table, "record") == 0 ? NULL : calloc(1, sizeof(*run));
    if (run) {
        for (const char *line = table; *line; ) {
            int id = 0, skip = 0;
            unsigned mods, vk;
            size_t len = strcspn(line, "\n");
            if (run->count < HK_COUNT && sscanf(line, "%d %u %u %n", &id, &mods, &vk, &skip) == 3 && id >= 1 && id <= HK_COUNT) {
                Shortcut *s = &run->list[run->count++];
                xdg_trigger(line + skip, len - (size_t)skip, s->trigger, sizeof(s->trigger));
                snprintf(s->id, sizeof(s->id), "%s-%s", kActions[id], s->trigger);
                s->action = id;
            }
            if (!line[len]) break;
            line += len + 1;
        }
        if (run->count && pipe2(run->stop, O_CLOEXEC) == 0) {
            if (pthread_create(&run->thread, NULL, shortcuts_main, run) == 0) g_run = run;
            else { close(run->stop[0]); close(run->stop[1]); }
        }
        if (g_run != run) free(run);
    }
    pthread_mutex_unlock(&g_run_lock);
    return 0;
}

// Whether the desktop asks apps for a light look: 1 yes, 0 no or unknown.
int32_t anyshot_os_prefers_light(void) {
    static time_t retry_after;
    static int32_t last;
    time_t now = time(NULL);
    if (now < retry_after) return last;
    DBusConnection *c = dbus_bus_get(DBUS_BUS_SESSION, NULL);
    DBusMessage *m = c ? dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, "org.freedesktop.portal.Settings", "Read") : NULL;
    DBusMessage *r = NULL;
    if (m) {
        const char *space = "org.freedesktop.appearance", *key = "color-scheme";
        dbus_message_append_args(m, DBUS_TYPE_STRING, &space, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID);
        r = dbus_connection_send_with_reply_and_block(c, m, 1000, NULL);
        dbus_message_unref(m);
    }
    if (c) dbus_connection_unref(c);
    DBusMessageIter it, in;
    if (!r || !dbus_message_iter_init(r, &it)) {
        // Without a portal every try would hold the app up for a moment.
        retry_after = now + 60;
        if (r) dbus_message_unref(r);
        return last;
    }
    while (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&it, &in);
        it = in;
    }
    dbus_uint32_t scheme = 1; // 0 no preference, 1 dark, 2 light
    if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&it, &scheme);
    dbus_message_unref(r);
    last = scheme != 1;
    return last;
}
