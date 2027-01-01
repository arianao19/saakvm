/* Wayland input through libei (the compositor's emulated-input protocol), for desktops where
 * /dev/uinput and /dev/input are not open to us. libei and liboeffis are loaded at run time,
 * so the binary needs neither to build or start. Injection gets its EIS connection from
 * $LIBEI_SOCKET or the RemoteDesktop portal (liboeffis); capture gets it from the
 * InputCapture portal (portal.c). Each portal asks the user once per start.
 * Declarations follow libei 1.x, whose ABI is stable. */
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ei.h"
#include "keymap.h"
#include "plat.h"
#include "portal.h"

struct ei;
struct ei_event;
struct ei_seat;
struct ei_device;
struct ei_region;
struct oeffis;

enum { CAP_POINTER = 1 << 0, CAP_ABSOLUTE = 1 << 1, CAP_KEYBOARD = 1 << 2, CAP_SCROLL = 1 << 4,
       CAP_BUTTON = 1 << 5 };
enum { EI_CONNECT = 1, EI_DISCONNECT, EI_SEAT_ADDED, EI_SEAT_REMOVED, EI_DEVICE_ADDED,
       EI_DEVICE_REMOVED, EI_DEVICE_PAUSED, EI_DEVICE_RESUMED };
enum { OEFFIS_KEYBOARD = 1 << 0, OEFFIS_POINTER = 1 << 1 };
enum { OEFFIS_NONE, OEFFIS_CONNECTED_TO_EIS, OEFFIS_CLOSED, OEFFIS_DISCONNECTED };
enum { BTN_LEFT_CODE = 0x110, BTN_RIGHT_CODE = 0x111, BTN_MIDDLE_CODE = 0x112 };

static struct {
    struct ei *(*new_sender)(void *);
    void (*configure_name)(struct ei *, const char *);
    int (*setup_backend_fd)(struct ei *, int);
    int (*setup_backend_socket)(struct ei *, const char *);
    int (*get_fd)(struct ei *);
    void (*dispatch)(struct ei *);
    struct ei_event *(*get_event)(struct ei *);
    uint64_t (*now)(struct ei *);
    struct ei *(*unref)(struct ei *);
    int (*event_type)(struct ei_event *);
    struct ei_seat *(*event_seat)(struct ei_event *);
    struct ei_device *(*event_device)(struct ei_event *);
    struct ei_event *(*event_unref)(struct ei_event *);
    void (*bind)(struct ei_seat *, ...);
    bool (*has_cap)(struct ei_device *, int);
    struct ei_device *(*device_ref)(struct ei_device *);
    struct ei_device *(*device_unref)(struct ei_device *);
    struct ei_region *(*region)(struct ei_device *, size_t);
    uint32_t (*region_x)(struct ei_region *);
    uint32_t (*region_y)(struct ei_region *);
    uint32_t (*region_width)(struct ei_region *);
    uint32_t (*region_height)(struct ei_region *);
    void (*start)(struct ei_device *, uint32_t);
    void (*stop)(struct ei_device *);
    void (*frame)(struct ei_device *, uint64_t);
    void (*motion)(struct ei_device *, double, double);
    void (*absolute)(struct ei_device *, double, double);
    void (*button)(struct ei_device *, uint32_t, bool);
    void (*scroll)(struct ei_device *, int32_t, int32_t);
    void (*key)(struct ei_device *, uint32_t, bool);
    struct oeffis *(*oeffis_new)(void *);
    struct oeffis *(*oeffis_unref)(struct oeffis *);
    int (*oeffis_fd)(struct oeffis *);
    int (*oeffis_eis_fd)(struct oeffis *);
    void (*oeffis_session)(struct oeffis *, uint32_t);
    void (*oeffis_dispatch)(struct oeffis *);
    int (*oeffis_event)(struct oeffis *);
    const char *(*oeffis_error)(struct oeffis *);
} f;

/* POSIX's sanctioned way to store a dlsym result in a function pointer. */
static int load(void *lib, const char *const *names, void **slots, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (!(slots[i] = dlsym(lib, names[i])))
            return 0;
    return 1;
}

