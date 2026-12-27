// Upload keys in the desktop's keyring (Secret Service), and the desktop's "Save as" dialog.
#define _GNU_SOURCE
#include "portal.h"
#include "desktop_linux.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECRETS "org.freedesktop.secrets"
#define SECRETS_PATH "/org/freedesktop/secrets"
#define SERVICE_IFACE "org.freedesktop.Secret.Service"
#define PROMPT_IFACE "org.freedesktop.Secret.Prompt"
#define DEFAULT_COLLECTION "/org/freedesktop/secrets/aliases/default"

typedef struct { DBusConnection *conn; char session[256]; } Ring;

static DBusMessage *call(Ring *r, DBusMessage *m, int timeout_ms) {
    if (!m) return NULL;
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(r->conn, m, timeout_ms, NULL);
    dbus_message_unref(m);
    return reply;
}

static void ring_close(Ring *r) {
    if (!r->conn) return;
    dbus_connection_close(r->conn);
    dbus_connection_unref(r->conn);
    r->conn = NULL;
}

static int ring_open(Ring *r) {
    memset(r, 0, sizeof(*r));
    r->conn = dbus_bus_get_private(DBUS_BUS_SESSION, NULL);
    if (!r->conn) return 0;
    dbus_connection_set_exit_on_disconnect(r->conn, FALSE);
    DBusMessage *m = dbus_message_new_method_call(SECRETS, SECRETS_PATH, SERVICE_IFACE, "OpenSession");
    DBusMessageIter it, v;
    const char *plain = "plain", *empty = "";
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &plain);
    dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "s", &v);
    dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &empty);
    dbus_message_iter_close_container(&it, &v);
    DBusMessage *reply = call(r, m, 8000);
    const char *path = NULL;
    if (reply && dbus_message_iter_init(reply, &it) && dbus_message_iter_next(&it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_OBJECT_PATH) {
        dbus_message_iter_get_basic(&it, &path);
        snprintf(r->session, sizeof(r->session), "%s", path);
    }
    if (reply) dbus_message_unref(reply);
    if (!r->session[0]) { ring_close(r); return 0; }
    return 1;
}

static void append_attributes(DBusMessageIter *to, const char *key) {
    const char *pairs[2][2] = { { "application", "anyshot" }, { "key", key } };
    DBusMessageIter d;
    dbus_message_iter_open_container(to, DBUS_TYPE_ARRAY, "{ss}", &d);
    for (int i = 0; i < 2; i++) {
        DBusMessageIter e;
        dbus_message_iter_open_container(&d, DBUS_TYPE_DICT_ENTRY, NULL, &e);
        dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &pairs[i][0]);
        dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &pairs[i][1]);
        dbus_message_iter_close_container(&d, &e);
    }
    dbus_message_iter_close_container(to, &d);
}

