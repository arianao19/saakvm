/* evdev + uinput backend (Linux; FreeBSD with evdev/uinput). Works under any
 * Wayland compositor, X11 or the text console, because it sits below them:
 * capture reads /dev/input/event* and takes EVIOCGRAB while forwarding;
 * injection writes to a virtual /dev/uinput device. Needs read access to
 * the event devices and write access to /dev/uinput (input group or udev). */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/input.h>
#include <linux/uinput.h>
#else
#include <dev/evdev/input.h>
#include <dev/evdev/uinput.h>
#endif
/* The arrow-key macros collide with wire.h event kinds; keys go through keymap tables instead. */
#undef KEY_UP
#undef KEY_DOWN

#include "ei.h"
#include "keymap.h"
#include "plat.h"

#define DEVICE_NAME "saakvm virtual input"

uint64_t plat_now_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        abort();
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

/* X11 keycodes are evdev codes + 8, so the X11 tables serve evdev too. */
static uint16_t evdev_to_hid(unsigned code)
{
    return code + 8 < 256 ? x11_to_hid[code + 8] : 0;
}

static unsigned hid_to_evdev(uint16_t hid)
{
    unsigned code = hid_to_x11[hid & 0xFF];
    return code >= 8 ? code - 8 : 0;
}

#define BITS(n) (((n) + 8 * sizeof(unsigned long) - 1) / (8 * sizeof(unsigned long)))
static int has_bit(const unsigned long *bits, unsigned bit)
{
    return (bits[bit / (8 * sizeof *bits)] >> (bit % (8 * sizeof *bits))) & 1;
}

/* ---- capture ---- */

enum { MAX_DEVICES = 32, RESCAN_MS = 2000 };

typedef struct {
    struct pollfd fds[MAX_DEVICES];
    unsigned node[MAX_DEVICES];     /* N of /dev/input/eventN */
    int count, grabbed, want_grab;
    int32_t dx, dy;
    uint8_t dropping[MAX_DEVICES];  /* kernel queue overflowed: skip to the next SYN_REPORT */
} Inputs;

static int is_open(const Inputs *in, unsigned node)
{
    for (int i = 0; i < in->count; ++i)
        if (in->fds[i].fd >= 0 && in->node[i] == node)
            return 1;
    return 0;
}

/* Keyboards (have KEY_A) and pointers (have REL_X), excluding our own uinput device. Called
 * again later, it adds what was plugged in since. */
