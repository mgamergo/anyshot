// Live pictures of one monitor through the ScreenCast portal and PipeWire, for recordings, GIFs
// and scroll capture on GNOME and Plasma. PipeWire is loaded on first use: X11 and wlroots
// sessions don't need it.
#define _GNU_SOURCE
#include "desktop_linux.h"
#include "portal.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pipewire/pipewire.h>
#include <pthread.h>
#include <signal.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PW_FUNCS(F) F(pw_init) F(pw_thread_loop_new) F(pw_thread_loop_start) F(pw_thread_loop_stop) F(pw_thread_loop_lock) \
    F(pw_thread_loop_unlock) F(pw_thread_loop_destroy) F(pw_thread_loop_get_loop) F(pw_context_new) F(pw_context_connect_fd) \
    F(pw_context_destroy) F(pw_core_disconnect) F(pw_properties_new) F(pw_stream_new) F(pw_stream_add_listener) F(pw_stream_connect) \
    F(pw_stream_update_params) F(pw_stream_dequeue_buffer) F(pw_stream_queue_buffer) F(pw_stream_destroy)
#define F(n) static typeof(&n) p_##n;
PW_FUNCS(F)
#undef F

enum { CAST_WRONG_SCREEN = 5, CAST_NO_PIPEWIRE = 6, CAST_NO_PICTURE = 7, CAST_NO_ENCODER = 8 };

static struct {
    int open;
    char session[256];
    Portal portal;
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook hook;
    struct spa_video_info_raw format;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    uint8_t *frame; // BGRA, tightly packed
    uint32_t w, h;
    uint64_t seen;
} g = { .lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER };

static int load_pipewire(void) {
    static int state;
    if (state) return state > 0;
    state = -1;
    void *lib = dlopen("libpipewire-0.3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return 0;
#define F(n) if (!(*(void **)&p_##n = dlsym(lib, #n))) return 0;
    PW_FUNCS(F)
#undef F
    p_pw_init(NULL, NULL);
    state = 1;
    return 1;
}

static void on_param(void *data, uint32_t id, const struct spa_pod *param) {
    (void)data;
    if (!param || id != SPA_PARAM_Format || spa_format_video_raw_parse(param, &g.format) < 0) return;
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[1] = { spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd))) };
    p_pw_stream_update_params(g.stream, params, 1);
}

static void on_process(void *data) {
    (void)data;
    struct pw_buffer *b = NULL, *next;
    while ((next = p_pw_stream_dequeue_buffer(g.stream))) {
        if (b) p_pw_stream_queue_buffer(g.stream, b);
        b = next;
    }
    if (!b) return;
    struct spa_data *d = &b->buffer->datas[0];
    uint32_t w = g.format.size.width, h = g.format.size.height;
    int64_t stride = d->chunk->stride > 0 ? d->chunk->stride : (int64_t)w * 4;
    uint64_t offset = d->chunk->offset;
    if (d->data && d->chunk->size && !(d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) && w && h && stride >= (int64_t)w * 4
        && offset + (uint64_t)stride * (h - 1) + (uint64_t)w * 4 <= d->maxsize) {
        int swap = g.format.format == SPA_VIDEO_FORMAT_RGBx || g.format.format == SPA_VIDEO_FORMAT_RGBA;
        pthread_mutex_lock(&g.lock);
        if (g.w != w || g.h != h || !g.frame) {
            free(g.frame);
            g.frame = malloc((size_t)w * h * 4);
            g.w = w;
            g.h = h;
        }
        for (uint32_t y = 0; g.frame && y < h; y++) {
            const uint8_t *src = (const uint8_t *)d->data + offset + (uint64_t)stride * y;
            uint8_t *dst = g.frame + (size_t)w * 4 * y;
            memcpy(dst, src, (size_t)w * 4);
            for (uint32_t x = 0; swap && x < w; x++) { uint8_t t = dst[x * 4]; dst[x * 4] = dst[x * 4 + 2]; dst[x * 4 + 2] = t; }
        }
        g.seen++;
        pthread_cond_broadcast(&g.ready);
        pthread_mutex_unlock(&g.lock);
    }
    p_pw_stream_queue_buffer(g.stream, b);
}