static int load_libei(void)
{
    static int state;  /* 0 untried, 1 loaded, -1 missing */
    if (state)
        return state > 0;
    static const char *const names[] = {
        "ei_new_sender", "ei_configure_name", "ei_setup_backend_fd", "ei_setup_backend_socket",
        "ei_get_fd", "ei_dispatch", "ei_get_event", "ei_now", "ei_unref", "ei_event_get_type",
        "ei_event_get_seat", "ei_event_get_device", "ei_event_unref", "ei_seat_bind_capabilities",
        "ei_device_has_capability", "ei_device_ref", "ei_device_unref", "ei_device_get_region",
        "ei_region_get_x", "ei_region_get_y", "ei_region_get_width", "ei_region_get_height",
        "ei_device_start_emulating", "ei_device_stop_emulating", "ei_device_frame", "ei_device_pointer_motion",
        "ei_device_pointer_motion_absolute", "ei_device_button_button", "ei_device_scroll_discrete",
        "ei_device_keyboard_key"};
    void *slots[sizeof names / sizeof *names];
    void *lib = dlopen("libei.so.1", RTLD_NOW | RTLD_LOCAL);
    state = lib && load(lib, names, slots, sizeof names / sizeof *names) ? 1 : -1;
    /* The struct lists the same pointers in the same order; refuse if an edit broke that. */
    if ((char *)&f.oeffis_new - (char *)&f != (long)sizeof slots)
        state = -1;
    if (state > 0)
        memcpy(&f, slots, sizeof slots);
    return state > 0;
}

static int load_oeffis(void)
{
    static int state;
    if (state)
        return state > 0;
    static const char *const names[] = {
        "oeffis_new", "oeffis_unref", "oeffis_get_fd", "oeffis_get_eis_fd", "oeffis_create_session",
        "oeffis_dispatch", "oeffis_get_event", "oeffis_get_error_message"};
    void *slots[sizeof names / sizeof *names];
    void *lib = dlopen("liboeffis.so.1", RTLD_NOW | RTLD_LOCAL);
    state = lib && load(lib, names, slots, sizeof names / sizeof *names) ? 1 : -1;
    if (state > 0)
        memcpy(&f.oeffis_new, slots, sizeof slots);
    return state > 0;
}

enum { DEVICES = 8 };

typedef struct {
    struct ei_device *device;
    int resumed, emulating;
} Device;

typedef struct {
    struct ei *ei;
    struct oeffis *portal;
    Device device[DEVICES];
    int count, dead, refused;  /* refused: the user stopped sharing in the portal */
    uint32_t sequence;
    int32_t width, height;  /* the desktop as announced to the server; ABS is in these pixels */
    uint64_t retry_at;
} Ei;

static void forget(Ei *e)
{
    for (int i = 0; i < e->count; ++i)
        f.device_unref(e->device[i].device);
    e->count = 0;
    if (e->ei)
        f.unref(e->ei);
    e->ei = NULL;
    if (e->portal)
        f.oeffis_unref(e->portal);
    e->portal = NULL;
}

static void handle(Ei *e, struct ei_event *event)
{
    struct ei_device *device = f.event_device(event);
    int i = 0;
    while (device && i < e->count && e->device[i].device != device)
        ++i;
    switch (f.event_type(event)) {
        case EI_SEAT_ADDED:
            f.bind(f.event_seat(event), CAP_POINTER, CAP_ABSOLUTE, CAP_KEYBOARD, CAP_SCROLL, CAP_BUTTON,
                   (void *)NULL);
            break;
        case EI_DEVICE_ADDED:
            if (e->count < DEVICES)
                e->device[e->count++] = (Device){f.device_ref(device), 0, 0};
            break;
        case EI_DEVICE_RESUMED:
            if (i < e->count)
                e->device[i].resumed = 1;
            break;
        case EI_DEVICE_PAUSED:  /* e.g. the screen locked; emulation restarts after resume */
            if (i < e->count)
                e->device[i].resumed = e->device[i].emulating = 0;
            break;
        case EI_DEVICE_REMOVED:
            if (i < e->count) {
                f.device_unref(e->device[i].device);
                e->device[i] = e->device[--e->count];
            }
            break;
        case EI_DISCONNECT:
            e->dead = 1;
            break;
    }
    f.event_unref(event);
}