static int open_inputs(Inputs *in)
{
    DIR *dir = opendir("/dev/input");
    struct dirent *entry;
    if (!dir)
        return 0;
    while ((entry = readdir(dir))) {
        char path[300], name[256] = "";
        unsigned node;
        int slot = 0;
        while (slot < in->count && in->fds[slot].fd >= 0)
            ++slot;
        if (slot == MAX_DEVICES)
            break;
        if (sscanf(entry->d_name, "event%u", &node) != 1 || is_open(in, node))
            continue;
        snprintf(path, sizeof path, "/dev/input/%s", entry->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long keys[BITS(KEY_MAX + 1)] = {0}, rels[BITS(REL_MAX + 1)] = {0};
        ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
        ioctl(fd, EVIOCGBIT(EV_REL, sizeof rels), rels);
        if (strcmp(name, DEVICE_NAME) == 0 || !(has_bit(keys, KEY_A) || has_bit(rels, REL_X))) {
            close(fd);
            continue;
        }
        if (in->grabbed)
            ioctl(fd, EVIOCGRAB, (void *)1L);
        in->fds[slot] = (struct pollfd){fd, POLLIN, 0};
        in->node[slot] = node;
        in->dropping[slot] = 0;
        in->count += slot == in->count;
    }
    closedir(dir);
    return in->count;
}

static void set_grab(Inputs *in, int on)
{
    for (int i = 0; i < in->count; ++i)
        if (in->fds[i].fd >= 0)
            ioctl(in->fds[i].fd, EVIOCGRAB, (void *)(long)on);
    in->grabbed = on;
}

/* Asks the kernel rather than counting events: a count drifts after SYN_DROPPED or an
 * unplug with a key held, and then the grab never comes. */
static int any_pressed(const Inputs *in)
{
    for (int i = 0; i < in->count; ++i) {
        unsigned long keys[BITS(KEY_MAX + 1)] = {0};
        if (in->fds[i].fd < 0 || ioctl(in->fds[i].fd, EVIOCGKEY(sizeof keys), keys) < 0)
            continue;
        for (size_t k = 0; k < sizeof keys / sizeof *keys; ++k)
            if (keys[k])
                return 1;
    }
    return 0;
}

static Event translate(Inputs *in, const struct input_event *e)
{
    if (e->type == EV_KEY) {
        int down = e->value != 0;
        if (e->code == BTN_LEFT || e->code == BTN_RIGHT || e->code == BTN_MIDDLE)
            return e->value == 2 ? (Event){0}
                 : (Event){down ? BUTTON_DOWN : BUTTON_UP,
                           e->code == BTN_LEFT ? 0 : e->code == BTN_RIGHT ? 1 : 2, 0, 0};
        uint16_t hid = evdev_to_hid(e->code);
        if (!hid)
            return (Event){0};
        return (Event){e->value == 2 ? KEY_REPEAT : down ? KEY_DOWN : KEY_UP, hid, 0, 0};
    }
    if (e->type == EV_REL) {
        if (e->code == REL_X)
            in->dx += e->value;
        else if (e->code == REL_Y)
            in->dy += e->value;
        else if (e->code == REL_WHEEL)
            return (Event){SCROLL, 0, 0, e->value};
        else if (e->code == REL_HWHEEL)
            return (Event){SCROLL, 0, -e->value, 0};
        return (Event){0};
    }
    if (e->type == EV_SYN && e->code == SYN_REPORT && (in->dx || in->dy)) {
        Event move = {MOVE, 0, in->dx, in->dy};
        in->dx = in->dy = 0;
        return move;
    }
    return (Event){0};
}

/* Hands event to the core; returns the delay until its next tick, -1 to stop. */
static long deliver(Inputs *in, const Capture *capture, Event event)
{
    int verdict = capture->event(event);
    if (verdict & CAPTURE_STOP)
        return -1;
    in->want_grab = (verdict & CAPTURE_ACTIVE) != 0;
    return capture->tick();
}

int plat_capture(const Capture *capture)
{
    Inputs in;
    memset(&in, 0, sizeof in);
    if (!open_inputs(&in)) {
        if (getenv("WAYLAND_DISPLAY"))
            return ei_capture(capture);
        fputs("No readable keyboard or mouse in /dev/input. Join the input group.\n", stderr);
        return 1;
    }
    long delay = capture->tick();
    int failed = 0;
    struct stat dir;
    time_t changed = stat("/dev/input", &dir) == 0 ? dir.st_mtime : 0;
    uint64_t looked = plat_now_ms();
    int scans = 0;
    while (delay >= 0) {
        if (plat_now_ms() - looked >= RESCAN_MS) {
            looked = plat_now_ms();
            if (stat("/dev/input", &dir) == 0 && dir.st_mtime != changed) {
                changed = dir.st_mtime;
                scans = 3;  /* udev grants access a moment after the node appears */
            }
            if (scans && scans--)
                open_inputs(&in);
        }
        int ready = poll(in.fds, (nfds_t)in.count, delay > 1000 ? 1000 : (int)delay);
        if (ready < 0 && errno != EINTR) {
            failed = 1;
            break;
        }
        if (ready <= 0) {
            delay = capture->tick();
            continue;
        }
        for (int i = 0; i < in.count && delay >= 0; ++i) {
            if (in.fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(in.fds[i].fd);
                in.fds[i].fd = -1;  /* unplugged; poll ignores negative fds */
                delay = deliver(&in, capture, (Event){RESET, 0, 0, 0});  /* releases it had queued are gone */
                continue;
            }
            if (!(in.fds[i].revents & POLLIN))
                continue;
            struct input_event events[64];
            ssize_t got = read(in.fds[i].fd, events, sizeof events);
            for (ssize_t k = 0; k < got / (ssize_t)sizeof *events; ++k) {
                const struct input_event *e = &events[k];
                Event event;
                if (e->type == EV_SYN && e->code == SYN_DROPPED) {
                    in.dropping[i] = 1;
                    in.dx = in.dy = 0;
                    continue;
                }
                /* Events were lost, maybe a key release: the packet is incomplete, so drop it
                 * and release everything held (Documentation/input/event-codes.rst). */
                if (!in.dropping[i]) {
                    event = translate(&in, e);
                } else if (e->type == EV_SYN && e->code == SYN_REPORT) {
                    in.dropping[i] = 0;
                    event = (Event){RESET, 0, 0, 0};
                } else {
                    continue;
                }
                if (!event.kind)
                    continue;
                if ((delay = deliver(&in, capture, event)) < 0)
                    break;
            }
        }
        /* Grab only once every key is up, or the compositor keeps a key it saw pressed stuck. */
        if (in.want_grab != in.grabbed && (!in.want_grab || !any_pressed(&in)))
            set_grab(&in, in.want_grab);
    }
    set_grab(&in, 0);
    for (int i = 0; i < in.count; ++i)
        if (in.fds[i].fd >= 0)
            close(in.fds[i].fd);
    return failed;
}

/* ---- desktop ---- */

static int32_t desktop_w, desktop_h;  /* what plat_screen last said; ABS from the server is in it */

/* Kernel input cannot see the desktop: SAAKVM_SCREEN=WxH, else the first connected
 * DRM output's preferred mode (Linux sysfs). */
int plat_screen(int32_t *width, int32_t *height)
{
    const char *given = getenv("SAAKVM_SCREEN");
    long w = 0, h = 0;
    if (given && sscanf(given, "%ldx%ld", &w, &h) == 2 && w > 0 && h > 0 && w <= 65535 && h <= 65535) {
        desktop_w = *width = (int32_t)w;
        desktop_h = *height = (int32_t)h;
        return 1;
    }
    DIR *dir = opendir("/sys/class/drm");
    struct dirent *entry;
    while (dir && (entry = readdir(dir))) {
        char path[512], line[64] = "";
        snprintf(path, sizeof path, "/sys/class/drm/%s/status", entry->d_name);
        FILE *file = fopen(path, "r");
        if (!file)
            continue;
        int connected = fgets(line, sizeof line, file) && strncmp(line, "connected", 9) == 0;
        fclose(file);
        snprintf(path, sizeof path, "/sys/class/drm/%s/modes", entry->d_name);
        if (!connected || !(file = fopen(path, "r")))
            continue;
        int ok = fgets(line, sizeof line, file) && sscanf(line, "%ldx%ld", &w, &h) == 2;
        fclose(file);
        if (ok && w > 0 && h > 0 && w <= 65535 && h <= 65535) {
            closedir(dir);
            desktop_w = *width = (int32_t)w;
            desktop_h = *height = (int32_t)h;
            return 1;
        }
    }
    if (dir)
        closedir(dir);
    return 0;
}

/* Wayland exposes neither; the server integrates deltas instead. */
int plat_pointer(int32_t *x, int32_t *y)
{
    return ei_pointer(x, y);
}

void plat_warp(int32_t x, int32_t y)
{
    ei_warp(x, y);
}

/* ---- clipboard: Wayland has no clipboard without a surface; wl-clipboard has one ---- */

/* The clipboard as type, by end: its size, 0 when there is no such form, more than size when it
 * does not fit, or -1 when the owner does not answer. */
static long paste(const char *type, char *buf, size_t size, uint64_t end)
{
    /* fork rather than popen: a hung selection owner hangs wl-paste, which must be killable. */
    int out[2];
    if (pipe(out) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        dup2(out[1], 1);
        if (null >= 0)
            dup2(null, 2);
        execlp("wl-paste", "wl-paste", "--no-newline", "--type", type, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    if (pid < 0) {
        close(out[0]);
        return -1;
    }
    size_t n = 0;
    int more = 0, done = 0;
    while (!done) {
        uint64_t now = plat_now_ms();
        struct pollfd fd = {out[0], POLLIN, 0};
        int ready = now < end ? poll(&fd, 1, (int)(end - now)) : 0;
        if (ready < 0 && errno == EINTR)
            continue;
        char spare;
        ssize_t got = ready <= 0 ? -1 : n < size ? read(out[0], buf + n, size - n) : read(out[0], &spare, 1);
        if (got < 0 && ready > 0 && errno == EINTR)
            continue;
        if (got > 0 && n == size)
            more = done = 1;
        else if (got > 0)
            n += (size_t)got;
        else
            done = got == 0 ? 1 : 2;  /* 2: timed out or failed */
    }
    close(out[0]);
    if (done == 2 || more)
        kill(pid, SIGKILL);
    int status = -1;  /* reads as failure if waitpid cannot reap */
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (more)
        return (long)size + 1;
    return done == 2 ? -1 : WIFEXITED(status) && WEXITSTATUS(status) == 0 ? (long)n : 0;
}

long plat_clip_get(void *context, char *buf, size_t size)
{
    (void)context;
    if (!getenv("WAYLAND_DISPLAY"))
        return -1;
    uint64_t end = plat_now_ms() + 500;
    /* KDE's mark, which password managers set on every desktop. First: an owner may let go once
     * it gave the text. */
    char hint[6];
    long n = paste("x-kde-passwordManagerHint", hint, sizeof hint, end);
    if (n < 0 || (n == 6 && !memcmp(hint, "secret", 6)))
        return n < 0 ? -1 : 0;
    n = paste("text", buf, size, end);
    return n > (long)size ? -1 : n;
}

void plat_clip_set(void *context, const char *text, size_t size)
{
    (void)context;
    if (!getenv("WAYLAND_DISPLAY"))
        return;
    FILE *pipe = popen("wl-copy --type text/plain 2>/dev/null", "w");
    if (!pipe)
        return;
    fwrite(text, 1, size, pipe);
    pclose(pipe);
}

typedef struct {
    int fd, abs_fd;  /* abs_fd: absolute pointer for ABS, created on first use */
    int32_t width, height;  /* the desktop abs_fd was made for */
    void *ei;        /* libei instead of uinput: Wayland without access to /dev/uinput */
} Uinput;

static int emit_raw(int fd, unsigned type, unsigned code, int value)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = (unsigned short)type;
    e.code = (unsigned short)code;
    e.value = value;
    return write(fd, &e, sizeof e) == (ssize_t)sizeof e;
}

/* Absolute axes plus buttons classify as an absolute mouse (like a VM tablet) under libinput. */
static int open_absolute(Uinput *u)
{
    int32_t width, height;
    if (!plat_screen(&width, &height))
        return 0;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return 0;
    int ok = ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0 && ioctl(fd, UI_SET_EVBIT, EV_ABS) == 0
          && ioctl(fd, UI_SET_EVBIT, EV_SYN) == 0 && ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) == 0
          && ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT) == 0 && ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE) == 0
          && ioctl(fd, UI_SET_ABSBIT, ABS_X) == 0 && ioctl(fd, UI_SET_ABSBIT, ABS_Y) == 0;
    struct uinput_user_dev dev;
    memset(&dev, 0, sizeof dev);
    snprintf(dev.name, UINPUT_MAX_NAME_SIZE, "%s pointer", DEVICE_NAME);
    dev.id.bustype = BUS_VIRTUAL;
    dev.absmax[ABS_X] = width - 1;
    dev.absmax[ABS_Y] = height - 1;
    ok = ok && write(fd, &dev, sizeof dev) == (ssize_t)sizeof dev && ioctl(fd, UI_DEV_CREATE) == 0;
    if (!ok) {
        close(fd);
        return 0;
    }
    u->abs_fd = fd;
    u->width = width;
    u->height = height;
    return 1;
}

