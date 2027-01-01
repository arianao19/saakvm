#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700  /* glibc shows realpath() only with XSI */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/resource.h>
#include <sys/select.h>
#endif
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <direct.h>
#include <io.h>
typedef long suseconds_t;  /* type of Winsock timeval.tv_usec */
#define mkdir(path, mode) _mkdir(path)
#define fsync _commit
#define O_NOFOLLOW 0
/* MSVCRT rename() refuses to replace an existing file. */
#define rename(from, to) (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1)
#define SEPARATOR '\\'
#else
#define SEPARATOR '/'
#endif

#include "config.h"
#include "keymap.h"
#include "net.h"
#include "plat.h"
#include "monocypher.h"
#include "wire.h"

#define SAAKVM_VERSION "0.1.0"  /* the release workflow checks this against the tag */

/* Active network transport; -1 means stdio mode. */
static int link_fd = -1;
static Session link_session;

static volatile sig_atomic_t stopped;
static int answer_pings;  /* client: echo each server PING so the server sees us alive */

static void stop(int signo)
{
    (void)signo;
    stopped = 1;
}

/* SAAKVM_PARENT names the GUI that started us: if it dies, input sharing must not go on headless. */
#ifdef _WIN32
static HANDLE parent;
static void watch_parent(void)
{
    if (parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0)
        stopped = 1;
}
#else
static long parent;
static void watch_parent(void)
{
    if (parent && (long)getppid() != parent)
        stopped = 1;
}
#endif

#ifdef _WIN32
/* Ctrl-C, Ctrl-Break and console close arrive on a thread of their own. */
static BOOL WINAPI console_stop(DWORD type)
{
    stop((int)type);
    /* On a closed console Windows ends the process as soon as this returns, or after 5 s; main
     * returns well before that and lets go of held input first. */
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT)
        Sleep(INFINITE);
    return TRUE;
}
#endif

/* Watchdog: release held input after 1 s of silence, end the session after 5 s. */
enum { SECOND_MS = 1000, SILENCE_LIMIT = 5, HOLD_BEAT_MS = 125, IDLE_BEAT_MS = 1000 };

/* FNV-1a; tells clipboard texts apart without keeping or comparing them. */
static uint64_t text_hash(const uint8_t *data, size_t size)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ data[i]) * UINT64_C(1099511628211);
    return hash ^ size;
}

/* Client clipboard: what the server sent, and the text present when the pointer arrived. */
static struct {
    uint8_t in[CLIP_MAX], out[CLIP_MAX];
    uint32_t size, used;
    int receiving, entered;
    uint64_t baseline;
} clip;

/* Hotkeys as HID usages; 0 disables quit. */
static uint16_t toggle_key = 0x41, quit_key = 0x45;

static int ignore(void *context, Event event)
{
    (void)context;
    (void)event;
    return 1;
}

static int holding(const Held *held)
{
    for (size_t i = 0; i < sizeof held->keys; ++i)
        if (held->keys[i])
            return 1;
    return held->buttons[0] | held->buttons[1] | held->buttons[2];
}

static int put_frame(const uint8_t frame[FRAME_SIZE])
{
    if (link_fd >= 0) {
        uint8_t record[RECORD_SIZE];
        return seal(&link_session, record, frame) && send_all(link_fd, record, RECORD_SIZE);
    }
    return write(STDOUT_FILENO, frame, FRAME_SIZE) == (ssize_t)FRAME_SIZE;
}

/* ---- sender: `saakvm send` to a pipe ---- */

#ifndef _WIN32
static struct {
    Held held;
    uint64_t next_beat;
    int active, failed;
} sender;

static int transmit(Event event)
{
    uint8_t frame[FRAME_SIZE];
    encode(frame, event);
    if (!put_frame(frame)) {
        sender.failed = 1;
        sender.active = 0;
        return 0;
    }
    int was = holding(&sender.held);
    apply(&sender.held, event, ignore, NULL);
    /* Fast heartbeat only while the peer holds our keys or buttons; idle links wake once a second. */
    if (!was && holding(&sender.held))
        sender.next_beat = plat_now_ms() + HOLD_BEAT_MS;
    return 1;
}

static int decide(Event event)
{
    int key = event.kind >= KEY_DOWN && event.kind <= KEY_REPEAT;
    if (key && (event.code == toggle_key || (quit_key && event.code == quit_key))) {
        if (event.kind != KEY_DOWN)
            return CAPTURE_SWALLOW;
        if (event.code == quit_key) {
            transmit((Event){RESET, 0, 0, 0});
            return CAPTURE_SWALLOW | CAPTURE_STOP;
        }
        if (!transmit((Event){RESET, 0, 0, 0}))
            return CAPTURE_STOP;
        sender.active = !sender.active;
        return CAPTURE_SWALLOW;
    }
    if (!sender.active)
        return 0;
    if (!event.kind)
        return CAPTURE_SWALLOW;  /* a key or button we cannot name still belongs to the peer */
    return transmit(event) ? CAPTURE_SWALLOW : CAPTURE_STOP;
}

static int on_event(Event event)
{
    int verdict = decide(event);
    return sender.active && !(verdict & CAPTURE_STOP) ? verdict | CAPTURE_ACTIVE : verdict;
}

static long on_tick(void)
{
    watch_parent();
    if (stopped || sender.failed) {
        if (!sender.failed)
            transmit((Event){RESET, 0, 0, 0});
        return -1;
    }
    uint64_t now = plat_now_ms();
    if (now >= sender.next_beat) {
        if (!transmit((Event){PING, 0, 0, 0}))
            return -1;
        sender.next_beat = now + (holding(&sender.held) ? HOLD_BEAT_MS : IDLE_BEAT_MS);
    }
    return (long)(sender.next_beat - now);
}
#endif

static void announce(void)
{
    int toggle = 0, quit = 0;
    for (int i = 1; i <= 24; ++i) {
        if (hid_fkey(i) == toggle_key)
            toggle = i;
        if (quit_key && hid_fkey(i) == quit_key)
            quit = i;
    }
    if (quit)
        fprintf(stderr, "Local control active. F%d toggles forwarding. F%d exits.\n", toggle, quit);
    else
        fprintf(stderr, "Local control active. F%d toggles forwarding. Ctrl-C exits.\n", toggle);
}

#ifndef _WIN32
static int run_sender(void)
{
    Capture capture = {on_event, on_tick, {toggle_key, quit_key}, 0, 0};
    memset(&sender, 0, sizeof sender);
    announce();
    int result = plat_capture(&capture) || sender.failed;
    if (result)
        fputs("Capture or transport stopped. Local input restored.\n", stderr);
    return result;
}

/* stdio modes need select() on pipes, which Winsock cannot do. */
static int send_input(void)
{
    struct stat output;
    int flags = fcntl(STDOUT_FILENO, F_GETFL);
    if (flags < 0 || fstat(STDOUT_FILENO, &output) < 0 || !S_ISFIFO(output.st_mode)
        || fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK) < 0) {
        fputs("send requires a pipe on stdout\n", stderr);
        return 1;
    }
    return run_sender();
}
#endif

/* ---- receiver ---- */

