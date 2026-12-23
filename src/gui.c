/* What the X11 and Wayland windows share: the form's texts, the screen layout, and the core
 * run as a child. The config is never parsed or written here: `saakvm config [-w]` does that,
 * so CLI and GUI always agree. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "gui.h"

char core[1024] = "saakvm", message[TEXT], status[TEXT] = "Stopped";
int focus = PEER, win_w, win_h;
pid_t child = -1;
int child_err = -1;
Place screens[SCREENS];
int nscreens, selected = -1, server_pointer;
/* The layout last read or written, so Save knows what to remove. */
static Place loaded[SCREENS];
static int nloaded;
static char unplaced[SCREENS][NAME_LEN + 1];
static int nunplaced;
static size_t partial;  /* bytes of the core's unfinished status line */

int server_mode(void)
{
    return strcmp(widgets[MODE].text, "server") == 0;
}

int shown(int w)
{
    return (w != LNAME && w != REMOVE) || server_mode();
}

static int find_name(const Place *list, int count, const char *name)
{
    for (int i = 0; i < count; ++i)
        if (strcmp(list[i].name, name) == 0)
            return i;
    return -1;
}

int find_cell(int x, int y)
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

static pid_t reap(pid_t pid, int *status)
{
    pid_t r;
    while ((r = waitpid(pid, status, 0)) < 0 && errno == EINTR)
        ;
    return r;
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
    if (pid < 0 || reap(pid, &status) != pid)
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

/* Beside the config file. */
static void default_key(char *out)
{
    char *slash = config_path(out, TEXT) ? strrchr(out, '/') : NULL;
    size_t n = slash ? (size_t)(slash + 1 - out) : 0;
    snprintf(out + n, TEXT - n, "pair.key");
}

/* What `saakvm config` printed at the last load or save. Save compares it with the file
 * now, so it never silently overwrites a change made from the shell meanwhile. */
static char on_disk[SCREENS * 64 + 4096];  /* room for a full layout */

static int read_config(char *out)
{
    char *argv[] = {core, "config", NULL};
    return run_core(argv, out, sizeof on_disk);
}

/* The layout in what `saakvm config` printed; returns the number of screens. */
static int read_layout(Place *list, const char *text)
{
    int n = 0;
    for (const char *line = text; line && n < SCREENS; line = strchr(line, '\n')) {
        line += *line == '\n';
        if (sscanf(line, "screen = %32s %d %d", list[n].name, &list[n].x, &list[n].y) == 3)
            list[n++].on = 0;
    }
    return n;
}

void load(void)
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
    nscreens = read_layout(screens, out);
    selected = -1;
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strstr(line, " = ");
        if (!eq)
            continue;
        *eq = '\0';
        for (size_t i = 0; i < sizeof map / sizeof *map; ++i)
            if (strcmp(line, map[i].name) == 0)
                snprintf(widgets[map[i].widget].text, TEXT, "%s", eq + 3);
    }
    memcpy(loaded, screens, (size_t)nscreens * sizeof *screens);
    nloaded = nscreens;
}

int save(void)
{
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
        nloaded = read_layout(loaded, now);  /* so that saving again undoes those changes */
        snprintf(message, sizeof message, "Changed outside this window. Save again to overwrite.");
        return 0;
    }
    int status = run_core(argv, now, sizeof now);  /* prints what it wrote, as `config` would */
    if (status == 0) {
        memcpy(on_disk, now, sizeof now);
        snprintf(message, sizeof message, "Saved.");
        memcpy(loaded, screens, (size_t)nscreens * sizeof *screens);
        nloaded = nscreens;
    } else
        first_line(message, now[0] ? now : "Cannot run saakvm next to this program.");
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
        first_line(message, out[0] ? out : "Cannot run saakvm next to this program.");
}

