/* core.c end to end: a real server and a real client (`saakvm run`) over loopback TCP, with
 * only the OS layer (plat.h) replaced. The server's capture loop is the script below; the
 * client's injection and clipboard write to a log the script reads back. */
#define _POSIX_C_SOURCE 200809L  /* as core.c, whose headers this include comes before */
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include <stdio.h>
/* core.c's stderr: the real one, or a file a test reads its status lines back from. */
static FILE *core_err;
static FILE *real_stderr(void)
{
    return stderr;
}
#undef stderr
#define stderr core_err
#undef _POSIX_C_SOURCE  /* FreeBSD's headers set it without the L, which -Werror refuses */
#define main saakvm_main
#include "../src/core.c"
#undef main
#undef stderr
#define stderr real_stderr()

#undef NDEBUG
#include <assert.h>
#include <ctype.h>

#ifdef _WIN32
/* No fork() or pipe(): the client is this program run again, its log an inherited pipe. */
static HANDLE log_r, start_w;
static int is_client, log_w = -1;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>

static int is_client, sending, log_w = -1, log_r = -1, start_w = -1;
#endif
static char clipboard[CLIP_MAX + 1];
static size_t clipboard_size;
static int32_t warp_x = -1, warp_y = -1;
static uint64_t skew;            /* moves the clock on: timeouts without the wait */
static int fast_clock;           /* every reading of the clock is a second later */
static uint64_t frozen;          /* nonzero: the clock stands here (plus skew) */
static int screen_mode;          /* 0 a screen, 1 none yet, 2 too large for the protocol */
static int32_t wide;             /* the screen's width once it has changed, or 0 */
static int inject_fails;
static void (*scene)(void);      /* replaces the capture loop when set */

#ifdef _WIN32
static void pause_ms(long ms)
{
    Sleep((DWORD)ms);
}

uint64_t plat_now_ms(void)
{
    static LARGE_INTEGER frequency;
    LARGE_INTEGER now;
    if (!frequency.QuadPart)
        QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    uint64_t ticks = (uint64_t)now.QuadPart, rate = (uint64_t)frequency.QuadPart;
    skew += fast_clock ? SECOND_MS : 0;
    return (frozen ? frozen : ticks / rate * 1000 + ticks % rate * 1000 / rate) + skew;
}

/* What the client logged so far, without waiting for more. */
static long log_read(char *buf, size_t size)
{
    DWORD available = 0, got = 0;
    if (!PeekNamedPipe(log_r, NULL, 0, NULL, &available, NULL) || !available)
        return 0;
    if (!ReadFile(log_r, buf, available < size ? available : (DWORD)size, &got, NULL))
        return -1;
    return (long)got;
}

static void start_client(void)
{
    DWORD put = 0;
    assert(WriteFile(start_w, "", 1, &put, NULL) && put == 1);
}
#else
static void pause_ms(long ms)
{
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    nanosleep(&t, NULL);
}

uint64_t plat_now_ms(void)
{
    struct timespec t; /* POSIX; gettimeofday is XSI and hidden on the BSDs here */
    clock_gettime(CLOCK_MONOTONIC, &t);
    skew += fast_clock ? SECOND_MS : 0;
    return (frozen ? frozen : (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000) + skew;
}

static long log_read(char *buf, size_t size)
{
    return (long)read(log_r, buf, size);
}

static void start_client(void)
{
    char go = 1;
    assert(write(start_w, &go, 1) == 1);  /* the client may start: the server listens */
}
#endif

static void log_line(const char *line)
{
    assert(write(log_w, line, strlen(line)) == (ssize_t)strlen(line));
}

void *plat_inject_open(void)
{
    return inject_fails ? NULL : &log_w;
}

static void fill_text(int seed);

/* The client's screen: every injected event is logged; Cmd-C ('c', HID 0x06) copies a text,
 * 'd' (HID 0x07) the longest text there can be. */
int plat_inject(void *context, Event event)
{
    (void)context;
    char line[64];
    snprintf(line, sizeof line, "%u %u %ld %ld\n", (unsigned)event.kind, (unsigned)event.code,
             (long)event.x, (long)event.y);
    log_line(line);
    if (event.kind == KEY_DOWN && event.code == 0x06) {
        memcpy(clipboard, "from right", 10);
        clipboard_size = 10;
    }
    if (event.kind == KEY_DOWN && event.code == 0x07)
        fill_text(5);
    return 1;
}

void plat_inject_close(void *context)
{
    (void)context;
}

int plat_screen(int32_t *width, int32_t *height)
{
    *width = screen_mode ? SCREEN_MAX + 1 : wide ? wide : is_client ? 800 : 1024;
    *height = is_client ? 600 : 768;
    return screen_mode != 1;
}

int plat_pointer(int32_t *x, int32_t *y)
{
    (void)x;
    (void)y;
    return 0;  /* like a backend that cannot read it: the server integrates deltas */
}

void plat_warp(int32_t x, int32_t y)
{
    warp_x = x;
    warp_y = y;
}

long plat_clip_get(void *context, char *buf, size_t size)
{
    (void)context;
    if (clipboard_size > size)
        return -1;
    memcpy(buf, clipboard, clipboard_size);
    return (long)clipboard_size;
}

void plat_clip_set(void *context, const char *text, size_t size)
{
    (void)context;
    assert(size < sizeof clipboard);
    memcpy(clipboard, text, size);
    clipboard_size = size;
    if (is_client) {
        char line[80];
        uint64_t hash = text_hash((const uint8_t *)clipboard, size);
        if (size > 64)  /* a long text by its size and hash */
            snprintf(line, sizeof line, "clip %lu bytes %08lx%08lx\n", (unsigned long)size,
                     (unsigned long)(hash >> 32), (unsigned long)(hash & 0xffffffff));
        else
            snprintf(line, sizeof line, "clip %.*s\n", (int)size, clipboard);
        log_line(line);
    }
}

static const Capture *capture;
static char pending[4096];
static size_t pending_used;

/* Next line the client logged; the server keeps ticking meanwhile, as its backend would. */
static void expect(const char *want)
{
    for (int i = 0; i < 1500; ++i) {
        char *end = memchr(pending, '\n', pending_used);
        if (end) {
            size_t length = (size_t)(end - pending);
            *end = '\0';
            if (strcmp(pending, want) != 0) {
                fprintf(stderr, "client logged \"%s\", expected \"%s\"\n", pending, want);
                assert(0);
            }
            memmove(pending, end + 1, pending_used - length - 1);
            pending_used -= length + 1;
            return;
        }
        capture->tick();
        long n = log_read(pending + pending_used, sizeof pending - pending_used);
        if (n > 0)
            pending_used += (size_t)n;
        else
            pause_ms(2);
    }
    fprintf(stderr, "client logged nothing, expected \"%s\"\n", want);
    assert(0);
}

static int event(int kind, int code, int x, int y)
{
    return capture->event((Event){(uint8_t)kind, (uint16_t)code, x, y});
}

/* A backend sleeps for what tick() returns: never negative while running, never past 100 ms. */
static long tick(void)
{
    if (frozen)
        server.due = 0;  /* a clock that stands still never reaches the next deadline */
    long wait = capture->tick();
    assert(wait >= 0 && wait <= 100);
    return wait;
}

static void tick_until(int (*done)(void))
{
    for (int i = 0; i < 1500 && !done(); ++i) {
        tick();
        pause_ms(2);
    }
    assert(done());
}

/* Keeps the server ticking for ms while the client must log nothing. An idle server
 * asks to sleep: a backend told 0 every time would spin. */
static void quiet(long ms)
{
    long slept = 0;
    for (uint64_t end = plat_now_ms() + (uint64_t)ms; plat_now_ms() < end;) {
        long wait = capture->tick();
        assert(wait >= 0 && wait <= 100);
        slept |= wait;
        long n = log_read(pending + pending_used, sizeof pending - pending_used);
        if (n > 0)
            pending_used += (size_t)n;
        if (pending_used) {
            fprintf(stderr, "client logged \"%.*s\", expected nothing\n", (int)pending_used, pending);
            assert(0);
        }
        pause_ms(2);
    }
    assert(slept);
}

static int client_running(void)
{
    return server.count == 1 && server.client[0].state == RUNNING;
}

static int clipboard_from_right(void)
{
    return clipboard_size == 10 && !memcmp(clipboard, "from right", 10);
}

enum { SWALLOW_ACTIVE = CAPTURE_SWALLOW | CAPTURE_ACTIVE };

/* Server 1024x768 at 0,0; client "right-hand-screen" (a name in several NAME frames)
 * 800x600 at 1,0; "up", "left" and "down" placed but absent. */
static void script(void)
{
    tick_until(client_running);
    assert(server.client[0].cell == 0 && server.client[0].width == 800 && server.client[0].height == 600);
    assert(!strcmp(server.client[0].name, "right-hand-screen"));
    assert(capture->hotkeys[0] == 0x41 && capture->hotkeys[1] == 0x45);  /* F8, F12 */
    assert(capture->edges == (EDGE_LEFT | EDGE_RIGHT | EDGE_TOP | EDGE_BOTTOM) && capture->track_pointer);

    /* Before any crossing the toggle key goes to the first placed client. */
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE);
    expect("12 0 400 300");
    assert(event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW);
    expect("12 0 799 300");
    expect("9 0 0 0");
    assert(server.active == -1 && warp_x == 512 && warp_y == 384);
    assert(event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);

    /* Off the right edge: same relative height there, the server's clipboard goes along. */
    memcpy(clipboard, "from server", 11);
    clipboard_size = 11;
    assert(event(MOVE, 0, 600, 0) == SWALLOW_ACTIVE);
    expect("clip from server");
    expect("12 0 0 300");
    assert(event(MOVE, 0, 100, 50) == SWALLOW_ACTIVE);
    expect("12 0 100 350");
    assert(event(MOVE, 0, 900, 0) == SWALLOW_ACTIVE);  /* no screen right of it: clamped */
    expect("12 0 799 350");
    assert(event(MOVE, 0, -699, 0) == SWALLOW_ACTIVE);
    expect("12 0 100 350");
    assert(event(BUTTON_DOWN, 0, 0, 0) == SWALLOW_ACTIVE);
    expect("6 0 0 0");
    assert(event(MOVE, 0, -300, 0) == SWALLOW_ACTIVE);  /* a drag does not cross */
    expect("12 0 0 350");
    assert(event(BUTTON_UP, 0, 0, 0) == SWALLOW_ACTIVE);
    expect("7 0 0 0");
    assert(event(MOVE, 0, 100, 0) == SWALLOW_ACTIVE);
    expect("12 0 100 350");

    /* A copy there comes back when the pointer leaves; the server's own clipboard gets it. */
    assert(event(KEY_DOWN, 0x06, 0, 0) == SWALLOW_ACTIVE);
    expect("2 6 0 0");
    assert(event(KEY_UP, 0x06, 0, 0) == SWALLOW_ACTIVE);
    expect("3 6 0 0");
    assert(event(MOVE, 0, 10, 0) == SWALLOW_ACTIVE);  /* the copy stays there until the pointer leaves */
    expect("12 0 110 350");
    quiet(40);
    assert(!clipboard_from_right());
    assert(event(MOVE, 0, -200, 10) == 0);
    expect("12 0 799 300");
    expect("9 0 0 0");
    assert(server.active == -1 && warp_x == 1023 && warp_y == 460);  /* 360 * 768 / 600 */
    tick_until(clipboard_from_right);

    /* At the right edge: a vertical move stays here, and so does a hand that is not quite still,
     * here and there; a push goes over and back. */
    for (int i = 0; i < 20; ++i)
        assert(event(MOVE, 0, i % 2 ? -3 : EDGE_PUSH - 1, 0) == 0);
    assert(server.active == -1 && server.x < 1023 && event(MOVE, 0, EDGE_PUSH - 1, 0) == 0);
    assert(event(MOVE, 0, 0, 5) == 0 && server.active == -1 && server.y == 465);
    assert(event(MOVE, 0, EDGE_PUSH, 0) == SWALLOW_ACTIVE);
    expect("12 0 0 363");
    assert(event(MOVE, 0, 0, 5) == SWALLOW_ACTIVE);  /* along its left edge: stays there */
    expect("12 0 0 368");
    assert(event(MOVE, 0, 2, 0) == SWALLOW_ACTIVE && event(MOVE, 0, -1, 0) == SWALLOW_ACTIVE);
    expect("12 0 2 368");
    expect("12 0 1 368");
    for (int i = 0; i < 10; ++i) {
        assert(event(MOVE, 0, 1 - EDGE_PUSH, 0) == SWALLOW_ACTIVE && event(MOVE, 0, 3, 0) == SWALLOW_ACTIVE);
        expect("12 0 0 368");
        expect("12 0 3 368");
    }
    /* Little by little is a push as well. */
    assert(event(MOVE, 0, -3, 0) == SWALLOW_ACTIVE);
    expect("12 0 0 368");
    for (int i = 3; i < EDGE_PUSH - 1; ++i) {
        assert(event(MOVE, 0, -1, 0) == SWALLOW_ACTIVE && event(MOVE, 0, 0, i % 2 ? 1 : -1) == SWALLOW_ACTIVE);
        expect(i % 2 ? "12 0 0 368" : "12 0 0 369");
        expect(i % 2 ? "12 0 0 369" : "12 0 0 368");
    }
    assert(event(MOVE, 0, -1, 0) == 0);
    expect("12 0 799 300");
    expect("9 0 0 0");
    assert(server.active == -1 && warp_x == 1023 && warp_y == 471);  /* 368 * 768 / 600 */

    /* The toggle key goes back to the last client's centre, taking a new copy from here along;
     * its autorepeat stays here. A button held there is released when the pointer comes home. */
    memcpy(clipboard, "second", 6);
    clipboard_size = 6;
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE);
    expect("clip second");
    expect("12 0 400 300");
    assert(event(KEY_REPEAT, 0x41, 0, 0) == SWALLOW_ACTIVE);
    assert(event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    assert(event(BUTTON_DOWN, 0, 0, 0) == SWALLOW_ACTIVE);
    expect("6 0 0 0");
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW);
    expect("7 0 0 0");  /* not aside first: what is dragged there would go along */
    expect("9 0 0 0");
    assert(server.active == -1 && warp_x == 512 && warp_y == 384);
    assert(event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);

    /* Modifiers held while crossing (left Ctrl, Shift, right GUI) apply to the first key there;
     * leaving releases them. Right Ctrl, cleared by a RESET from a backend that lost events,
     * does not go along. */
    assert(event(KEY_DOWN, 0xE4, 0, 0) == 0 && event(RESET, 0, 0, 0) == 0);
    assert(event(KEY_DOWN, 0xE0, 0, 0) == 0);
    assert(event(KEY_DOWN, 0xE1, 0, 0) == 0 && event(KEY_DOWN, 0xE7, 0, 0) == 0);
    assert(event(MOVE, 0, 0, 1000) == 0 && server.active == -1 && server.y == 767);
    assert(event(MOVE, 0, 2000, 0) == SWALLOW_ACTIVE);
    expect("12 0 0 599");
    expect("2 224 0 0");
    expect("2 225 0 0");
    expect("2 231 0 0");
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW);
    expect("12 0 799 300");
    expect("3 224 0 0");
    expect("3 225 0 0");
    expect("3 231 0 0");
    expect("9 0 0 0");
    assert(event(KEY_UP, 0xE0, 0, 0) == 0 && event(KEY_UP, 0xE1, 0, 0) == 0 && event(KEY_UP, 0xE7, 0, 0) == 0);
    assert(event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);

    /* A key held there past the client's 1 s watchdog stays down: the server beats fast. */
    assert(event(MOVE, 0, 2000, 0) == SWALLOW_ACTIVE);
    expect("12 0 0 300");
    assert(event(KEY_DOWN, 0x04, 0, 0) == SWALLOW_ACTIVE);
    expect("2 4 0 0");
    quiet(1300);
    assert(event(KEY_UP, 0x04, 0, 0) == SWALLOW_ACTIVE);
    expect("3 4 0 0");
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW);
    expect("12 0 799 300");
    expect("9 0 0 0");
    assert(event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);

    /* Idle past the 5 s silence limit with the pointer here: beats and their echoes keep
     * the same connection up. */
    uint64_t since = server.client[0].since;
    quiet(5500);
    assert(client_running() && server.client[0].since == since);

    /* Local input stays local; no client above, so the top edge only clamps. */
    assert(event(KEY_DOWN, 0x04, 0, 0) == 0 && event(KEY_UP, 0x04, 0, 0) == 0);
    assert(event(MOVE, 0, 0, -1000) == 0 && server.active == -1 && server.y == 0);
    assert(event(MOVE, 0, -5000, 0) == 0 && server.x == 0);  /* nothing on the left either */

    assert(event(KEY_DOWN, 0x45, 0, 0) == (CAPTURE_SWALLOW | CAPTURE_STOP));  /* quit */

    /* Stopped (Ctrl-C) with the pointer over there: the client is told to let go. */
    assert(event(MOVE, 0, 5000, 0) == SWALLOW_ACTIVE);
    expect("12 0 0 0");
    stopped = 1;
    assert(capture->tick() < 0);
    expect("9 0 0 0");
}