static void pump(Ei *e)
{
    if (e->portal) {
        f.oeffis_dispatch(e->portal);
        int type;
        while ((type = f.oeffis_event(e->portal)) != OEFFIS_NONE)
            if ((type == OEFFIS_CLOSED || type == OEFFIS_DISCONNECTED) && !e->refused) {
                e->dead = e->refused = 1;  /* the user ended sharing or the portal went away */
                fputs("Remote input was stopped on this desktop; restart saakvm to share again.\n", stderr);
            }
    }
    f.dispatch(e->ei);
    struct ei_event *event;
    while ((event = f.get_event(e->ei)))
        handle(e, event);
}

static Device *pick(Ei *e, int cap)
{
    for (int i = 0; i < e->count; ++i) {
        Device *d = &e->device[i];
        if (d->resumed && f.has_cap(d->device, cap)) {
            if (!d->emulating) {
                f.start(d->device, ++e->sequence);
                d->emulating = 1;
            }
            return d;
        }
    }
    return NULL;
}

static int has(Ei *e, int cap)
{
    for (int i = 0; i < e->count; ++i)
        if (e->device[i].resumed && f.has_cap(e->device[i].device, cap))
            return 1;
    return 0;
}

/* Waits for fd to be readable, at most until deadline. A signal here is Ctrl-C or the GUI's
 * Stop (the core installs no other handler), so it ends the wait. */
static int wait_fd(int fd, uint64_t deadline)
{
    uint64_t now = plat_now_ms();
    if (now >= deadline)
        return 0;
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, (int)(deadline - now)) > 0;
}

/* The portal waits on the user, so it gets minutes; a socket answers at once. */
static int connect_eis(Ei *e)
{
    e->dead = 0;
    if (!(e->ei = f.new_sender(NULL)))
        return 0;
    f.configure_name(e->ei, "saakvm");
    int fd = -1;
    if (getenv("LIBEI_SOCKET")) {
        if (f.setup_backend_socket(e->ei, NULL) != 0)
            return 0;
    } else {
        if (!load_oeffis() || !(e->portal = f.oeffis_new(NULL)))
            return 0;
        f.oeffis_session(e->portal, OEFFIS_KEYBOARD | OEFFIS_POINTER);
        fputs("Waiting for remote input to be allowed on this desktop...\n", stderr);
        uint64_t deadline = plat_now_ms() + 120000;
        while (fd < 0 && wait_fd(f.oeffis_fd(e->portal), deadline)) {
            f.oeffis_dispatch(e->portal);
            int type;
            while ((type = f.oeffis_event(e->portal)) != OEFFIS_NONE) {
                if (type == OEFFIS_CONNECTED_TO_EIS)
                    fd = f.oeffis_eis_fd(e->portal);
                else {
                    const char *why = f.oeffis_error(e->portal);
                    fprintf(stderr, "Remote input portal: %s\n", why ? why : "closed");
                    return 0;
                }
            }
        }
        if (fd < 0 || f.setup_backend_fd(e->ei, fd) != 0)
            return 0;
    }
    /* Ready once the compositor gave a keyboard and a relative pointer. */
    uint64_t deadline = plat_now_ms() + 5000;
    while (!e->dead && !(has(e, CAP_KEYBOARD) && has(e, CAP_POINTER)) && wait_fd(f.get_fd(e->ei), deadline))
        pump(e);
    return !e->dead && has(e, CAP_KEYBOARD) && has(e, CAP_POINTER);
}

void *ei_open(void)
{
    if (!load_libei()) {
        fputs("No libei.so.1: install libei and liboeffis for input on Wayland without uinput.\n", stderr);
        return NULL;
    }
    Ei *e = calloc(1, sizeof *e);
    if (!e)
        return NULL;
    if (!plat_screen(&e->width, &e->height))
        e->width = e->height = 0;
    if (!connect_eis(e)) {
        forget(e);
        free(e);
        return NULL;
    }
    fputs("Injecting through libei.\n", stderr);
    return e;
}

void ei_close(void *context)
{
    Ei *e = context;
    forget(e);
    free(e);
}