/* uinput when writable: kernel-level and no prompt. Otherwise libei through the
 * RemoteDesktop portal on Wayland, or $LIBEI_SOCKET when set (it wins, for tests). */
void *plat_inject_open(void)
{
    void *ei = getenv("LIBEI_SOCKET") ? ei_open() : NULL;
    int fd = ei ? -1 : open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    int error = errno;
    if (!ei && fd < 0 && getenv("WAYLAND_DISPLAY"))
        ei = ei_open();
    if (ei) {
        Uinput *u = malloc(sizeof *u);
        if (!u) {
            ei_close(ei);
            return NULL;
        }
        *u = (Uinput){-1, -1, 0, 0, ei};
        return u;
    }
    if (fd < 0) {
        fprintf(stderr, "Cannot open /dev/uinput: %s. Load uinput and grant access.\n", strerror(error));
        return NULL;
    }
    int ok = ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0 && ioctl(fd, UI_SET_EVBIT, EV_REL) == 0
          && ioctl(fd, UI_SET_EVBIT, EV_SYN) == 0;
    for (unsigned code = 1; ok && code < 256; ++code)
        ok = ioctl(fd, UI_SET_KEYBIT, code) == 0;
    ok = ok && ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) == 0 && ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT) == 0
         && ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE) == 0;
    static const unsigned rels[] = {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL};
    for (size_t i = 0; ok && i < sizeof rels / sizeof *rels; ++i)
        ok = ioctl(fd, UI_SET_RELBIT, rels[i]) == 0;
    /* The legacy setup write works on every kernel with uinput, unlike UI_DEV_SETUP (4.5+). */
    struct uinput_user_dev dev;
    memset(&dev, 0, sizeof dev);
    snprintf(dev.name, UINPUT_MAX_NAME_SIZE, DEVICE_NAME);
    dev.id.bustype = BUS_VIRTUAL;
    ok = ok && write(fd, &dev, sizeof dev) == (ssize_t)sizeof dev && ioctl(fd, UI_DEV_CREATE) == 0;
    Uinput *u = ok ? malloc(sizeof *u) : NULL;
    if (!u) {
        fputs("Cannot create uinput device.\n", stderr);
        close(fd);
        return NULL;
    }
    u->fd = fd;
    u->abs_fd = -1;
    u->ei = NULL;
    /* Made up front where the size is known: a compositor needs a moment to adopt a device. */
    open_absolute(u);
    return u;
}