void stop_core(void)
{
    if (child <= 0)
        return;
    kill(child, SIGTERM);  /* the core releases held input before exiting */
    /* A core stuck in DNS or connect may ignore SIGTERM for a while; never freeze the window on it. */
    pid_t r;
    int i = 0;
    while (((r = waitpid(child, NULL, WNOHANG)) == 0 || (r < 0 && errno == EINTR)) && i++ < 200)
        nanosleep(&(struct timespec){0, 10000000}, NULL);
    if (r == 0) {
        kill(child, SIGKILL);
        reap(child, NULL);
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
    child = fork();
    if (child == 0) {
        int null = open("/dev/null", O_RDWR);
        dup2(null, STDIN_FILENO);
        dup2(null, STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        /* The core stops if this GUI dies, so input sharing never goes on headless. */
        char parent[24];
        snprintf(parent, sizeof parent, "%ld", (long)getppid());
        setenv("SAAKVM_PARENT", parent, 1);
        execlp(core, core, "run", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    if (child < 0) {
        close(pipefd[0]);
        return;
    }
    /* Keep the pipe out of `saakvm config` children, or a stuck one would hold it open. */
    fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    child_err = pipefd[0];
    clear_online();
    snprintf(status, sizeof status, "Running");
    snprintf(widgets[RUN].text, TEXT, "Stop");
}

/* Server status lines mark the grid; "pointer on server" names the server, not a client. */
void core_line(const char *line)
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
            if (j == nunplaced && nunplaced < SCREENS && strlen(name) <= NAME_LEN)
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
void core_output(void)
{
    static char line[TEXT];
    size_t used = partial;
    char buf[512];
    ssize_t n = read(child_err, buf, sizeof buf);
    if (n < 0 && errno == EINTR)
        return;
    if (n <= 0) {
        int code = 0;
        reap(child, &code);
        child = -1;
        partial = 0;
        close(child_err);
        child_err = -1;
        snprintf(widgets[RUN].text, TEXT, "Start");
        if (code)
            snprintf(message, sizeof message, "Stopped: %.280s", status);
        snprintf(status, sizeof status, "Stopped");
        clear_online();
        return;
    }
    for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == '\n') {
            line[used] = '\0';
            snprintf(status, sizeof status, "%s", line);
            core_line(line);
            used = 0;
        } else if (used < sizeof line - 1) {
            line[used++] = buf[i];
        }
    }
    partial = used;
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

void grid(Grid *g)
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
    g->aw = win_w - 2 * grid_area.margin;
    g->ah = win_h - grid_area.bottom - grid_area.top;
    g->cw = g->aw / g->cols;
    g->ch = g->ah / g->rows;
    g->cw = g->cw > 120 ? 120 : g->cw < 8 ? 8 : g->cw;
    g->ch = g->ch > 60 ? 60 : g->ch < 6 ? 6 : g->ch;
    g->ox = grid_area.margin + (g->aw - g->cols * g->cw) / 2;
    g->oy = grid_area.top + (g->ah - g->rows * g->ch) / 2;
}

int hit(int x, int y)
{
    for (int i = 0; i < WIDGETS; ++i)
        if (shown(i) && x >= widgets[i].x && x < widgets[i].x + widgets[i].w
            && y >= widgets[i].y && y < widgets[i].y + widgets[i].h)
            return i;
    return -1;
}

void click(int w, int button)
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
void click_grid(int px, int py)
{
    Grid g;
    grid(&g);
    message[0] = '\0';
    if (px < grid_area.margin || py < grid_area.top || px >= grid_area.margin + g.aw
        || py >= grid_area.top + g.ah || px < g.ox || py < g.oy)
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
    if (!config_name_ok(name)) {
        snprintf(message, sizeof message, "Client name: 1-32 of A-Z a-z 0-9 . _ -");
        return;
    }
    if (x < -GRID || x > GRID || y < -GRID || y > GRID) {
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

void type(int c, int back)
{
    static const int order[] = {PEER, LISTEN, NAME, KEY, LNAME};
    if (c == '\t') {
        int i = 0;
        while (order[i] != focus)
            ++i;
        do
            i = (i + (back ? 4 : 1)) % 5;
        while (!shown(order[i]));
        focus = order[i];
        return;
    }
    if (focus == LNAME)
        selected = -1;  /* the field no longer names the selected cell */
    char *text = widgets[focus].text;
    size_t len = strlen(text);
    if (c == '\b' && len)
        text[len - 1] = '\0';
    else if (c == '\n')
        click(SAVE, 1);
    else if (c >= 0x20 && c != 0x7f && len < TEXT - 1) {
        text[len] = (char)c;
        text[len + 1] = '\0';
    }
}

void message_line(char line[TEXT])
{
    snprintf(line, TEXT, "%s", message);
    if (message[0] || !nunplaced)
        return;
    size_t used = (size_t)snprintf(line, TEXT, "Not placed:");
    for (int i = 0; i < nunplaced && used + strlen(unplaced[i]) + 2 < TEXT; ++i)
        used += (size_t)snprintf(line + used, TEXT - used, " %s", unplaced[i]);
}
