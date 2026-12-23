/* The InputCapture portal (org.freedesktop.portal.InputCapture) over libdbus, loaded at run
 * time: a session with pointer barriers on the screen edges that have a neighbour, and the EIS
 * socket the captured input then arrives on. Wayland compositors give input to no one else.
 * Declarations follow libdbus 1.x, whose ABI is stable. */
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plat.h"
#include "portal.h"

typedef struct DBusConnection DBusConnection;
typedef struct DBusMessage DBusMessage;
typedef struct { void *opaque[16]; } Iter;  /* DBusMessageIter: 72 bytes on LP64, never more */
typedef struct { const char *name, *message; unsigned bits; void *padding; } Error;  /* DBusError */

static struct {
    void (*error_init)(Error *);
    void (*error_free)(Error *);
    DBusConnection *(*bus_get)(int, Error *);
    void (*exit_on_disconnect)(DBusConnection *, unsigned);
    const char *(*unique_name)(DBusConnection *);
    void (*add_match)(DBusConnection *, const char *, Error *);
    DBusMessage *(*new_call)(const char *, const char *, const char *, const char *);
    void (*init_append)(DBusMessage *, Iter *);
    unsigned (*append)(Iter *, int, const void *);
    unsigned (*open)(Iter *, int, const char *, Iter *);
    unsigned (*close)(Iter *, Iter *);
    DBusMessage *(*call)(DBusConnection *, DBusMessage *, int, Error *);
    void (*unref)(DBusMessage *);
    unsigned (*iter_init)(DBusMessage *, Iter *);
    int (*type)(Iter *);
    void (*get)(Iter *, void *);
    void (*recurse)(Iter *, Iter *);
    unsigned (*next)(Iter *);
    unsigned (*read_write)(DBusConnection *, int);
    DBusMessage *(*pop)(DBusConnection *);
    unsigned (*is_signal)(DBusMessage *, const char *, const char *);
    const char *(*path)(DBusMessage *);
    unsigned (*unix_fd)(DBusConnection *, int *);
    void (*conn_close)(DBusConnection *);
    void (*conn_unref)(DBusConnection *);
} d;

static int load_dbus(void)
{
    static int state;  /* 0 untried, 1 loaded, -1 missing */
    if (state)
        return state > 0;
    static const char *const names[] = {
        "dbus_error_init", "dbus_error_free", "dbus_bus_get_private",
        "dbus_connection_set_exit_on_disconnect", "dbus_bus_get_unique_name", "dbus_bus_add_match",
        "dbus_message_new_method_call", "dbus_message_iter_init_append", "dbus_message_iter_append_basic",
        "dbus_message_iter_open_container", "dbus_message_iter_close_container",
        "dbus_connection_send_with_reply_and_block", "dbus_message_unref", "dbus_message_iter_init",
        "dbus_message_iter_get_arg_type", "dbus_message_iter_get_basic", "dbus_message_iter_recurse",
        "dbus_message_iter_next", "dbus_connection_read_write", "dbus_connection_pop_message",
        "dbus_message_is_signal", "dbus_message_get_path", "dbus_connection_get_unix_fd",
        "dbus_connection_close", "dbus_connection_unref"};
    enum { COUNT = sizeof names / sizeof *names };
    void *slots[COUNT];
    void *lib = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
    state = lib && sizeof d == sizeof slots ? 1 : -1;
    for (size_t i = 0; state > 0 && i < COUNT; ++i)
        if (!(slots[i] = dlsym(lib, names[i])))
            state = -1;
    if (state > 0)
        memcpy(&d, slots, sizeof slots);  /* the struct lists the same pointers in the same order */
    return state > 0;
}

#define DESKTOP "org.freedesktop.portal.Desktop"
#define DESKTOP_PATH "/org/freedesktop/portal/desktop"
#define CAPTURE "org.freedesktop.portal.InputCapture"
#define REQUEST "org.freedesktop.portal.Request"

enum { ZONES = 16 };

typedef struct {
    DBusConnection *bus;
    char session[256], sender[128];
    unsigned edges, token;
    int stale;  /* the zones changed after portal_arm last asked for them */
    uint32_t zone_set;
    int32_t zone[ZONES][4], zones;  /* x, y, width, height */
} Portal;

