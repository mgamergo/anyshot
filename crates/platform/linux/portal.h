#pragma once
#include <dbus/dbus.h>

#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"

enum { PORTAL_OK = 0, PORTAL_CANCELLED = 1, PORTAL_FAILED = 2, PORTAL_MISSING = 3, PORTAL_TIMEOUT = 4 };

typedef struct {
    DBusConnection *conn;
    int named; // the desktop knows this connection as "anyshot"
} Portal;

int portal_open(Portal *p);
void portal_close(Portal *p);
void portal_close_object(Portal *p, const char *path, const char *iface);
void portal_dict(DBusMessageIter *d, const char *key, const char *sig, const void *value);
// Opens the trailing options dict of a request; the caller adds to it and closes it.
void portal_options(DBusMessageIter *args, DBusMessageIter *d);
// Sends `call` (consumed) and waits for its Response. Returns it (caller unrefs), or NULL.
DBusMessage *portal_request(Portal *p, DBusMessage *call, int timeout_ms, int stop_fd, int *status);
int portal_result(DBusMessage *m, const char *key, DBusMessageIter *value);
int portal_find(DBusMessageIter *dict, const char *key, DBusMessageIter *value);
// The path of a file:// address. Returns 0 when it is not one.
int portal_decode_uri(const char *uri, char *out, size_t cap);