#ifndef _WIN32
/* `saakvm send`: what a GUI reads from the pipe while the user toggles forwarding. */
static void send_script(void)
{
    assert(capture->hotkeys[0] == 0x41 && capture->hotkeys[1] == 0x45);
    long wait = capture->tick();  /* idle: one PING, then one a second */
    assert(wait > 900 && wait <= 1000);
    assert(event(MOVE, 0, 5, 5) == 0);  /* not forwarding yet */
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE);
    assert(event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    assert(event(KEY_DOWN, 0x04, 0, 0) == SWALLOW_ACTIVE);
    assert(event(MOVE, 0, 3, -2) == SWALLOW_ACTIVE);
    wait = capture->tick();  /* a held key beats fast so the peer can tell a lost link */
    assert(wait > 0 && wait <= 125);
    pause_ms(wait + 5);
    assert(capture->tick() > 0);
    assert(event(KEY_UP, 0x04, 0, 0) == SWALLOW_ACTIVE);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW);
    assert(event(KEY_DOWN, 0x04, 0, 0) == 0 && event(KEY_UP, 0x04, 0, 0) == 0);
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE);
    assert(event(KEY_DOWN, 0x45, 0, 0) == (CAPTURE_SWALLOW | CAPTURE_STOP));
    stopped = 1;  /* Ctrl-C: the peer is told to let go */
    assert(capture->tick() < 0);
}
#endif

int plat_capture(const Capture *given)
{
    capture = given;
    if (scene) {
        scene();
        return 0;
    }
#ifndef _WIN32
    if (sending) {
        send_script();
        return 0;
    }
#endif
    start_client();
    script();
    return 0;
}

/* ---- the server against scripted peers, the client and the CLI in this process ---- */

static unsigned free_port(void);

#ifdef _WIN32
#define SOCK(fd) ((SOCKET)(fd))
typedef int addr_size;
#else
#define SOCK(fd) (fd)
typedef socklen_t addr_size;
#endif

static long said_at;

static void listen_to_core(void)
{
#ifdef _WIN32
    core_err = fopen("tc-said.tmp", "w+bD");
#else
    core_err = tmpfile();
#endif
    assert(core_err);
    said_at = 0;
}

static void stop_listening(void)
{
    fclose(core_err);
    core_err = real_stderr();
}

/* What core.c printed since the last check. */
static const char *said(void)
{
    static char got[4096];
    assert(fflush(core_err) == 0 && fseek(core_err, said_at, SEEK_SET) == 0);
    size_t n = fread(got, 1, sizeof got - 1, core_err);
    got[n] = '\0';
    said_at += (long)n;
    assert(fseek(core_err, 0, SEEK_END) == 0);
    return got;
}

static void heard(const char *want)
{
    const char *got = said();
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "core said \"%s\", expected \"%s\"\n", got, want);
        assert(0);
    }
}

/* The GUI that started us is gone (watch_parent sees it), or there is none. */
static void orphan(void)
{
#ifdef _WIN32
    parent = CreateEventA(NULL, TRUE, TRUE, NULL);  /* signalled, as an exited process is */
    assert(parent);
#else
    parent = (long)getppid() + 1;
#endif
}

static void adopt(void)
{
#ifdef _WIN32
    CloseHandle(parent);
    parent = NULL;
#else
    parent = 0;
#endif
    stopped = 0;
}

static unsigned listen_port;
static uint8_t psk[KEY_SIZE];

/* A raw TCP connection to the server under test, non-blocking; small: a 4 KB receive window. */
static int dial(unsigned port, int small)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)port);
    address.sin_addr.s_addr = htonl(0x7f000001); /* 127.0.0.1; FreeBSD hides INADDR_LOOPBACK */
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0), size = 4096, one = 1;
    assert(fd >= 0 && setsockopt(SOCK(fd), IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one) == 0);
    assert(!small || setsockopt(SOCK(fd), SOL_SOCKET, SO_RCVBUF, (const char *)&size, sizeof size) == 0);
    assert(connect(SOCK(fd), (struct sockaddr *)&address, sizeof address) == 0 && net_nonblocking(fd));
    return fd;
}

/* Closes with a RST, as a crashed peer or a dropped link does. */
static void reset_close(int fd)
{
    struct linger hard = {1, 0};
    assert(setsockopt(SOCK(fd), SOL_SOCKET, SO_LINGER, (const char *)&hard, sizeof hard) == 0);
    net_close(fd);
}

static int open_clients(void)
{
    int n = 0;
    for (int i = 0; i < server.count; ++i)
        n += server.client[i].fd >= 0;
    return n;
}

static int no_clients(void)
{
    return !open_clients();
}

static int one_client(void)
{
    return open_clients() == 1;
}

/* Reads exactly size bytes while the server keeps ticking. */
static void peer_read(int fd, uint8_t *buf, size_t size)
{
    size_t used = 0;
    for (int i = 0; i < 3000 && used < size; ++i) {
        long n = net_recv(fd, buf + used, size - used);
        assert(n >= 0);
        used += (size_t)n;
        if (used < size) {
            tick();
            pause_ms(1);
        }
    }
    assert(used == size);
}

/* The peer's end is closed by the server: anything still in flight is skipped. */
static void peer_dropped(int fd)
{
    uint8_t sink[4096];
    long n = 0;
    for (int i = 0; i < 3000 && (n = net_recv(fd, sink, sizeof sink)) >= 0; ++i)
        if (!n) {
            tick();
            pause_ms(1);
        }
    assert(n < 0);
    net_close(fd);
}

typedef struct {
    int fd, slot;
    Session s;
} Peer;

static void peer_send(Peer *p, Event event)
{
    uint8_t frame[FRAME_SIZE], record[RECORD_SIZE];
    encode(frame, event);
    assert(seal(&p->s, record, frame) && send_all(p->fd, record, RECORD_SIZE));
}

/* The next frame from the server other than a PING. */
static Event peer_next(Peer *p)
{
    uint8_t record[RECORD_SIZE], frame[FRAME_SIZE];
    Event e;
    do {
        peer_read(p->fd, record, RECORD_SIZE);
        assert(open_record(&p->s, frame, record) && decode(&e, frame));
    } while (e.kind == PING);
    return e;
}

static void peer_expect(Peer *p, int kind, int code, int x, int y)
{
    Event e = peer_next(p);
    if (e.kind != kind || e.code != code || e.x != x || e.y != y) {
        fprintf(stderr, "peer got %u %u %ld %ld, expected %d %d %d %d\n", (unsigned)e.kind,
                (unsigned)e.code, (long)e.x, (long)e.y, kind, code, x, y);
        assert(0);
    }
}

/* The pointer left this client, w pixels wide and h high, and waits out of the way there. */
static void peer_left(Peer *p, int w, int h)
{
    peer_expect(p, ABS, 0, w - 1, h / 2);
    peer_expect(p, RESET, 0, 0, 0);
}

/* The handshake as a client does it, one step per server tick. */
static Peer peer_keys(int small)
{
    Peer p;
    memset(&p, 0, sizeof p);
    p.fd = dial(listen_port, small);
    Ephemeral e;
    uint8_t in[48], tag_own[TAG_SIZE], tag_peer[TAG_SIZE];
    assert(ephemeral_make(&e) && send_all(p.fd, e.pub, 32));
    peer_read(p.fd, in, sizeof in);
    assert(session_derive(&p.s, tag_own, tag_peer, psk, &e, in, 0) && !crypto_verify16(in + 32, tag_peer));
    assert(send_all(p.fd, tag_own, TAG_SIZE));
    crypto_wipe(&e, sizeof e);
    return p;
}

static int find_running(const char *name, int besides)
{
    for (int i = 0; i < server.count; ++i)
        if (i != besides && server.client[i].fd >= 0 && server.client[i].state == RUNNING
            && !strcmp(server.client[i].name, name))
            return i;
    return -1;
}

static int part_read(void)
{
    for (int i = 0; i < server.count; ++i)
        if (server.client[i].fd >= 0 && server.client[i].state == GREETING && server.client[i].used == 10)
            return 1;
    return 0;
}

/* A client named name greets the server; its first record arrives in two pieces. */
static Peer peer_join(const char *name, int32_t width, int32_t height, int small)
{
    int old = find_running(name, -1);
    Peer p = peer_keys(small);
    uint8_t frame[FRAME_SIZE], record[RECORD_SIZE];
    size_t length = strlen(name);
    encode(frame, (Event){HELLO, (uint16_t)length, width, height});
    assert(seal(&p.s, record, frame) && send_all(p.fd, record, 10));
    tick_until(part_read);
    assert(send_all(p.fd, record + 10, RECORD_SIZE - 10));
    for (size_t at = 0; at < length; at += 8) {
        uint8_t chunk[8] = {0};
        memcpy(chunk, name + at, length - at < 8 ? length - at : 8);
        Event part = {NAME, (uint16_t)at, 0, 0};
        for (int b = 0; b < 4; ++b) {
            part.x = (int32_t)((uint32_t)part.x << 8 | chunk[b]);
            part.y = (int32_t)((uint32_t)part.y << 8 | chunk[b + 4]);
        }
        peer_send(&p, part);
    }
    p.slot = -1;
    for (int i = 0; i < 1500 && p.slot < 0; ++i) {
        tick();
        p.slot = find_running(name, old);
        pause_ms(1);
    }
    assert(p.slot >= 0);
    return p;
}