/* ---- message building ---- */

static void entry(Iter *dict, const char *key, int type, const char *signature, const void *value)
{
    Iter e, v;
    d.open(dict, 'e', NULL, &e);
    d.append(&e, 's', &key);
    d.open(&e, 'v', signature, &v);
    d.append(&v, type, value);
    d.close(&e, &v);
    d.close(dict, &e);
}

/* Starts method on the session, with its options dict open in *dict and a request token in it. */
static DBusMessage *start(Portal *p, const char *method, Iter *args, Iter *dict, char *request, size_t size)
{
    DBusMessage *m = d.new_call(DESKTOP, DESKTOP_PATH, CAPTURE, method);
    if (!m) {
        fputs("Input capture portal: out of memory\n", stderr);
        exit(1);
    }
    d.init_append(m, args);
    if (strcmp(method, "CreateSession") == 0) {
        const char *parent = "";
        d.append(args, 's', &parent);
    } else {
        const char *session = p->session;
        d.append(args, 'o', &session);
    }
    d.open(args, 'a', "{sv}", dict);
    if (request) {
        char token[32];
        snprintf(token, sizeof token, "saakvm%u", ++p->token);
        const char *value = token;
        entry(dict, "handle_token", 's', "s", &value);
        snprintf(request, size, DESKTOP_PATH "/request/%s/%s", p->sender, token);
    }
    return m;
}

static DBusMessage *call(Portal *p, DBusMessage *m, const char *what)
{
    Error error;
    d.error_init(&error);
    DBusMessage *reply = d.call(p->bus, m, 5000, &error);
    d.unref(m);
    if (!reply) {
        fprintf(stderr, "Input capture portal: %s: %s\n", what, error.message ? error.message : "no reply");
        d.error_free(&error);
    }
    return reply;
}

/* Drops a message nobody waits for, but remembers that it said the zones changed. */
static void discard(Portal *p, DBusMessage *m)
{
    p->stale |= d.is_signal(m, CAPTURE, "ZonesChanged") != 0;
    d.unref(m);
}

/* Waits for the Response on a request path: the portal may ask the user first. A signal here
 * is Ctrl-C or the GUI's Stop, so it ends the wait. */
static DBusMessage *response(Portal *p, const char *request, const char *what)
{
    uint64_t deadline = plat_now_ms() + 120000;
    do {
        DBusMessage *m;  /* first what came along with the call's reply */
        while ((m = d.pop(p->bus))) {
            if (d.is_signal(m, REQUEST, "Response") && strcmp(d.path(m), request) == 0) {
                Iter it;
                uint32_t code = 1;
                if (d.iter_init(m, &it) && d.type(&it) == 'u')
                    d.get(&it, &code);
                if (code == 0)
                    return m;
                fprintf(stderr, "Input capture portal: %s %s\n", what, code == 1 ? "denied" : "failed");
                d.unref(m);
                return NULL;
            }
            discard(p, m);
        }
        struct pollfd fd = {portal_fd(p), POLLIN, 0};
        if (poll(&fd, 1, 500) < 0)
            return NULL;
    } while (d.read_write(p->bus, 0) && plat_now_ms() < deadline);
    fprintf(stderr, "Input capture portal: %s timed out\n", what);
    return NULL;
}

/* ---- message reading ---- */

/* Finds key in the a{sv} at *dict and leaves *value inside its variant. */
static int find(Iter *dict, const char *key, Iter *value)
{
    Iter entries, e;
    if (d.type(dict) != 'a')
        return 0;
    d.recurse(dict, &entries);
    for (; d.type(&entries) == 'e'; d.next(&entries)) {
        const char *name;
        d.recurse(&entries, &e);
        d.get(&e, &name);
        if (strcmp(name, key) == 0 && d.next(&e) && d.type(&e) == 'v') {
            d.recurse(&e, value);
            return 1;
        }
    }
    return 0;
}

/* The results dict of a Response (u, a{sv}) or the options of a signal (o, a{sv}). */
static int results(DBusMessage *m, Iter *dict)
{
    return d.iter_init(m, dict) && d.next(dict) && d.type(dict) == 'a';
}

