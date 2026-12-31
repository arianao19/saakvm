/* X11 backend (Linux, FreeBSD, OpenBSD, any X11R6 server): core Xlib plus
 * XTest. Capture grabs keyboard and pointer while forwarding and measures
 * motion against a warped centre point, so it needs no XInput2 or root. */
#define _POSIX_C_SOURCE 200809L

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#ifndef NO_XI2
#include <X11/extensions/XInput2.h>  /* raw motion: the server wakes us only when the mouse moves */
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "keymap.h"
#include "plat.h"

uint64_t plat_now_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        abort();
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static Display *open_display(void)
{
    Display *display = XOpenDisplay(NULL);
    /* A busy X server refuses some of a burst of new connections; it frees up within moments. */
    for (int tries = 0; !display && getenv("DISPLAY") && tries < 10; ++tries) {
        poll(NULL, 0, 200);
        display = XOpenDisplay(NULL);
    }
    int event, error, major, minor;
    if (!display) {
        fputs("Cannot open X display. Is DISPLAY set?\n", stderr);
        return NULL;
    }
    if (!XTestQueryExtension(display, &event, &error, &major, &minor)) {
        fputs("X server lacks the XTEST extension.\n", stderr);
        XCloseDisplay(display);
        return NULL;
    }
    return display;
}

/* ---- desktop ---- */

static Display *capturing;  /* the capture connection, for pointer and warp */
static Display *injecting;  /* the inject connection */

int plat_screen(int32_t *width, int32_t *height)
{
    Display *own = capturing ? capturing : injecting;
    Display *display = own ? own : XOpenDisplay(NULL);
    if (!display)
        return 0;
    /* DisplayWidth() keeps the size of when the connection opened; the root window is resized. */
    Window root;
    int x, y;
    unsigned w = 0, h = 0, border, depth;
    XGetGeometry(display, DefaultRootWindow(display), &root, &x, &y, &w, &h, &border, &depth);
    *width = (int32_t)w;
    *height = (int32_t)h;
    if (display != own)
        XCloseDisplay(display);
    return *width > 0 && *height > 0;
}

int plat_pointer(int32_t *x, int32_t *y)
{
    Window root, child;
    int rx, ry, wx, wy;
    unsigned mask;
    if (!capturing || !XQueryPointer(capturing, DefaultRootWindow(capturing), &root, &child,
                                     &rx, &ry, &wx, &wy, &mask))
        return 0;
    *x = rx;
    *y = ry;
    return 1;
}

void plat_warp(int32_t x, int32_t y)
{
    if (capturing)
        XWarpPointer(capturing, None, DefaultRootWindow(capturing), 0, 0, 0, 0, x, y);
}

/* ---- clipboard ---- */

/* The clipboard as target, by end: its size, 0 when the owner has no such form, more than size
 * when it does not fit, or -1 when the owner does not answer. */
static long convert(Display *d, Window w, const char *target, int format, void *buf, size_t size, uint64_t end)
{
    Atom prop = XInternAtom(d, "SAAKVM_CLIP", False);
    XConvertSelection(d, XInternAtom(d, "CLIPBOARD", False), XInternAtom(d, target, False), prop, w, CurrentTime);
    XFlush(d);
    XEvent e;
    while (!XCheckTypedWindowEvent(d, w, SelectionNotify, &e)) {
        if (plat_now_ms() >= end)
            return -1;
        struct pollfd fd = {ConnectionNumber(d), POLLIN, 0};
        poll(&fd, 1, 10);
    }
    if (e.xselection.property == None)
        return 0;
    long result = (long)size + 1;
    Atom type;
    int got;
    unsigned long n, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(d, w, prop, 0, (long)(size / 4 + 1), True, AnyPropertyType,
                           &type, &got, &n, &after, &data) == Success && data) {
        n *= format == 32 ? sizeof(long) : 1;  /* Xlib's idea of 32 bits */
        /* INCR (very large) transfers are not followed: the size cap is far below them. */
        if (type == XInternAtom(d, "INCR", False))
            after = 1;
        else if (got != format)
            n = after = 0;
        if (!after && n <= size) {
            memcpy(buf, data, n);
            result = (long)n;
        }
        XFree(data);
    }
    return result;
}

/* 1 when the clipboard has KDE's mark, which password managers set on every desktop, 0 when not,
 * -1 when the owner does not say. xclip gives its text as any target, so only a mark that is
 * listed counts. */