/* As peer_join, with small buffers on both sides of its connection. */
static Peer peer_join_slow(void)
{
    Peer p = peer_join("a", 800, 600, 1);
    int size = 4096;
    assert(setsockopt(SOCK(server.client[p.slot].fd), SOL_SOCKET, SO_SNDBUF, (const char *)&size, sizeof size) == 0);
    return p;
}

/* Fills the server's socket to a slow peer, so its queue holds what follows. Windows takes
 * one whole send of any size while its buffer is not full; this is that send. */
static void stuff(const Peer *p)
{
    static const uint8_t junk[65536];
    int sends = 0;
    while (net_send_some(server.client[p->slot].fd, junk, sizeof junk) > 0)
        assert(++sends < 100);
}

enum { WAITS, REFUSED, ADMITTED };

static int from_here(void)
{
    int n = 0;
    for (int i = 0; i < server.count; ++i)
        n += server.client[i].fd >= 0 && !server.client[i].from[0];
    return n;
}

/* One more peer from here, when n of those in the places are from elsewhere and all have been
 * there for age ms, or 1 ms more if they are fewer. Without any from elsewhere only the last
 * one is that old, the others 1 ms less. It waits BURST_MS whatever their age, then
 * this becomes of it. It stays connected as *kept. */
static int newcomer(int n, uint64_t age, int *kept)
{
    tick();  /* sees that nobody waits */
    for (int i = 0, k = 0; i < server.count; ++i)
        if (server.client[i].fd >= 0)
            server.client[i].from[0] = k++ < n;
    int here = from_here();
    static const uint64_t step[] = {0, BURST_MS - 1, 1};
    uint8_t byte;
    int fd = dial(listen_port, 0), result = WAITS;
    for (int s = 0; s < 3; ++s) {
        assert(result == WAITS);
        skew += step[s];
        for (int i = 0; i < server.count; ++i)
            server.client[i].since = plat_now_ms() - age - (n > here && !server.client[i].from[0]) +
                                     (!n && i + 1 < server.count);
        for (int i = 0; i < (s < 2 ? 20 : 1500) && result == WAITS; ++i) {
            tick();
            pause_ms(1);
            for (int k = 0; k < server.count; ++k)
                if (server.client[k].since == plat_now_ms())
                    result = ADMITTED;
            if (net_recv(fd, &byte, 1) < 0)
                result = REFUSED;
        }
    }
    assert(open_clients() == PENDING_MAX);
    assert(n <= here || from_here() == here + 1);  /* the many gave way, not the oldest */
    *kept = fd;
    return result;
}

/* An address that floods gets the places nobody else wants, and only those, even if it leaves
 * and comes back so fast that they are never old. A peer from another address gets in after the
 * time a burst of honest clients is given. One from the same address is told to come back until
 * the oldest has had its grace. */
static void handshake_flood(void)
{
    static const struct {
        int elsewhere;
        uint64_t age;
        int result;
    } then[] = {
        {0, 2, REFUSED},
        {PENDING_MAX, 1, ADMITTED},
        {PENDING_MAX / 2 + 1, 1, ADMITTED},  /* 17 against 15 and this one */
        {PENDING_MAX / 2, 1, REFUSED},
        {0, HANDSHAKE_GRACE_MS - 1, REFUSED},
        {0, HANDSHAKE_GRACE_MS, ADMITTED},
    };
    enum { CASES = sizeof then / sizeof *then };
    enum { QUEUED = PENDING_MAX + 8 };
    int raw[PENDING_MAX + CASES + QUEUED], n = 0;
    while (n < PENDING_MAX)
        raw[n++] = dial(listen_port, 0);
    for (int i = 0; i < 1500 && open_clients() < PENDING_MAX; ++i) {
        tick();
        pause_ms(1);
    }
    for (int i = 0; i < CASES; ++i)
        assert(newcomer(then[i].elsewhere, then[i].age, &raw[n++]) == then[i].result);

    /* All who wait have their answer at once, or a flood would fill the system's queue. */
    tick();
    int first = n;
    while (n < first + QUEUED)
        raw[n++] = dial(listen_port, 0);
    pause_ms(50);
    tick();
    skew += BURST_MS;
    for (int i = 0; i < server.count; ++i)
        server.client[i].since = plat_now_ms() - 1;
    tick();
    pause_ms(50);
    uint8_t byte;
    for (int i = first; i < n; ++i)
        assert(net_recv(raw[i], &byte, 1) < 0);
    assert(open_clients() == PENDING_MAX);
    while (n)
        net_close(raw[--n]);
    tick_until(no_clients);
}

/* Peers that are gone before they are accepted hold up nobody. macOS hands them out dead. */
static void handshake_gone(void)
{
    for (int i = 0; i < 20; ++i)
        reset_close(dial(listen_port, 0));
    int fd = dial(listen_port, 0);
    pause_ms(50);
    assert(tick() <= BUSY_TICK_MS);
    pause_ms(50);
    tick();
    assert(open_clients() == 1);
    net_close(fd);
    tick_until(no_clients);
}

/* A round of accepts ends with its time, however many wait: input comes first. */
static void handshake_round(void)
{
    int a = dial(listen_port, 0), b = dial(listen_port, 0);
    pause_ms(50);
    server.due = 0;
    fast_clock = 1;
    tick();
    fast_clock = 0;
    assert(open_clients() == 1);
    server.due = 0;
    tick();
    assert(open_clients() == 2);
    net_close(a);
    net_close(b);
    tick_until(no_clients);
}

/* A client that never finishes its greeting, or never starts it, is let go quietly. */
static void handshake_drops(void)
{
    /* Each a step further: a low-order key, a wrong tag, a record that does not open, a NAME
     * before HELLO, a name the config would refuse, nothing at all for 2 s. */
    uint8_t zero[48] = {0};
    int fd = dial(listen_port, 0);
    tick_until(one_client);
    assert(send_all(fd, zero, 32));
    tick_until(no_clients);
    net_close(fd);

    fd = dial(listen_port, 0);
    Ephemeral e;
    uint8_t in[48];
    assert(ephemeral_make(&e) && send_all(fd, e.pub, 32));
    peer_read(fd, in, sizeof in);
    assert(send_all(fd, zero, TAG_SIZE));
    tick_until(no_clients);
    net_close(fd);

    Peer p = peer_keys(0);
    assert(send_all(p.fd, zero, RECORD_SIZE));
    tick_until(no_clients);
    net_close(p.fd);

    p = peer_keys(0);
    peer_send(&p, (Event){NAME, 0, 0, 0});
    tick_until(no_clients);
    net_close(p.fd);

    p = peer_keys(0);
    peer_send(&p, (Event){HELLO, 3, 800, 600});
    peer_send(&p, (Event){NAME, 0, 'a' << 24 | ' ' << 16 | 'b' << 8, 0});
    tick_until(no_clients);
    net_close(p.fd);

    fd = dial(listen_port, 0);
    tick_until(one_client);
    skew += HANDSHAKE_MS + 1;
    tick();
    assert(no_clients());
    net_close(fd);

    /* PENDING_MAX peers that never send take every slot for strangers; the next waits for the
     * grace time, then the oldest gives way to it. */
    int raw[PENDING_MAX + 1];
    for (int i = 0; i <= PENDING_MAX; ++i)
        raw[i] = dial(listen_port, 0);
    for (int i = 0; i < 1500 && open_clients() < PENDING_MAX; ++i) {
        tick();
        pause_ms(1);
    }
    for (int i = 0; i < 5; ++i) {
        tick();
        pause_ms(2);
    }
    assert(open_clients() == PENDING_MAX);
    skew += HANDSHAKE_GRACE_MS;
    tick();
    assert(open_clients() == PENDING_MAX);
    int evicted = 0;
    pause_ms(50);  /* for the FIN to arrive */
    for (int i = 0; i <= PENDING_MAX; ++i) {  /* accept order is the kernel's */
        uint8_t byte;
        evicted += net_recv(raw[i], &byte, 1) < 0;
    }
    assert(evicted == 1);
    for (int i = 0; i <= PENDING_MAX; ++i)
        net_close(raw[i]);
    tick_until(no_clients);
    handshake_flood();
    handshake_gone();
    handshake_round();
    crypto_wipe(&e, sizeof e);
    heard("");
}

static void fill_text(int seed)
{
    for (size_t i = 0; i < CLIP_MAX; ++i)
        clipboard[i] = (char)('a' + (i * 7 + (size_t)seed) % 26);
    clipboard_size = CLIP_MAX;
}

/* Lets the 2 s between two looks at the server's own screen pass. */
static void look(Peer *a, int32_t width)
{
    peer_send(a, (Event){PING, 0, 0, 0});  /* or it would be dropped as silent */
    pause_ms(20);
    tick();
    wide = width;
    skew += ALL_BEAT_MS;
    tick();
    assert(server.width == (width ? width : 1024));
}

static void screens_change(Peer *a)
{
    server.x = server.y = 384;
    look(a, 2000);
    heard("server is now 2000x768\n");
    assert(event(MOVE, 0, 1000, 0) == 0 && server.active < 0);  /* over the old edge, not the new */
    look(a, 600);
    heard("server is now 600x768\n");
    assert(event(MOVE, 0, 1, 0) == SWALLOW_ACTIVE && server.active == a->slot);  /* not from there: no push needed */
    heard("pointer on a\n");
    peer_expect(a, ABS, 0, 0, 300);
    screen_mode = 1;  /* a screen that cannot be read just now keeps its size */
    look(a, 600);
    screen_mode = 0;

    assert(event(MOVE, 0, 700, 0) == SWALLOW_ACTIVE && event(KEY_DOWN, 4, 0, 0) == SWALLOW_ACTIVE);
    peer_expect(a, ABS, 0, 700, 300);
    peer_expect(a, KEY_DOWN, 4, 0, 0);
    for (int i = 0; i < 50; ++i)
        peer_send(a, (Event){HELLO, 1, 400 + i % 2, 300});
    for (int i = 0; i < 2; ++i)
        peer_send(a, (Event){HELLO, 1, 400, 200});
    for (int i = 0; i < 1500 && server.client[a->slot].height != 200; ++i) {
        tick();
        pause_ms(1);
    }
    heard("");
    look(a, 600);
    heard("client a is now 400x200\n");  /* once, however often it changed or was said again */
    peer_send(a, (Event){HELLO, 1, 400, 200});
    look(a, 600);
    heard("");
    assert(server.x == 399 && server.y == 199 && server.active == a->slot);
    assert(event(MOVE, 0, 0, -10) == SWALLOW_ACTIVE && event(KEY_UP, 4, 0, 0) == SWALLOW_ACTIVE);
    peer_expect(a, ABS, 0, 399, 189);
    peer_expect(a, KEY_UP, 4, 0, 0);
    assert(event(MOVE, 0, -400, 0) == 0 && server.active < 0);
    heard("pointer on server\n");
    assert(warp_x == 599);
    peer_left(a, 400, 200);
    peer_send(a, (Event){HELLO, 1, 800, 600});
    look(a, 0);
    heard("client a is now 800x600\nserver is now 1024x768\n");
}

/* Moves the clock to ms after the pointer left a, which is not silent meanwhile. */
static void since_left(Peer *a, uint64_t ms)
{
    uint64_t now;
    do {
        peer_send(a, (Event){PING, 0, 0, 0});
        pause_ms(20);
        tick();
        now = plat_now_ms();
        uint64_t left = server.left_at + ms - now;
        skew += left < 1000 ? left : 1000;
    } while (plat_now_ms() - server.left_at < ms);
}

/* Sends five bytes, the head and the text at their times; taken or not. */
static int text_at(Peer *a, const char *five, uint64_t head, uint64_t text)
{
    since_left(a, head);
    peer_send(a, (Event){CLIP, 0, 5, 0});
    pause_ms(20);
    tick();
    since_left(a, text);
    peer_send(a, (Event){CLIP_DATA, 0, five[0] << 24 | five[1] << 16 | five[2] << 8 | five[3], five[4] << 24});
    pause_ms(20);
    tick();
    return !memcmp(clipboard, five, 5);
}

/* Returns to a and leaves it again, for a new time to count from. */
static void visit(Peer *a)
{
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE && event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    peer_expect(a, ABS, 0, 400, 300);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);
    peer_left(a, 800, 600);
    heard("pointer on a\npointer on server\n");
}

/* A client the pointer has left may still send what was copied there: for 10 s, and a text begun
 * by then for a second more per 4 KB, here 1 ms. */
static void clips_late(Peer *a)
{
    assert(text_at(a, "begun", 9999, 10000) && text_at(a, "limit", 10000, 10001));
    assert(!text_at(a, "tardy", 10001, 10001) && server.in_from == -1);
    visit(a);
    assert(!text_at(a, "drawn", 10000, 10002) && server.in_from == -1);
    visit(a);
    assert(text_at(a, "hello", 0, 0));
}

/* Server 1024x768 with "a" at 1,0 and "b" at -1,0; peers stand in for the clients. The
 * clock stands still, so only skew lets a timeout pass, however slow the machine. */