static uint32_t get_u32(Iter *dict, const char *key, uint32_t fallback)
{
    Iter v;
    uint32_t value = fallback;
    if (find(dict, key, &v) && d.type(&v) == 'u')
        d.get(&v, &value);
    return value;
}

static int get_point(Iter *dict, double *x, double *y)
{
    Iter v, s;
    if (!find(dict, "cursor_position", &v) || d.type(&v) != 'r')
        return 0;
    d.recurse(&v, &s);
    if (d.type(&s) != 'd')
        return 0;
    d.get(&s, x);
    d.next(&s);
    if (d.type(&s) != 'd')
        return 0;
    d.get(&s, y);
    return 1;
}

/* ---- session ---- */

static int create_session(Portal *p)
{
    Iter args, dict;
    char request[256];
    DBusMessage *m = start(p, "CreateSession", &args, &dict, request, sizeof request);
    const char *token = "saakvm";
    uint32_t capabilities = 1 | 2;  /* keyboard, pointer */
    entry(&dict, "session_handle_token", 's', "s", &token);
    entry(&dict, "capabilities", 'u', "u", &capabilities);
    d.close(&args, &dict);
    DBusMessage *reply = call(p, m, "CreateSession");
    if (!reply)
        return 0;
    d.unref(reply);
    if (!(m = response(p, request, "CreateSession")))
        return 0;
    Iter res, v;
    const char *handle = NULL;
    if (results(m, &res) && find(&res, "session_handle", &v) && (d.type(&v) == 's' || d.type(&v) == 'o'))
        d.get(&v, &handle);
    if (handle)
        snprintf(p->session, sizeof p->session, "%s", handle);
    d.unref(m);
    return handle != NULL;
}

static int get_zones(Portal *p)
{
    Iter args, dict;
    char request[256];
    DBusMessage *m = start(p, "GetZones", &args, &dict, request, sizeof request);
    d.close(&args, &dict);
    DBusMessage *reply = call(p, m, "GetZones");
    if (!reply)
        return 0;
    d.unref(reply);
    if (!(m = response(p, request, "GetZones")))
        return 0;
    Iter res, v, list, zone;
    p->zones = 0;
    if (results(m, &res)) {
        p->zone_set = get_u32(&res, "zone_set", 0);
        if (find(&res, "zones", &v) && d.type(&v) == 'a')
            for (d.recurse(&v, &list); d.type(&list) == 'r' && p->zones < ZONES; d.next(&list)) {
                uint32_t w = 0, h = 0;
                int32_t x = 0, y = 0;
                /* (uuii); get_basic writes as many bytes as the type has, so check each. */
                d.recurse(&list, &zone);
                int ok = d.type(&zone) == 'u';
                if (ok)
                    d.get(&zone, &w);
                ok = ok && d.next(&zone) && d.type(&zone) == 'u';
                if (ok)
                    d.get(&zone, &h);
                ok = ok && d.next(&zone) && d.type(&zone) == 'i';
                if (ok)
                    d.get(&zone, &x);
                ok = ok && d.next(&zone) && d.type(&zone) == 'i';
                if (ok)
                    d.get(&zone, &y);
                if (!ok || !w || !h || w > 65535 || h > 65535 || x < -1000000 || x > 1000000
                    || y < -1000000 || y > 1000000)
                    continue;
                p->zone[p->zones][0] = x;
                p->zone[p->zones][1] = y;
                p->zone[p->zones][2] = (int32_t)w;
                p->zone[p->zones][3] = (int32_t)h;
                ++p->zones;
            }
    }
    d.unref(m);
    return p->zones > 0;
}

void portal_bounds(void *portal, int32_t box[4])
{
    Portal *p = portal;
    int32_t left = INT32_MAX, top = INT32_MAX, right = INT32_MIN, bottom = INT32_MIN;
    if (!p->zones) {
        box[0] = box[1] = box[2] = box[3] = 0;
        return;
    }
    for (int i = 0; i < p->zones; ++i) {
        const int32_t *z = p->zone[i];
        left = z[0] < left ? z[0] : left;
        top = z[1] < top ? z[1] : top;
        right = z[0] + z[2] > right ? z[0] + z[2] : right;
        bottom = z[1] + z[3] > bottom ? z[1] + z[3] : bottom;
    }
    box[0] = left;
    box[1] = top;
    box[2] = right - left;
    box[3] = bottom - top;
}