static const struct pw_stream_events kEvents = { PW_VERSION_STREAM_EVENTS, .param_changed = on_param, .process = on_process };

// The desktop hands back a token that skips its "share your screen" question next time.
static void token_path(char *out, size_t cap) {
    const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    char dir[3072];
    if (state && state[0] == '/') snprintf(dir, sizeof(dir), "%s", state);
    else snprintf(dir, sizeof(dir), "%s/.local/state", home ? home : "/tmp");
    mkdir(dir, 0700);
    snprintf(out, cap, "%s/anyshot", dir);
    mkdir(out, 0700);
    snprintf(out, cap, "%s/anyshot/screen-share", dir);
}

static DBusMessage *cast_call(const char *member, const char *session, DBusMessageIter *it, DBusMessageIter *d) {
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, "org.freedesktop.portal.ScreenCast", member);
    dbus_message_iter_init_append(m, it);
    if (session) dbus_message_iter_append_basic(it, DBUS_TYPE_OBJECT_PATH, &session);
    if (strcmp(member, "Start") == 0) {
        const char *parent = "";
        dbus_message_iter_append_basic(it, DBUS_TYPE_STRING, &parent);
    }
    portal_options(it, d);
    return m;
}

static int read_pair(DBusMessageIter *props, const char *key, int32_t out[2]) {
    DBusMessageIter copy = *props, v, s;
    if (!portal_find(&copy, key, &v) || dbus_message_iter_get_arg_type(&v) != DBUS_TYPE_STRUCT) return 0;
    dbus_message_iter_recurse(&v, &s);
    if (dbus_message_iter_get_arg_type(&s) != DBUS_TYPE_INT32) return 0;
    dbus_message_iter_get_basic(&s, &out[0]);
    if (!dbus_message_iter_next(&s)) return 0;
    dbus_message_iter_get_basic(&s, &out[1]);
    return 1;
}

// Asks for a monitor. Returns the PipeWire socket, or -1 with *status set.
static int choose_monitor(int32_t x, int32_t y, uint32_t *node, int *status) {
    Portal *p = &g.portal;
    DBusMessageIter it, d, v;
    char token[256] = "", file[3200];
    const char *str;
    token_path(file, sizeof(file));
    FILE *f = fopen(file, "r");
    if (f) { if (!fgets(token, sizeof(token), f)) token[0] = '\0'; fclose(f); }
    if (!portal_open(p)) { *status = PORTAL_MISSING; return -1; }

    DBusMessage *m = cast_call("CreateSession", NULL, &it, &d);
    str = "anyshot_cast";
    portal_dict(&d, "session_handle_token", "s", &str);
    dbus_message_iter_close_container(&it, &d);
    DBusMessage *r = portal_request(p, m, 30000, -1, status);
    if (!r) return -1;
    if (portal_result(r, "session_handle", &v)) {
        dbus_message_iter_get_basic(&v, &str);
        snprintf(g.session, sizeof(g.session), "%s", str);
    }
    dbus_message_unref(r);
    if (g.session[0] != '/') { *status = PORTAL_FAILED; return -1; }

    uint32_t monitors = 1, embedded = 2, keep = 2;
    dbus_bool_t many = FALSE;
    m = cast_call("SelectSources", g.session, &it, &d);
    portal_dict(&d, "types", "u", &monitors);
    portal_dict(&d, "multiple", "b", &many);
    portal_dict(&d, "cursor_mode", "u", &embedded);
    portal_dict(&d, "persist_mode", "u", &keep);
    str = token;
    if (token[0]) portal_dict(&d, "restore_token", "s", &str);
    dbus_message_iter_close_container(&it, &d);
    r = portal_request(p, m, 30000, -1, status);
    if (!r) return -1;
    dbus_message_unref(r);

    m = cast_call("Start", g.session, &it, &d);
    dbus_message_iter_close_container(&it, &d);
    r = portal_request(p, m, 120000, -1, status);
    if (!r) return -1;
    int found = 0, wrong = 0;
    if (portal_result(r, "streams", &v) && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_ARRAY) {
        DBusMessageIter a, s, props;
        dbus_message_iter_recurse(&v, &a);
        if (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRUCT) {
            int32_t at[2];
            dbus_message_iter_recurse(&a, &s);
            dbus_message_iter_get_basic(&s, node);
            found = 1;
            if (dbus_message_iter_next(&s) && dbus_message_iter_get_arg_type(&s) == DBUS_TYPE_ARRAY) {
                dbus_message_iter_recurse(&s, &props);
                wrong = read_pair(&props, "position", at) && (at[0] != x || at[1] != y);
            }
        }
    }
    if (found && !wrong && portal_result(r, "restore_token", &v)) {
        dbus_message_iter_get_basic(&v, &str);
        int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) { ssize_t ignored = write(fd, str, strlen(str)); (void)ignored; close(fd); }
    }
    dbus_message_unref(r);
    if (wrong) unlink(file);
    if (!found || wrong) { *status = wrong ? CAST_WRONG_SCREEN : PORTAL_FAILED; return -1; }

    m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote");
    str = g.session;
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &str);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &d);
    dbus_message_iter_close_container(&it, &d);
    r = dbus_connection_send_with_reply_and_block(p->conn, m, 10000, NULL);
    dbus_message_unref(m);
    int fd = -1;
    if (r) {
        dbus_message_get_args(r, NULL, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID);
        dbus_message_unref(r);
    }
    *status = fd >= 0 ? PORTAL_OK : PORTAL_FAILED;
    return fd;
}