/* ABS pixels map onto the bounding box of the absolute device's regions. */
static void absolute(Ei *e, Device *d, int32_t x, int32_t y)
{
    uint32_t left = UINT32_MAX, top = UINT32_MAX, right = 0, bottom = 0;
    struct ei_region *r;
    for (size_t i = 0; (r = f.region(d->device, i)); ++i) {
        uint32_t rx = f.region_x(r), ry = f.region_y(r);
        left = rx < left ? rx : left;
        top = ry < top ? ry : top;
        right = rx + f.region_width(r) > right ? rx + f.region_width(r) : right;
        bottom = ry + f.region_height(r) > bottom ? ry + f.region_height(r) : bottom;
    }
    if (right <= left || bottom <= top)
        return;
    double w = e->width > 1 ? (double)e->width : right - left;
    double h = e->height > 1 ? (double)e->height : bottom - top;
    f.absolute(d->device, left + x * ((right - left) / w), top + y * ((bottom - top) / h));
}

void ei_desktop(void *context, int32_t width, int32_t height)
{
    Ei *e = context;
    e->width = width;
    e->height = height;
}

int ei_inject(void *context, Event input)
{
    Ei *e = context;
    if (e->dead) {
        /* A restarted compositor is retried at most every 5 s. A portal the user closed is
         * not: asking again every few seconds would be harassment. */
        uint64_t now = plat_now_ms();
        if (e->refused || now < e->retry_at)
            return 0;
        e->retry_at = now + 5000;
        forget(e);
        if (!connect_eis(e)) {
            e->dead = 1;
            return 0;
        }
    }
    pump(e);
    Device *d = NULL;
    switch (input.kind) {
        case KEY_DOWN: case KEY_UP:  /* code: evdev */
            if ((d = pick(e, CAP_KEYBOARD)))
                f.key(d->device, input.code, input.kind == KEY_DOWN);
            break;
        case KEY_REPEAT:
            return 1;  /* Wayland compositors repeat held keys themselves */
        case BUTTON_DOWN: case BUTTON_UP: {
            static const uint32_t buttons[3] = {BTN_LEFT_CODE, BTN_RIGHT_CODE, BTN_MIDDLE_CODE};
            if ((d = pick(e, CAP_BUTTON)))
                f.button(d->device, buttons[input.code], input.kind == BUTTON_DOWN);
            break;
        }
        case MOVE:
            if ((d = pick(e, CAP_POINTER)))
                f.motion(d->device, input.x, input.y);
            break;
        case ABS:
            if ((d = pick(e, CAP_ABSOLUTE)))
                absolute(e, d, input.x, input.y);
            break;
        case RESET:  /* the pointer left this screen: end the sequence so the compositor may pause us */
            for (int i = 0; i < e->count; ++i)
                if (e->device[i].emulating) {
                    f.stop(e->device[i].device);
                    e->device[i].emulating = 0;
                }
            return 1;
        case SCROLL:  /* the wire counts up and left as positive, libei down and right; 120 a notch */
            if ((d = pick(e, CAP_SCROLL)))
                f.scroll(d->device, -input.x * 120, -input.y * 120);
            break;
        default:
            return 1;
    }
    if (!d)
        return !e->dead;  /* paused (screen locked): drop the event, keep the session */
    f.frame(d->device, f.now(e->ei));
    return 1;
}

/* ---- capture: the InputCapture portal hands input over once the pointer hits a barrier ---- */

enum { EI_FRAME = 100, EI_POINTER_MOTION = 300, EI_BUTTON = 500, EI_SCROLL_DELTA = 600,
       EI_SCROLL_DISCRETE = 603, EI_KEY = 700 };

static struct {
    struct ei *(*new_receiver)(void *);
    double (*dx)(struct ei_event *);
    double (*dy)(struct ei_event *);
    uint32_t (*button)(struct ei_event *);
    bool (*button_press)(struct ei_event *);
    double (*scroll_dx)(struct ei_event *);
    double (*scroll_dy)(struct ei_event *);
    int32_t (*discrete_dx)(struct ei_event *);
    int32_t (*discrete_dy)(struct ei_event *);
    uint32_t (*key)(struct ei_event *);
    bool (*key_press)(struct ei_event *);
} r;