static void barrier(Iter *list, uint32_t id, int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    Iter dict, e, v, s;
    const char *key = "position";
    int32_t position[4] = {x1, y1, x2, y2};
    d.open(list, 'a', "{sv}", &dict);
    entry(&dict, "barrier_id", 'u', "u", &id);
    d.open(&dict, 'e', NULL, &e);
    d.append(&e, 's', &key);
    d.open(&e, 'v', "(iiii)", &v);
    d.open(&v, 'r', NULL, &s);
    for (int i = 0; i < 4; ++i)
        d.append(&s, 'i', &position[i]);
    d.close(&v, &s);
    d.close(&e, &v);
    d.close(&dict, &e);
    d.close(list, &dict);
}

/* Barriers sit on zone edges that are also edges of the whole desktop; the id says which. */
static int set_barriers(Portal *p)
{
    int32_t box[4];
    portal_bounds(p, box);
    Iter args, dict, list;
    char request[256];
    DBusMessage *m = start(p, "SetPointerBarriers", &args, &dict, request, sizeof request);
    d.close(&args, &dict);
    d.open(&args, 'a', "a{sv}", &list);
    int count = 0;
    for (int i = 0; i < p->zones; ++i) {
        int32_t x = p->zone[i][0], y = p->zone[i][1], w = p->zone[i][2], h = p->zone[i][3];
        const struct { unsigned edge; int on; int32_t x1, y1, x2, y2; } side[4] = {
            {EDGE_LEFT, x == box[0], x, y, x, y + h - 1},
            {EDGE_RIGHT, x + w == box[0] + box[2], x + w, y, x + w, y + h - 1},
            {EDGE_TOP, y == box[1], x, y, x + w - 1, y},
            {EDGE_BOTTOM, y + h == box[1] + box[3], x, y + h, x + w - 1, y + h},
        };
        for (int k = 0; k < 4; ++k)
            if ((p->edges & side[k].edge) && side[k].on) {
                barrier(&list, (uint32_t)i << 4 | side[k].edge, side[k].x1, side[k].y1, side[k].x2, side[k].y2);
                ++count;
            }
    }
    d.close(&args, &list);
    d.append(&args, 'u', &p->zone_set);
    DBusMessage *reply = call(p, m, "SetPointerBarriers");
    if (!reply)
        return 0;
    d.unref(reply);
    if (!(m = response(p, request, "SetPointerBarriers")))
        return 0;
    Iter res, v;
    int failed = 0;
    if (results(m, &res) && find(&res, "failed_barriers", &v) && d.type(&v) == 'a') {
        Iter ids;
        for (d.recurse(&v, &ids); d.type(&ids) == 'u'; d.next(&ids))
            ++failed;
    }
    d.unref(m);
    if (failed)
        fprintf(stderr, "Input capture portal: %d of %d edge barriers refused\n", failed, count);
    return failed < count;
}

/* Calls a method that answers at once: Enable, Disable, or Release (release set). */
static int simple(Portal *p, const char *method, int release, uint32_t activation, double x, double y)
{
    Iter args, dict;
    DBusMessage *m = start(p, method, &args, &dict, NULL, 0);
    if (release) {
        Iter e, v, s;
        const char *key = "cursor_position";
        entry(&dict, "activation_id", 'u', "u", &activation);
        d.open(&dict, 'e', NULL, &e);
        d.append(&e, 's', &key);
        d.open(&e, 'v', "(dd)", &v);
        d.open(&v, 'r', NULL, &s);
        d.append(&s, 'd', &x);
        d.append(&s, 'd', &y);
        d.close(&v, &s);
        d.close(&e, &v);
        d.close(&dict, &e);
    }
    d.close(&args, &dict);
    DBusMessage *reply = call(p, m, method);
    if (reply)
        d.unref(reply);
    return reply != NULL;
}