static void peers_script(void)
{
    frozen = plat_now_ms() - skew;
    char line[256];
    snprintf(line, sizeof line, "server 1024x768 listening on %u, 2 screen(s) placed\n"
             "Local control active. F8 toggles forwarding. F12 exits.\n", listen_port);
    heard(line);
    handshake_drops();

    Peer a = peer_join("a", 800, 600, 0), c = peer_join("c", 640, 480, 0);
    heard("client a connected 800x600 at 1,0\nclient c connected 640x480, not placed\n");

    /* A peer that sends faster than it is read gets 256 records a turn; the rest wait. */
    for (int i = 0; i < 300; ++i)
        peer_send(&c, (Event){PING, 0, 0, 0});
    pause_ms(50);
    assert(client_input(c.slot, plat_now_ms()) == 1 && client_input(c.slot, plat_now_ms()) == 0);
    net_close(c.fd);
    for (int i = 0; i < 1500 && server.client[c.slot].fd >= 0; ++i) {
        tick();
        pause_ms(1);
    }
    heard("client c left (closed)\n");

    /* The same name again replaces the first connection, also as the toggle's target. */
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE && event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    peer_expect(&a, ABS, 0, 400, 300);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);
    peer_left(&a, 800, 600);
    Peer a2 = peer_join("a", 800, 600, 0);
    heard("pointer on a\npointer on server\nclient a left (replaced by a new connection)\n"
          "client a connected 800x600 at 1,0\n");
    assert(server.last == a2.slot);
    peer_dropped(a.fd);

    /* Only the server sends input. */
    Peer b = peer_join("b", 1280, 1024, 0);
    peer_send(&b, (Event){KEY_DOWN, 4, 0, 0});
    for (int i = 0; i < 1500 && server.client[b.slot].fd >= 0; ++i) {
        tick();
        pause_ms(1);
    }
    heard("client b connected 1280x1024 at -1,0\nclient b left (unexpected frame)\n");
    peer_dropped(b.fd);

    /* A key or button without a code of ours is kept from local programs all the same. */
    assert(event(0, 0, 0, 0) == 0);
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE && event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    assert(event(0, 0, 0, 0) == SWALLOW_ACTIVE);
    peer_expect(&a2, ABS, 0, 400, 300);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);
    peer_left(&a2, 800, 600);
    heard("pointer on a\npointer on server\n");

    /* Either screen changes size, with the pointer over there and a key held: crossings go by the
     * new edges, the pointer stays on the screen and the key is let go as ever. */
    screens_change(&a2);

    /* A client that leaves halfway through sending its clipboard. */
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE && event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    peer_expect(&a2, ABS, 0, 400, 300);
    peer_send(&a2, (Event){CLIP, 0, 100, 0});
    peer_send(&a2, (Event){CLIP_DATA, 0, 0x41424344, 0x45464748});
    for (int i = 0; i < 1500 && server.in_used != 8; ++i) {
        tick();
        pause_ms(1);
    }
    assert(server.in_from == a2.slot && server.in_used == 8);
    net_close(a2.fd);
    for (int i = 0; i < 1500 && server.client[a2.slot].fd >= 0; ++i) {
        tick();
        pause_ms(1);
    }
    assert(server.in_from == -1 && server.active == -1);
    heard("pointer on a\nclient a left (closed)\npointer on server\n");

    /* Text copied on the client with the pointer there becomes the server's on return. */
    Peer a3 = peer_join("a", 800, 600, 0);
    assert(event(KEY_DOWN, 0x41, 0, 0) == SWALLOW_ACTIVE && event(KEY_UP, 0x41, 0, 0) == SWALLOW_ACTIVE);
    peer_expect(&a3, ABS, 0, 400, 300);
    peer_send(&a3, (Event){CLIP, 0, 5, 0});
    peer_send(&a3, (Event){CLIP_DATA, 0, 'h' << 24 | 'e' << 16 | 'l' << 8 | 'l', 'o' << 24});
    for (int i = 0; i < 1500 && !server.clip_known; ++i) {
        tick();
        pause_ms(1);
    }
    assert(server.clip_size == 5 && clipboard_size == 0);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);
    peer_left(&a3, 800, 600);
    assert(clipboard_size == 5 && !memcmp(clipboard, "hello", 5));
    heard("client a connected 800x600 at 1,0\npointer on a\npointer on server\n");

    clips_late(&a3);

    /* A button held here keeps the pointer here. */
    assert(event(BUTTON_DOWN, 0, 0, 0) == 0 && event(MOVE, 0, 5000, 0) == 0 && server.active == -1);
    assert(event(BUTTON_UP, 0, 0, 0) == 0 && event(MOVE, 0, EDGE_PUSH - 1, 0) == 0);  /* letting go is not leaving */
    assert(event(MOVE, 0, 1, 0) == SWALLOW_ACTIVE);
    peer_expect(&a3, ABS, 0, 0, 300);  /* the text is there already: nothing else */

    /* A record that cannot be sealed, then a send to a peer that reset: dropped either way. */
    server.client[a3.slot].session.send_count = UINT64_MAX;
    assert(event(KEY_DOWN, 4, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 4, 0, 0) == 0);
    heard("pointer on a\nclient a left (seal)\npointer on server\n");
    peer_dropped(a3.fd);
    Peer a4 = peer_join("a", 800, 600, 0);
    assert(event(MOVE, 0, 5000, 0) == SWALLOW_ACTIVE);
    peer_expect(&a4, CLIP, 0, 5, 0);
    peer_expect(&a4, CLIP_DATA, 0, 'h' << 24 | 'e' << 16 | 'l' << 8 | 'l', 'o' << 24);
    peer_expect(&a4, ABS, 0, 0, 234);  /* 300 * 600 / 768 */
    /* Shift is down there when it goes; X11 never shows its release here, so the next client
     * must not get it. */
    assert(event(KEY_DOWN, 0xE1, 0, 0) == SWALLOW_ACTIVE);
    reset_close(a4.fd);
    pause_ms(50);
    assert(event(KEY_DOWN, 4, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 4, 0, 0) == 0);
    assert(server.active == -1 && !server.mods);
    heard("client a connected 800x600 at 1,0\npointer on a\nclient a left (stalled or gone)\npointer on server\n");

    /* A 256 KB text for a client that does not read stays queued. Crossing to another client
     * meanwhile drops the first, which reconnects by itself; the second gets all of it. */
    fill_text(0);
    Peer slow = peer_join_slow(), b2 = peer_join("b", 1280, 1024, 0);
    stuff(&slow);
    assert(event(MOVE, 0, 5000, 0) == SWALLOW_ACTIVE);
    assert(server.q_client == slow.slot && server.q_tail - server.q_head > 4096 * RECORD_SIZE);
    assert(event(MOVE, 0, -5000, 0) == 0 && event(MOVE, 0, -5000, 0) == SWALLOW_ACTIVE);
    heard("client a connected 800x600 at 1,0\nclient b connected 1280x1024 at -1,0\npointer on a\n"
          "pointer on server\nclient a left (clipboard queue busy)\npointer on b\n");
    net_close(slow.fd);  /* its kernel holds more than it would read soon */
    peer_expect(&b2, CLIP, 0, CLIP_MAX, 0);
    for (size_t at = 0; at < CLIP_MAX; at += 8) {
        Event e = peer_next(&b2);
        assert(e.kind == CLIP_DATA);
        for (int k = 0; k < 8; ++k)
            assert((char)((uint32_t)(k < 4 ? e.x : e.y) >> (24 - 8 * (k % 4))) == clipboard[at + (size_t)k]);
    }
    peer_expect(&b2, ABS, 0, 1279, 309);  /* y 182 on a, 232 here, 309 on b */
    peer_send(&b2, (Event){PING, 0, 0, 0});  /* as its replies to the server's would */

    /* A second text while the first still waits does not fit: that client goes. */
    slow = peer_join_slow();
    assert(event(MOVE, 0, 5000, 0) == 0);
    stuff(&slow);
    assert(event(MOVE, 0, 5000, 0) == SWALLOW_ACTIVE);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);
    fill_text(1);
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW && event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);
    heard("client a connected 800x600 at 1,0\npointer on server\npointer on a\npointer on server\n"
          "client a left (clipboard queue full)\npointer on server\n");
    net_close(slow.fd);  /* its kernel holds more than it would read soon */
    peer_left(&b2, 1280, 1024);

    /* Input behind a queued text waits with it, up to the queue's end; then the client goes. */
    slow = peer_join_slow();
    stuff(&slow);
    assert(event(MOVE, 0, 5000, 0) == SWALLOW_ACTIVE);
    size_t room = (sizeof server.queue - server.q_tail) / RECORD_SIZE, moves = 0;
    assert(room == 4096 - 2);  /* the queue holds a full text and 4096 records more */
    while (server.client[slow.slot].fd >= 0) {
        event(MOVE, 0, 0, 0);
        assert(++moves < 20000);
    }
    assert(moves > room);  /* the room left, and what the kernel took meanwhile */
    heard("client a connected 800x600 at 1,0\npointer on a\nclient a left (stalled)\npointer on server\n");
    net_close(slow.fd);  /* its kernel holds more than it would read soon */

    /* A client that resets while its text drains. */
    slow = peer_join_slow();
    stuff(&slow);
    assert(event(MOVE, 0, 5000, 0) == SWALLOW_ACTIVE);
    reset_close(slow.fd);
    pause_ms(50);
    tick();
    assert(server.client[slow.slot].fd < 0);
    heard("client a connected 800x600 at 1,0\npointer on a\nclient a left (gone)\npointer on server\n");

    /* The text cannot be sealed for it. */
    Peer a5 = peer_join("a", 800, 600, 0);
    server.client[a5.slot].session.send_count = UINT64_MAX;
    assert(event(MOVE, 0, 5000, 0) == 0);
    heard("client a connected 800x600 at 1,0\nclient a left (seal)\npointer on server\n");
    peer_dropped(a5.fd);

    /* Clients silent for 5 s are let go. */
    Peer d = peer_join("d", 640, 480, 0);
    heard("client d connected 640x480, not placed\n");
    char want[256] = "";
    for (int i = 0; i < server.count; ++i)
        if (server.client[i].fd >= 0)
            snprintf(want + strlen(want), sizeof want - strlen(want), "client %s left (silent)\n",
                     server.client[i].name);
    assert(open_clients() == 2);
    skew += SILENCE_LIMIT * SECOND_MS + 1;
    tick();
    assert(no_clients());
    heard(want);
    peer_dropped(d.fd);
    peer_dropped(b2.fd);

    stopped = 1;
    assert(capture->tick() < 0);
    frozen = 0;
}

static Config config;

static void set(const char *name, const char *value)
{
    assert(!config_set(&config, name, value));
}

static int run(void)
{
    memset(&server, 0, sizeof server);
    return config.mode == MODE_SERVER ? run_server(&config) : run_client(&config);
}

static int sent_on;           /* the link's far end, where the tests write */
static Session server_side;   /* sealing for that end */
static int narrow;            /* the next link's kernel buffers hold little */

static void open_link(void)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(0x7f000001); /* 127.0.0.1; FreeBSD hides INADDR_LOOPBACK */
    addr_size size = sizeof address;
    int listener = (int)socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && bind(SOCK(listener), (struct sockaddr *)&address, size) == 0);
    int small = 4096;  /* the accepted socket inherits it */
    assert(!narrow || setsockopt(SOCK(listener), SOL_SOCKET, SO_RCVBUF, (const char *)&small, sizeof small) == 0);
    assert(listen(SOCK(listener), 1) == 0 && getsockname(SOCK(listener), (struct sockaddr *)&address, &size) == 0);
    link_fd = dial(ntohs(address.sin_port), 0);
    sent_on = (int)accept(SOCK(listener), NULL, NULL);
    assert(sent_on >= 0);
    net_close(listener);
    Ephemeral c, s;
    uint8_t tag_c[TAG_SIZE], tag_s[TAG_SIZE];
    assert(ephemeral_make(&c) && ephemeral_make(&s));
    assert(session_derive(&link_session, tag_c, tag_s, psk, &c, s.pub, 0));
    assert(session_derive(&server_side, tag_s, tag_c, psk, &s, c.pub, 1));
}

static void close_link(void)
{
    net_close(link_fd);
    net_close(sent_on);
    link_fd = -1;
}

static int fail_kinds;  /* event kinds whose injection fails, a bit each */
static int then_silence;  /* the next injected event is the last: the clock runs fast after it */

/* An injector: Cmd-C (HID 0x06) copies a text, as in plat_inject. */
static int inject(void *context, Event event)
{
    (void)context;
    fast_clock |= then_silence;
    then_silence = 0;
    if (fail_kinds & 1 << event.kind)
        return 0;
    if (event.kind == KEY_DOWN && event.code == 0x06) {
        memcpy(clipboard, "copied", 6);
        clipboard_size = 6;
    }
    if (event.kind == KEY_DOWN && event.code == 0x07)
        fill_text(5);
    return 1;
}

static void send_frame(const uint8_t frame[FRAME_SIZE])
{
    uint8_t record[RECORD_SIZE];
    assert(seal(&server_side, record, frame) && send_all(sent_on, record, RECORD_SIZE));
}

static void send_event(Event event)
{
    uint8_t frame[FRAME_SIZE];
    encode(frame, event);
    send_frame(frame);
}