// Shows the keyring's own question, such as its password dialog, and waits for the answer.
static int answer_prompt(Ring *r, const char *prompt) {
    if (strcmp(prompt, "/") == 0) return 1;
    char rule[512];
    snprintf(rule, sizeof(rule), "type='signal',interface='" PROMPT_IFACE "',member='Completed',path='%s'", prompt);
    dbus_bus_add_match(r->conn, rule, NULL);
    DBusMessage *m = dbus_message_new_method_call(SECRETS, prompt, PROMPT_IFACE, "Prompt");
    const char *window = "";
    dbus_message_append_args(m, DBUS_TYPE_STRING, &window, DBUS_TYPE_INVALID);
    DBusMessage *reply = call(r, m, 10000);
    if (!reply) return 0;
    dbus_message_unref(reply);
    for (int waited = 0; waited < 120000; waited += 250) {
        if (!dbus_connection_read_write(r->conn, 250)) return 0;
        while ((m = dbus_connection_pop_message(r->conn))) {
            if (dbus_message_is_signal(m, PROMPT_IFACE, "Completed") && dbus_message_has_path(m, prompt)) {
                dbus_bool_t dismissed = TRUE;
                DBusMessageIter it;
                if (dbus_message_iter_init(m, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_BOOLEAN) dbus_message_iter_get_basic(&it, &dismissed);
                dbus_message_unref(m);
                return !dismissed;
            }
            dbus_message_unref(m);
        }
    }
    return 0;
}

static int unlock(Ring *r, const char *object) {
    DBusMessage *m = dbus_message_new_method_call(SECRETS, SECRETS_PATH, SERVICE_IFACE, "Unlock");
    const char **list = &object;
    dbus_message_append_args(m, DBUS_TYPE_ARRAY, DBUS_TYPE_OBJECT_PATH, &list, 1, DBUS_TYPE_INVALID);
    DBusMessage *reply = call(r, m, 10000);
    if (!reply) return 0;
    char prompt[256] = "/";
    DBusMessageIter it;
    if (dbus_message_iter_init(reply, &it) && dbus_message_iter_next(&it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_OBJECT_PATH) {
        const char *p = NULL;
        dbus_message_iter_get_basic(&it, &p);
        snprintf(prompt, sizeof(prompt), "%s", p);
    }
    dbus_message_unref(reply);
    return answer_prompt(r, prompt);
}

// The stored item for `key`: 1 found, 0 not there, -1 no answer from the keyring. `locked` tells whether the keyring has to be unlocked to read it.
static int find_item(Ring *r, const char *key, char *path, size_t cap, int *locked) {
    DBusMessage *m = dbus_message_new_method_call(SECRETS, SECRETS_PATH, SERVICE_IFACE, "SearchItems");
    DBusMessageIter it, a;
    dbus_message_iter_init_append(m, &it);
    append_attributes(&it, key);
    DBusMessage *reply = call(r, m, 8000);
    int found = reply ? 0 : -1;
    if (reply && dbus_message_iter_init(reply, &it)) {
        for (int list = 0; list < 2 && !found; list++) {
            if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) break;
            dbus_message_iter_recurse(&it, &a);
            if (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_OBJECT_PATH) {
                const char *p = NULL;
                dbus_message_iter_get_basic(&a, &p);
                snprintf(path, cap, "%s", p);
                *locked = list;
                found = 1;
            }
            dbus_message_iter_next(&it);
        }
    }
    if (reply) dbus_message_unref(reply);
    return found;
}

static int weak_path(char *out, size_t cap, const char *dir, const char *key) {
    if (!dir[0]) return 0;
    int n = snprintf(out, cap, "%s/upload-%s.key", dir, key);
    return n > 0 && (size_t)n < cap;
}

static int is_stored_weakly(const char *dir, const char *key) {
    char path[4096];
    return weak_path(path, sizeof(path), dir, key) && access(path, R_OK) == 0;
}

// 1 in the keyring, 2 in a file only this user can read, 0 not stored, -1 no keyring here.
int32_t anyshot_os_secret_state(const char *key, const char *weak_dir) {
    Ring r;
    char item[256];
    int locked;
    if (!ring_open(&r)) return is_stored_weakly(weak_dir, key) ? 2 : -1;
    int found = find_item(&r, key, item, sizeof(item), &locked);
    ring_close(&r);
    return found > 0 ? 1 : is_stored_weakly(weak_dir, key) ? 2 : 0;
}

static int remove_item(Ring *r, const char *key) {
    char item[256];
    int locked;
    int found = find_item(r, key, item, sizeof(item), &locked);
    if (found <= 0) return found == 0;
    if (locked && !unlock(r, item)) return 0;
    DBusMessage *reply = call(r, dbus_message_new_method_call(SECRETS, item, "org.freedesktop.Secret.Item", "Delete"), 10000);
    if (!reply) return 0;
    const char *prompt = "/";
    char kept[256];
    dbus_message_get_args(reply, NULL, DBUS_TYPE_OBJECT_PATH, &prompt, DBUS_TYPE_INVALID);
    snprintf(kept, sizeof(kept), "%s", prompt);
    dbus_message_unref(reply);
    return answer_prompt(r, kept);
}

static int create_item(Ring *r, const char *key, const char *value) {
    if (!unlock(r, DEFAULT_COLLECTION)) return 0;
    DBusMessage *m = dbus_message_new_method_call(SECRETS, DEFAULT_COLLECTION, "org.freedesktop.Secret.Collection", "CreateItem");
    DBusMessageIter it, d, e, v, s, b;
    const char *label_key = "org.freedesktop.Secret.Item.Label", *attr_key = "org.freedesktop.Secret.Item.Attributes";
    const char *label = "anyshot uploads", *session = r->session, *mime = "text/plain";
    dbus_bool_t replace = TRUE;
    int len = (int)strlen(value);
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &d);
    portal_dict(&d, label_key, "s", &label);
    dbus_message_iter_open_container(&d, DBUS_TYPE_DICT_ENTRY, NULL, &e);
    dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &attr_key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "a{ss}", &v);
    append_attributes(&v, key);
    dbus_message_iter_close_container(&e, &v);
    dbus_message_iter_close_container(&d, &e);
    dbus_message_iter_close_container(&it, &d);
    dbus_message_iter_open_container(&it, DBUS_TYPE_STRUCT, NULL, &s);
    dbus_message_iter_append_basic(&s, DBUS_TYPE_OBJECT_PATH, &session);
    dbus_message_iter_open_container(&s, DBUS_TYPE_ARRAY, "y", &b);
    dbus_message_iter_close_container(&s, &b);
    dbus_message_iter_open_container(&s, DBUS_TYPE_ARRAY, "y", &b);
    dbus_message_iter_append_fixed_array(&b, DBUS_TYPE_BYTE, &value, len);
    dbus_message_iter_close_container(&s, &b);
    dbus_message_iter_append_basic(&s, DBUS_TYPE_STRING, &mime);
    dbus_message_iter_close_container(&it, &s);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_BOOLEAN, &replace);
    DBusMessage *reply = call(r, m, 10000);
    if (!reply) return 0;
    const char *item = "/", *prompt = "/";
    char kept[256];
    int ok = dbus_message_get_args(reply, NULL, DBUS_TYPE_OBJECT_PATH, &item, DBUS_TYPE_OBJECT_PATH, &prompt, DBUS_TYPE_INVALID);
    snprintf(kept, sizeof(kept), "%s", prompt);
    dbus_message_unref(reply);
    return ok && answer_prompt(r, kept);
}