void anyshot_os_cast_close(void) {
    if (g.loop) p_pw_thread_loop_stop(g.loop);
    if (g.stream) p_pw_stream_destroy(g.stream);
    if (g.core) p_pw_core_disconnect(g.core);
    if (g.context) p_pw_context_destroy(g.context);
    if (g.loop) p_pw_thread_loop_destroy(g.loop);
    g.stream = NULL; g.core = NULL; g.context = NULL; g.loop = NULL;
    if (g.portal.conn) {
        if (g.session[0]) portal_close_object(&g.portal, g.session, "org.freedesktop.portal.Session");
        portal_close(&g.portal);
    }
    g.session[0] = '\0';
    pthread_mutex_lock(&g.lock);
    free(g.frame);
    g.frame = NULL;
    g.w = g.h = 0;
    g.seen = 0;
    pthread_mutex_unlock(&g.lock);
    g.open = 0;
}

// Starts live pictures of the monitor at x,y. Returns 0, or why it can't (PORTAL_* and CAST_*).
int32_t anyshot_os_cast_open(int32_t x, int32_t y) {
    if (g.open) return 0;
    if (!load_pipewire()) return CAST_NO_PIPEWIRE;
    int status = PORTAL_FAILED;
    uint32_t node = 0;
    int fd = choose_monitor(x, y, &node, &status);
    if (fd < 0) { anyshot_os_cast_close(); return status; }
    g.loop = p_pw_thread_loop_new("anyshot-cast", NULL);
    g.context = g.loop ? p_pw_context_new(p_pw_thread_loop_get_loop(g.loop), NULL, 0) : NULL;
    if (!g.context || p_pw_thread_loop_start(g.loop) < 0) { close(fd); anyshot_os_cast_close(); return PORTAL_FAILED; }
    p_pw_thread_loop_lock(g.loop);
    g.core = p_pw_context_connect_fd(g.context, fd, NULL, 0);
    int ok = 0;
    if (g.core) {
        g.stream = p_pw_stream_new(g.core, "anyshot", p_pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL));
        uint8_t buf[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        const struct spa_pod *params[1] = { spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1920, 1080), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(16384, 16384)),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(60, 1), &SPA_FRACTION(0, 1), &SPA_FRACTION(240, 1))) };
        if (g.stream) {
            p_pw_stream_add_listener(g.stream, &g.hook, &kEvents, NULL);
            ok = p_pw_stream_connect(g.stream, PW_DIRECTION_INPUT, node, PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, 1) >= 0;
        }
    }
    p_pw_thread_loop_unlock(g.loop);
    if (ok) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 5;
        pthread_mutex_lock(&g.lock);
        while (!g.seen && pthread_cond_timedwait(&g.ready, &g.lock, &until) == 0) {}
        ok = g.seen > 0;
        pthread_mutex_unlock(&g.lock);
    }
    if (!ok) { anyshot_os_cast_close(); return CAST_NO_PICTURE; }
    g.open = 1;
    return 0;
}