#ifndef _WIN32
static int report(void *context, Event input)
{
    (void)context;
    /* Flushed per event so a reader on a pipe sees it live. */
    return printf("%u %u %ld %ld\n", (unsigned)input.kind,
                  (unsigned)input.code, (long)input.x, (long)input.y) > 0 && fflush(stdout) == 0;
}
#endif

/* A record (or a stdio frame) read in part: TCP may hold its rest back for a retransmission. */
static uint8_t partial[RECORD_SIZE];
static size_t partial_used;

/* Idle, as on a pipe before its first frame, waits without a deadline; the watchdog starts at the first byte. */
static int read_frame(uint8_t out[FRAME_SIZE], int idle)
{
    int fd = link_fd >= 0 ? link_fd : STDIN_FILENO;
    size_t size = link_fd >= 0 ? RECORD_SIZE : FRAME_SIZE;
    uint8_t *target = partial;
    uint64_t started = plat_now_ms();
    size_t used = partial_used;
    while (used < size && !stopped
           && ((idle && !used) || plat_now_ms() - started < SECOND_MS)) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_ADD(fd, &ready);
        /* Sleep until data or the deadline; idle waits are capped so a signal racing select() is seen within 1 s. */
        uint64_t elapsed = plat_now_ms() - started;
        uint64_t left = idle && !used ? SECOND_MS : elapsed < SECOND_MS ? SECOND_MS - elapsed : 0;
        /* +1 ms rounds up; carry it so tv_usec stays below 1 s (BSD select() fails with EINVAL otherwise). */
        uint64_t wait_us = left * 1000 + 1000;
        struct timeval timeout = {(time_t)(wait_us / 1000000), (suseconds_t)(wait_us % 1000000)};
        int available = select(fd + 1, &ready, NULL, NULL, &timeout);
        watch_parent();
#ifdef _WIN32
        if (available < 0)  /* Winsock reports through WSAGetLastError, never EINTR in errno */
            return -1;
#endif
        if (available < 0 && errno != EINTR)
            return -1;
        if (available <= 0)
            continue;
#ifdef _WIN32
        ssize_t count = recv((SOCKET)fd, (char *)target + used, (int)(size - used), 0);
#else
        ssize_t count = read(fd, target + used, size - used);
#endif
#ifndef _WIN32
        if (count < 0 && errno == EINTR)
            continue;
#endif
        if (count <= 0)
            return count == 0 && !used ? 0 : -1;
        if (idle && !used)
            started = plat_now_ms();
        used += (size_t)count;
    }
    /* -2 is silence, also inside a record: the bytes read so far wait for the rest. */
    partial_used = used == size ? 0 : used;
    if (used != size)
        return stopped ? 0 : -2;
    if (link_fd < 0)
        memcpy(out, partial, FRAME_SIZE);
    else if (!open_record(&link_session, out, partial))
        return -1;
    return 1;
}

/* Client: only text copied while the pointer was here goes back, as in Barrier. */
static int client_clipboard(Event event, void *context)
{
    if (event.kind == CLIP) {
        clip.size = (uint32_t)event.x;
        clip.used = 0;
        clip.receiving = 1;
    } else if (event.kind == CLIP_DATA && clip.receiving) {
        uint32_t left = clip.size - clip.used;
        unpack(clip.in + clip.used, left, event);
        clip.used += left < 8 ? left : 8;
    } else if (event.kind == ABS && !clip.entered) {
        long n = plat_clip_get(context, (char *)clip.out, CLIP_MAX);
        clip.baseline = n >= 0 ? text_hash(clip.out, (size_t)n) : 0;
        clip.entered = 1;
    } else if (event.kind == RESET && clip.entered) {
        clip.entered = 0;
        long n = plat_clip_get(context, (char *)clip.out, CLIP_MAX);
        uint64_t hash = n > 0 ? text_hash(clip.out, (size_t)n) : clip.baseline;
        if (hash != clip.baseline) {
            uint8_t frame[FRAME_SIZE];
            encode(frame, (Event){CLIP, 0, (int32_t)n, 0});
            if (!put_frame(frame))
                return 0;
            for (long at = 0; at < n && !stopped; at += 8) {
                Event part = {CLIP_DATA, 0, 0, 0};
                pack(&part, clip.out + at, (size_t)(n - at));
                encode(frame, part);
                if (!put_frame(frame))
                    return 0;
            }
            clip.baseline = hash;
        }
    }
    if (clip.receiving && clip.used == clip.size) {
        clip.receiving = 0;
        if (text_valid(clip.in, clip.size))
            plat_clip_set(context, (const char *)clip.in, clip.size);
        clip.baseline = text_hash(clip.in, clip.size);
    }
    return 1;
}

/* Client: echo each PING. A long transfer (a clipboard on a slow link) holds them back for
 * longer than the server's silence limit, so while frames arrive, one goes out a second anyway. */
static int echo(Event event, uint64_t *echoed)
{
    uint64_t now = plat_now_ms();
    if (event.kind != PING && now - *echoed < SECOND_MS)
        return 1;
    *echoed = now;
    uint8_t frame[FRAME_SIZE];
    encode(frame, (Event){PING, 0, 0, 0});
    return put_frame(frame);
}

/* Client: what the last HELLO said, and when the screen was last looked at. */
static struct {
    uint16_t length;
    int32_t width, height;
    uint64_t looked;
} hello;

enum { LOOK_MS = 2000 };

/* Monitors come and go and resolutions change. One we cannot say keeps the size we said last. */
static int screen_changed(void)
{
    int32_t width, height;
    if (!plat_screen(&width, &height) || (width == hello.width && height == hello.height)
        || width > SCREEN_MAX || height > SCREEN_MAX)
        return 0;
    hello.width = width;
    hello.height = height;
    return 1;
}

/* A server too old to take a second HELLO drops us, and we return with the new size. */
static int tell_screen(void)
{
    uint64_t now = plat_now_ms();
    if (now - hello.looked < LOOK_MS)
        return 1;
    hello.looked = now;
    if (!screen_changed())
        return 1;
    uint8_t frame[FRAME_SIZE];
    encode(frame, (Event){HELLO, hello.length, hello.width, hello.height});
    return put_frame(frame);
}

static int receive_stream(Emit emit, void *context)
{
    Held held;
    memset(&held, 0, sizeof held);
    uint8_t frame[FRAME_SIZE];
    Event event;
    /* A server that finished the handshake owes a PING within 2 s; a pipe may wait for its writer. */
    int status, first = link_fd < 0, silent = 0;
    const char *why = "release failed";
    uint64_t echoed = plat_now_ms();
    partial_used = 0;
    clip.receiving = clip.entered = 0;  /* a broken session can leave both set */
    while ((status = read_frame(frame, first)) != 0) {
        if (status == -2) {
            /* Release held input after 1 s of silence but keep the session for Wi-Fi stalls. */
            if (!release(&held, emit, context) || ++silent >= SILENCE_LIMIT) {
                why = silent >= SILENCE_LIMIT ? "timeout, peer silent" : "release failed";
                status = -1;
                break;
            }
            continue;
        }
        if (status < 0) {
            why = "stream broken or not authentic";
            break;
        }
        first = 0;
        silent = 0;
        why = !decode(&event, frame)                                          ? "invalid frame"
              : !apply(&held, event, emit, context)                           ? "injection failed"
              : answer_pings && !echo(event, &echoed)                         ? "reply failed"
              : answer_pings && event.kind == PING && !tell_screen()          ? "reply failed"
              : answer_pings && !client_clipboard(event, context)             ? "clipboard reply failed"
                                                                              : NULL;
        if (why) {
            status = -1;
            break;
        }
    }
    if (!release(&held, emit, context) || status < 0) {
        fprintf(stderr, "Input session ended: %s.\n", why ? why : "release failed");
        return 1;
    }
    return 0;
}