/* How a client's session ends when the stream does not go on as it should. */
static void receive_ends(void)
{
    answer_pings = 1;
    memset(&clip, 0, sizeof clip);

    open_link();
    uint8_t junk[RECORD_SIZE] = {0};
    assert(send_all(sent_on, junk, sizeof junk));
    assert(receive_stream(inject, NULL) == 1);
    heard("Input session ended: stream broken or not authentic.\n");
    close_link();

    open_link();
    uint8_t frame[FRAME_SIZE];
    encode(frame, (Event){PING, 0, 0, 0});
    frame[0] = WIRE_VERSION + 1;
    send_frame(frame);
    assert(receive_stream(inject, NULL) == 1);
    heard("Input session ended: invalid frame.\n");
    close_link();

    /* Five silent seconds (on a clock that runs a second per reading) end it; the first PING
     * is answered. */
    open_link();
    send_event((Event){PING, 0, 0, 0});
    send_event((Event){MOVE, 0, 1, 1});
    then_silence = 1;
    assert(receive_stream(inject, NULL) == 1);
    fast_clock = 0;
    heard("Input session ended: timeout, peer silent.\n");
    uint8_t record[RECORD_SIZE];
    Event e;
    assert(recv(SOCK(sent_on), (char *)record, RECORD_SIZE, 0) == RECORD_SIZE);
    assert(open_record(&server_side, frame, record) && decode(&e, frame) && e.kind == PING);
    close_link();

    /* So do five from the start: the server may vanish before its first PING. */
    open_link();
    fast_clock = 1;
#ifndef _WIN32
    alarm(20);  /* a client that waits without a deadline would hang here */
#endif
    assert(receive_stream(inject, NULL) == 1);
#ifndef _WIN32
    alarm(0);
#endif
    fast_clock = 0;
    heard("Input session ended: timeout, peer silent.\n");
    close_link();

    /* A screen that changed size goes out as another HELLO, once, at a PING, unless it is as
     * before or larger than the protocol can say. */
    static const int32_t widths[] = {800, 801, SCREEN_MAX - 1, SCREEN_MAX, SCREEN_MAX + 1};
    is_client = 1;
    for (int i = 0; i < 5; ++i) {
        open_link();
        hello.length = 1;
        hello.width = 800;
        hello.height = 600;
        hello.looked = 0;
        wide = widths[i];
        send_event((Event){PING, 0, 0, 0});
        send_event((Event){PING, 0, 0, 0});
        assert(shutdown(SOCK(sent_on), 1) == 0);
        receive_stream(inject, NULL);
        said();
        net_close(link_fd);
        link_fd = -1;
        int hellos = 0;
        while (recv(SOCK(sent_on), (char *)record, RECORD_SIZE, 0) == RECORD_SIZE) {
            assert(open_record(&server_side, frame, record) && decode(&e, frame));
            if (e.kind == HELLO)
                assert(++hellos == 1 && e.code == 1 && e.x == widths[i] && e.y == 600);
        }
        assert(hellos == (i > 0 && i < 4));
        net_close(sent_on);
    }
    is_client = 0;
    wide = 0;

    /* A held key that cannot be let go in a silence ends it at once. */
    open_link();
    send_event((Event){KEY_DOWN, 4, 0, 0});
    then_silence = 1;
    fail_kinds = 1 << KEY_UP;
    assert(receive_stream(inject, NULL) == 1);
    fast_clock = fail_kinds = 0;
    heard("Input session ended: release failed.\n");
    close_link();

    /* A copy made here cannot go back to a server we can no longer write to. */
    open_link();
    memcpy(clipboard, "before", 6);
    clipboard_size = 6;
    send_event((Event){ABS, 0, 1, 1});
    send_event((Event){KEY_DOWN, 0x06, 0, 0});
    send_event((Event){RESET, 0, 0, 0});
#ifdef _WIN32
    assert(shutdown(SOCK(link_fd), SD_SEND) == 0);
#else
    assert(shutdown(link_fd, SHUT_WR) == 0);
#endif
    assert(receive_stream(inject, NULL) == 1);
    heard("Input session ended: clipboard reply failed.\n");
    close_link();

    /* Nor to one that takes nothing any more: given up in the end, or at once when we are to
     * stop. */
    for (int stopping = 0; stopping <= 1; ++stopping) {
#ifdef _WIN32
        if (stopping)
            break;
#endif
        narrow = 1;
        open_link();
        narrow = 0;
#ifdef _WIN32
        u_long nonblocking = 0;
        assert(ioctlsocket(SOCK(link_fd), FIONBIO, &nonblocking) == 0);
#else
        int sv[2];  /* full at once and for good, where TCP can take a megabyte (FreeBSD) */
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        assert(dup2(sv[0], link_fd) == link_fd && dup2(sv[1], sent_on) == sent_on);
        close(sv[0]);
        close(sv[1]);
        assert(fcntl(link_fd, F_SETFL, 0) == 0);  /* a client's socket blocks */
#endif
        int small = 4096;
        assert(setsockopt(SOCK(link_fd), SOL_SOCKET, SO_SNDBUF, (const char *)&small, sizeof small) == 0);
        clipboard_size = 6;
        send_event((Event){ABS, 0, 1, 1});
        send_event((Event){KEY_DOWN, 0x07, 0, 0});
        send_event((Event){RESET, 0, 0, 0});
#ifndef _WIN32
        struct sigaction act, old;
        memset(&act, 0, sizeof act);
        act.sa_handler = stop;
        assert(sigaction(SIGALRM, &act, &old) == 0);
        if (stopping)
            alarm(1);
#endif
        time_t began = time(NULL);  /* plat_now_ms() may stand still here */
        int broken = receive_stream(inject, NULL);
        assert(stopping ? stopped && time(NULL) - began < 5 : broken);
#ifndef _WIN32
        assert(sigaction(SIGALRM, &old, NULL) == 0);
#endif
        stopped = 0;
        if (stopping)
            said();  /* the signal may come between two records too: then the session ends well */
        else
            heard("Input session ended: clipboard reply failed.\n");
        close_link();
    }

    /* The link breaks with the pointer here. Text copied before it comes back stays here: the
     * reply to ABS and RESET is nothing. */
    open_link();
    send_event((Event){ABS, 0, 1, 1});
    assert(shutdown(SOCK(sent_on), 1) == 0);  /* SHUT_WR, SD_SEND */
    assert(receive_stream(inject, NULL) == 0);
    close_link();
    memcpy(clipboard, "secret", 6);
    clipboard_size = 6;
    open_link();
    send_event((Event){ABS, 0, 1, 1});
    send_event((Event){RESET, 0, 0, 0});
    assert(shutdown(SOCK(sent_on), 1) == 0);
    assert(receive_stream(inject, NULL) == 0);
    assert(shutdown(SOCK(link_fd), 1) == 0);
    assert(recv(SOCK(sent_on), (char *)record, RECORD_SIZE, 0) == 0);
    close_link();
    heard("");
    memset(&clip, 0, sizeof clip);
}

/* run as server and client up to where each gives up. */
static void run_ends(const char *dir, const char *key)
{
    char missing[300], short_key[300], line[700], port[8];
    snprintf(missing, sizeof missing, "%s%cmissing", dir, SEPARATOR);
    snprintf(short_key, sizeof short_key, "%s%cshort", dir, SEPARATOR);
    snprintf(port, sizeof port, "%u", free_port());

    config_default(&config);
    set("mode", "server");
    set("listen", port);
    set("key", missing);
    assert(run() == 1);
    snprintf(line, sizeof line, "cannot load key %s: no such file (make one with: saakvm keygen %s)\n",
             missing, missing);
    heard(line);

    set("key", key);
    int busy = net_listen(port);
    assert(busy >= 0);
    assert(run() == 1);
    heard("cannot listen\n");
    net_close(busy);

    /* No desktop yet, and the GUI goes away while we wait for one. */
    screen_mode = 1;
    orphan();
    assert(run() == 1);
    adopt();
    heard("waiting for the screen (kernel input needs SAAKVM_SCREEN=WIDTHxHEIGHT)\n");

    config_default(&config);
    set("mode", "client");
    snprintf(line, sizeof line, "127.0.0.1:%s", port);
    set("connect", line);
    set("name", "x");
    FILE *f = fopen(short_key, "wb");
    assert(f && fwrite("0123456789012345678901234567890", 1, 31, f) == 31 && fclose(f) == 0);
    set("key", short_key);
    assert(run() == 1);
    snprintf(line, sizeof line, "cannot load key %s: it must be a 32-byte file only you can read\n", short_key);
    heard(line);
    unlink(short_key);

    set("key", key);
    screen_mode = 2;
    assert(run() == 1);
    heard("screen larger than the protocol allows\n");
    screen_mode = 0;
    inject_fails = 1;
    assert(run() == 1);
    inject_fails = 0;
    heard("");

    /* Without a name the host's is used, up to its first dot, in the characters names allow.
     * With nobody listening it says so once; the GUI going away ends the wait. */
    config.name[0] = '\0';
    char host[256] = "", name[NAME_BYTES + 1] = "";
    gethostname(host, sizeof host - 1);
    size_t n = 0;
    for (const char *p = host; *p && *p != '.' && n < NAME_BYTES; ++p)
        if (isalnum((unsigned char)*p) || *p == '_' || *p == '-')
            name[n++] = *p;
    if (!n)
        memcpy(name, "client", sizeof "client");
    orphan();
    assert(run() == 0);
    adopt();
    snprintf(line, sizeof line, "client %s 1024x768 connecting to 127.0.0.1:%s\nwaiting for the server\n",
             name, port);
    heard(line);
    link_fd = -1;
    answer_pings = 0;
}

/* Runs `saakvm config ...` here, its standard output into out. */
static int config_cli(int argc, char **argv, const char *out, char *shown, size_t size)
{
    fflush(stdout);
    int saved = dup(STDOUT_FILENO), fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(saved >= 0 && fd >= 0 && dup2(fd, STDOUT_FILENO) != -1);  /* msvcrt: 0 */
    close(fd);
    optind = 1;  /* each earlier parse ran to its end */
    int status = configured(argc, argv, 1);
    fflush(stdout);
    assert(dup2(saved, STDOUT_FILENO) != -1);
    close(saved);
    FILE *f = fopen(out, "r");
    assert(f);
    shown[fread(shown, 1, size - 1, f)] = '\0';
    fclose(f);
    return status;
}

#define USAGE "usage: saakvm run|config [-f FILE] [-m server|client] [-c HOST:PORT]\n" \
    "       [-l PORT] [-k KEYFILE] [-t fN] [-q fN|none] [-n NAME] [-s 'NAME X Y'|NAME]...\n" \
    "       [-w (config only)]\n"