typedef struct { uint32_t x, y, w, h; } Crop;

// The part of the picture inside a rectangle given as fractions of the monitor. Needs g.lock.
static Crop crop_of(double fx, double fy, double fw, double fh) {
    Crop c = { 0 };
    double x0 = fx * g.w + 0.5, y0 = fy * g.h + 0.5, x1 = (fx + fw) * g.w + 0.5, y1 = (fy + fh) * g.h + 0.5;
    c.x = x0 < 0 ? 0 : (uint32_t)x0;
    c.y = y0 < 0 ? 0 : (uint32_t)y0;
    uint32_t r = x1 < 0 ? 0 : (uint32_t)x1, b = y1 < 0 ? 0 : (uint32_t)y1;
    if (r > g.w) r = g.w;
    if (b > g.h) b = g.h;
    if (r > c.x) c.w = r - c.x;
    if (b > c.y) c.h = b - c.y;
    return c;
}

// Holds the newest picture of the rectangle as RGBA. Returns its size in bytes, or 0.
uint64_t anyshot_os_cast_frame(double fx, double fy, double fw, double fh, uint32_t *w, uint32_t *h) {
    uint8_t *out = NULL;
    pthread_mutex_lock(&g.lock);
    Crop c = g.frame ? crop_of(fx, fy, fw, fh) : (Crop){ 0 };
    uint64_t len = (uint64_t)c.w * c.h * 4;
    if (len && (out = malloc(len))) {
        for (uint32_t y = 0; y < c.h; y++) {
            const uint8_t *s = g.frame + ((size_t)g.w * (c.y + y) + c.x) * 4;
            uint8_t *d = out + (size_t)c.w * y * 4;
            for (uint32_t x = 0; x < c.w; x++, s += 4, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; }
        }
    }
    pthread_mutex_unlock(&g.lock);
    *w = c.w;
    *h = c.h;
    return out ? anyshot_hold_bytes(out, len) : 0;
}

static struct { pthread_t thread; int running, fd, fps; _Atomic int stop; pid_t pid; Crop crop; } rec;

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return 0;
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

static void *record_main(void *arg) {
    (void)arg;
    size_t row = (size_t)rec.crop.w * 4, size = row * rec.crop.h;
    uint8_t *px = calloc(1, size);
    struct timespec start, t;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (uint64_t n = 0; px && !rec.stop; n++) {
        uint64_t due = n * 1000000000ULL / (uint64_t)rec.fps;
        t.tv_sec = start.tv_sec + (time_t)(due / 1000000000ULL);
        t.tv_nsec = start.tv_nsec + (long)(due % 1000000000ULL);
        if (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; t.tv_sec++; }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) {}
        pthread_mutex_lock(&g.lock);
        if (g.frame && rec.crop.x + rec.crop.w <= g.w && rec.crop.y + rec.crop.h <= g.h) {
            for (uint32_t y = 0; y < rec.crop.h; y++) memcpy(px + row * y, g.frame + ((size_t)g.w * (rec.crop.y + y) + rec.crop.x) * 4, row);
        }
        pthread_mutex_unlock(&g.lock);
        if (!write_all(rec.fd, px, size)) break;
    }
    free(px);
    return NULL;
}