static int secret(Display *d, Window w, uint64_t end)
{
    static const char name[] = "x-kde-passwordManagerHint";
    Atom list[1024], mark = XInternAtom(d, name, False);
    char hint[6];
    int listed = 0;
    long n = convert(d, w, "TARGETS", 32, list, sizeof list, end);
    for (long i = 0; n <= (long)sizeof list && i < n / (long)sizeof *list; ++i)
        listed |= list[i] == mark;
    if (!listed)
        return n < 0 || n > (long)sizeof list ? -1 : 0;
    n = convert(d, w, name, 8, hint, sizeof hint, end);
    return n <= 0 ? -1 : n == 6 && !memcmp(hint, "secret", 6);
}

long plat_clip_get(void *context, char *buf, size_t size)
{
    Display *d = context ? context : capturing;
    if (!d)
        return -1;
    Atom clipboard = XInternAtom(d, "CLIPBOARD", False);
    Window owner = XGetSelectionOwner(d, clipboard);
    if (owner == None)
        return 0;
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
    /* The owner answers through the server; give a slow application half a second. */
    uint64_t end = plat_now_ms() + 500;
    int marked = secret(d, w, end);  /* first: an owner may let go once it gave the text */
    long n = marked ? 0 : convert(d, w, "UTF8_STRING", 8, buf, size, end);
    Window last = XGetSelectionOwner(d, clipboard);  /* another's text may be marked */
    XDestroyWindow(d, w);
    return marked < 0 || (last != owner && last != None) || n > (long)size ? -1 : n;
}

/* A requestor may vanish before the reply: BadWindow must not end the owner. */
static int ignore_error(Display *d, XErrorEvent *e)
{
    (void)d;
    (void)e;
    return 0;
}

static int lost_server(Display *d)
{
    (void)d;
    _exit(0);
}

/* Selections live in their owner: a detached child owns CLIPBOARD and serves
 * requests until another client takes it over. */
void plat_clip_set(void *context, const char *text, size_t size)
{
    (void)context;
    pid_t pid = fork();
    if (pid < 0)
        return;
    if (pid > 0) {
        waitpid(pid, NULL, 0);
        return;
    }
    if (fork() != 0)
        _exit(0);
    long open_max = sysconf(_SC_OPEN_MAX);
    for (int fd = 3; fd < (open_max > 0 && open_max < 65536 ? open_max : 1024); ++fd)
        close(fd);  /* the session socket must not outlive the parent here */
    int null = open("/dev/null", O_RDWR);  /* stderr may be the GUI's pipe: holding it hides the core's exit */
    for (int fd = 0; null >= 0 && fd < 3; ++fd)
        dup2(null, fd);
    signal(SIGTERM, SIG_DFL);  /* the core's handler only sets a flag nobody reads here */
    Display *d = XOpenDisplay(NULL);
    if (!d)
        _exit(1);
    XSetErrorHandler(ignore_error);
    XSetIOErrorHandler(lost_server);  /* the default calls exit(), running the parent's atexit work */
    Atom clipboard = XInternAtom(d, "CLIPBOARD", False), utf8 = XInternAtom(d, "UTF8_STRING", False);
    Atom targets = XInternAtom(d, "TARGETS", False);
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
    XSetSelectionOwner(d, clipboard, w, CurrentTime);
    if (XGetSelectionOwner(d, clipboard) != w)
        _exit(1);
    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type == SelectionClear)
            _exit(0);
        if (e.type != SelectionRequest)
            continue;
        XSelectionRequestEvent *r = &e.xselectionrequest;
        Atom property = r->property != None ? r->property : r->target;
        XSelectionEvent reply;
        memset(&reply, 0, sizeof reply);
        reply.type = SelectionNotify;
        reply.display = d;
        reply.requestor = r->requestor;
        reply.selection = r->selection;
        reply.target = r->target;
        reply.time = r->time;
        reply.property = None;
        if (r->target == targets) {
            Atom list[2] = {targets, utf8};  /* not STRING: that is Latin-1 and the text is UTF-8 */
            XChangeProperty(d, r->requestor, property, XA_ATOM, 32, PropModeReplace, (unsigned char *)list, 2);
            reply.property = property;
        } else if (r->target == utf8) {
            XChangeProperty(d, r->requestor, property, r->target, 8, PropModeReplace,
                            (const unsigned char *)text, (int)size);
            reply.property = property;
        }
        XSendEvent(d, r->requestor, False, 0, (XEvent *)&reply);
        XFlush(d);
    }
}

/* ---- capture ---- */