#ifndef _WIN32
static int receive_input(void)
{
    void *context = plat_inject_open();
    if (!context)
        return 1;
    int result = receive_stream(plat_inject, context);
    plat_inject_close(context);
    return result;
}
#endif

static void key_error(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 && errno == ENOENT)
        fprintf(stderr, "cannot load key %s: no such file (make one with: saakvm keygen %s)\n", path, path);
    else
        fprintf(stderr, "cannot load key %s: it must be a 32-byte file only you can read\n", path);
}

static int keygen(const char *path)
{
    errno = 0;
    if (!key_generate(path)) {
        fprintf(stderr, "cannot generate key %s: %s\n", path, errno ? strerror(errno) : "no randomness");
        return 1;
    }
    return 0;
}

/* ---- server: many clients placed on a grid around this screen ---- */

enum { PENDING_MAX = 32, HANDSHAKE_MS = 2000, HANDSHAKE_GRACE_MS = 500, BURST_MS = 100, ACCEPT_MS = 2, BUSY_TICK_MS = 10, IDLE_TICK_MS = 100, ALL_BEAT_MS = 2000,
       LEFT_MS = 10000 };
enum { KEYS, TAG, GREETING, RUNNING };  /* client states */

typedef struct {
    int fd, state, cell;  /* cell: index in the layout, -1 = not placed */
    Session session;
    uint8_t tag[TAG_SIZE], in[48], from[16];  /* from: its address */
    size_t used, name_used;
    uint64_t since, seen;
    char name[NAME_BYTES + 1];
    int32_t width, height;
    int resized;         /* since the last beat to all, which says so */
    uint64_t clip_hash;  /* text this client holds, valid when clip_has */
    int clip_has;
} Client;

static struct {
    const Config *config;
    uint8_t psk[KEY_SIZE];
    int listener, count, active, last;  /* active/last: client index, -1 = this screen */
    int left;                           /* the client the pointer last left, -1 = none */
    uint64_t left_at;
    unsigned local_buttons;             /* held on this screen: a drag here stays here */
    unsigned mods;                      /* HID modifiers 0xE0-0xE7 held on the keyboard */
    Client client[SCREENS];
    int32_t x, y, width, height;        /* pointer on the active screen; local desktop */
    int guarded;                        /* an edge needs a push: it came over one, or a drag goes on */
    int32_t push_x, push_y;             /* how far it was pushed on at an edge, up to EDGE_PUSH */
    Held held;                          /* input held on the active client */
    /* Clipboard: the current text, this computer's text when the pointer arrived here,
     * one incoming transfer, and one outgoing queue (big texts must not block input). */
    uint8_t clip[CLIP_MAX], scratch[CLIP_MAX], incoming[CLIP_MAX];
    uint32_t clip_size, in_size, in_used;
    uint64_t clip_hash, local_hash;
    int clip_known, in_from, q_client;
    uint8_t queue[(CLIP_MAX / 8 + 4096) * RECORD_SIZE];  /* a full text plus input sent while it drains */
    size_t q_head, q_tail;
    uint64_t next_all, next_active, due; /* due: earliest work; ticks before it return at once */
    uint64_t full_since;  /* no place for a peer, and one waits; 0: none waits */
} server;

static void drop(int i, const char *why)
{
    Client *c = &server.client[i];
    if (server.q_client == i)
        server.q_head = server.q_tail = 0;
    if (server.in_from == i)
        server.in_from = -1;
    if (c->state == RUNNING)
        fprintf(stderr, "client %s left (%s)\n", c->name, why);
    if (server.active == i) {
        server.active = -1;
        server.mods = 0;  /* as in enter(): their release here may go unseen */
        memset(&server.held, 0, sizeof server.held);
        fputs("pointer on server\n", stderr);
    }
    if (server.last == i)
        server.last = -1;
    if (server.left == i)
        server.left = -1;
    net_close(c->fd);
    crypto_wipe(c, sizeof *c);
    c->fd = -1;
}

/* Moves unsent records to the front so space already sent is reused. */
static void compact(void)
{
    memmove(server.queue, server.queue + server.q_head, server.q_tail - server.q_head);
    server.q_tail -= server.q_head;
    server.q_head = 0;
}

/* Sends what the socket takes now; the rest waits for the next tick. */
static int flush(void)
{
    if (server.q_tail == server.q_head)
        return 1;
    int i = server.q_client;
    long n = net_send_some(server.client[i].fd, server.queue + server.q_head, server.q_tail - server.q_head);
    if (n < 0) {
        drop(i, "gone");
        return 0;
    }
    server.q_head += (size_t)n;
    if (server.q_head == server.q_tail)
        server.q_head = server.q_tail = 0;
    return 1;
}

static int send_to(int i, Event event)
{
    uint8_t frame[FRAME_SIZE], record[RECORD_SIZE];
    encode(frame, event);
    if (!seal(&server.client[i].session, record, frame)) {
        drop(i, "seal");
        return 0;
    }
    /* Records are counter-sealed: while a queue is draining, later ones must follow it. */
    if (server.q_tail != server.q_head && server.q_client == i) {
        if (server.q_tail + RECORD_SIZE > sizeof server.queue)
            compact();
        if (server.q_tail + RECORD_SIZE > sizeof server.queue) {
            drop(i, "stalled");
            return 0;
        }
        memcpy(server.queue + server.q_tail, record, RECORD_SIZE);
        server.q_tail += RECORD_SIZE;
        return flush() && server.client[i].fd >= 0;
    }
    if (server.q_tail == server.q_head) {
        /* A full socket is no stalled client: Windows takes a whole queue in one send and is
         * full after it, and a slow link drains that slowly. What it does not take waits. */
        long n = net_send_some(server.client[i].fd, record, RECORD_SIZE);
        if (n >= 0 && n < RECORD_SIZE) {
            memcpy(server.queue, record + n, RECORD_SIZE - (size_t)n);
            server.q_head = 0;
            server.q_tail = RECORD_SIZE - (size_t)n;
            server.q_client = i;
            server.due = 0;
        }
        if (n >= 0)
            return 1;
    } else if (net_send_now(server.client[i].fd, record, RECORD_SIZE))
        return 1;
    drop(i, "stalled or gone");
    return 0;
}