int portal_arm(void *portal)
{
    Portal *p = portal;
    int ok = 0;
    /* Docking changes the zones more than once: barriers for older ones are refused or gone. */
    for (int tries = 0; tries < 5; ++tries) {
        p->stale = 0;
        ok = get_zones(p) && set_barriers(p) && simple(p, "Enable", 0, 0, 0, 0);
        DBusMessage *m;
        while (!ok && (m = d.pop(p->bus)))
            discard(p, m);
        if (!p->stale)
            break;
    }
    return ok;
}

void *portal_open(unsigned edges)
{
    if (!load_dbus()) {
        fputs("No libdbus-1.so.3: input capture on Wayland needs D-Bus.\n", stderr);
        return NULL;
    }
    Portal *p = calloc(1, sizeof *p);
    if (!p)
        return NULL;
    p->edges = edges;
    Error error;
    d.error_init(&error);
    if (!(p->bus = d.bus_get(0, &error))) {  /* 0: the session bus */
        fprintf(stderr, "Input capture portal: %s\n", error.message ? error.message : "no session bus");
        d.error_free(&error);
        free(p);
        return NULL;
    }
    d.exit_on_disconnect(p->bus, 0);  /* libdbus would otherwise _exit() with input captured */
    size_t n = 0;
    for (const char *c = d.unique_name(p->bus) + 1; *c && n + 1 < sizeof p->sender; ++c)
        p->sender[n++] = *c == '.' ? '_' : *c;
    d.add_match(p->bus, "type='signal',interface='" REQUEST "',member='Response'", NULL);
    d.add_match(p->bus, "type='signal',interface='" CAPTURE "'", NULL);
    fputs("Waiting for input capture to be allowed on this desktop...\n", stderr);
    if (!create_session(p) || !portal_arm(p)) {
        portal_close(p);
        return NULL;
    }
    return p;
}

int portal_eis_fd(void *portal)
{
    Portal *p = portal;
    Iter args, dict, it;
    DBusMessage *m = start(p, "ConnectToEIS", &args, &dict, NULL, 0);
    d.close(&args, &dict);
    DBusMessage *reply = call(p, m, "ConnectToEIS");
    int fd = -1;
    if (reply && d.iter_init(reply, &it) && d.type(&it) == 'h')
        d.get(&it, &fd);
    if (reply)
        d.unref(reply);
    return fd;
}

int portal_fd(void *portal)
{
    int fd = -1;
    return d.unix_fd(((Portal *)portal)->bus, &fd) ? fd : -1;
}

int portal_next(void *portal, PortalSignal *out)
{
    Portal *p = portal;
    int up = d.read_write(p->bus, 0);
    DBusMessage *m;
    while ((m = d.pop(p->bus))) {
        static const char *const names[] = {NULL, "Activated", "Deactivated", "Disabled", "ZonesChanged"};
        int kind = PORTAL_NONE;
        for (int k = PORTAL_ACTIVATED; k <= PORTAL_ZONES && !kind; ++k)
            if (d.is_signal(m, CAPTURE, names[k]))
                kind = k;
        Iter it, dict;
        const char *session = "";
        if (kind && d.iter_init(m, &it) && d.type(&it) == 'o')
            d.get(&it, &session);
        if (kind && strcmp(session, p->session) == 0 && results(m, &dict)) {
            *out = (PortalSignal){kind, get_u32(&dict, "activation_id", 0), get_u32(&dict, "barrier_id", 0), 0, 0};
            get_point(&dict, &out->x, &out->y);
            d.unref(m);
            return 1;
        }
        d.unref(m);
    }
    *out = (PortalSignal){PORTAL_DISABLED, 0, 0, 0, 0};
    return !up;  /* without the bus no edge reports again */
}

void portal_release(void *portal, uint32_t activation, double x, double y)
{
    simple(portal, "Release", 1, activation, x, y);
}

void portal_close(void *portal)
{
    Portal *p = portal;
    if (p->bus) {
        if (p->session[0])
            simple(p, "Disable", 0, 0, 0, 0);
        d.conn_close(p->bus);
        d.conn_unref(p->bus);
    }
    free(p);
}