/* Without XInput2 the server polls the pointer this often while local (core X reports
 * motion only to grabs and windows under the pointer). */
enum { TRACK_MS = 8 };

/* Returns the XInput opcode after selecting raw motion on the root, or -1. */
static int watch_motion(Display *display)
{
#ifndef NO_XI2
    /* 2.1 delivers raw events while another client holds a grab (an open menu); an older
     * server answers with what it has. */
    int opcode, event, error, major = 2, minor = 1;
    if (!XQueryExtension(display, "XInputExtension", &opcode, &event, &error)
        || XIQueryVersion(display, &major, &minor) != Success)
        return -1;
    unsigned char bits[XIMaskLen(XI_RawMotion)] = {0};
    XIEventMask mask = {XIAllMasterDevices, (int)sizeof bits, bits};
    XISetMask(bits, XI_RawMotion);
    if (XISelectEvents(display, DefaultRootWindow(display), &mask, 1) != Success)
        return -1;
    return opcode;
#else
    (void)display;
    return -1;
#endif
}

typedef struct {
    Display *display;
    Window root;
    int width, height;  /* of the root window */
    int grabbed, centre_x, centre_y, ref_x, ref_y;
    unsigned long warp;  /* serial of the pending centre warp, 0 when none */
    uint8_t down[256];  /* by X keycode, to tell repeats from presses */
} Grab;

/* Parks the pointer in the middle, where it can move any way. */
static void recentre(Grab *g)
{
    g->centre_x = g->width / 2;
    g->centre_y = g->height / 2;
    g->warp = NextRequest(g->display);
    XWarpPointer(g->display, None, g->root, 0, 0, 0, 0, g->centre_x, g->centre_y);
}