/* Gives client i the current clipboard unless it already has it. */
static void push_clip(int i)
{
    Client *c = &server.client[i];
    if (!server.clip_known || (c->clip_has && c->clip_hash == server.clip_hash))
        return;
    /* One queue: a client still draining a previous text is reconnected (it does so itself). */
    if (server.q_tail != server.q_head && server.q_client != i)
        drop(server.q_client, "clipboard queue busy");
    size_t need = (2 + server.clip_size / 8) * RECORD_SIZE;
    if (server.q_tail + need > sizeof server.queue)
        compact();
    if (server.q_tail + need > sizeof server.queue) {
        drop(i, "clipboard queue full");
        return;
    }
    server.q_client = i;
    Event part = {CLIP, 0, (int32_t)server.clip_size, 0};
    for (uint32_t at = 0;; at += 8) {
        uint8_t frame[FRAME_SIZE];
        encode(frame, part);
        if (!seal(&c->session, server.queue + server.q_tail, frame)) {
            drop(i, "seal");
            return;
        }
        server.q_tail += RECORD_SIZE;
        if (at >= server.clip_size)
            break;
        part.kind = CLIP_DATA;
        pack(&part, server.clip + at, server.clip_size - at);
    }
    c->clip_hash = server.clip_hash;
    c->clip_has = 1;
    flush();
    server.due = 0;  /* keep draining from the next tick */
}

/* Makes text the current clipboard and hands it to the screen with the pointer. */
static void clip_now(const uint8_t *text, uint32_t size, uint64_t hash)
{
    memcpy(server.clip, text, size);
    server.clip_size = size;
    server.clip_hash = hash;
    server.clip_known = 1;
    if (server.active >= 0)
        push_clip(server.active);
    else if (server.local_hash != hash) {
        plat_clip_set(NULL, (const char *)server.clip, size);
        server.local_hash = hash;
    }
}

/* The pointer can go to client i. */
static int placed(int i)
{
    const Client *c = &server.client[i];
    return c->fd >= 0 && c->state == RUNNING && c->cell >= 0;
}

/* Client at grid cell gx,gy: index, -2 for this screen, -1 for none. */
static int screen_at(int gx, int gy)
{
    if (!gx && !gy)
        return -2;
    for (int i = 0; i < server.count; ++i) {
        if (!placed(i))
            continue;
        const Screen *s = &server.config->screen[server.client[i].cell];
        if (s->x == gx && s->y == gy)
            return i;
    }
    return -1;
}

static int dragging(void)
{
    return server.held.buttons[0] | server.held.buttons[1] | server.held.buttons[2] || server.local_buttons;
}

/* Hands the pointer to target (-1 = this screen) at x,y on it. */
static void enter(int target, int32_t x, int32_t y)
{
    if (server.active >= 0) {
        /* Out of the way, or two pointers look alike in use. At the right edge an arrow shows
         * one pixel; not in a corner, where the OS may act on it. A drag there would go along. */
        int i = server.active;
        Event aside = {ABS, 0, server.client[i].width - 1, server.client[i].height / 2};
        if ((dragging() || send_to(i, aside)) && send_to(i, (Event){RESET, 0, 0, 0}))
            memset(&server.held, 0, sizeof server.held);
    }
    if (server.active < 0 && target >= 0) {
        /* Text copied here while the pointer was here becomes the current clipboard. */
        long n = plat_clip_get(NULL, (char *)server.scratch, CLIP_MAX);
        uint64_t hash = n > 0 ? text_hash(server.scratch, (size_t)n) : server.local_hash;
        if (hash != server.local_hash) {
            memcpy(server.clip, server.scratch, (size_t)n);
            server.clip_size = (uint32_t)n;
            server.clip_hash = server.local_hash = hash;
            server.clip_known = 1;
        }
    }
    if (server.active >= 0) {
        server.left = server.active;
        server.left_at = plat_now_ms();
    }
    server.active = target;
    server.local_buttons = 0;  /* a release the backend missed must not pin the pointer */
    server.x = x;
    server.y = y;
    server.guarded = 1;
    if (target < 0) {
        server.mods = 0;  /* X11 cannot see local keys: a release here would go unseen */
        plat_warp(x, y);
        if (server.clip_known && server.local_hash != server.clip_hash) {
            plat_clip_set(NULL, (const char *)server.clip, server.clip_size);
            server.local_hash = server.clip_hash;
        }
        fputs("pointer on server\n", stderr);
        return;
    }
    server.last = target;
    push_clip(target);
    if (server.client[target].fd >= 0 && send_to(target, (Event){ABS, 0, x, y}))
        fprintf(stderr, "pointer on %s\n", server.client[target].name);
    /* Shift held while crossing must shift the first key there; its release follows as usual. */
    for (int bit = 0; bit < 8; ++bit) {
        Event down = {KEY_DOWN, (uint16_t)(0xE0 + bit), 0, 0};
        if (server.mods & 1u << bit && send_to(target, down))
            apply(&server.held, down, ignore, NULL);
    }
}

static int32_t clamp(int32_t value, int32_t low, int32_t high)
{
    return value < low ? low : value > high ? high : value;
}

/* Crossing an edge needs a neighbour there. */
static int cross(int dx, int dy)
{
    int gx = 0, gy = 0;
    int32_t w = server.width, h = server.height;
    if (server.active >= 0) {
        const Client *c = &server.client[server.active];
        gx = server.config->screen[c->cell].x;
        gy = server.config->screen[c->cell].y;
        w = c->width;
        h = c->height;
    }
    int target = screen_at(gx + dx, gy + dy);
    if (target == -1)
        return 0;
    int32_t tw = target < 0 ? server.width : server.client[target].width;
    int32_t th = target < 0 ? server.height : server.client[target].height;
    /* Keep the relative position along the edge. */
    int32_t x = dx ? (dx > 0 ? 0 : tw - 1) : (int32_t)((int64_t)server.x * tw / w);
    int32_t y = dy ? (dy > 0 ? 0 : th - 1) : (int32_t)((int64_t)server.y * th / h);
    enter(target == -2 ? -1 : target, clamp(x, 0, tw - 1), clamp(y, 0, th - 1));
    return 1;
}

/* A move by "by" that ends at edge -1, 1 or none (0): the direction to cross in, or 0. Moves
 * along the edge are part of a push. */
static int pushed(int32_t *push, int edge, int32_t by)
{
    if (*push * edge <= 0)
        *push = 0;
    if (edge)
        *push = clamp(*push + by, -EDGE_PUSH, EDGE_PUSH);
    return (edge < 0 ? by < 0 : by > 0) && *push * edge >= (server.guarded ? EDGE_PUSH : 1) ? edge : 0;
}

static int near_edge(int32_t at, int32_t size)
{
    return at < EDGE_PUSH || at >= size - EDGE_PUSH;
}