// Records the rectangle of the open cast until anyshot_os_cast_record_stop. `audio`: 1 what the
// computer plays, 2 the microphone.
int32_t anyshot_os_cast_record(const char *path, double fx, double fy, double fw, double fh, uint32_t fps, uint32_t crf, uint32_t audio) {
    if (!g.open || rec.running) return PORTAL_FAILED;
    pthread_mutex_lock(&g.lock);
    rec.crop = crop_of(fx, fy, fw, fh);
    pthread_mutex_unlock(&g.lock);
    rec.crop.w &= ~1u;
    rec.crop.h &= ~1u;
    if (!rec.crop.w || !rec.crop.h) return PORTAL_FAILED;
    int in[2], failed[2];
    if (pipe2(in, O_CLOEXEC) != 0) return PORTAL_FAILED;
    if (pipe2(failed, O_CLOEXEC) != 0) { close(in[0]); close(in[1]); return PORTAL_FAILED; }
    char size[32], rate[16], quality[16];
    snprintf(size, sizeof(size), "%ux%u", rec.crop.w, rec.crop.h);
    snprintf(rate, sizeof(rate), "%u", fps);
    snprintf(quality, sizeof(quality), "%u", crf);
    // The sizes of anyshot.core.RecordingQuality.preset, which each have their own quality.
    double most = crf >= 28 ? 1280 : crf >= 25 ? 1920 : 3840, least = crf >= 28 ? 720 : crf >= 25 ? 1080 : 2160;
    double wide = rec.crop.w, high = rec.crop.h, k = 1, a = most / (wide > high ? wide : high), b = least / (wide > high ? high : wide);
    if (a < k) k = a;
    if (b < k) k = b;
    char scale[48];
    snprintf(scale, sizeof(scale), "scale=%u:%u", (unsigned)(wide * k / 2 + 0.5) * 2, (unsigned)(high * k / 2 + 0.5) * 2);
    const char *bundled = getenv("ANYSHOT_FFMPEG"), *ffmpeg = bundled && bundled[0] ? bundled : "ffmpeg";
    const char *argv[64];
    int n = 0;
#define ADD(...) do { const char *more[] = { __VA_ARGS__ }; for (size_t i = 0; i < sizeof(more) / sizeof(more[0]); i++) argv[n++] = more[i]; } while (0)
    ADD(ffmpeg, "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "bgra", "-s", size, "-r", rate, "-i", "pipe:0");
    if (audio & 1) ADD("-thread_queue_size", "1024", "-f", "pulse", "-i", "@DEFAULT_MONITOR@");
    if (audio & 2) ADD("-thread_queue_size", "1024", "-f", "pulse", "-i", "@DEFAULT_SOURCE@");
    if (audio == 3) ADD("-filter_complex", "[1:a][2:a]amix=inputs=2:normalize=0[a]", "-map", "0:v", "-map", "[a]");
    else if (audio) ADD("-map", "0:v", "-map", "1:a");
    if (audio) ADD("-c:a", "aac", "-b:a", "160k", "-shortest");
    ADD("-vf", scale, "-c:v", "libx264", "-preset", "veryfast", "-crf", quality, "-pix_fmt", "yuv420p", "-movflags", "+faststart", path);
#undef ADD
    argv[n] = NULL;
    signal(SIGPIPE, SIG_IGN);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) { dup2(null, 1); dup2(null, 2); }
        execvp(ffmpeg, (char *const *)argv);
        ssize_t ignored = write(failed[1], "x", 1);
        (void)ignored;
        _exit(127);
    }
    close(in[0]);
    close(failed[1]);
    char bad;
    int missing = pid < 0 || read(failed[0], &bad, 1) == 1;
    close(failed[0]);
    if (missing) {
        close(in[1]);
        if (pid > 0) waitpid(pid, NULL, 0);
        return CAST_NO_ENCODER;
    }
    rec.fd = in[1];
    rec.fps = (int)(fps ? fps : 30);
    rec.pid = pid;
    rec.stop = 0;
    if (pthread_create(&rec.thread, NULL, record_main, NULL) != 0) { close(in[1]); waitpid(pid, NULL, 0); return PORTAL_FAILED; }
    rec.running = 1;
    return 0;
}

// Finishes the file. Returns 0, or the encoder's exit code.
int32_t anyshot_os_cast_record_stop(void) {
    if (!rec.running) return 0;
    rec.stop = 1;
    pthread_join(rec.thread, NULL);
    close(rec.fd);
    int code = 0;
    while (waitpid(rec.pid, &code, 0) < 0 && errno == EINTR) {}
    rec.running = 0;
    return WIFEXITED(code) ? WEXITSTATUS(code) : 1;
}