static void grab(Grab *g)
{
    int keyboard = XGrabKeyboard(g->display, g->root, False, GrabModeAsync, GrabModeAsync, CurrentTime);
    int pointer = XGrabPointer(g->display, g->root, False,
                               ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                               GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
    if (keyboard != GrabSuccess || pointer != GrabSuccess) {
        XUngrabKeyboard(g->display, CurrentTime);
        XUngrabPointer(g->display, CurrentTime);
        return;
    }
    Window root, child;
    int wx, wy;
    unsigned mask;
    XQueryPointer(g->display, g->root, &root, &child, &g->ref_x, &g->ref_y, &wx, &wy, &mask);
    recentre(g);
    g->grabbed = 1;
}

static void ungrab(Grab *g)
{
    XUngrabKeyboard(g->display, CurrentTime);
    XUngrabPointer(g->display, CurrentTime);
    g->grabbed = 0;
    memset(g->down, 0, sizeof g->down);  /* releases now go elsewhere; a stale bit turns the next press into a repeat */
}

static Event translate(Grab *g, XEvent *x)
{
    switch (x->type) {
        case KeyPress: case KeyRelease: {
            unsigned code = x->xkey.keycode & 0xFF;
            uint16_t hid = x11_to_hid[code];
            int press = x->type == KeyPress, repeat = press && g->down[code];
            g->down[code] = (uint8_t)press;
            if (!hid)
                return (Event){0};
            return (Event){repeat ? KEY_REPEAT : press ? KEY_DOWN : KEY_UP, hid, 0, 0};
        }
        case ButtonPress: case ButtonRelease: {
            unsigned button = x->xbutton.button;
            int press = x->type == ButtonPress;
            if (button >= 4 && button <= 7)  /* wheel: one step per press */
                return press ? (Event){SCROLL, 0, button == 6 ? 1 : button == 7 ? -1 : 0,
                                       button == 4 ? 1 : button == 5 ? -1 : 0} : (Event){0};
            if (button < 1 || button > 3)
                return (Event){0};
            /* X buttons 1, 2, 3 are left, middle, right; the wire uses left, right, middle. */
            static const uint16_t wire[4] = {0, 0, 2, 1};
            return (Event){press ? BUTTON_DOWN : BUTTON_UP, wire[button], 0, 0};
        }
        case MotionNotify: {
            if (!g->grabbed)
                return (Event){0};
            /* Events queued before the server ran our warp are relative to the previous
             * event, not the centre; the serial tells which side of the warp they are. */
            if (g->warp && x->xmotion.serial >= g->warp) {
                g->ref_x = g->centre_x;
                g->ref_y = g->centre_y;
                g->warp = 0;
            }
            int dx = x->xmotion.x_root - g->ref_x, dy = x->xmotion.y_root - g->ref_y;
            g->ref_x = x->xmotion.x_root;
            g->ref_y = x->xmotion.y_root;
            if (!dx && !dy)
                return (Event){0};  /* our own warp back to the centre */
            /* Recentre only once the pointer has wandered half way to the nearest edge: a warp
             * per event doubles the X traffic, and no single event moves that far. */
            int slack = (g->centre_x < g->centre_y ? g->centre_x : g->centre_y) / 2;
            if (!g->warp && (abs(g->ref_x - g->centre_x) > slack || abs(g->ref_y - g->centre_y) > slack))
                recentre(g);
            return (Event){MOVE, 0, dx, dy};
        }
        default:
            return (Event){0};
    }
}

static int grab_failed;

static int note_error(Display *d, XErrorEvent *e)
{
    (void)d;
    grab_failed |= e->error_code == BadAccess;
    return 0;
}

static void hotkeys(Grab *g, const Capture *capture, int on)
{
    for (int i = 0; i < 2; ++i) {
        unsigned code = capture->hotkeys[i] ? hid_to_x11[capture->hotkeys[i] & 0xFF] : 0;
        if (!code)
            continue;
        if (on) {
            /* Another client holding the key answers BadAccess, fatal under the default handler. */
            int (*old)(Display *, XErrorEvent *) = XSetErrorHandler(note_error);
            grab_failed = 0;
            XGrabKey(g->display, (int)code, AnyModifier, g->root, False, GrabModeAsync, GrabModeAsync);
            XSync(g->display, False);
            XSetErrorHandler(old);
            if (grab_failed)
                fprintf(stderr, "Hotkey (HID 0x%x) is grabbed by another program; it will not work.\n",
                        (unsigned)capture->hotkeys[i]);
        } else
            XUngrabKey(g->display, (int)code, AnyModifier, g->root);
    }
}

int plat_capture(const Capture *capture)
{
    Grab g;
    memset(&g, 0, sizeof g);
    if (!(g.display = open_display()))
        return 1;
    g.root = DefaultRootWindow(g.display);
    XSelectInput(g.display, g.root, StructureNotifyMask);  /* before the size is read: none is missed */
    capturing = g.display;
    int32_t width = 0, height = 0;
    plat_screen(&width, &height);
    g.width = width;
    g.height = height;
    Bool detectable;
    XkbSetDetectableAutoRepeat(g.display, True, &detectable);
    hotkeys(&g, capture, 1);
    XSync(g.display, False);
    struct pollfd fd = {ConnectionNumber(g.display), POLLIN, 0};
    int32_t last_x = 0, last_y = 0;
    int resync = 0, moved = 1;
    double push_x = 0, push_y = 0;  /* raw motion since the last read: the hand still moves at an edge */
    int raw = capture->track_pointer ? watch_motion(g.display) : -1;
    plat_pointer(&last_x, &last_y);
    long delay = capture->tick();
    int failed = 0;
    while (delay >= 0) {
        int32_t px = last_x, py = last_y;
        int32_t dx = 0, dy = 0;
        Window root, child;
        int rx, ry, wx, wy;
        unsigned mask;
        int look = capture->track_pointer && !g.grabbed && (raw < 0 || moved);
        if (look)
            moved = 0;
        if (look && XQueryPointer(g.display, g.root, &root, &child, &rx, &ry, &wx, &wy, &mask)) {
            px = rx;
            py = ry;
            dx = px - last_x;
            dy = py - last_y;
            /* X stops the pointer at the screen edge; the raw motion says it is still pushed. */
            if (!dx && !dy) {
                dx = px >= g.width - 1 && push_x > 0 ? 1 : px <= 0 && push_x < 0 ? -1 : 0;
                dy = py >= g.height - 1 && push_y > 0 ? 1 : py <= 0 && push_y < 0 ? -1 : 0;
            }
            push_x = push_y = 0;
            if (mask & (Button1Mask | Button2Mask | Button3Mask)) {
                last_x = px;  /* a drag on this screen never crosses; X sends no button events to us here */
                last_y = py;
                dx = dy = 0;
            }
        }
        if (dx || dy) {
            Event move = {MOVE, 0, dx, dy};
            last_x = px;
            last_y = py;
            int verdict = capture->event(move);
            if (verdict & CAPTURE_STOP)
                break;
            if (verdict & CAPTURE_ACTIVE)
                grab(&g);
            delay = capture->tick();
            XFlush(g.display);
            continue;
        }
        if (resync && !g.grabbed) {
            plat_pointer(&last_x, &last_y);  /* measure from where the grab left the pointer */
            resync = 0;
        }
        if (!XPending(g.display)) {
            long wait = delay > 1000 ? 1000 : delay;
            if (capture->track_pointer && raw < 0 && !g.grabbed && wait > TRACK_MS)
                wait = TRACK_MS;
            int ready = poll(&fd, 1, (int)wait);
            if (ready < 0 && errno == EINTR)
                ready = 0;
            if (ready < 0) {
                failed = 1;
                break;
            }
            if (!ready) {
                delay = capture->tick();
                continue;
            }
            if (fd.revents & (POLLERR | POLLHUP)) {
                failed = 1;
                break;
            }
        }
        while (delay >= 0 && XPending(g.display)) {
            XEvent x;
            XNextEvent(g.display, &x);
            if (x.type == GenericEvent && x.xcookie.extension == raw) {
                moved = 1;  /* position is read once the queue is drained */
#ifndef NO_XI2
                if (!g.grabbed && XGetEventData(g.display, &x.xcookie)) {
                    const XIRawEvent *r = x.xcookie.data;
                    const double *v = r->raw_values;
                    for (int a = 0; a < 2 && a < r->valuators.mask_len * 8; ++a)
                        if (XIMaskIsSet(r->valuators.mask, a))
                            *(a ? &push_y : &push_x) += *v++;
                    XFreeEventData(g.display, &x.xcookie);
                }
#endif
                continue;
            }
            if (x.type == ConfigureNotify && x.xconfigure.window == g.root) {
                g.width = x.xconfigure.width;
                g.height = x.xconfigure.height;
                continue;
            }
            Event event = translate(&g, &x);
            if (!event.kind && x.type != KeyPress)
                continue;
            int verdict = capture->event(event);
            if (verdict & CAPTURE_STOP) {
                delay = -1;
                break;
            }
            if ((verdict & CAPTURE_ACTIVE) && !g.grabbed)
                grab(&g);
            else if (!(verdict & CAPTURE_ACTIVE) && g.grabbed
                     && !g.down[hid_to_x11[capture->hotkeys[0] & 0xFF]]) {
                /* Not while the toggle key is down: its repeats would arrive as new presses. */
                ungrab(&g);
                resync = 1;
            }
            delay = capture->tick();
        }
        XFlush(g.display);
    }
    if (g.grabbed)
        ungrab(&g);
    hotkeys(&g, capture, 0);
    capturing = NULL;
    XCloseDisplay(g.display);
    return failed;
}

/* ---- injection ---- */

void *plat_inject_open(void)
{
    return injecting = open_display();
}

void plat_inject_close(void *context)
{
    injecting = NULL;
    XCloseDisplay(context);
}

int plat_inject(void *context, Event input)
{
    Display *display = context;
    switch (input.kind) {
        case KEY_REPEAT:
            return 1;  /* the server autorepeats XTest-held keys itself */
        case KEY_DOWN: case KEY_UP: {
            unsigned code = hid_to_x11[input.code & 0xFF];
            if (!code)
                return 1;  /* no such key in this server's keymap */
            XTestFakeKeyEvent(display, code, input.kind != KEY_UP, CurrentTime);
            break;
        }
        case BUTTON_DOWN: case BUTTON_UP: {
            static const unsigned x_button[3] = {1, 3, 2};
            XTestFakeButtonEvent(display, x_button[input.code], input.kind == BUTTON_DOWN, CurrentTime);
            break;
        }
        case MOVE:
            XTestFakeRelativeMotionEvent(display, input.x, input.y, CurrentTime);
            break;
        case ABS:
            XTestFakeMotionEvent(display, -1, input.x, input.y, CurrentTime);
            break;
        case SCROLL: {
            /* Wheel buttons: 4 up, 5 down, 6 left, 7 right, one click per step. */
            int steps[2] = {input.y, input.x};
            unsigned buttons[2][2] = {{5, 4}, {7, 6}};
            for (int axis = 0; axis < 2; ++axis) {
                int n = steps[axis] < 0 ? -steps[axis] : steps[axis];
                unsigned button = buttons[axis][steps[axis] > 0];
                for (int i = 0; i < n && i < 32; ++i) {
                    XTestFakeButtonEvent(display, button, True, CurrentTime);
                    XTestFakeButtonEvent(display, button, False, CurrentTime);
                }
            }
            break;
        }
        default:
            return 1;
    }
    XFlush(display);
    return 1;
}