static void server_move(Event event)
{
    int from_edge = near_edge(server.x, server.active < 0 ? server.width : server.client[server.active].width)
                 || near_edge(server.y, server.active < 0 ? server.height : server.client[server.active].height);
    int32_t w = server.width, h = server.height;
    if (server.active < 0) {
        /* Backends that cannot read the pointer integrate deltas; clamping resyncs at edges. */
        if (!plat_pointer(&server.x, &server.y)) {
            server.x = clamp(server.x + event.x, 0, w - 1);
            server.y = clamp(server.y + event.y, 0, h - 1);
        }
    } else {
        w = server.client[server.active].width;
        h = server.client[server.active].height;
        server.x += event.x;
        server.y += event.y;
    }
    /* A drag stays on its screen, and letting go at an edge is not leaving. */
    int drag = dragging();
    if (drag || !from_edge)
        server.guarded = drag;
    int dx = pushed(&server.push_x, drag ? 0 : server.x <= 0 ? -1 : server.x >= w - 1, event.x);
    int dy = pushed(&server.push_y, drag ? 0 : server.y <= 0 ? -1 : server.y >= h - 1, event.y);
    if ((dx && cross(dx, 0)) || (dy && cross(0, dy)))
        return;
    if (server.active >= 0) {
        server.x = clamp(server.x, 0, w - 1);
        server.y = clamp(server.y, 0, h - 1);
        send_to(server.active, (Event){ABS, 0, server.x, server.y});
    }
}

static int server_decide(Event event)
{
    int key = event.kind >= KEY_DOWN && event.kind <= KEY_REPEAT;
    if (key && (event.code == toggle_key || (quit_key && event.code == quit_key))) {
        if (event.kind != KEY_DOWN)
            return CAPTURE_SWALLOW;
        if (event.code == quit_key)
            return CAPTURE_SWALLOW | CAPTURE_STOP;
        if (server.active >= 0) {
            enter(-1, server.width / 2, server.height / 2);
            return CAPTURE_SWALLOW;
        }
        /* Back to the last client; before any crossing, to the first placed one. */
        int to = server.last;
        if (to < 0 || !placed(to))
            for (to = 0; to < server.count && !placed(to); ++to)
                ;
        if (to < server.count)
            enter(to, server.client[to].width / 2, server.client[to].height / 2);
        return CAPTURE_SWALLOW;
    }
    if (event.kind == MOVE) {
        server_move(event);
        return server.active >= 0 ? CAPTURE_SWALLOW : 0;
    }
    if (server.active < 0 && event.kind == RESET)
        server.local_buttons = 0;  /* the backend lost events; its button state is unknown */
    if (event.kind == RESET)
        server.mods = 0;
    if ((event.kind == KEY_DOWN || event.kind == KEY_UP) && event.code >= 0xE0 && event.code <= 0xE7)
        server.mods = event.kind == KEY_DOWN ? server.mods | 1u << (event.code - 0xE0)
                                             : server.mods & ~(1u << (event.code - 0xE0));
    if (server.active < 0 && (event.kind == BUTTON_DOWN || event.kind == BUTTON_UP) && event.code < 3)
        server.local_buttons = event.kind == BUTTON_DOWN ? server.local_buttons | 1u << event.code
                                                         : server.local_buttons & ~(1u << event.code);
    if (server.active < 0)
        return 0;
    if (!event.kind)
        return CAPTURE_SWALLOW;  /* a key or button we cannot name still belongs to the peer */
    int i = server.active;
    if (send_to(i, event)) {
        int was = holding(&server.held);
        apply(&server.held, event, ignore, NULL);
        if (!was && holding(&server.held)) {
            server.next_active = plat_now_ms() + HOLD_BEAT_MS;
            if (server.next_active < server.due)
                server.due = server.next_active;
        }
    }
    return CAPTURE_SWALLOW;
}

static int server_event(Event event)
{
    int verdict = server_decide(event);
    return server.active >= 0 && !(verdict & CAPTURE_STOP) ? verdict | CAPTURE_ACTIVE : verdict;
}

/* The size of client i's screen changed; the pointer, if there, stays on it. */
static void resize(int i, Event event)
{
    Client *c = &server.client[i];
    c->resized |= c->width != event.x || c->height != event.y;
    c->width = event.x;
    c->height = event.y;
    if (server.active == i) {
        server.x = clamp(server.x, 0, c->width - 1);
        server.y = clamp(server.y, 0, c->height - 1);
    }
}

/* A HELLO and its NAME frames identify the client and place it on the grid. */
static void greet(int i, Event event)
{
    Client *c = &server.client[i];
    if (event.kind == HELLO && !c->width) {
        c->width = event.x;
        c->height = event.y;
        c->name[event.code] = '\0';
        c->name_used = 0;
        memset(c->name, 0, event.code);
        c->tag[0] = (uint8_t)event.code;  /* tag is spent; reuse it for the name length */
        return;
    }
    size_t length = c->tag[0];
    if (event.kind != NAME || !c->width || event.code != c->name_used) {
        drop(i, "bad greeting");
        return;
    }
    unpack((uint8_t *)c->name + c->name_used, length - c->name_used, event);
    c->name_used += 8;
    if (c->name_used < length)
        return;
    if (!config_name_ok(c->name)) {
        drop(i, "bad name");
        return;
    }
    for (int j = 0; j < server.count; ++j)
        if (j != i && server.client[j].fd >= 0 && server.client[j].state == RUNNING
            && strcmp(server.client[j].name, c->name) == 0) {
            int was_last = server.last == j;
            drop(j, "replaced by a new connection");
            if (was_last)
                server.last = i;
        }
    c->cell = -1;
    for (int s = 0; s < server.config->screens; ++s)
        if (strcmp(server.config->screen[s].name, c->name) == 0)
            c->cell = s;
    c->state = RUNNING;
    if (c->cell >= 0)
        fprintf(stderr, "client %s connected %ldx%ld at %d,%d\n", c->name, (long)c->width, (long)c->height,
                server.config->screen[c->cell].x, server.config->screen[c->cell].y);
    else
        fprintf(stderr, "client %s connected %ldx%ld, not placed\n", c->name, (long)c->width, (long)c->height);
}

/* Only the screen the user copied on may set the clipboard: the one the pointer is on, or just
 * left. That one hears of it only behind a queued text, up to 7 s on a slow link, and its own
 * text is given 4 KB/s; without an end it could overwrite what is copied here at any time. */
static int may_copy(int i, uint32_t size, uint64_t now)
{
    return i == server.active || (i == server.left && now - server.left_at <= LEFT_MS + size / 4);
}