static void config_ends(const char *dir, const char *key)
{
    char conf[300], out[300], want[1300], shown[1300], path[1200], file[320];
    snprintf(conf, sizeof conf, "%s%cc.conf", dir, SEPARATOR);
    snprintf(out, sizeof out, "%s%cout", dir, SEPARATOR);

    /* The hotkeys from the command line, written and shown the same. */
    char *keys[] = {"config", "-f", conf, "-m", "server", "-k", (char *)key, "-t", "f7", "-q", "none", "-w", NULL};
    assert(config_cli(12, keys, out, shown, sizeof shown) == 0);
    snprintf(want, sizeof want, "mode = server\nlisten = 24801\nkey = %s\ntoggle_key = f7\nquit_key = none\n", key);
    assert(!strcmp(shown, want));
    FILE *f = fopen(conf, "r");
    assert(f);
    shown[fread(shown, 1, sizeof shown - 1, f)] = '\0';
    fclose(f);
    assert(!strcmp(shown, want));
    unlink(conf);

    /* One option more than a full layout and every setting. */
    static char *many[2 + 2 * (SCREENS + 17)];  /* NULL-terminated, as argv is */
    many[0] = "config";
    for (int i = 0; i <= SCREENS + 16; ++i) {
        many[1 + 2 * i] = "-s";
        many[2 + 2 * i] = "x 1 0";
    }
    assert(config_cli(1 + 2 * (SCREENS + 17), many, out, shown, sizeof shown) == 2 && !shown[0]);
    heard(USAGE);

    /* No -f: the per-user file, here missing, so only the options count. */
#ifdef _WIN32
    char env[400];
    snprintf(env, sizeof env, "APPDATA=%s", dir);
    assert(_putenv(env) == 0);
#else
    assert(setenv("XDG_CONFIG_HOME", dir, 1) == 0);
#endif
    char *bare[] = {"config", "-m", "server", NULL};
    assert(config_path(path, sizeof path));
    assert(config_cli(3, bare, out, shown, sizeof shown) == 2 && !shown[0]);
    snprintf(want, sizeof want, "%s: key is not set\n", path);
    heard(want);
    unlink(out);

    /* Writes that cannot happen leave nothing behind. */
    config_default(&config);
    for (int i = 0; i < 1100; ++i)
        path[i] = i % 2 ? '/' : 'a';
    path[1100] = '\0';
    errno = 0;
    assert(!save_config(&config, path) && errno == ENAMETOOLONG);
    snprintf(file, sizeof file, "%s%cfile", dir, SEPARATOR);
    f = fopen(file, "w");
    assert(f && fclose(f) == 0);
    snprintf(path, sizeof path, "%s%ca%cb%cs.conf", file, SEPARATOR, SEPARATOR, SEPARATOR);
    assert(!save_config(&config, path));  /* the parent is under a file */
    snprintf(path, sizeof path, "%s%ca%cs.conf", file, SEPARATOR, SEPARATOR);
    assert(!save_config(&config, path));  /* the directory is */
    unlink(file);
    snprintf(path, sizeof path, "%s%csub", dir, SEPARATOR);
    assert(mkdir(path, 0700) == 0);
    assert(!save_config(&config, path));  /* a directory where the file goes */
    snprintf(file, sizeof file, "%s%csub.%ld.tmp", dir, SEPARATOR, (long)getpid());
    assert(!fopen(file, "r"));
    rmdir(path);

    /* What another writer has begun is neither removed nor taken over. */
    snprintf(path, sizeof path, "%s.tmp", conf);
    f = fopen(path, "w");
    assert(f && fputs("theirs", f) >= 0 && fclose(f) == 0);
    assert(save_config(&config, conf));
    f = fopen(path, "r");
    assert(f && fgets(shown, sizeof shown, f) && !strcmp(shown, "theirs") && fclose(f) == 0);
    unlink(path);

#ifndef _WIN32
    /* A link, as dotfile managers place it, stays one: the file behind it is written. */
    struct stat st;
    snprintf(file, sizeof file, "%s%clink", dir, SEPARATOR);
    assert(symlink("c.conf", file) == 0);
    config.quit = 1;
    assert(save_config(&config, file));
    assert(lstat(file, &st) == 0 && S_ISLNK(st.st_mode));
    assert(lstat(conf, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600);
    f = fopen(conf, "r");
    assert(f);
    shown[fread(shown, 1, sizeof shown - 1, f)] = '\0';
    fclose(f);
    assert(strstr(shown, "quit_key = f1\n"));
    /* One that leads nowhere is no place to write to. */
    unlink(conf);
    assert(!save_config(&config, file) && errno == ENOENT);
    assert(lstat(file, &st) == 0 && S_ISLNK(st.st_mode));
    unlink(file);
#endif
    unlink(conf);
}

#ifndef _WIN32
static void sender_tick(void)
{
    assert(capture->tick() < 0);
}

/* `saakvm send` and `receive` when their ends fail. */
static void pipe_ends(void)
{
    open_link();
    assert(shutdown(link_fd, SHUT_WR) == 0);
    scene = sender_tick;
    assert(run_sender() == 1);
    scene = NULL;
    heard("Local control active. F8 toggles forwarding. F12 exits.\n"
          "Capture or transport stopped. Local input restored.\n");
    memset(&sender, 0, sizeof sender);
    assert(on_event((Event){KEY_DOWN, 0x41, 0, 0}) == CAPTURE_STOP);
    close_link();

    FILE *f = tmpfile();
    assert(f);
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    assert(saved >= 0 && dup2(fileno(f), STDOUT_FILENO) == STDOUT_FILENO);
    assert(send_input() == 1);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
    fclose(f);
    heard("send requires a pipe on stdout\n");

    inject_fails = 1;
    assert(receive_input() == 1);
    inject_fails = 0;
    heard("");
}
#endif

/* ---- a lossy link: the client reaches the server through a proxy in this process ---- */

/* What TCP shows of a bad network: delay and jitter, a slow link, reads cut at any byte, and
 * stalls of 200 ms to 2 s while a lost segment waits for its retransmission. The choices
 * come from a fixed seed; only the machine's timing differs from run to run. */
static uint32_t lossy_seed = 0x5aa4b1;

static uint32_t lossy_rand(uint32_t n)  /* 0 to n - 1 */
{
    lossy_seed ^= lossy_seed << 13;
    lossy_seed ^= lossy_seed >> 17;
    lossy_seed ^= lossy_seed << 5;
    return lossy_seed % n;
}

static struct {
    long delay, jitter;      /* ms before bytes read go on */
    long bytes_per_ms;       /* 0: as fast as the sockets take them */
    long pause;              /* up to this many ms after 1 in 64 writes that cut a read short */
    uint32_t stall_odds;     /* 1 in this many writes stalls (0: none), at most once a second */
    long stall_min, stall_max;
} lossy;

enum { FLOW_BYTES = 65536, FLOW_SEGS = 1024, PAIRS = 4 };

/* One direction: bytes read from one socket wait their turn, then go on to the other. */
typedef struct {
    int from, to, eof, shut, hold;  /* hold: nothing goes on, as on a dead route */
    uint8_t buf[FLOW_BYTES];
    size_t head, tail;              /* buf[head, tail) is read and not passed on yet */
    uint64_t got, sent;             /* stream offsets: read so far, passed on so far */
    uint64_t seg_end[FLOW_SEGS], seg_at[FLOW_SEGS];  /* each read: where it ends, when it may go */
    int seg_head, segs;
    uint64_t newest, wait_until, calm, credit_at, last_write, eof_at;
    long credit;
    uint64_t stall_at, reset_at;    /* nonzero: stall or reset when sent reaches it */
    long stall_ms;
    uint64_t stalled;               /* when the last stall began */
} Flow;

typedef struct {
    int live;
    Flow up, down;                  /* client to server, server to client */
} Pair;

static Pair pairs[PAIRS];
static Pair *pair;                  /* the newest connection */
static int proxy_listener;
static long (*real_tick)(void);

/* hard: with a RST, which a socket the peer has closed may refuse to arrange */
static void pair_close(Pair *p, int hard)
{
    struct linger now = {1, 0};
    int fds[2] = {p->up.from, p->down.from};
    for (int i = 0; i < 2; ++i) {
        if (hard)
            setsockopt(SOCK(fds[i]), SOL_SOCKET, SO_LINGER, (const char *)&now, sizeof now);
        net_close(fds[i]);
    }
    p->live = 0;
}

/* Reads what has come, passes on what is due; -1 when the connection must be reset. */
static int flow_pump(Flow *f, uint64_t now)
{
    if (!f->eof && f->segs < FLOW_SEGS) {
        if (f->tail == FLOW_BYTES && f->head) {
            memmove(f->buf, f->buf + f->head, f->tail - f->head);
            f->tail -= f->head;
            f->head = 0;
        }
        long n = f->tail < FLOW_BYTES ? net_recv(f->from, f->buf + f->tail, FLOW_BYTES - f->tail) : 0;
        if (n < 0) {
            f->eof = 1;
            f->eof_at = now;
        } else if (n > 0) {
            uint64_t at = now + (uint64_t)lossy.delay + lossy_rand((uint32_t)lossy.jitter + 1);
            if (at < f->newest)
                at = f->newest;  /* a stream: later bytes never pass earlier ones */
            f->newest = at;
            f->tail += (size_t)n;
            f->got += (uint64_t)n;
            int k = (f->seg_head + f->segs++) % FLOW_SEGS;
            f->seg_end[k] = f->got;
            f->seg_at[k] = at;
        }
    }
    if (lossy.bytes_per_ms) {
        uint64_t elapsed = now - f->credit_at < 50 ? now - f->credit_at : 50;  /* bursts of 50 ms */
        f->credit += (long)elapsed * lossy.bytes_per_ms;
        if (f->credit > 50 * lossy.bytes_per_ms)
            f->credit = 50 * lossy.bytes_per_ms;
    }
    f->credit_at = now;
    while (!f->hold && f->segs && now >= f->seg_at[f->seg_head] && now >= f->wait_until) {
        uint64_t end = f->seg_end[f->seg_head];
        uint64_t n = 1 + lossy_rand(64);
        if (n > end - f->sent)
            n = end - f->sent;
        if (f->stall_at > f->sent && f->stall_at - f->sent < n)
            n = f->stall_at - f->sent;
        if (f->reset_at > f->sent && f->reset_at - f->sent < n)
            n = f->reset_at - f->sent;
        if (lossy.bytes_per_ms && (long)n > f->credit)
            n = (uint64_t)f->credit;
        if (!n)
            break;
        long w = net_send_some(f->to, f->buf + f->head, (size_t)n);
        if (w < 0)
            return -1;
        if (!w)
            break;
        f->head += (size_t)w;
        f->sent += (uint64_t)w;
        f->credit -= lossy.bytes_per_ms ? w : 0;
        f->last_write = now;
        if (f->head == f->tail)
            f->head = f->tail = 0;
        if (f->sent == end) {
            f->seg_head = (f->seg_head + 1) % FLOW_SEGS;
            --f->segs;
        }
        if (f->sent == f->reset_at)
            return -1;
        if (f->sent == f->stall_at) {
            f->stall_at = 0;
            f->stalled = now;
            f->wait_until = now + (uint64_t)f->stall_ms;
        } else if (lossy.stall_odds && now >= f->calm && !lossy_rand(lossy.stall_odds)) {
            f->stalled = now;
            f->wait_until = now + (uint64_t)lossy.stall_min
                + lossy_rand((uint32_t)(lossy.stall_max - lossy.stall_min + 1));
            f->calm = f->wait_until + 1000;  /* two stalls in a row would be one of over 1 s */
        } else if (lossy.pause && f->sent != end && !lossy_rand(64))
            f->wait_until = now + lossy_rand((uint32_t)lossy.pause + 1);
        if (f->wait_until > now)
            break;
    }
    if (f->eof && !f->segs && !f->hold && !f->shut) {  /* the FIN goes on after the data */
#ifdef _WIN32
        shutdown(SOCK(f->to), SD_SEND);
#else
        shutdown(f->to, SHUT_WR);
#endif
        f->shut = 1;
    }
    return 0;
}

static void lossy_pump(void)
{
    uint64_t now = plat_now_ms();
    uint8_t from[16];
    for (int fd; (fd = net_accept_socket(proxy_listener, from)) >= 0;) {
        Pair *p = pairs;
        while (p < pairs + PAIRS && p->live)
            ++p;
        assert(p < pairs + PAIRS);
        memset(p, 0, sizeof *p);
        p->live = 1;
        p->up.from = p->down.to = fd;
        p->up.to = p->down.from = dial(listen_port, 0);
        pair = p;
    }
    for (Pair *p = pairs; p < pairs + PAIRS; ++p)
        if (p->live && (flow_pump(&p->up, now) < 0 || flow_pump(&p->down, now) < 0))
            pair_close(p, 1);
        else if (p->live && p->up.shut && p->down.shut)
            pair_close(p, 0);
}

static long lossy_tick(void)
{
    lossy_pump();
    long wait = real_tick();
    lossy_pump();
    return wait;
}

/* Runs the server and the link for ms. */
static void lossy_for(long ms)
{
    for (uint64_t end = plat_now_ms() + (uint64_t)ms; plat_now_ms() < end; pause_ms(1))
        capture->tick();
}

static int lossy_wait(int (*done)(void), long ms)
{
    for (uint64_t end = plat_now_ms() + (uint64_t)ms; !done(); pause_ms(1)) {
        if (plat_now_ms() >= end)
            return 0;
        capture->tick();
    }
    return 1;
}

/* The client's next log line if one comes within ms; the server and the link run meanwhile. */
static int next_line(char *line, size_t size, long ms)
{
    for (uint64_t end = plat_now_ms() + (uint64_t)ms;;) {
        char *nl = memchr(pending, '\n', pending_used);
        if (nl) {
            size_t length = (size_t)(nl - pending);
            assert(length < size);
            memcpy(line, pending, length);
            line[length] = '\0';
            memmove(pending, nl + 1, pending_used - length - 1);
            pending_used -= length + 1;
            return 1;
        }
        long n = log_read(pending + pending_used, sizeof pending - pending_used);
        if (n > 0) {
            pending_used += (size_t)n;
            continue;
        }
        if (plat_now_ms() >= end)
            return 0;
        capture->tick();
        pause_ms(1);
    }
}

static void lossy_expect(const char *want, long ms)
{
    char line[96];
    if (!next_line(line, sizeof line, ms)) {
        fprintf(stderr, "client logged nothing in %ld ms, expected \"%s\"; core said \"%s\"\n", ms, want,
                said());
        assert(0);
    }
    if (strcmp(line, want) != 0) {
        fprintf(stderr, "client logged \"%s\", expected \"%s\"\n", line, want);
        assert(0);
    }
}

static int lossy_running(void)
{
    return find_running("right-hand-screen", -1) >= 0;
}

static int lossy_gone(void)
{
    return !lossy_running();
}

static int big_text_back(void)
{
    if (clipboard_size != CLIP_MAX)
        return 0;
    for (size_t i = 0; i < CLIP_MAX; ++i)
        if (clipboard[i] != (char)('a' + (i * 7 + 5) % 26))  /* what fill_text(5) wrote there */
            return 0;
    return 1;
}

/* Where the client's next record starts: after the 48-byte handshake answer, 28 bytes each. */
static uint64_t next_record(const Flow *f)
{
    return f->sent <= 48 ? 48 : 48 + (f->sent - 48 + RECORD_SIZE - 1) / RECORD_SIZE * RECORD_SIZE;
}

static void at_pointer(char *want, size_t size)
{
    snprintf(want, size, "12 0 %ld %ld", (long)server.x, (long)server.y);
}

static void clip_line(char *want, size_t size)
{
    uint64_t hash = text_hash((const uint8_t *)clipboard, clipboard_size);
    snprintf(want, size, "clip %lu bytes %08lx%08lx", (unsigned long)clipboard_size,
             (unsigned long)(hash >> 32), (unsigned long)(hash & 0xffffffff));
}

/* Server 1024x768 with the client "right-hand-screen" 800x600 at 1,0, through the proxy. */
static void lossy_script(void)
{
    static Capture wrapped;
    wrapped = *capture;
    real_tick = wrapped.tick;
    wrapped.tick = lossy_tick;
    capture = &wrapped;
    char want[96], clip_want[96], line[96];

    /* It joins over a slow (64 KB/s), jittery link with reads cut short. */
    lossy.delay = 20;
    lossy.jitter = 40;
    lossy.bytes_per_ms = 64;
    lossy.pause = 5;
    clipboard_size = 0;
    start_client();
    assert(lossy_wait(lossy_running, 10000));
    char started[200];
    snprintf(started, sizeof started, "server 1024x768 listening on %u, 1 screen(s) placed\n"
             "Local control active. F8 toggles forwarding. F12 exits.\n"
             "client right-hand-screen connected 800x600 at 1,0\n", listen_port);
    heard(started);

    /* Order holds through stalls of 200 to 600 ms, and no key is let go in them. */
    lossy.stall_odds = 60;
    lossy.stall_min = 200;
    lossy.stall_max = 600;
    assert(event(MOVE, 0, 2000, 0) == SWALLOW_ACTIVE);
    at_pointer(want, sizeof want);
    lossy_expect(want, 5000);
    enum { ORDERED = 240 };
    static char lines[ORDERED][32];
    int sent = 0, seen = 0;
    while (seen < ORDERED) {
        if (sent < ORDERED) {
            int code = 0x1E + sent / 4 % 10;  /* '1' to '0': no hotkey, no copy */
            if (sent % 4 == 0 || sent % 4 == 2) {
                assert(event(sent % 4 ? KEY_UP : KEY_DOWN, code, 0, 0) == SWALLOW_ACTIVE);
                snprintf(lines[sent], sizeof lines[sent], "%d %d 0 0", sent % 4 ? KEY_UP : KEY_DOWN, code);
            } else {
                assert(event(MOVE, 0, 1, 0) == SWALLOW_ACTIVE);
                at_pointer(lines[sent], sizeof lines[sent]);
            }
            ++sent;
            lossy_for((long)lossy_rand(20));
        }
        while (seen < sent && next_line(line, sizeof line, sent < ORDERED ? 0 : 5000)) {
            if (strcmp(line, lines[seen]) != 0) {
                fprintf(stderr, "client logged \"%s\", expected \"%s\"\n", line, lines[seen]);
                assert(0);
            }
            ++seen;
        }
        assert(sent < ORDERED || seen == ORDERED);
    }

    /* 1.8 s inside a record, as a segment waits for a retransmission after a timeout: the
     * held key is let go after 1 s, and the session goes on with nothing lost. */
    lossy.stall_odds = 0;
    lossy_for(300);
    int slot = find_running("right-hand-screen", -1);
    uint64_t since = server.client[slot].since;
    assert(event(KEY_DOWN, 0x04, 0, 0) == SWALLOW_ACTIVE);
    lossy_expect("2 4 0 0", 3000);
    pair->down.stall_at = next_record(&pair->down) + 11;
    pair->down.stall_ms = 1800;
    assert(event(MOVE, 0, 1, 0) == SWALLOW_ACTIVE);
    at_pointer(want, sizeof want);
    lossy_expect("3 4 0 0", 3000);
    long held = (long)(plat_now_ms() - pair->down.stalled);
    assert(held >= 700 && held < 1600);
    lossy_expect(want, 3000);
    assert(find_running("right-hand-screen", -1) == slot && server.client[slot].since == since);
    assert(event(KEY_UP, 0x04, 0, 0) == SWALLOW_ACTIVE);  /* already up there: not injected */
    assert(event(MOVE, 0, 1, 0) == SWALLOW_ACTIVE);
    at_pointer(want, sizeof want);
    lossy_expect(want, 3000);
    heard("pointer on right-hand-screen\n");

    /* The longest clipboard both ways through stalls at 128 KB/s, over 5 s each: it arrives
     * whole, and neither side takes the other for silent or gone meanwhile. */
    lossy.bytes_per_ms = 128;
    lossy.stall_odds = 5000;
    assert(event(KEY_DOWN, 0x41, 0, 0) == CAPTURE_SWALLOW);
    lossy_expect("12 0 799 300", 20000);  /* after a copy from there, if there is one */
    lossy_expect("9 0 0 0", 3000);
    assert(event(KEY_UP, 0x41, 0, 0) == CAPTURE_SWALLOW);
    fill_text(11);
    clip_line(clip_want, sizeof clip_want);
    assert(event(MOVE, 0, 2000, 0) == SWALLOW_ACTIVE);
    at_pointer(want, sizeof want);
    lossy_expect(clip_want, 20000);
    lossy_expect(want, 3000);
    assert(event(KEY_DOWN, 0x07, 0, 0) == SWALLOW_ACTIVE);
    lossy_expect("2 7 0 0", 3000);
    assert(event(KEY_UP, 0x07, 0, 0) == SWALLOW_ACTIVE);
    lossy_expect("3 7 0 0", 3000);
    assert(event(MOVE, 0, -2000, 0) == 0);
    lossy_expect("12 0 799 300", 20000);  /* after a copy from there, if there is one */
    lossy_expect("9 0 0 0", 3000);
    assert(lossy_wait(big_text_back, 20000));
    lossy.bytes_per_ms = 1000;
    clip_line(clip_want, sizeof clip_want);
    heard("pointer on server\npointer on right-hand-screen\npointer on server\n");

    /* A reset inside a record: the held key is let go at once, the client comes back. */
    lossy.stall_odds = 0;
    assert(event(MOVE, 0, 2000, 0) == SWALLOW_ACTIVE);  /* it has this text already */
    at_pointer(want, sizeof want);
    lossy_expect(want, 3000);
    assert(event(KEY_DOWN, 0x08, 0, 0) == SWALLOW_ACTIVE);
    lossy_expect("2 8 0 0", 3000);
    lossy_for(300);
    pair->down.reset_at = next_record(&pair->down) + 13;
    assert(event(MOVE, 0, 1, 0) == SWALLOW_ACTIVE);
    lossy_expect("3 8 0 0", 3000);
    uint64_t reset = plat_now_ms();
    assert(lossy_wait(lossy_gone, 3000));
    const char *got = said();  /* its read or a write may see the reset first */
    if (strncmp(got, "pointer on right-hand-screen\nclient right-hand-screen left (", 60) != 0
        || !strstr(got, ")\npointer on server\n")) {
        fprintf(stderr, "core said \"%s\"\n", got);
        assert(0);
    }
    assert(lossy_wait(lossy_running, 10000));
    long back = (long)(plat_now_ms() - reset);
    assert(back >= 900 && back < 6000);  /* it waits a second between tries */
    heard("client right-hand-screen connected 800x600 at 1,0\n");

    /* A dead route: nothing either way. The key is let go after 1 s; each side gives up after
     * 5 s of silence, and the client comes back on a new connection. */
    assert(event(MOVE, 0, 2000, 0) == SWALLOW_ACTIVE);  /* a new session gets the text again */
    at_pointer(want, sizeof want);
    lossy_expect(clip_want, 20000);
    lossy_expect(want, 3000);
    assert(event(KEY_DOWN, 0x08, 0, 0) == SWALLOW_ACTIVE);
    lossy_expect("2 8 0 0", 3000);
    lossy_for(300);
    Pair *dead = pair;
    dead->up.hold = dead->down.hold = 1;
    lossy_expect("3 8 0 0", 3000);
    held = (long)(plat_now_ms() - dead->down.last_write);
    assert(held >= 800 && held < 1600);
    uint64_t server_gone = 0, end = plat_now_ms() + 9000;
    for (; (!server_gone || !dead->up.eof) && plat_now_ms() < end; pause_ms(1)) {
        capture->tick();
        if (!server_gone && lossy_gone())
            server_gone = plat_now_ms();
    }
    assert(server_gone && dead->up.eof);
    long server_waited = (long)(server_gone - dead->up.last_write);
    long client_waited = (long)(dead->up.eof_at - dead->down.last_write);
    assert(server_waited >= 5000 && server_waited < 6500);
    assert(client_waited >= 4900 && client_waited < 6500);
    heard("pointer on right-hand-screen\nclient right-hand-screen left (silent)\npointer on server\n");
    assert(lossy_wait(lossy_running, 10000));
    pair_close(dead, 1);
    heard("client right-hand-screen connected 800x600 at 1,0\n");

    /* Stopped with the pointer there: the client is told to let go. */
    assert(event(MOVE, 0, 2000, 0) == SWALLOW_ACTIVE);
    at_pointer(want, sizeof want);
    lossy_expect(clip_want, 20000);
    lossy_expect(want, 3000);
    stopped = 1;
    assert(capture->tick() < 0);
    lossy_expect("9 0 0 0", 3000);
    heard("pointer on right-hand-screen\n");
}

static void lossy_client(unsigned port, const char *key);
static void lossy_client_end(void);

static void lossy_run(const char *key)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(0x7f000001);
    addr_size size = sizeof address;
    proxy_listener = (int)socket(AF_INET, SOCK_STREAM, 0);
    assert(proxy_listener >= 0 && bind(SOCK(proxy_listener), (struct sockaddr *)&address, size) == 0);
    assert(listen(SOCK(proxy_listener), 4) == 0);
    assert(getsockname(SOCK(proxy_listener), (struct sockaddr *)&address, &size) == 0);
    assert(net_nonblocking(proxy_listener));
    pending_used = 0;  /* the first client's last lines */
    lossy_client(ntohs(address.sin_port), key);

    char port[8];
    listen_port = free_port();
    snprintf(port, sizeof port, "%u", listen_port);
    config_default(&config);
    set("mode", "server");
    set("listen", port);
    set("key", key);
    set("screen", "right-hand-screen 1 0");
    scene = lossy_script;
    assert(run() == 0);
    scene = NULL;
    stopped = 0;
    heard("client right-hand-screen left (server stopped)\npointer on server\n");
    lossy_client_end();
    for (Pair *p = pairs; p < pairs + PAIRS; ++p)
        if (p->live)
            pair_close(p, 0);
    net_close(proxy_listener);
    pending_used = 0;
}