static int load_receiver(void)
{
    static const char *const names[] = {
        "ei_new_receiver", "ei_event_pointer_get_dx", "ei_event_pointer_get_dy",
        "ei_event_button_get_button", "ei_event_button_get_is_press", "ei_event_scroll_get_dx",
        "ei_event_scroll_get_dy", "ei_event_scroll_get_discrete_dx", "ei_event_scroll_get_discrete_dy",
        "ei_event_keyboard_get_key", "ei_event_keyboard_get_key_is_press"};
    void *slots[sizeof names / sizeof *names];
    void *lib = dlopen("libei.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!load_libei() || !lib || sizeof r != sizeof slots || !load(lib, names, slots, sizeof names / sizeof *names))
        return 0;
    memcpy(&r, slots, sizeof slots);
    return 1;
}

typedef struct {
    const Capture *capture;
    void *portal;
    int32_t box[4], width, height;  /* compositor zones; the desktop size the server uses */
    uint32_t activation;
    int active, stop, failed, pointer_known;
    int32_t x, y;                   /* pointer in desktop pixels, while pointer_known */
    double dx, dy, sx, sy;          /* motion and smooth scroll not yet sent */
} Taken;

static Taken *taken;  /* plat_pointer and plat_warp reach the session through this */

int ei_pointer(int32_t *x, int32_t *y)
{
    if (!taken || !taken->pointer_known)
        return 0;
    *x = taken->x;
    *y = taken->y;
    return 1;
}

void ei_warp(int32_t x, int32_t y)
{
    if (taken) {
        taken->x = x;
        taken->y = y;
    }
}

/* Hands input back where the server last put the pointer. */
static void give_back(Taken *t)
{
    double x = t->box[0] + (double)t->x * t->box[2] / t->width;
    double y = t->box[1] + (double)t->y * t->box[3] / t->height;
    portal_release(t->portal, t->activation, x, y);
    t->active = 0;
}

static int deliver(Taken *t, Event event)
{
    if (t->stop)
        return 0;
    int verdict = t->capture->event(event);
    t->stop = (verdict & CAPTURE_STOP) != 0;
    if (t->active && !(verdict & CAPTURE_ACTIVE))
        give_back(t);
    return verdict;
}

/* Brings the server home, unless it is home already (its client dropped); a toggle would leave. */
static void come_home(Taken *t)
{
    if (deliver(t, (Event){MOVE, 0, 0, 0}) & CAPTURE_ACTIVE) {
        deliver(t, (Event){KEY_DOWN, t->capture->hotkeys[0], 0, 0});
        deliver(t, (Event){KEY_UP, t->capture->hotkeys[0], 0, 0});
    }
}

/* The pointer hit an edge barrier: say so to the server as a push across that edge. */
static void activated(Taken *t, const PortalSignal *s)
{
    int32_t x = (int32_t)((s->x - t->box[0]) * t->width / t->box[2]);
    int32_t y = (int32_t)((s->y - t->box[1]) * t->height / t->box[3]);
    t->x = x < 0 ? 0 : x >= t->width ? t->width - 1 : x;
    t->y = y < 0 ? 0 : y >= t->height ? t->height - 1 : y;
    t->activation = s->activation;
    t->active = 1;
    t->dx = t->dy = t->sx = t->sy = 0;
    unsigned edge = s->barrier & 15;
    t->pointer_known = 1;
    deliver(t, (Event){MOVE, 0, edge == EDGE_LEFT ? -EDGE_PUSH : edge == EDGE_RIGHT ? EDGE_PUSH : 0,
                         edge == EDGE_TOP ? -EDGE_PUSH : edge == EDGE_BOTTOM ? EDGE_PUSH : 0});
    t->pointer_known = 0;
}

static void received(Taken *t, struct ei_event *event)
{
    switch (f.event_type(event)) {
        case EI_SEAT_ADDED:
            f.bind(f.event_seat(event), CAP_POINTER, CAP_KEYBOARD, CAP_SCROLL, CAP_BUTTON, (void *)NULL);
            break;
        case EI_DISCONNECT:
            fputs("Input capture portal: the compositor closed the connection\n", stderr);
            t->stop = t->failed = 1;
            break;
        case EI_POINTER_MOTION:
            t->dx += r.dx(event);
            t->dy += r.dy(event);
            break;
        case EI_FRAME: {
            int32_t dx = (int32_t)t->dx, dy = (int32_t)t->dy;
            t->dx -= dx;
            t->dy -= dy;
            if (t->active && (dx || dy))
                deliver(t, (Event){MOVE, 0, dx, dy});
            break;
        }
        case EI_BUTTON: {
            uint32_t b = r.button(event);
            if (t->active && b >= BTN_LEFT_CODE && b <= BTN_MIDDLE_CODE)
                deliver(t, (Event){r.button_press(event) ? BUTTON_DOWN : BUTTON_UP,
                                   (uint16_t)(b == BTN_LEFT_CODE ? 0 : b == BTN_RIGHT_CODE ? 1 : 2), 0, 0});
            break;
        }
        case EI_SCROLL_DISCRETE:  /* 120 per notch, positive down and right; wire is up and left */
            t->sx -= r.discrete_dx(event) / 120.0;
            t->sy -= r.discrete_dy(event) / 120.0;
            goto scroll;
        case EI_SCROLL_DELTA:     /* touchpads: logical pixels, 10 per notch as mutter sends wheels */
            t->sx -= r.scroll_dx(event) / 10.0;
            t->sy -= r.scroll_dy(event) / 10.0;
        scroll: {
            int32_t sx = (int32_t)t->sx, sy = (int32_t)t->sy;
            t->sx -= sx;
            t->sy -= sy;
            if (t->active && (sx || sy))
                deliver(t, (Event){SCROLL, 0, sx, sy});
            break;
        }
        case EI_KEY: {
            uint32_t code = r.key(event);
            uint16_t hid = code + 8 < 256 ? x11_to_hid[code + 8] : 0;
            if (t->active && hid)
                deliver(t, (Event){r.key_press(event) ? KEY_DOWN : KEY_UP, hid, 0, 0});
            break;
        }
    }
    f.event_unref(event);
}

/* The size the server goes by, which it asks plat_screen for as well. */
static void size_desktop(Taken *t)
{
    if (!plat_screen(&t->width, &t->height)) {
        t->width = t->box[2];
        t->height = t->box[3];
    }
}

int ei_capture(const Capture *capture)
{
    if (!load_receiver()) {
        fputs("No libei.so.1: install libei to share input from a Wayland desktop.\n", stderr);
        return 1;
    }
    Taken t = {.capture = capture};
    if (!capture->edges) {
        fputs("No screen placed next to this one: nothing to capture.\n", stderr);
        return 1;
    }
    if (!(t.portal = portal_open(capture->edges)))
        return 1;
    portal_bounds(t.portal, t.box);
    size_desktop(&t);
    if (t.box[2] <= 0 || t.box[3] <= 0 || t.width <= 0 || t.height <= 0) {
        fputs("Input capture portal: no screen to capture on\n", stderr);
        portal_close(t.portal);
        return 1;
    }
    struct ei *ei = r.new_receiver(NULL);
    int fd = portal_eis_fd(t.portal);
    if (!ei || fd < 0 || (f.configure_name(ei, "saakvm"), f.setup_backend_fd(ei, fd)) != 0) {
        fputs("Input capture portal: no EIS connection\n", stderr);
        if (ei)
            f.unref(ei);
        else if (fd >= 0)
            close(fd);
        portal_close(t.portal);
        return 1;
    }
    taken = &t;
    fputs("Capturing through the input capture portal.\n", stderr);
    long delay = capture->tick();
    while (delay >= 0 && !t.stop) {
        struct pollfd p[2] = {{f.get_fd(ei), POLLIN, 0}, {portal_fd(t.portal), POLLIN, 0}};
        if (poll(p, 2, delay > 1000 ? 1000 : (int)delay) < 0)
            break;  /* a signal: Ctrl-C or the GUI's Stop */
        PortalSignal s;
        while (!t.stop && portal_next(t.portal, &s)) {
            if (s.kind == PORTAL_ACTIVATED && !t.active)
                activated(&t, &s);
            else if (s.kind == PORTAL_DEACTIVATED && t.active) {
                t.active = 0;  /* the compositor took input back (e.g. Escape) */
                come_home(&t);
            } else if (s.kind == PORTAL_DISABLED || s.kind == PORTAL_ZONES) {
                if (t.active)
                    come_home(&t);  /* and gives the input back, which nobody said was taken */
                t.active = 0;
                if (portal_arm(t.portal)) {
                    portal_bounds(t.portal, t.box);  /* arming succeeds only with zones */
                    size_desktop(&t);
                } else
                    t.stop = t.failed = 1;
            }
        }
        f.dispatch(ei);
        struct ei_event *event;
        while ((event = f.get_event(ei)))
            received(&t, event);
        delay = capture->tick();
    }
    if (t.active)
        give_back(&t);
    taken = NULL;
    f.unref(ei);
    portal_close(t.portal);
    return t.failed;
}
