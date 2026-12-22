/* Settings and control window for X11 (and Wayland via XWayland). Core Xlib
 * with the server's "fixed" font, so it runs on any X11R6 server without
 * toolkits. Like the macOS GUI it never parses or writes the config itself:
 * `saakvm config [-w]` does, so CLI and GUI always agree. It sleeps in poll()
 * on the X socket and the core's stderr pipe; there are no timers. */
#define _POSIX_C_SOURCE 200809L

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { WIDTH = 520, HEIGHT = 520, ROW = 34, FIELD_X = 140, TEXT = 1024 };
enum { MODE, PEER, LISTEN, NAME, KEY, NEWKEY, TOGGLE, QUIT, LNAME, REMOVE, SAVE, RUN, WIDGETS };
/* Same limits as the core's config.h; the grid starts below the last field row. */
enum { SCREENS = 1024, NAME_MAX = 32, GRID_Y = 20 + 6 * ROW, GRID_BOTTOM = 84 };

typedef struct {
    const char *label;
    int x, y, w, h, editable;
    char text[TEXT];
} Widget;

static Widget widgets[WIDGETS] = {
    {"Mode", FIELD_X, 20, 120, 24, 0, "server"},
    {"Server/peer", FIELD_X, 20 + ROW, 320, 24, 1, ""},
    {"Listen port", FIELD_X, 20 + 2 * ROW, 80, 24, 1, "24801"},
    {"Name", FIELD_X + 160, 20 + 2 * ROW, 160, 24, 1, ""},
    {"Pairing key", FIELD_X, 20 + 3 * ROW, 250, 24, 1, ""},
    {NULL, FIELD_X + 260, 20 + 3 * ROW, 60, 24, 0, "New"},
    {"Toggle key", FIELD_X, 20 + 4 * ROW, 60, 24, 0, "f8"},
    {"Quit key", FIELD_X + 160, 20 + 4 * ROW, 60, 24, 0, "f12"},
    {"Client name", FIELD_X, 20 + 5 * ROW, 200, 24, 1, ""},
    {NULL, FIELD_X + 210, 20 + 5 * ROW, 70, 24, 0, "Remove"},
    {NULL, WIDTH - 220, HEIGHT - 44, 90, 28, 0, "Save"},
    {NULL, WIDTH - 110, HEIGHT - 44, 90, 28, 0, "Start"},
};

/* on: 0 offline, 1 connected, 2 connected with the pointer (from the core's status lines). */
typedef struct {
    char name[NAME_MAX + 1];
    int x, y, on;
} Place;

static char core[1024] = "saakvm", message[TEXT], status[TEXT] = "Stopped";
static int focus = PEER, win_w = WIDTH, win_h = HEIGHT;
static pid_t child = -1;
static int child_err = -1;
/* loaded: the layout last read or written, so Save knows what to remove. */
static Place screens[SCREENS], loaded[SCREENS];
static int nscreens, nloaded, selected = -1, server_pointer;
static char unplaced[SCREENS][NAME_MAX + 1];
static int nunplaced;
static size_t partial;  /* bytes of the core's unfinished status line */
static unsigned long light_green, dark_green, grey;

static int server_mode(void)
{
    return strcmp(widgets[MODE].text, "server") == 0;
}

static int shown(int w)
{
    return (w != LNAME && w != REMOVE) || server_mode();
}

static int name_ok(const char *name)
{
    size_t n = strlen(name);
    return n >= 1 && n <= NAME_MAX
        && strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == n;
}

static int find_name(const Place *list, int count, const char *name)
{
    for (int i = 0; i < count; ++i)
        if (strcmp(list[i].name, name) == 0)
            return i;
    return -1;
}

static int find_cell(int x, int y)
{
    for (int i = 0; i < nscreens; ++i)
        if (screens[i].x == x && screens[i].y == y)
            return i;
    return -1;
}

static void clear_online(void)
{
    for (int i = 0; i < nscreens; ++i)
        screens[i].on = 0;
    server_pointer = 0;
    nunplaced = 0;
}