static void more(const char *dir, const char *key)
{
    stopped = 0;
    clipboard_size = 0;
    assert(key_load(psk, key));
    listen_to_core();

    quit_key = 0;
    announce();
    quit_key = 0x45;
    heard("Local control active. F8 toggles forwarding. Ctrl-C exits.\n");

    char port[8];
    listen_port = free_port();
    snprintf(port, sizeof port, "%u", listen_port);
    config_default(&config);
    set("mode", "server");
    set("listen", port);
    set("key", key);
    set("screen", "a 1 0");
    set("screen", "b -1 0");
    scene = peers_script;
    assert(run() == 0);
    scene = NULL;
    stopped = 0;
    heard("");

    lossy_run(key);
    receive_ends();
    run_ends(dir, key);
    config_ends(dir, key);
#ifndef _WIN32
    pipe_ends();
#endif
    stop_listening();

    /* A GUI that is not our parent (POSIX) or not a process (Windows) is refused at start. */
#ifdef _WIN32
    char *version[] = {"saakvm", "version", NULL};
    assert(_putenv("SAAKVM_PARENT=0") == 0);
    assert(saakvm_main(2, version) == 1 && !parent);
    assert(_putenv("SAAKVM_PARENT=") == 0);
#else
    char *version[] = {"saakvm", "version", NULL}, other[24];
    snprintf(other, sizeof other, "%ld", (long)getppid() + 1);
    assert(setenv("SAAKVM_PARENT", other, 1) == 0);
    assert(saakvm_main(2, version) == 1);
    assert(unsetenv("SAAKVM_PARENT") == 0);
    adopt();
#endif
    crypto_wipe(psk, KEY_SIZE);
}

#ifdef _WIN32
static unsigned free_port(void)
{
    SOCKET fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    int size = sizeof address;
    assert(fd != INVALID_SOCKET && bind(fd, (struct sockaddr *)&address, size) == 0);
    assert(getsockname(fd, (struct sockaddr *)&address, &size) == 0);
    closesocket(fd);
    return ntohs(address.sin_port);
}

/* The client again, through the lossy link's proxy. */
static HANDLE lossy_process;
static DWORD lossy_pid;

static void lossy_client(unsigned port, const char *key)
{
    char self[MAX_PATH], command[3 * MAX_PATH];
    SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
    HANDLE log_child = NULL, start_child = NULL;  /* clang: a failed first CreatePipe skips the second */
    assert(SetHandleInformation((HANDLE)(SOCKET)proxy_listener, HANDLE_FLAG_INHERIT, 0));
    assert(CreatePipe(&log_r, &log_child, &inherit, 0) && CreatePipe(&start_child, &start_w, &inherit, 0));
    assert(SetHandleInformation(log_r, HANDLE_FLAG_INHERIT, 0)
           && SetHandleInformation(start_w, HANDLE_FLAG_INHERIT, 0));
    DWORD length = GetModuleFileNameA(NULL, self, sizeof self);
    assert(length && length < sizeof self);
    snprintf(command, sizeof command, "\"%s\" client %u %lu %lu %lu \"%s\"", self, port,
             (unsigned long)(uintptr_t)log_child, (unsigned long)(uintptr_t)start_child,
             (unsigned long)GetCurrentProcessId(), key);
    STARTUPINFOA startup;
    memset(&startup, 0, sizeof startup);
    startup.cb = sizeof startup;
    PROCESS_INFORMATION child;
    assert(CreateProcessA(NULL, command, NULL, NULL, TRUE, CREATE_NEW_PROCESS_GROUP, NULL, NULL,
                          &startup, &child));
    CloseHandle(log_child);
    CloseHandle(start_child);
    CloseHandle(child.hThread);
    lossy_process = child.hProcess;
    lossy_pid = child.dwProcessId;
}