/* Returns 1 when the client still has unread records (read again soon). */
static int client_input(int i, uint64_t now)
{
    Client *c = &server.client[i];
    /* A peer that never lets the socket drain must not starve local input and the other clients. */
    for (int records = 0; records < 256; ++records) {
        size_t want = c->state == KEYS ? 32 : c->state == TAG ? TAG_SIZE : RECORD_SIZE;
        long n = net_recv(c->fd, c->in + c->used, want - c->used);
        if (n < 0) {
            drop(i, "closed");
            return 0;
        }
        if (!n)
            return 0;
        c->seen = now;
        c->used += (size_t)n;
        if (c->used < want)
            continue;
        c->used = 0;
        if (c->state == KEYS) {
            uint8_t reply[48];
            if (!handshake_answer(&c->session, c->tag, reply, server.psk, c->in)
                || !net_send_now(c->fd, reply, sizeof reply)) {
                drop(i, "handshake");
                return 0;
            }
            c->state = TAG;
        } else if (c->state == TAG) {
            if (crypto_verify16(c->in, c->tag) != 0) {
                drop(i, "wrong key");
                return 0;
            }
            c->state = GREETING;
        } else {
            uint8_t frame[FRAME_SIZE];
            Event event;
            if (!open_record(&c->session, frame, c->in) || !decode(&event, frame)) {
                drop(i, "bad record");
                return 0;
            }
            if (c->state == GREETING)
                greet(i, event);
            else if (event.kind == HELLO)
                resize(i, event);
            else if (event.kind == CLIP) {
                if (may_copy(i, 0, now)) {  /* others are ignored, not dropped (races) */
                    server.in_from = i;
                    server.in_size = (uint32_t)event.x;
                    server.in_used = 0;
                }
            } else if (event.kind == CLIP_DATA && server.in_from == i && !may_copy(i, server.in_size, now)) {
                server.in_from = -1;
            } else if (event.kind == CLIP_DATA && server.in_from == i) {
                uint32_t left = server.in_size - server.in_used;
                unpack(server.incoming + server.in_used, left, event);
                server.in_used += left < 8 ? left : 8;
            } else if (event.kind != PING && event.kind != CLIP_DATA)
                drop(i, "unexpected frame");
            if (c->fd >= 0 && server.in_from == i && server.in_used == server.in_size) {
                uint64_t hash = text_hash(server.incoming, server.in_size);
                server.in_from = -1;
                c->clip_hash = hash;
                c->clip_has = 1;
                if (text_valid(server.incoming, server.in_size))
                    clip_now(server.incoming, server.in_size, hash);
            }
            if (c->fd < 0)
                return 0;
        }
    }
    return 1;
}

/* Peers that have not proven the key get few slots. When they are full, picks the one that gives
 * way to a peer from an address, or -1: come back later. The address with the most pays, so one
 * that floods cannot lock the others out; among equals the oldest goes, once it has had time. */
static int make_room(const int *pending, int count, const uint8_t from[16], uint64_t now)
{
    int victim = -1, most = 0, own = 0;
    for (int i = 0; i < count; ++i) {
        const Client *c = &server.client[pending[i]];
        int held = 0;
        for (int k = 0; k < count; ++k)
            held += !memcmp(server.client[pending[k]].from, c->from, sizeof c->from);
        own += !memcmp(c->from, from, sizeof c->from);
        if (held > most || (held == most && c->since < server.client[victim].since)) {
            most = held;
            victim = pending[i];
        }
    }
    return most > own + 1 || (count && now - server.client[victim].since >= HANDSHAKE_GRACE_MS) ? victim : -1;
}

static long server_tick(void)
{
    uint64_t now = plat_now_ms();
    if (stopped) {
        if (server.active >= 0)
            send_to(server.active, (Event){RESET, 0, 0, 0});
        return -1;
    }
    watch_parent();
    /* Backends tick after every input event; between deadlines that must cost nothing. */
    if (now < server.due)
        return (long)(server.due - now);
    if (!flush())
        server.due = 0;
    static int fds[SCREENS + 1], index[SCREENS + 1];
    static uint8_t readable[SCREENS + 1];
    int n = 0, shaking = 0;
    fds[n] = server.listener;
    index[n++] = -1;
    for (int i = 0; i < server.count; ++i) {
        Client *c = &server.client[i];
        if (c->fd < 0)
            continue;
        uint64_t limit = c->state == RUNNING ? (uint64_t)SILENCE_LIMIT * SECOND_MS : HANDSHAKE_MS;
        if (now - (c->state == RUNNING ? c->seen : c->since) > limit) {
            drop(i, c->state == RUNNING ? "silent" : "handshake timeout");
            continue;
        }
        shaking |= c->state != RUNNING;
        fds[n] = c->fd;
        index[n++] = i;
    }
    if (!net_poll(fds, n, readable)) {
        server.due = now + IDLE_TICK_MS;
        return IDLE_TICK_MS;
    }
    for (int k = 1; k < n; ++k)
        if (readable[k] && server.client[index[k]].fd >= 0)
            shaking |= client_input(index[k], now);
    if (!readable[0]) {
        server.full_since = 0;
    } else {
        /* All who wait, or a flood fills the backlog, but for a moment only: input keeps flowing. */
        shaking = 1;
        uint64_t began = plat_now_ms();
        do {
            int i = 0, free_slot = -1, pending[PENDING_MAX], count = 0;
            for (; i < SCREENS; ++i) {
                const Client *o = &server.client[i];
                if (o->fd < 0) {
                    if (free_slot < 0)
                        free_slot = i;
                } else if (o->state < GREETING) {
                    pending[count++] = i;
                }
            }
            int full = count >= PENDING_MAX || free_slot < 0;
            /* A burst of real clients needs a moment, not a refusal: the rest wait in the backlog.
             * Once, until nobody waits: a flood renews the places, and must not renew this. */
            if (full && !server.full_since)
                server.full_since = now;
            if (full && count && now - server.full_since < BURST_MS)
                break;
            uint8_t from[16];
            int fd = net_accept_socket(server.listener, from);
            if (fd == -1)
                break;
            if (fd < 0)
                continue;
            i = full ? make_room(pending, count, from, now) : free_slot;
            if (i < 0) {
                net_close(fd);
                continue;
            }
            if (full)
                drop(i, "handshake evicted");
            Client *c = &server.client[i];
            memset(c, 0, sizeof *c);
            c->fd = fd;
            memcpy(c->from, from, sizeof from);
            c->cell = -1;
            c->since = c->seen = now;
            if (i >= server.count)
                server.count = i + 1;
        } while (plat_now_ms() - began < ACCEPT_MS);
    }
    /* Liveness for every client, well inside the 5 s silence limit. Only a client holding our
     * keys needs more (below); faster beats would wake every idle client's radio for nothing. */
    if (now >= server.next_all) {
        for (int i = 0; i < server.count; ++i) {
            Client *c = &server.client[i];
            if (c->fd < 0 || c->state != RUNNING)
                continue;
            if (c->resized)  /* here, so that no client can fill the log */
                fprintf(stderr, "client %s is now %ldx%ld\n", c->name, (long)c->width, (long)c->height);
            c->resized = 0;
            send_to(i, (Event){PING, 0, 0, 0});
        }
        server.next_all = now + ALL_BEAT_MS;
        /* Edges and crossings go by the desktop as it is now, not as it was at the start. */
        int32_t width, height;
        if (plat_screen(&width, &height) && (width != server.width || height != server.height)) {
            server.width = width;
            server.height = height;
            fprintf(stderr, "server is now %ldx%ld\n", (long)width, (long)height);
        }
    }
    /* The active client holding our keys hears from us often enough for its 1 s watchdog. */
    if (server.active >= 0 && holding(&server.held) && now >= server.next_active) {
        send_to(server.active, (Event){PING, 0, 0, 0});
        server.next_active = now + HOLD_BEAT_MS;
    }
    uint64_t next = server.next_all;
    if (server.active >= 0 && holding(&server.held) && server.next_active < next)
        next = server.next_active;
    long wait = next > now ? (long)(next - now) : 0;
    long cap = shaking || server.q_tail != server.q_head ? BUSY_TICK_MS : IDLE_TICK_MS;
    if (wait > cap)
        wait = cap;
    server.due = now + (uint64_t)wait;
    return wait;
}