// Stores `value`, or forgets the key when it is empty. Returns like anyshot_os_secret_state, with 0
// when the keyring refused. Without a working keyring the key goes to a file only if `weak_dir` allows it.
int32_t anyshot_os_secret_set(const char *key, const char *value, const char *weak_dir) {
    char path[4096];
    int weak = weak_path(path, sizeof(path), weak_dir, key);
    Ring r;
    if (ring_open(&r)) {
        int ok = value[0] ? create_item(&r, key, value) : remove_item(&r, key), locked;
        char item[256];
        // An older key in the keyring would still be read instead of the file.
        if (!ok && weak && find_item(&r, key, item, sizeof(item), &locked) != 0) weak = 0;
        ring_close(&r);
        if (ok && weak) unlink(path);
        if (ok || !weak || !value[0]) return ok;
    }
    if (!value[0]) { if (weak) unlink(path); return 1; }
    if (!weak) return -1;
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    size_t len = strlen(value);
    int ok = write(fd, value, len) == (ssize_t)len;
    close(fd);
    return ok ? 2 : 0;
}

// Returns the length of the key held for anyshot_os_take_bytes, or 0.
uint64_t anyshot_os_secret_get(const char *key, const char *weak_dir) {
    Ring r;
    char item[256], path[4096];
    int locked = 0;
    uint8_t *out = NULL;
    size_t len = 0;
    if (ring_open(&r)) {
        if (find_item(&r, key, item, sizeof(item), &locked) > 0 && (!locked || unlock(&r, item))) {
            DBusMessage *m = dbus_message_new_method_call(SECRETS, item, "org.freedesktop.Secret.Item", "GetSecret");
            const char *session = r.session;
            dbus_message_append_args(m, DBUS_TYPE_OBJECT_PATH, &session, DBUS_TYPE_INVALID);
            DBusMessage *reply = call(&r, m, 10000);
            DBusMessageIter it, s, b;
            if (reply && dbus_message_iter_init(reply, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRUCT) {
                dbus_message_iter_recurse(&it, &s);
                dbus_message_iter_next(&s);
                dbus_message_iter_next(&s);
                if (dbus_message_iter_get_arg_type(&s) == DBUS_TYPE_ARRAY) {
                    const uint8_t *data = NULL;
                    int n = 0;
                    dbus_message_iter_recurse(&s, &b);
                    dbus_message_iter_get_fixed_array(&b, &data, &n);
                    if (n > 0 && (out = malloc((size_t)n))) memcpy(out, data, len = (size_t)n);
                }
            }
            if (reply) dbus_message_unref(reply);
        }
        ring_close(&r);
    }
    if (!out && weak_path(path, sizeof(path), weak_dir, key)) {
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) {
            out = malloc(16384);
            ssize_t n = out ? read(fd, out, 16384) : 0;
            len = n > 0 ? (size_t)n : 0;
            close(fd);
        }
    }
    if (!len) { free(out); return 0; }
    return anyshot_hold_bytes(out, len);
}