static void lossy_client_end(void)
{
    DWORD status = 1;
    assert(GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, lossy_pid));
    int done = WaitForSingleObject(lossy_process, 3000) == WAIT_OBJECT_0;
    if (!done) {
        TerminateProcess(lossy_process, 1);
        WaitForSingleObject(lossy_process, INFINITE);
    }
    assert(done && GetExitCodeProcess(lossy_process, &status) && status == 0);
    CloseHandle(lossy_process);
    CloseHandle(log_r);
    CloseHandle(start_w);
}

/* test-core client PORT LOG START PARENT KEY: the client side, started by main below. */
static int client_main(char **argv)
{
    char parent_pid[40], connect_to[32], go;
    DWORD got = 0;
    is_client = 1;
    snprintf(parent_pid, sizeof parent_pid, "SAAKVM_PARENT=%s", argv[5]);
    assert(_putenv(parent_pid) == 0);
    log_w = _open_osfhandle((intptr_t)strtoul(argv[3], NULL, 10), 0);
    assert(log_w >= 0 && _setmode(log_w, _O_BINARY) != -1);
    assert(ReadFile((HANDLE)(uintptr_t)strtoul(argv[4], NULL, 10), &go, 1, &got, NULL) && got == 1);
    snprintf(connect_to, sizeof connect_to, "127.0.0.1:%s", argv[2]);
    char *args[] = {"saakvm", "run", "-f", "NUL", "-m", "client", "-c", connect_to,
                    "-k", argv[6], "-n", "right-hand-screen", NULL};
    return saakvm_main(12, args);
}

int main(int argc, char **argv)
{
    core_err = real_stderr();
    if (argc == 7 && !strcmp(argv[1], "client"))
        return client_main(argv);
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    char dir[MAX_PATH + 32], key[MAX_PATH + 48], port[8], self[MAX_PATH], command[3 * MAX_PATH];
    DWORD length = GetTempPathA(MAX_PATH, dir);
    assert(length && length < MAX_PATH);
    snprintf(dir + length, sizeof dir - length, "saakvm-core-%lu", (unsigned long)GetCurrentProcessId());
    assert(_mkdir(dir) == 0);
    snprintf(key, sizeof key, "%s\\key", dir);
    assert(key_generate(key));
    snprintf(port, sizeof port, "%u", free_port());

    SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
    HANDLE log_child = NULL, start_child = NULL;  /* clang: a failed first CreatePipe skips the second */
    assert(CreatePipe(&log_r, &log_child, &inherit, 0) && CreatePipe(&start_child, &start_w, &inherit, 0));
    assert(SetHandleInformation(log_r, HANDLE_FLAG_INHERIT, 0)
           && SetHandleInformation(start_w, HANDLE_FLAG_INHERIT, 0));
    length = GetModuleFileNameA(NULL, self, sizeof self);
    assert(length && length < sizeof self);
    /* the client stops when we die, as with its GUI: no stray process */
    snprintf(command, sizeof command, "\"%s\" client %s %lu %lu %lu \"%s\"", self, port,
             (unsigned long)(uintptr_t)log_child, (unsigned long)(uintptr_t)start_child,
             (unsigned long)GetCurrentProcessId(), key);
    STARTUPINFOA startup;
    memset(&startup, 0, sizeof startup);
    startup.cb = sizeof startup;
    PROCESS_INFORMATION child;
    /* Its own process group, so a Ctrl-Break reaches it alone. */
    assert(CreateProcessA(NULL, command, NULL, NULL, TRUE, CREATE_NEW_PROCESS_GROUP, NULL, NULL,
                          &startup, &child));
    CloseHandle(log_child);
    CloseHandle(start_child);
    CloseHandle(child.hThread);

    char *argv_server[] = {"saakvm", "run", "-f", "NUL", "-m", "server", "-l", port, "-k", key,
                           "-s", "right-hand-screen 1 0", "-s", "up 0 -1", "-s", "left -1 0", "-s", "down 0 1", NULL};
    int stdin_open = _get_osfhandle(STDIN_FILENO) != -1;
    assert(saakvm_main(18, argv_server) == 0);
    assert(!stdin_open || _get_osfhandle(STDIN_FILENO) != -1);  /* only its own sockets were closed */
    assert(server.client[0].fd < 0);  /* the server dropped its client on the way out */
    for (int i = 0; i < KEY_SIZE; ++i)
        assert(!server.psk[i]);
    puts("skipped: descriptor limit checks; Windows has no RLIMIT_NOFILE");
    stopped = 0;

    /* A stopped service (Ctrl-Break, as Ctrl-C from the GUI): the client ends cleanly, and soon. */
    DWORD status = 1;
    assert(GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, child.dwProcessId));
    int done = WaitForSingleObject(child.hProcess, 3000) == WAIT_OBJECT_0;
    if (!done) {
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, INFINITE);
    }
    assert(done && GetExitCodeProcess(child.hProcess, &status) && status == 0);
    CloseHandle(child.hProcess);
    CloseHandle(log_r);
    CloseHandle(start_w);
    puts("skipped: saakvm send and receive; Windows builds have no stdio modes");
    more(dir, key);

    unlink(key);
    _rmdir(dir);
    puts("core server/client tests passed");
    return 0;
}
#else
static unsigned free_port(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    socklen_t size = sizeof address;
    assert(fd >= 0 && bind(fd, (struct sockaddr *)&address, size) == 0);
    assert(getsockname(fd, (struct sockaddr *)&address, &size) == 0);
    close(fd);
    return ntohs(address.sin_port);
}

/* The client again, through the lossy link's proxy. */
static pid_t lossy_pid;

static void lossy_client(unsigned port, const char *key)
{
    int start[2], log[2];
    char parent_pid[24], connect_to[32];
    snprintf(parent_pid, sizeof parent_pid, "%ld", (long)getpid());
    snprintf(connect_to, sizeof connect_to, "127.0.0.1:%u", port);
    assert(pipe(start) == 0 && pipe(log) == 0);
    lossy_pid = fork();
    assert(lossy_pid >= 0);
    if (lossy_pid == 0) {
        char go;
        core_err = real_stderr();  /* not the server's file of status lines */
        is_client = 1;
        clipboard_size = 0;
        setenv("SAAKVM_PARENT", parent_pid, 1);
        net_close(proxy_listener);
        log_w = log[1];
        close(log[0]);
        close(start[1]);
        assert(read(start[0], &go, 1) == 1);
        char *argv[] = {"saakvm", "run", "-f", "/dev/null", "-m", "client", "-c", connect_to,
                        "-k", (char *)key, "-n", "right-hand-screen", NULL};
        optind = 1;  /* the server's parse ran to its end */
        _exit(saakvm_main(12, argv));
    }
    close(start[0]);
    close(log[1]);
    if (start_w >= 0)
        close(start_w);
    if (log_r >= 0)
        close(log_r);
    start_w = start[1];
    log_r = log[0];
    assert(fcntl(log_r, F_SETFL, fcntl(log_r, F_GETFL) | O_NONBLOCK) == 0);
}

static void lossy_client_end(void)
{
    int status, done = 0;
    kill(lossy_pid, SIGHUP);  /* its terminal closed: held keys must still be let go */
    for (int i = 0; i < 300 && !done; ++i) {
        done = waitpid(lossy_pid, &status, WNOHANG) == lossy_pid;
        if (!done)
            pause_ms(10);
    }
    if (!done) {
        kill(lossy_pid, SIGKILL);
        waitpid(lossy_pid, &status, 0);
    }
    assert(done && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void)
{
    core_err = real_stderr();
    const char *tmp = getenv("TMPDIR");
    char dir[200], key[256], port[8], connect_to[32];
    snprintf(dir, sizeof dir, "%s/saakvm-core-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    assert(mkdtemp(dir));
    snprintf(key, sizeof key, "%s/key", dir);
    assert(key_generate(key));
    snprintf(port, sizeof port, "%u", free_port());
    snprintf(connect_to, sizeof connect_to, "127.0.0.1:%s", port);

    int start[2], log[2];
    assert(pipe(start) == 0 && pipe(log) == 0);
    char parent_pid[24];  /* the client stops when we die, as with its GUI: no stray process */
    snprintf(parent_pid, sizeof parent_pid, "%ld", (long)getpid());
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        char go;
        is_client = 1;
        setenv("SAAKVM_PARENT", parent_pid, 1);
        log_w = log[1];
        close(log[0]);
        close(start[1]);
        assert(read(start[0], &go, 1) == 1);
        char *argv[] = {"saakvm", "run", "-f", "/dev/null", "-m", "client", "-c", connect_to,
                        "-k", key, "-n", "right-hand-screen", NULL};
        _exit(saakvm_main(12, argv));
    }
    close(start[0]);
    close(log[1]);
    start_w = start[1];
    log_r = log[0];
    assert(fcntl(log_r, F_SETFL, fcntl(log_r, F_GETFL) | O_NONBLOCK) == 0);
    char *argv[] = {"saakvm", "run", "-f", "/dev/null", "-m", "server", "-l", port, "-k", key,
                    "-s", "right-hand-screen 1 0", "-s", "up 0 -1", "-s", "left -1 0", "-s", "down 0 1", NULL};
    struct rlimit files;
    assert(getrlimit(RLIMIT_NOFILE, &files) == 0);
    files.rlim_cur = files.rlim_cur < 256 ? files.rlim_cur : 256;  /* a common default */
    assert(setrlimit(RLIMIT_NOFILE, &files) == 0);
    int stdin_open = fcntl(STDIN_FILENO, F_GETFD) != -1;
    assert(saakvm_main(18, argv) == 0);
    assert(!stdin_open || fcntl(STDIN_FILENO, F_GETFD) != -1);  /* only its own fds were closed */
    assert(server.client[0].fd < 0);  /* the server dropped its client on the way out */
    for (int i = 0; i < KEY_SIZE; ++i)
        assert(!server.psk[i]);
    /* Room for every client the layout allows, as far as the hard limit lets it. */
    assert(getrlimit(RLIMIT_NOFILE, &files) == 0);
    assert(files.rlim_cur >= (files.rlim_max < SCREENS + 64 ? files.rlim_max : SCREENS + 64));
    stopped = 0;

    kill(pid, SIGTERM);  /* a stopped service: the client ends cleanly, and soon */
    int status, done = 0;
    for (int i = 0; i < 300 && !done; ++i) {
        done = waitpid(pid, &status, WNOHANG) == pid;
        if (!done)
            pause_ms(10);
    }
    if (!done) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    assert(done && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    int out[2];
    assert(pipe(out) == 0 && (pid = fork()) >= 0);
    if (pid == 0) {
        char *argv[] = {"saakvm", "send", NULL};
        sending = 1;
        assert(dup2(out[1], STDOUT_FILENO) == STDOUT_FILENO);
        close(out[0]);
        close(out[1]);
        _exit(saakvm_main(2, argv));
    }
    close(out[1]);
    const Event want[] = {{PING, 0, 0, 0}, {RESET, 0, 0, 0}, {KEY_DOWN, 0x04, 0, 0}, {MOVE, 0, 3, -2},
                          {PING, 0, 0, 0}, {KEY_UP, 0x04, 0, 0}, {RESET, 0, 0, 0}, {RESET, 0, 0, 0},
                          {RESET, 0, 0, 0}, {RESET, 0, 0, 0}};
    uint8_t frames[sizeof want / sizeof *want * FRAME_SIZE + 1];
    size_t got = 0;
    for (ssize_t n; (n = read(out[0], frames + got, sizeof frames - got)) > 0;)
        got += (size_t)n;
    close(out[0]);
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(got == sizeof frames - 1);
    for (size_t i = 0; i < sizeof want / sizeof *want; ++i) {
        Event e;
        assert(decode(&e, frames + i * FRAME_SIZE));
        assert(e.kind == want[i].kind && e.code == want[i].code && e.x == want[i].x && e.y == want[i].y);
    }

    /* `saakvm receive`: frames from a pipe are injected; at EOF a held key is let go. */
    int in[2], seen[2];
    assert(pipe(in) == 0 && pipe(seen) == 0 && (pid = fork()) >= 0);
    if (pid == 0) {
        char *argv[] = {"saakvm", "receive", NULL};
        log_w = seen[1];
        close(seen[0]);
        close(in[1]);
        assert(dup2(in[0], STDIN_FILENO) == STDIN_FILENO);
        close(in[0]);
        _exit(saakvm_main(2, argv));
    }
    close(in[0]);
    close(seen[1]);
    uint8_t sent[2 * FRAME_SIZE];
    encode(sent, (Event){KEY_DOWN, 0x04, 0, 0});
    encode(sent + FRAME_SIZE, (Event){MOVE, 0, 1, 2});
    assert(write(in[1], sent, sizeof sent) == (ssize_t)sizeof sent);
    close(in[1]);
    char injected[64];
    size_t used = 0;
    for (ssize_t n; (n = read(seen[0], injected + used, sizeof injected - 1 - used)) > 0;)
        used += (size_t)n;
    injected[used] = '\0';
    close(seen[0]);
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(!strcmp(injected, "2 4 0 0\n5 0 1 2\n3 4 0 0\n"));
    more(dir, key);

    unlink(key);
    rmdir(dir);
    puts("core server/client tests passed");
    return 0;
}
#endif