/* The desktop can come up after us (a login item, an X server still starting, a display
 * busy with other clients): wait for it as a client waits for its server. */
static int wait_screen(int32_t *width, int32_t *height)
{
    for (int said = 0; !stopped; sleep(1)) {
        if (plat_screen(width, height))
            return 1;
        if (!said++)
            fputs("waiting for the screen (kernel input needs SAAKVM_SCREEN=WIDTHxHEIGHT)\n", stderr);
        watch_parent();
    }
    return 0;
}

static int run_server(const Config *config)
{
    /* server is static and zero; clearing it all would fault in the clipboard buffers. */
    for (int i = 0; i < SCREENS; ++i)
        server.client[i].fd = -1;
    server.config = config;
    server.active = server.last = server.left = server.in_from = -1;
    if (!key_load(server.psk, config->key)) {
        key_error(config->key);
        return 1;
    }
    if (!wait_screen(&server.width, &server.height)) {
        crypto_wipe(server.psk, KEY_SIZE);
        return 1;
    }
#ifndef _WIN32
    /* macOS and OpenBSD start at 256 or fewer descriptors; every client holds one. */
    struct rlimit files;
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < SCREENS + 64) {
        files.rlim_cur = files.rlim_max < SCREENS + 64 ? files.rlim_max : SCREENS + 64;
        setrlimit(RLIMIT_NOFILE, &files);
    }
#endif
    server.listener = net_listen(config->port);
    if (server.listener < 0 || !net_nonblocking(server.listener)) {
        crypto_wipe(server.psk, KEY_SIZE);
        fputs("cannot listen\n", stderr);
        return 1;
    }
    server.x = server.width / 2;
    server.y = server.height / 2;
    plat_pointer(&server.x, &server.y);
    fprintf(stderr, "server %ldx%ld listening on %s, %d screen(s) placed\n",
            (long)server.width, (long)server.height, config->port, config->screens);
    announce();
    Capture capture = {server_event, server_tick, {toggle_key, quit_key}, 1, 0};
    for (int i = 0; i < config->screens; ++i) {
        const Screen *s = &config->screen[i];
        capture.edges |= s->y == 0 && s->x == -1 ? EDGE_LEFT : s->y == 0 && s->x == 1 ? EDGE_RIGHT
                       : s->x == 0 && s->y == -1 ? EDGE_TOP : s->x == 0 && s->y == 1 ? EDGE_BOTTOM : 0;
    }
    int result = plat_capture(&capture);
    for (int i = 0; i < server.count; ++i)
        if (server.client[i].fd >= 0)
            drop(i, "server stopped");
    net_close(server.listener);
    crypto_wipe(server.psk, KEY_SIZE);
    crypto_wipe(server.clip, server.clip_size);
    return result;
}

/* ---- client ---- */

static int run_client(const Config *config)
{
    char name[NAME_BYTES + 1] = "";
    if (config->name[0])
        memcpy(name, config->name, strlen(config->name) + 1);
    else {
        char host[256] = "";
        gethostname(host, sizeof host - 1);
        size_t n = 0;
        for (const char *p = host; *p && *p != '.' && n < NAME_BYTES; ++p)
            if (strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-", *p))
                name[n++] = *p;
        name[n] = '\0';
        if (!n)
            memcpy(name, "client", sizeof "client");
    }
    uint8_t psk[KEY_SIZE];
    if (!key_load(psk, config->key)) {
        key_error(config->key);
        return 1;
    }
    int32_t width, height;
    if (!wait_screen(&width, &height) || width > SCREEN_MAX || height > SCREEN_MAX) {
        if (!stopped)
            fputs("screen larger than the protocol allows\n", stderr);
        crypto_wipe(psk, KEY_SIZE);
        return 1;
    }
    void *context = plat_inject_open();
    if (!context) {
        crypto_wipe(psk, KEY_SIZE);
        return 1;
    }
    fprintf(stderr, "client %s %ldx%ld connecting to %s:%s\n", name, (long)width, (long)height,
            config->host, config->port);
    answer_pings = 1;
    hello.length = (uint16_t)strlen(name);
    hello.width = width;
    hello.height = height;
    int said = 0;
    /* Reconnect forever: a restarted or briefly unreachable server is routine. */
    while (!stopped) {
        int fd = net_connect(config->host, config->port, psk, &link_session);
        watch_parent();
        if (fd < 0) {
            if (!said++)
                fputs("waiting for the server\n", stderr);
            sleep(1);
            continue;
        }
        said = 0;
        link_fd = fd;
        size_t length = hello.length;
        uint8_t frame[FRAME_SIZE];
        screen_changed();
        hello.looked = plat_now_ms();
        encode(frame, (Event){HELLO, hello.length, hello.width, hello.height});
        int ok = put_frame(frame);
        for (size_t at = 0; ok && at < length; at += 8) {
            Event part = {NAME, (uint16_t)at, 0, 0};
            pack(&part, (const uint8_t *)name + at, length - at);
            encode(frame, part);
            ok = put_frame(frame);
        }
        if (ok) {
            fputs("session started\n", stderr);
            receive_stream(plat_inject, context);
            fputs("session ended\n", stderr);
        }
        net_close(fd);
        link_fd = -1;
        crypto_wipe(&link_session, sizeof link_session);
        if (!stopped)
            sleep(1);
    }
    plat_inject_close(context);
    crypto_wipe(psk, KEY_SIZE);
    return 0;
}

static int replace_file(const Config *config, const char *path)
{
    char tmp[1100], dir[1100];
    /* Ours alone: a GUI and the shell may write at once, and neither may remove the other's. */
    if (snprintf(tmp, sizeof tmp, "%s.%ld.tmp", path, (long)getpid()) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG;
        return 0;
    }
    /* Create the config directory and its parent (~/.config/saakvm) when missing. */
    memcpy(dir, path, strlen(path) + 1);  /* fits: tmp above is longer */
    char *slash = strrchr(dir, SEPARATOR);
    if (slash && slash != dir) {
        *slash = '\0';
        char *parent = strrchr(dir, SEPARATOR);
        if (parent && parent != dir) {
            *parent = '\0';
            if (mkdir(dir, 0700) != 0 && errno != EEXIST)
                return 0;
            *parent = SEPARATOR;
        }
        if (mkdir(dir, 0700) != 0 && errno != EEXIST)
            return 0;
    }
    unlink(tmp);  /* of a process that had our number and died */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    FILE *file = fd < 0 ? NULL : fdopen(fd, "w");
    if (!file) {
        if (fd >= 0)
            close(fd);
        return 0;
    }
    int ok = config_write(config, file) && fflush(file) == 0 && fsync(fd) == 0;
    ok &= fclose(file) == 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
#ifndef _WIN32
    /* The rename survives a crash only once the directory is on disk too. Some file
     * systems cannot fsync a directory (EINVAL); the file itself is already synced. */
    int dfd = open(!slash ? "." : slash == dir ? "/" : dir, O_RDONLY);
    if (dfd >= 0) {
        ok = fsync(dfd) == 0 || errno == EINVAL;
        close(dfd);
        if (!ok)
            return 0;
    }
#endif
    return 1;
}

/* A link, as dotfile managers place it, stays: the file behind it is replaced. */
static int save_config(const Config *config, const char *path)
{
#ifdef _WIN32
    return replace_file(config, path);
#else
    char *real = realpath(path, NULL);
    int error = errno;
    struct stat st;
    if (!real && lstat(path, &st) == 0) {
        errno = error;  /* a link that leads nowhere */
        return 0;
    }
    int ok = replace_file(config, real ? real : path);
    error = errno;
    free(real);
    errno = error;
    return ok;
#endif
}

/* One `run` per config file, so the GUI and a shell cannot both drive this machine's
 * input. The OS drops the lock when the process ends, however it ends. */
static int sole_runner(const char *path)
{
    char lock[1100];
    if (snprintf(lock, sizeof lock, "%s.lock", path) >= (int)sizeof lock)
        return 1;
#ifdef _WIN32
    HANDLE h = CreateFileA(lock, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION)
        return 1;  /* held until exit; other failures (no directory yet) do not block */
#else
    int fd = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0)
        return 1;  /* no config directory yet, so nothing else runs from it */
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    struct flock whole;
    memset(&whole, 0, sizeof whole);
    whole.l_type = F_WRLCK;
    whole.l_whence = SEEK_SET;
    if (fcntl(fd, F_SETLK, &whole) == 0 || (errno != EACCES && errno != EAGAIN))
        return 1;  /* fd stays open: closing it would drop the lock */
    close(fd);
#endif
    fprintf(stderr, "already running with %s\n", path);
    return 0;
}