/* Runs the core to completion; stdout+stderr land in out. Returns exit status or -1. */
static int run_core(char *const argv[], char *out, size_t size)
{
    int pipefd[2];
    out[0] = '\0';
    if (pipe(pipefd) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execvp(core, argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t used = 0;
    ssize_t n;
    while (pid > 0 && (n = read(pipefd[0], out + used, size - 1 - used)) != 0) {
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || (used += (size_t)n) == size - 1)
            break;
    }
    out[used] = '\0';
    close(pipefd[0]);
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void first_line(char *dst, const char *src)
{
    size_t n = strcspn(src, "\n");
    if (n >= TEXT)
        n = TEXT - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void default_key(char *out)
{
    const char *base = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (base && base[0] == '/')
        snprintf(out, TEXT, "%s/saakvm/pair.key", base);
    else
        snprintf(out, TEXT, "%s/.config/saakvm/pair.key", home ? home : "");
}

/* What `saakvm config` printed at the last load or save. Save compares it with the file
 * now, so it never silently overwrites a change made from the shell meanwhile. */
static char on_disk[SCREENS * 64 + 4096];  /* room for a full layout */

static int read_config(char *out)
{
    char *argv[] = {core, "config", NULL};
    return run_core(argv, out, sizeof on_disk);
}

static void load(void)
{
    static char out[sizeof on_disk];
    default_key(widgets[KEY].text);
    int status = read_config(out);
    memcpy(on_disk, out, sizeof out);
    if (status != 0) {
        first_line(message, out[0] ? out : "Cannot run saakvm next to this program.");
        return;
    }
    static const struct { const char *name; int widget; } map[] = {
        {"mode", MODE}, {"connect", PEER}, {"listen", LISTEN}, {"key", KEY},
        {"toggle_key", TOGGLE}, {"quit_key", QUIT}, {"name", NAME},
    };
    nscreens = 0;
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strstr(line, " = ");
        if (!eq)
            continue;
        *eq = '\0';
        Place *s = &screens[nscreens];
        if (strcmp(line, "screen") == 0 && nscreens < SCREENS
            && sscanf(eq + 3, "%32s %d %d", s->name, &s->x, &s->y) == 3) {
            s->on = 0;
            ++nscreens;
        }
        for (size_t i = 0; i < sizeof map / sizeof *map; ++i)
            if (strcmp(line, map[i].name) == 0)
                snprintf(widgets[map[i].widget].text, TEXT, "%s", eq + 3);
    }
    memcpy(loaded, screens, (size_t)nscreens * sizeof *screens);
    nloaded = nscreens;
}

static int save(void)
{
    char out[4096];
    int send = strcmp(widgets[MODE].text, "client") == 0;
    static char *argv[16 + 4 * SCREENS], spec[SCREENS][64];
    char *head[] = {core, "config", "-w", "-m", widgets[MODE].text, "-k", widgets[KEY].text,
                    "-t", widgets[TOGGLE].text, "-q", widgets[QUIT].text, "-n", widgets[NAME].text,
                    send ? "-c" : "-l", send ? widgets[PEER].text : widgets[LISTEN].text};
    int argc = (int)(sizeof head / sizeof *head);
    memcpy(argv, head, sizeof head);
    /* The core places screens one at a time and refuses a taken cell, so removed and
     * moved screens go first. Unchanged ones stay unsaid: the core caps the option count. */
    for (int i = 0; i < nloaded; ++i) {
        int at = find_name(screens, nscreens, loaded[i].name);
        if (at < 0 || screens[at].x != loaded[i].x || screens[at].y != loaded[i].y) {
            argv[argc++] = "-s";
            argv[argc++] = loaded[i].name;
        }
    }
    for (int i = 0; i < nscreens; ++i) {
        int was = find_name(loaded, nloaded, screens[i].name);
        if (was >= 0 && loaded[was].x == screens[i].x && loaded[was].y == screens[i].y)
            continue;
        snprintf(spec[i], sizeof spec[i], "%.32s %d %d", screens[i].name, screens[i].x, screens[i].y);
        argv[argc++] = "-s";
        argv[argc++] = spec[i];
    }
    argv[argc] = NULL;
    static char now[sizeof on_disk];
    read_config(now);
    if (strcmp(now, on_disk) != 0) {
        memcpy(on_disk, now, sizeof now);
        snprintf(message, sizeof message, "Changed outside this window. Save again to overwrite.");
        return 0;
    }
    int status = run_core(argv, out, sizeof out);
    if (status == 0) {
        read_config(on_disk);
        snprintf(message, sizeof message, "Saved.");
        memcpy(loaded, screens, (size_t)nscreens * sizeof *screens);
        nloaded = nscreens;
    } else
        first_line(message, out[0] ? out : "Cannot run saakvm next to this program.");
    return status == 0;
}

static void new_key(void)
{
    char out[1024], dir[TEXT];
    if (!widgets[KEY].text[0])
        default_key(widgets[KEY].text);
    /* keygen refuses to overwrite; make ~/.config/saakvm first. */
    snprintf(dir, sizeof dir, "%s", widgets[KEY].text);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        char *parent = strrchr(dir, '/');
        if (parent && parent != dir) {
            *parent = '\0';
            mkdir(dir, 0700);
            *parent = '/';
        }
        mkdir(dir, 0700);
    }
    char *argv[] = {core, "keygen", widgets[KEY].text, NULL};
    if (run_core(argv, out, sizeof out) == 0)
        snprintf(message, sizeof message, "New key written. Copy it to the peer securely.");
    else
        first_line(message, out);
}

static void stop_core(void)
{
    if (child <= 0)
        return;
    kill(child, SIGTERM);  /* the core releases held input before exiting */
    pid_t done = 0;
    for (int tries = 0; tries < 200 && !done; ++tries) {  /* 2 s, then it is stuck */
        done = waitpid(child, NULL, WNOHANG);
        if (done < 0 && errno == EINTR)
            done = 0;
        if (!done)
            nanosleep(&(struct timespec){0, 10000000}, NULL);
    }
    if (!done) {
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
            ;
    }
    child = -1;
    partial = 0;
    if (child_err >= 0)
        close(child_err);
    child_err = -1;
    snprintf(status, sizeof status, "Stopped");
    snprintf(widgets[RUN].text, TEXT, "Start");
    clear_online();
}

static void start_core(void)
{
    if (!save())
        return;
    int pipefd[2];
    if (pipe(pipefd) != 0)
        return;
    char self[24];
    snprintf(self, sizeof self, "%ld", (long)getpid());
    child = fork();
    if (child == 0) {
        setenv("SAAKVM_PARENT", self, 1);  /* the core stops if this GUI dies without stop_core */
        int null = open("/dev/null", O_RDWR);
        dup2(null, STDIN_FILENO);
        dup2(null, STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execlp(core, core, "run", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    if (child < 0) {
        close(pipefd[0]);
        return;
    }
    child_err = pipefd[0];
    clear_online();
    snprintf(status, sizeof status, "Running");
    snprintf(widgets[RUN].text, TEXT, "Stop");
}

/* Server status lines mark the grid; "pointer on server" names the server, not a client. */
static void core_line(const char *line)
{
    char name[64];
    int end = 0;
    if (sscanf(line, "pointer on %63s%n", name, &end) == 1 && end) {
        server_pointer = strcmp(name, "server") == 0;
        for (int i = 0; i < nscreens; ++i)
            if (screens[i].on)
                screens[i].on = server_pointer || strcmp(screens[i].name, name) ? 1 : 2;
    } else if (sscanf(line, "client %63s connected%n", name, &end) == 1 && end) {
        int i = find_name(screens, nscreens, name);
        if (strstr(line, ", not placed")) {
            int j = 0;
            while (j < nunplaced && strcmp(unplaced[j], name))
                ++j;
            if (j == nunplaced && nunplaced < SCREENS && strlen(name) <= NAME_MAX)
                memcpy(unplaced[nunplaced++], name, strlen(name) + 1);
            message[0] = '\0';  /* the message line now lists it */
        } else if (i >= 0 && !screens[i].on) {
            screens[i].on = 1;
        }
    } else if (sscanf(line, "client %63s left%n", name, &end) == 1 && end) {
        int i = find_name(screens, nscreens, name);
        if (i >= 0)
            screens[i].on = 0;
        for (int j = 0; j < nunplaced; ++j)
            if (strcmp(unplaced[j], name) == 0)
                memmove(unplaced[j], unplaced[--nunplaced], sizeof *unplaced);
    }
}

/* Keeps the last complete line the core printed as the status. */
static void core_output(void)
{
    static char line[TEXT];
    char buf[512];
    ssize_t n = read(child_err, buf, sizeof buf);
    if (n <= 0) {
        int code = 0;
        waitpid(child, &code, 0);
        child = -1;
        close(child_err);
        child_err = -1;
        partial = 0;
        snprintf(widgets[RUN].text, TEXT, "Start");
        if (code)
            snprintf(message, sizeof message, "Stopped: %.280s", status);
        snprintf(status, sizeof status, "Stopped");
        clear_online();
        return;
    }
    for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == '\n') {
            line[partial] = '\0';
            snprintf(status, sizeof status, "%s", line);
            core_line(line);
            partial = 0;
        } else if (partial < sizeof line - 1) {
            line[partial++] = buf[i];
        }
    }
}

static void cycle(int w, int step)
{
    if (w == MODE) {
        static const char *const modes[] = {"server", "client"};
        int i = strcmp(widgets[MODE].text, "server") != 0;
        snprintf(widgets[MODE].text, TEXT, "%s", modes[(i + step + 2) % 2]);
        if (!shown(focus))
            focus = PEER;
        return;
    }
    int max = w == QUIT ? 21 : 20;  /* 21 = none */
    int n = strcmp(widgets[w].text, "none") == 0 ? 21 : atoi(widgets[w].text + 1);
    n = (n - 1 + step + max) % max + 1;
    if (n == 21)
        snprintf(widgets[w].text, TEXT, "none");
    else
        snprintf(widgets[w].text, TEXT, "f%d", n);
}

/* The grid covers the placed screens plus one empty ring, so a neighbour can always be
 * added; cells shrink to fit the area down to a floor, past which the grid is clipped. */
typedef struct {
    int minx, miny, cols, rows, cw, ch, ox, oy, aw, ah;
} Grid;

static void grid(Grid *g)
{
    int minx = 0, maxx = 0, miny = 0, maxy = 0;
    for (int i = 0; i < nscreens; ++i) {
        if (screens[i].x < minx) minx = screens[i].x;
        if (screens[i].x > maxx) maxx = screens[i].x;
        if (screens[i].y < miny) miny = screens[i].y;
        if (screens[i].y > maxy) maxy = screens[i].y;
    }
    g->minx = minx - 1;
    g->miny = miny - 1;
    g->cols = maxx - minx + 3;
    g->rows = maxy - miny + 3;
    g->aw = win_w - 40;
    g->ah = win_h - GRID_BOTTOM - GRID_Y;
    g->cw = g->aw / g->cols;
    g->ch = g->ah / g->rows;
    g->cw = g->cw > 120 ? 120 : g->cw < 8 ? 8 : g->cw;
    g->ch = g->ch > 60 ? 60 : g->ch < 6 ? 6 : g->ch;
    g->ox = 20 + (g->aw - g->cols * g->cw) / 2;
    g->oy = GRID_Y + (g->ah - g->rows * g->ch) / 2;
}

static void draw_cell(Display *d, Window win, GC gc, XFontStruct *font, const Grid *g,
                      int x, int y, unsigned long fill, unsigned long ink, const char *label)
{
    int px = g->ox + (x - g->minx) * g->cw, py = g->oy + (y - g->miny) * g->ch;
    XSetForeground(d, gc, fill);
    XFillRectangle(d, win, gc, px + 1, py + 1, (unsigned)g->cw - 1, (unsigned)g->ch - 1);
    int room = (g->cw - 4) / (font->max_bounds.width ? font->max_bounds.width : 6);
    int len = (int)strlen(label);
    XSetForeground(d, gc, ink);
    if (g->ch > font->ascent + font->descent && room > 0)
        XDrawString(d, win, gc, px + 3, py + (g->ch + font->ascent) / 2, label, len < room ? len : room);
}

static void draw_grid(Display *d, Window win, GC gc, XFontStruct *font)
{
    unsigned long black = BlackPixel(d, DefaultScreen(d)), white = WhitePixel(d, DefaultScreen(d));
    Grid g;
    grid(&g);
    XRectangle area = {20, GRID_Y, (unsigned short)(g.aw + 1), (unsigned short)(g.ah + 1)};  /* + the closing lines */
    XSetClipRectangles(d, gc, 0, 0, &area, 1, Unsorted);
    int right = g.ox + g.cols * g.cw, bottom = g.oy + g.rows * g.ch;
    XSetForeground(d, gc, black);
    for (int c = 0; c <= g.cols; ++c)
        XDrawLine(d, win, gc, g.ox + c * g.cw, g.oy, g.ox + c * g.cw, bottom);
    for (int r = 0; r <= g.rows; ++r)
        XDrawLine(d, win, gc, g.ox, g.oy + r * g.ch, right, g.oy + r * g.ch);
    draw_cell(d, win, gc, font, &g, 0, 0, server_pointer ? dark_green : grey,
              server_pointer ? white : black, "this computer");
    for (int i = 0; i < nscreens; ++i) {
        const Place *s = &screens[i];
        draw_cell(d, win, gc, font, &g, s->x, s->y, s->on == 2 ? dark_green : s->on ? light_green : white,
                  s->on == 2 ? white : black, s->name);
    }
    if (selected >= 0) {
        int px = g.ox + (screens[selected].x - g.minx) * g.cw, py = g.oy + (screens[selected].y - g.miny) * g.ch;
        XSetForeground(d, gc, black);
        XDrawRectangle(d, win, gc, px + 1, py + 1, (unsigned)g.cw - 2, (unsigned)g.ch - 2);
        XDrawRectangle(d, win, gc, px + 2, py + 2, (unsigned)g.cw - 4, (unsigned)g.ch - 4);
    }
    XSetClipMask(d, gc, None);
}

static void draw(Display *d, Window win, GC gc, XFontStruct *font)
{
    unsigned long black = BlackPixel(d, DefaultScreen(d)), white = WhitePixel(d, DefaultScreen(d));
    XSetForeground(d, gc, white);
    XFillRectangle(d, win, gc, 0, 0, (unsigned)win_w, (unsigned)win_h);
    if (server_mode())
        draw_grid(d, win, gc, font);
    XSetForeground(d, gc, black);
    int ascent = font->ascent;
    for (int i = 0; i < WIDGETS; ++i) {
        Widget *w = &widgets[i];
        if (!shown(i))
            continue;
        int ty = w->y + (w->h + ascent) / 2 - 1;
        if (w->label)
            XDrawString(d, win, gc, w->x > FIELD_X ? w->x - 70 : 20, ty, w->label, (int)strlen(w->label));
        XDrawRectangle(d, win, gc, w->x, w->y, (unsigned)w->w, (unsigned)w->h);
        if (!w->editable)
            XDrawRectangle(d, win, gc, w->x + 2, w->y + 2, (unsigned)w->w - 4, (unsigned)w->h - 4);
        /* Show the tail of long values so the end of a path stays visible. */
        int len = (int)strlen(w->text), room = (w->w - 10) / (font->max_bounds.width ? font->max_bounds.width : 6);
        const char *shown = len > room ? w->text + len - room : w->text;
        int shown_len = len > room ? room : len;
        XDrawString(d, win, gc, w->x + 5, ty, shown, shown_len);
        if (i == focus && w->editable) {
            int cx = w->x + 5 + XTextWidth(font, shown, shown_len);
            XDrawLine(d, win, gc, cx, w->y + 4, cx, w->y + w->h - 4);
        }
    }
    /* Connected but unplaced clients stay listed until a message takes the line. */
    char line[TEXT];
    snprintf(line, sizeof line, "%s", message);
    if (!message[0] && nunplaced) {
        size_t used = (size_t)snprintf(line, sizeof line, "Not placed:");
        for (int i = 0; i < nunplaced && used + strlen(unplaced[i]) + 2 < sizeof line; ++i)
            used += (size_t)snprintf(line + used, sizeof line - used, " %s", unplaced[i]);
    }
    XDrawString(d, win, gc, 20, win_h - 70, line, (int)strlen(line));
    int room = (widgets[SAVE].x - 30) / (font->max_bounds.width ? font->max_bounds.width : 6);
    int len = (int)strlen(status);  /* stop short of the Save button */
    XDrawString(d, win, gc, 20, win_h - 26, status, len < room ? len : room);
}

static int hit(int x, int y)
{
    for (int i = 0; i < WIDGETS; ++i)
        if (shown(i) && x >= widgets[i].x && x < widgets[i].x + widgets[i].w
            && y >= widgets[i].y && y < widgets[i].y + widgets[i].h)
            return i;
    return -1;
}

static void click(int w, int button)
{
    message[0] = '\0';
    if (w < 0)
        return;
    if (widgets[w].editable)
        focus = w;
    else if (w == MODE || w == TOGGLE || w == QUIT)
        cycle(w, button == 3 ? -1 : 1);
    else if (w == NEWKEY)
        new_key();
    else if (w == REMOVE) {
        int i = selected >= 0 ? selected : find_name(screens, nscreens, widgets[LNAME].text);
        if (i < 0) {
            snprintf(message, sizeof message, "Click a screen in the grid first.");
            return;
        }
        snprintf(message, sizeof message, "Removed %.32s. Save to apply.", screens[i].name);
        screens[i] = screens[--nscreens];
        selected = -1;
    }
    else if (w == SAVE) {
        if (save() && child > 0) {
            stop_core();
            start_core();
        }
    } else if (w == RUN) {
        if (child > 0)
            stop_core();
        else
            start_core();
    }
}

/* An empty cell takes the typed name (moving it if placed); a placed cell is selected. */
static void click_grid(int px, int py)
{
    Grid g;
    grid(&g);
    message[0] = '\0';
    if (px < 20 || py < GRID_Y || px >= 20 + g.aw || py >= GRID_Y + g.ah || px < g.ox || py < g.oy)
        return;
    int c = (px - g.ox) / g.cw, r = (py - g.oy) / g.ch;
    if (c >= g.cols || r >= g.rows)
        return;
    int x = g.minx + c, y = g.miny + r, at = find_cell(x, y);
    if (!x && !y) {
        snprintf(message, sizeof message, "That cell is this computer.");
        return;
    }
    if (at >= 0) {
        selected = at;
        snprintf(widgets[LNAME].text, TEXT, "%s", screens[at].name);
        focus = LNAME;
        return;
    }
    const char *name = widgets[LNAME].text;
    if (!name_ok(name)) {
        snprintf(message, sizeof message, "Client name: 1-32 of A-Z a-z 0-9 . _ -");
        return;
    }
    if (x < -1000 || x > 1000 || y < -1000 || y > 1000) {
        snprintf(message, sizeof message, "Too far: screens must stay within 1000 cells of this computer.");
        return;
    }
    at = find_name(screens, nscreens, name);
    if (at < 0) {
        if (nscreens == SCREENS) {
            snprintf(message, sizeof message, "At most %d screens.", SCREENS);
            return;
        }
        at = nscreens++;
        memcpy(screens[at].name, name, strlen(name) + 1);
        screens[at].on = 0;
    }
    screens[at].x = x;
    screens[at].y = y;
    selected = at;
    snprintf(message, sizeof message, "%.32s at %d,%d. Save to apply.", name, x, y);
}

static void type(XKeyEvent *key)
{
    char buf[8];
    KeySym sym;
    int n = XLookupString(key, buf, sizeof buf, &sym, NULL);
    static const int order[] = {PEER, LISTEN, NAME, KEY, LNAME};
    if (sym == XK_Tab || sym == XK_ISO_Left_Tab) {
        int i = 0;
        while (order[i] != focus)
            ++i;
        do
            i = (i + ((key->state & ShiftMask) ? 4 : 1)) % 5;
        while (!shown(order[i]));
        focus = order[i];
        return;
    }
    if (focus == LNAME)
        selected = -1;  /* the field no longer names the selected cell */
    char *text = widgets[focus].text;
    size_t len = strlen(text);
    if (sym == XK_BackSpace && len)
        text[len - 1] = '\0';
    else if (sym == XK_Return || sym == XK_KP_Enter)
        click(SAVE, 1);
    else if (n == 1 && (unsigned char)buf[0] >= 0x20 && buf[0] != 0x7f && len < TEXT - 1) {
        text[len] = buf[0];
        text[len + 1] = '\0';
    }
}

/* Tray icon over the XEmbed system tray protocol, which X11 panels speak and KDE and GNOME
 * (with its AppIndicator extension) bridge from XWayland. Without a tray the window is
 * the whole program, as before. Left click shows or hides the window, right click opens
 * a menu. */
enum { MENU_W = 120, MENU_ROW = 22, MENU_ITEMS = 3 };
static Window tray, menu;
static int docked, tray_w = 22, tray_h = 22;
static Atom tray_selection, tray_opcode;

static void dock(Display *d)
{
    Window owner = XGetSelectionOwner(d, tray_selection);
    if (owner == None)
        return;
    XEvent e;
    memset(&e, 0, sizeof e);
    e.xclient.type = ClientMessage;
    e.xclient.window = owner;
    e.xclient.message_type = tray_opcode;
    e.xclient.format = 32;
    e.xclient.data.l[0] = CurrentTime;
    e.xclient.data.l[1] = 0;  /* SYSTEM_TRAY_REQUEST_DOCK */
    e.xclient.data.l[2] = (long)tray;
    XSendEvent(d, owner, False, NoEventMask, &e);
}

static void draw_tray(Display *d, GC gc, XFontStruct *font)
{
    unsigned long black = BlackPixel(d, DefaultScreen(d)), white = WhitePixel(d, DefaultScreen(d));
    int m = (tray_w < tray_h ? tray_w : tray_h) / 6;
    XSetForeground(d, gc, child > 0 ? dark_green : grey);
    XFillRectangle(d, tray, gc, m, m, (unsigned)(tray_w - 2 * m), (unsigned)(tray_h - 2 * m));
    XSetForeground(d, gc, child > 0 ? white : black);
    XDrawRectangle(d, tray, gc, m, m, (unsigned)(tray_w - 2 * m - 1), (unsigned)(tray_h - 2 * m - 1));
    XDrawString(d, tray, gc, (tray_w - XTextWidth(font, "K", 1)) / 2, (tray_h + font->ascent) / 2 - 1, "K", 1);
}

static const char *menu_item(int i)
{
    return i == 0 ? (child > 0 ? "Stop" : "Start") : i == 1 ? "Settings" : "Quit";
}

static void draw_menu(Display *d, GC gc, XFontStruct *font)
{
    XSetForeground(d, gc, WhitePixel(d, DefaultScreen(d)));
    XFillRectangle(d, menu, gc, 0, 0, MENU_W, MENU_ROW * MENU_ITEMS);
    XSetForeground(d, gc, BlackPixel(d, DefaultScreen(d)));
    XDrawRectangle(d, menu, gc, 0, 0, MENU_W - 1, MENU_ROW * MENU_ITEMS - 1);
    for (int i = 0; i < MENU_ITEMS; ++i)
        XDrawString(d, menu, gc, 10, i * MENU_ROW + (MENU_ROW + font->ascent) / 2 - 1,
                    menu_item(i), (int)strlen(menu_item(i)));
}

/* Opens at the pointer, kept on screen; the pointer grab closes it on a click elsewhere. */
static void open_menu(Display *d, int x, int y)
{
    int sw = DisplayWidth(d, DefaultScreen(d)), sh = DisplayHeight(d, DefaultScreen(d));
    x = x + MENU_W > sw ? sw - MENU_W : x;
    y = y + MENU_ROW * MENU_ITEMS > sh ? y - MENU_ROW * MENU_ITEMS : y;
    XMoveWindow(d, menu, x, y);
    XMapRaised(d, menu);
    XGrabPointer(d, menu, False, ButtonPressMask, GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
}

static void show_window(Display *d, Window win, int show)
{
    if (show)
        XMapRaised(d, win);
    else
        XUnmapWindow(d, win);
}

int main(int argc, char **argv)
{
    (void)argc;
    /* Prefer the core installed next to this program. */
    const char *slash = strrchr(argv[0], '/');
    if (slash && (size_t)(slash - argv[0]) + 8 < sizeof core)
        snprintf(core, sizeof core, "%.*s/saakvm", (int)(slash - argv[0]), argv[0]);
    signal(SIGPIPE, SIG_IGN);
    Display *d = XOpenDisplay(NULL);
    if (!d) {
        fputs("Cannot open X display.\n", stderr);
        return 1;
    }
    int screen = DefaultScreen(d);
    Window win = XCreateSimpleWindow(d, RootWindow(d, screen), 0, 0, WIDTH, HEIGHT, 1,
                                     BlackPixel(d, screen), WhitePixel(d, screen));
    XStoreName(d, win, "Saakvm");
    XSizeHints hints = {0};
    hints.flags = PMinSize;
    hints.min_width = 480;
    hints.min_height = 360;
    XSetWMNormalHints(d, win, &hints);
    /* Named colours; without them a monochrome display still shows the pointer cell in black. */
    Colormap map = DefaultColormap(d, screen);
    XColor color, exact;
    light_green = XAllocNamedColor(d, map, "pale green", &color, &exact) ? color.pixel : WhitePixel(d, screen);
    dark_green = XAllocNamedColor(d, map, "forest green", &color, &exact) ? color.pixel : BlackPixel(d, screen);
    grey = XAllocNamedColor(d, map, "gray85", &color, &exact) ? color.pixel : WhitePixel(d, screen);
    Atom wm_delete = XInternAtom(d, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(d, win, &wm_delete, 1);
    XSelectInput(d, win, ExposureMask | ButtonPressMask | KeyPressMask | StructureNotifyMask);
    XFontStruct *font = XLoadQueryFont(d, "fixed");
    if (!font) {
        fputs("Cannot load the X core font \"fixed\".\n", stderr);
        return 1;
    }
    GC gc = XCreateGC(d, win, 0, NULL);
    XSetFont(d, gc, font->fid);
    char name[32];
    snprintf(name, sizeof name, "_NET_SYSTEM_TRAY_S%d", screen);
    tray_selection = XInternAtom(d, name, False);
    tray_opcode = XInternAtom(d, "_NET_SYSTEM_TRAY_OPCODE", False);
    Atom manager = XInternAtom(d, "MANAGER", False), xembed_info = XInternAtom(d, "_XEMBED_INFO", False);
    tray = XCreateSimpleWindow(d, RootWindow(d, screen), 0, 0, (unsigned)tray_w, (unsigned)tray_h, 0,
                               BlackPixel(d, screen), WhitePixel(d, screen));
    XStoreName(d, tray, "Saakvm");
    long info[2] = {0, 1};  /* XEmbed version 0, XEMBED_MAPPED: the tray maps it */
    XChangeProperty(d, tray, xembed_info, xembed_info, 32, PropModeReplace, (unsigned char *)info, 2);
    XSelectInput(d, tray, ExposureMask | ButtonPressMask | StructureNotifyMask);
    XSetWindowAttributes popup = {0};
    popup.override_redirect = True;
    menu = XCreateWindow(d, RootWindow(d, screen), 0, 0, MENU_W, MENU_ROW * MENU_ITEMS, 0, CopyFromParent,
                         InputOutput, CopyFromParent, CWOverrideRedirect, &popup);
    XSelectInput(d, menu, ExposureMask | ButtonPressMask);
    XSelectInput(d, RootWindow(d, screen), StructureNotifyMask);  /* MANAGER: a tray started */
    dock(d);
    load();
    XMapWindow(d, win);
    for (int running = 1; running;) {
        while (running && XPending(d)) {
            XEvent e;
            XNextEvent(d, &e);
            int w = -1;
            if (e.xany.window == menu) {
                if (e.type == ButtonPress) {
                    XUngrabPointer(d, CurrentTime);
                    XUnmapWindow(d, menu);
                    int x = e.xbutton.x, y = e.xbutton.y, i = y / MENU_ROW;
                    if (x < 0 || x >= MENU_W || y < 0 || i >= MENU_ITEMS)
                        continue;
                    if (i == 0)
                        click(RUN, 1);
                    else if (i == 1)
                        show_window(d, win, 1);
                    else
                        running = 0;
                    draw(d, win, gc, font);  /* Start/Stop changed the button */
                } else if (e.type == Expose)
                    draw_menu(d, gc, font);
                continue;
            }
            if (e.xany.window == tray) {
                if (e.type == ConfigureNotify) {
                    tray_w = e.xconfigure.width;
                    tray_h = e.xconfigure.height;
                } else if (e.type == ReparentNotify) {
                    /* Docked only once the tray takes the icon; back on root, the tray went away. */
                    docked = e.xreparent.parent != RootWindow(d, screen);
                    if (!docked) {
                        XUnmapWindow(d, tray);
                        show_window(d, win, 1);
                    }
                } else if (e.type == ButtonPress && e.xbutton.button == 3)
                    open_menu(d, e.xbutton.x_root, e.xbutton.y_root);
                else if (e.type == ButtonPress && e.xbutton.button == 1) {
                    XWindowAttributes a;
                    show_window(d, win, !(XGetWindowAttributes(d, win, &a) && a.map_state == IsViewable));
                }
                if (e.type == Expose || e.type == ConfigureNotify)
                    draw_tray(d, gc, font);
                continue;
            }
            if (e.xany.window == RootWindow(d, screen)) {
                if (e.type == ClientMessage && e.xclient.message_type == manager
                    && (Atom)e.xclient.data.l[1] == tray_selection)
                    dock(d);
                continue;
            }
            if (e.type == ButtonPress && (w = hit(e.xbutton.x, e.xbutton.y)) < 0 && server_mode())
                click_grid(e.xbutton.x, e.xbutton.y);
            else if (e.type == ButtonPress)
                click(w, (int)e.xbutton.button);
            else if (e.type == ConfigureNotify) {
                if (e.xconfigure.width == win_w && e.xconfigure.height == win_h)
                    continue;
                win_w = e.xconfigure.width;
                win_h = e.xconfigure.height;
                widgets[SAVE].x = win_w - 220;
                widgets[RUN].x = win_w - 110;
                widgets[SAVE].y = widgets[RUN].y = win_h - 44;
            } else if (e.type == KeyPress)
                type(&e.xkey);
            else if (e.type == ClientMessage && (Atom)e.xclient.data.l[0] == wm_delete) {
                if (docked)
                    XUnmapWindow(d, win);  /* keeps running in the tray, like on Windows */
                else
                    running = 0;
            } else if (e.type != Expose)
                continue;
            draw(d, win, gc, font);
        }
        if (docked)
            draw_tray(d, gc, font);
        if (!running)
            break;
        XFlush(d);
        struct pollfd fds[2] = {{ConnectionNumber(d), POLLIN, 0}, {child_err, POLLIN, 0}};
        if (poll(fds, child_err >= 0 ? 2 : 1, -1) < 0 && errno != EINTR)
            break;
        if (child_err >= 0 && (fds[1].revents & (POLLIN | POLLHUP))) {
            core_output();
            draw(d, win, gc, font);
        }
    }
    stop_core();
    XFreeFont(d, font);
    XFreeGC(d, gc);
    XCloseDisplay(d);
    return 0;
}