void plat_inject_close(void *context)
{
    Uinput *u = context;
    if (u->ei) {
        ei_close(u->ei);
        free(u);
        return;
    }
    if (u->abs_fd >= 0) {
        ioctl(u->abs_fd, UI_DEV_DESTROY);
        close(u->abs_fd);
    }
    ioctl(u->fd, UI_DEV_DESTROY);
    close(u->fd);
    free(u);
}

int plat_inject(void *context, Event input)
{
    Uinput *u = context;
    if (u->ei) {
        if (input.kind == KEY_DOWN || input.kind == KEY_UP || input.kind == KEY_REPEAT)
            if (!(input.code = (uint16_t)hid_to_evdev(input.code)))
                return 1;
        if (input.kind == ABS)
            ei_desktop(u->ei, desktop_w, desktop_h);
        return ei_inject(u->ei, input);
    }
    int ok = 1;
    switch (input.kind) {
        case KEY_DOWN: case KEY_UP: case KEY_REPEAT: {
            unsigned code = hid_to_evdev(input.code);
            if (!code)
                return 1;
            ok = emit_raw(u->fd, EV_KEY, code, input.kind == KEY_UP ? 0 : input.kind == KEY_DOWN ? 1 : 2);
            break;
        }
        case BUTTON_DOWN: case BUTTON_UP: {
            static const unsigned buttons[3] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
            ok = emit_raw(u->fd, EV_KEY, buttons[input.code], input.kind == BUTTON_DOWN);
            break;
        }
        case MOVE:
            ok = (!input.x || emit_raw(u->fd, EV_REL, REL_X, input.x))
              && (!input.y || emit_raw(u->fd, EV_REL, REL_Y, input.y));
            break;
        case ABS:
            /* The axes of a device are fixed once it exists: another desktop size takes another. */
            if (u->abs_fd >= 0 && (u->width != desktop_w || u->height != desktop_h)) {
                ioctl(u->abs_fd, UI_DEV_DESTROY);
                close(u->abs_fd);
                u->abs_fd = -1;
            }
            if (u->abs_fd < 0 && !open_absolute(u))
                return 0;
            return emit_raw(u->abs_fd, EV_ABS, ABS_X, input.x) && emit_raw(u->abs_fd, EV_ABS, ABS_Y, input.y)
                && emit_raw(u->abs_fd, EV_SYN, SYN_REPORT, 0);
        case SCROLL:
            ok = (!input.y || emit_raw(u->fd, EV_REL, REL_WHEEL, input.y))
              && (!input.x || emit_raw(u->fd, EV_REL, REL_HWHEEL, -input.x));
            break;
        default:
            return 1;
    }
    return ok && emit_raw(u->fd, EV_SYN, SYN_REPORT, 0);
}