/* run|config [-f FILE] [-m MODE] [-c HOST:PORT] [-l PORT] [-k KEY] [-t FKEY] [-q FKEY|none] [-w] */
static int configured(int argc, char **argv, int show)
{
    static Config config;  /* 40 KB with the layout; keep it off the stack */
    static const char *names[SCREENS + 16], *values[SCREENS + 16];
    const char *file = NULL;
    int count = 0, option, write_back = 0, explicit = 0;
    char path[1024];
    config_default(&config);
    while ((option = getopt(argc, argv, "f:m:c:l:k:t:q:n:s:w")) != -1) {
        const char *name = NULL;
        switch (option) {
            case 'f': file = optarg; explicit = 1; continue;
            case 'w': write_back = show; if (!show) goto usage; continue;
            case 'm': name = "mode"; break;
            case 'c': name = "connect"; break;
            case 'l': name = "listen"; break;
            case 'k': name = "key"; break;
            case 't': name = "toggle_key"; break;
            case 'q': name = "quit_key"; break;
            case 'n': name = "name"; break;
            case 's': name = "screen"; break;
            default: goto usage;
        }
        if (count == SCREENS + 16)
            goto usage;
        names[count] = name;
        values[count++] = optarg;
    }
    if (optind != argc)
        goto usage;
    if (!file) {
        if (!config_path(path, sizeof path)) {
            fputs("cannot find config path: set HOME or use -f\n", stderr);
            return 2;
        }
        file = path;
    }
    FILE *input = fopen(file, "r");
    if (input) {
        int ok = config_read(&config, input, file, stderr);
        fclose(input);
        if (!ok)
            return 2;
    } else if (errno != ENOENT || (explicit && !write_back)) {
        fprintf(stderr, "%s: %s\n", file, strerror(errno));
        return 2;
    }
    for (int i = 0; i < count; ++i) {
        const char *error = config_set(&config, names[i], values[i]);
        if (error) {
            fprintf(stderr, "%s: %s\n", names[i], error);
            return 2;
        }
    }
    const char *missing = config_check(&config);
    if (missing) {
        fprintf(stderr, "%s: %s\n", file, missing);
        return 2;
    }
    if (show) {
        if (write_back && !save_config(&config, file)) {
            fprintf(stderr, "%s: cannot write: %s\n", file, strerror(errno));
            return 1;
        }
        return config_write(&config, stdout) ? 0 : 1;
    }
    struct stat st;  /* -f /dev/null, as the tests use it, names no shared settings */
    if ((!explicit || (stat(file, &st) == 0 && S_ISREG(st.st_mode))) && !sole_runner(file))
        return 1;
    toggle_key = hid_fkey(config.toggle);
    quit_key = config.quit ? hid_fkey(config.quit) : 0;
    return config.mode == MODE_SERVER ? run_server(&config) : run_client(&config);
usage:
    fputs("usage: saakvm run|config [-f FILE] [-m server|client] [-c HOST:PORT]\n"
          "       [-l PORT] [-k KEYFILE] [-t fN] [-q fN|none] [-n NAME] [-s 'NAME X Y'|NAME]...\n"
          "       [-w (config only)]\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    /* msvcrt buffers stderr when it is a pipe, hiding status lines from the GUIs. */
    setvbuf(stderr, NULL, _IONBF, 0);
    const char *gui = getenv("SAAKVM_PARENT");
#ifdef _WIN32
    WSADATA wsa;
    /* A parent that once ignored Ctrl-C passes that on; take it back so Stop stays graceful. */
    SetConsoleCtrlHandler(NULL, FALSE);
    if (!SetConsoleCtrlHandler(console_stop, TRUE) || WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        return 1;
    if (gui && !(parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)strtoul(gui, NULL, 10))))
        return 1;
#else
    /* No SA_RESTART: a stop signal must also end a blocking connect() or accept(). */
    struct sigaction on_stop;
    memset(&on_stop, 0, sizeof on_stop);
    on_stop.sa_handler = stop;
    sigemptyset(&on_stop.sa_mask);
    if (sigaction(SIGINT, &on_stop, NULL) != 0 || sigaction(SIGTERM, &on_stop, NULL) != 0
        || signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        return 1;
    /* A closed terminal must let go of held input too; nohup's SIG_IGN stays. */
    struct sigaction hangup;
    if (sigaction(SIGHUP, NULL, &hangup) != 0
        || (hangup.sa_handler != SIG_IGN && sigaction(SIGHUP, &on_stop, NULL) != 0))
        return 1;
    if (gui && (parent = strtol(gui, NULL, 10)) != (long)getppid())
        return 1;
#endif
    if (argc >= 2 && (strcmp(argv[1], "run") == 0 || strcmp(argv[1], "config") == 0))
        return configured(argc - 1, argv + 1, argv[1][0] == 'c');
    if (argc == 3 && strcmp(argv[1], "keygen") == 0)
        return keygen(argv[2]);
    if (argc == 2 && strcmp(argv[1], "version") == 0)
        return puts("saakvm " SAAKVM_VERSION) < 0;
#ifndef _WIN32
    if (argc == 2 && strcmp(argv[1], "send") == 0)
        return send_input();
    if (argc == 2 && strcmp(argv[1], "receive") == 0)
        return receive_input();
    if (argc == 2 && strcmp(argv[1], "trace") == 0)
        return receive_stream(report, NULL);
#endif
    fputs("usage: saakvm run|config|send|receive|trace|keygen|version ...\n", stderr);
    return 2;
}