static void dict_path(DBusMessageIter *d, const char *key, const char *path) {
    DBusMessageIter e, v, b;
    dbus_message_iter_open_container(d, DBUS_TYPE_DICT_ENTRY, NULL, &e);
    dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "ay", &v);
    dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "y", &b);
    dbus_message_iter_append_fixed_array(&b, DBUS_TYPE_BYTE, &path, (int)strlen(path) + 1);
    dbus_message_iter_close_container(&v, &b);
    dbus_message_iter_close_container(&e, &v);
    dbus_message_iter_close_container(d, &e);
}

// Asks where to save. Returns the length of the path held for anyshot_os_take_bytes, 0 when the
// user cancelled, or all ones when this desktop has no dialog.
uint64_t anyshot_os_ask_save(const char *folder, const char *name) {
    Portal p;
    if (!portal_open(&p)) return UINT64_MAX;
    DBusMessage *m = dbus_message_new_method_call(PORTAL_NAME, PORTAL_PATH, "org.freedesktop.portal.FileChooser", "SaveFile");
    DBusMessageIter it, d, v, a;
    const char *parent = "", *title = "Save screenshot";
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &title);
    portal_options(&it, &d);
    portal_dict(&d, "current_name", "s", &name);
    dict_path(&d, "current_folder", folder);
    dbus_message_iter_close_container(&it, &d);
    int status;
    DBusMessage *r = portal_request(&p, m, 30 * 60 * 1000, -1, &status);
    uint64_t out = status == PORTAL_CANCELLED || status == PORTAL_TIMEOUT ? 0 : UINT64_MAX;
    if (r && portal_result(r, "uris", &v) && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_ARRAY) {
        dbus_message_iter_recurse(&v, &a);
        char *path = malloc(4096);
        const char *uri = NULL;
        if (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&a, &uri);
        if (uri && path && portal_decode_uri(uri, path, 4096)) out = anyshot_hold_bytes((uint8_t *)path, strlen(path));
        else free(path);
    }
    if (r) dbus_message_unref(r);
    portal_close(&p);
    return out;
}
