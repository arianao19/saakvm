/* core.c end to end: a real server and a real client (`saakvm run`) over loopback TCP, with
 * only the OS layer (plat.h) replaced. The server's capture loop is the script below; the
 * client's injection and clipboard write to a log the script reads back. */
#define main saakvm_main
#include "../src/core.c"
#undef main

#undef NDEBUG
#include <assert.h>

#ifdef _WIN32
/* No fork() or pipe(): the client is this program run again, its log an inherited pipe. */
static HANDLE log_r, start_w;
static int is_client, log_w = -1;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>

static int is_client, sending, log_w = -1, log_r = -1, start_w = -1;
#endif
static char clipboard[64];
static size_t clipboard_size;
static int32_t warp_x = -1, warp_y = -1;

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
    return ticks / rate * 1000 + ticks % rate * 1000 / rate;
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
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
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
    return &log_w;
}

/* The client's screen: every injected event is logged; Cmd-C ('c', HID 0x06) copies a text. */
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
    return 1;
}

void plat_inject_close(void *context)
{
    (void)context;
}

int plat_screen(int32_t *width, int32_t *height)
{
    *width = is_client ? 800 : 1024;
    *height = is_client ? 600 : 768;
    return 1;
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
    clipboard[size] = '\0';
    clipboard_size = size;
    if (is_client) {
        char line[80];
        snprintf(line, sizeof line, "clip %s\n", clipboard);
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
static void tick(void)
{
    long wait = capture->tick();
    assert(wait >= 0 && wait <= 100);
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
    expect("9 0 0 0");
    assert(server.active == -1 && warp_x == 1023 && warp_y == 460);  /* 360 * 768 / 600 */
    tick_until(clipboard_from_right);

    /* At the right edge: a vertical move stays here, a one-pixel move goes over and back. */
    assert(event(MOVE, 0, 0, 5) == 0 && server.active == -1 && server.y == 465);
    assert(event(MOVE, 0, 1, 0) == SWALLOW_ACTIVE);
    expect("12 0 0 363");
    assert(event(MOVE, 0, 0, 5) == SWALLOW_ACTIVE);  /* along its left edge: stays there */
    expect("12 0 0 368");
    assert(event(MOVE, 0, 2, 0) == SWALLOW_ACTIVE && event(MOVE, 0, -1, 0) == SWALLOW_ACTIVE);
    expect("12 0 2 368");
    expect("12 0 1 368");
    assert(event(MOVE, 0, -2, 0) == 0);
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
    expect("7 0 0 0");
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
    HANDLE log_child, start_child;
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

int main(void)
{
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

    unlink(key);
    rmdir(dir);
    puts("core server/client tests passed");
    return 0;
}
#endif
