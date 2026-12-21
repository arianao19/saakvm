/* Settings window and tray icon for Windows XP and later. Plain Win32 controls,
 * no resources or extra DLLs. Like the macOS and X11 GUIs it never parses or
 * writes the config itself: the core next to it (`saakvm config [-w]`, `keygen`,
 * `run`) does, so CLI and GUI always agree. */
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CORE_EXE
#define CORE_EXE "saakvm.exe"
#endif
#ifndef NOTIFYICONDATAA_V2_SIZE
#define NOTIFYICONDATAA_V2_SIZE sizeof(NOTIFYICONDATAA)
#endif

/* CMDLINE is CreateProcess's limit with the NUL; the core takes at most SCREENS + 16 options. */
enum { FIELD = 1024, OUTPUT = 4096, SCREENS = 1024, NAMELEN = 33, CMDLINE = 32767 };
enum { MODE = 100, PEER, LISTEN, KEY, NEWKEY, TOGGLE, QUIT, SAVE, RUN, STATUS, MESSAGE, SELF, CLIENT,
       REMOVE, GRID };
enum { TRAY = WM_APP + 1, CORE_LINE, CORE_EXIT };
enum { MENU_RUN = 1, MENU_SHOW, MENU_QUIT };

static HWND window;
static char core[MAX_PATH];
static HANDLE child, child_err;
static DWORD child_id;  /* GetProcessId is missing before XP SP1 */
static UINT taskbar_created;
static NOTIFYICONDATAA tray;
static char cmd[CMDLINE];

/* Layout as edited (placed) and as last loaded or saved (stored), so Save knows what went away. */
typedef struct {
    char name[NAMELEN];
    int x, y, online;
} Screen;
static Screen placed[SCREENS], stored[SCREENS];
static int nplaced, nstored, chosen = -1;
static char pointer[NAMELEN];  /* client with the pointer; pointer_home when it is on the server */
static int pointer_home;
static HWND grid;
static HBRUSH online_brush, pointer_brush;
static int minx, miny, cols, rows, cw, ch;  /* grid cell 0,0 is screen minx,miny */

static void set(int id, const char *text) { SetDlgItemTextA(window, id, text); }
static void get(int id, char *out) { GetDlgItemTextA(window, id, out, FIELD); }

/* Quotes one argument the way msvcrt's argv parser reads it back. */
static int quote(char *cmd, size_t size, const char *arg)
{
    size_t n = strlen(cmd);
    if (n + 3 >= size)
        return 0;
    if (n)
        cmd[n++] = ' ';
    cmd[n++] = '"';
    for (const char *p = arg;; ++p) {
        size_t slashes = 0;
        while (*p == '\\') {
            ++slashes;
            ++p;
        }
        /* Backslashes double only before a quote, including the closing one. */
        size_t copies = *p == '"' || !*p ? slashes * 2 : slashes;
        if (n + copies + 4 >= size)
            return 0;
        memset(cmd + n, '\\', copies);
        n += copies;
        if (!*p)
            break;
        if (*p == '"')
            cmd[n++] = '\\';
        cmd[n++] = *p;
    }
    cmd[n++] = '"';
    cmd[n] = '\0';
    return 1;
}

/* Builds cmd; 0 when it would not fit in one Windows command line. */
static int command(const char *const argv[])
{
    cmd[0] = '\0';
    if (!quote(cmd, sizeof cmd, core))
        return 0;
    for (int i = 0; argv[i]; ++i)
        if (!quote(cmd, sizeof cmd, argv[i]))
            return 0;
    return 1;
}

static int spawn(const char *const argv[], HANDLE out, PROCESS_INFORMATION *pi)
{
    if (!command(argv))
        return 0;
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out;
    si.hStdError = out;
    /* CREATE_NO_WINDOW still gives the core a console, so Stop can send it Ctrl-C. */
    return CreateProcessA(core, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, pi) != 0;
}

/* Runs the core to completion; its output lands in out. Returns its exit code or -1. */
static int run_core(const char *const argv[], char *out, size_t size)
{
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE r, w;
    out[0] = '\0';
    if (!CreatePipe(&r, &w, &sa, 0))
        return -1;
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    PROCESS_INFORMATION pi;
    int started = spawn(argv, w, &pi);
    CloseHandle(w);
    DWORD used = 0, n;
    while (started && used < size - 1 && ReadFile(r, out + used, (DWORD)(size - 1 - used), &n, NULL) && n)
        used += n;
    out[used] = '\0';
    CloseHandle(r);
    if (!started)
        return -1;
    DWORD code = (DWORD)-1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

static void first_line(const char *src)
{
    char line[FIELD];
    size_t n = strcspn(src, "\r\n");
    if (n >= sizeof line)
        n = sizeof line - 1;
    memcpy(line, src, n);
    line[n] = '\0';
    set(MESSAGE, line);
}

/* The ANSI copy of %APPDATA% turns letters outside the code page into '?'; its 8.3 form is
 * plain ASCII and opens with the ANSI file functions. */
static const char *appdata(char *buf, size_t size)
{
    const char *base = getenv("APPDATA");
    if (base && strchr(base, '?')) {
        const wchar_t *wide = _wgetenv(L"APPDATA");
        wchar_t brief[MAX_PATH];
        BOOL lossy = FALSE;
        DWORD n = wide ? GetShortPathNameW(wide, brief, MAX_PATH) : 0;
        if (n && n < MAX_PATH
            && WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, brief, -1, buf, (int)size, NULL, &lossy) > 0
            && !lossy)
            return buf;
    }
    return base;
}

static void default_key(char *out)
{
    char short_base[MAX_PATH * 2];
    const char *base = appdata(short_base, sizeof short_base);
    snprintf(out, FIELD, "%s\\saakvm\\pair.key", base ? base : ".");
}

static void select_text(int id, const char *text)
{
    LRESULT i = SendDlgItemMessageA(window, id, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)text);
    SendDlgItemMessageA(window, id, CB_SETCURSEL, i == CB_ERR ? 0 : (WPARAM)i, 0);
}

static void selected(int id, char *out)
{
    LRESULT i = SendDlgItemMessageA(window, id, CB_GETCURSEL, 0, 0);
    out[0] = '\0';
    if (i != CB_ERR)
        SendDlgItemMessageA(window, id, CB_GETLBTEXT, (WPARAM)i, (LPARAM)out);
}

static int mode_is(const char *name)
{
    char mode[16];
    selected(MODE, mode);
    return !strcmp(mode, name);
}

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int find(const Screen *list, int n, const char *name)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(list[i].name, name))
            return i;
    return -1;
}

/* The core's rule, checked here so a bad click fails before Save. */
static int name_ok(const char *s)
{
    size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-");
    return n && n <= 32 && !s[n];
}

/* Bounding box of the server and all screens plus one empty ring, so a free neighbour always shows. */
static void grid_layout(void)
{
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int i = 0; i < nplaced; ++i) {
        x0 = placed[i].x < x0 ? placed[i].x : x0;
        y0 = placed[i].y < y0 ? placed[i].y : y0;
        x1 = placed[i].x > x1 ? placed[i].x : x1;
        y1 = placed[i].y > y1 ? placed[i].y : y1;
    }
    minx = x0 - 1;
    miny = y0 - 1;
    cols = x1 - x0 + 3;
    rows = y1 - y0 + 3;
    RECT r;
    GetClientRect(grid, &r);
    cw = clamp(r.right / cols, 24, 120);
    ch = clamp(r.bottom / rows, 16, 60);
    /* Bars always shown, so the client area and thus the cell size never change under us. */
    SCROLLINFO si = {sizeof si, SIF_RANGE | SIF_PAGE | SIF_DISABLENOSCROLL, 0, cols * cw - 1, (UINT)r.right, 0, 0};
    SetScrollInfo(grid, SB_HORZ, &si, TRUE);
    si.nMax = rows * ch - 1;
    si.nPage = (UINT)r.bottom;
    SetScrollInfo(grid, SB_VERT, &si, TRUE);
    InvalidateRect(grid, NULL, FALSE);
}

/* Where cell 0,0 starts: centred when the grid fits, scrolled when it does not. */
static POINT origin(void)
{
    RECT r;
    GetClientRect(grid, &r);
    POINT o = {(r.right > cols * cw ? (r.right - cols * cw) / 2 : 0) - GetScrollPos(grid, SB_HORZ),
               (r.bottom > rows * ch ? (r.bottom - rows * ch) / 2 : 0) - GetScrollPos(grid, SB_VERT)};
    return o;
}

static void cell(HDC dc, POINT o, const RECT *dirty, int x, int y, HBRUSH fill, const char *label, int mark)
{
    RECT c = {o.x + (x - minx) * cw + 1, o.y + (y - miny) * ch + 1, 0, 0};
    c.right = c.left + cw - 1;
    c.bottom = c.top + ch - 1;
    if (c.right <= dirty->left || c.left >= dirty->right || c.bottom <= dirty->top || c.top >= dirty->bottom)
        return;
    FillRect(dc, &c, fill);
    if (mark) {
        FrameRect(dc, &c, GetSysColorBrush(COLOR_HIGHLIGHT));
        InflateRect(&c, -1, -1);
        FrameRect(dc, &c, GetSysColorBrush(COLOR_HIGHLIGHT));
    }
    InflateRect(&c, -2, 0);
    SetTextColor(dc, fill == pointer_brush ? RGB(255, 255, 255) : GetSysColor(COLOR_WINDOWTEXT));
    DrawTextA(dc, label, -1, &c, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

/* Only the dirty part is drawn and nothing is allocated, so 1024 screens repaint cheaply. */
static void paint(HDC dc, const RECT *dirty)
{
    POINT o = origin();
    FillRect(dc, dirty, GetSysColorBrush(COLOR_WINDOW));
    HGDIOBJ old = SelectObject(dc, GetSysColorBrush(COLOR_BTNSHADOW));
    int c0 = clamp((dirty->left - o.x) / cw, 0, cols), c1 = clamp((dirty->right - o.x) / cw + 1, 0, cols);
    int r0 = clamp((dirty->top - o.y) / ch, 0, rows), r1 = clamp((dirty->bottom - o.y) / ch + 1, 0, rows);
    for (int c = c0; c <= c1; ++c)
        PatBlt(dc, o.x + c * cw, o.y + r0 * ch, 1, (r1 - r0) * ch + 1, PATCOPY);
    for (int r = r0; r <= r1; ++r)
        PatBlt(dc, o.x + c0 * cw, o.y + r * ch, (c1 - c0) * cw + 1, 1, PATCOPY);
    SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(dc, TRANSPARENT);
    cell(dc, o, dirty, 0, 0, pointer_home ? pointer_brush : GetSysColorBrush(COLOR_BTNFACE), "this computer", 0);
    for (int i = 0; i < nplaced; ++i) {
        HBRUSH fill = !strcmp(pointer, placed[i].name) ? pointer_brush
                      : placed[i].online                ? online_brush
                                                        : GetSysColorBrush(COLOR_INFOBK);
        cell(dc, o, dirty, placed[i].x, placed[i].y, fill, placed[i].name, i == chosen);
    }
    SelectObject(dc, old);
}

/* An occupied cell selects its screen; an empty one places (or moves) the typed name there. */
static void click(int x, int y)
{
    char name[FIELD], text[FIELD];
    int i = 0;
    if (!x && !y) {
        set(MESSAGE, "That cell is this computer. Pick another one.");
        return;
    }
    while (i < nplaced && (placed[i].x != x || placed[i].y != y))
        ++i;
    if (i < nplaced) {
        chosen = i;
        set(CLIENT, placed[i].name);
        InvalidateRect(grid, NULL, FALSE);
        return;
    }
    get(CLIENT, name);
    if (!name_ok(name)) {
        set(MESSAGE, "Type a client name first: 1-32 of A-Z a-z 0-9 . _ -");
        return;
    }
    if (x < -1000 || x > 1000 || y < -1000 || y > 1000) {
        set(MESSAGE, "Too far: screens must stay within 1000 cells of this computer.");
        return;
    }
    if ((i = find(placed, nplaced, name)) < 0) {
        if (nplaced == SCREENS) {
            set(MESSAGE, "At most 1024 screens.");
            return;
        }
        i = nplaced++;
        memcpy(placed[i].name, name, strlen(name) + 1);
        placed[i].online = 0;
    }
    placed[i].x = x;
    placed[i].y = y;
    chosen = i;
    snprintf(text, sizeof text, "%s placed at %d,%d. Save to keep it.", name, x, y);
    set(MESSAGE, text);
    grid_layout();
}

static void remove_chosen(void)
{
    char text[FIELD];
    if (chosen < 0) {
        set(MESSAGE, "Click a screen in the layout to select it first.");
        return;
    }
    snprintf(text, sizeof text, "%s removed. Save to keep it.", placed[chosen].name);
    placed[chosen] = placed[--nplaced];
    chosen = -1;
    set(CLIENT, "");
    set(MESSAGE, text);
    grid_layout();
}

static void scroll(int bar, int code)
{
    SCROLLINFO si;
    si.cbSize = sizeof si;
    si.fMask = SIF_ALL;
    GetScrollInfo(grid, bar, &si);
    int pos = si.nPos, step = bar == SB_HORZ ? cw : ch;
    switch (code) {
        case SB_LINEUP: pos -= step; break;
        case SB_LINEDOWN: pos += step; break;
        case SB_PAGEUP: pos -= (int)si.nPage; break;
        case SB_PAGEDOWN: pos += (int)si.nPage; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        case SB_TOP: pos = si.nMin; break;
        case SB_BOTTOM: pos = si.nMax; break;
        default: return;
    }
    si.fMask = SIF_POS;
    si.nPos = pos;  /* SetScrollInfo clamps it to the range */
    SetScrollInfo(grid, bar, &si, TRUE);
    InvalidateRect(grid, NULL, FALSE);
}

static LRESULT CALLBACK grid_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            paint(BeginPaint(w, &ps), &ps.rcPaint);
            EndPaint(w, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;  /* paint() covers everything; erasing first only flickers */
        case WM_LBUTTONDOWN: {
            POINT o = origin();
            int px = (short)LOWORD(lp) - o.x, py = (short)HIWORD(lp) - o.y;
            if (!mode_is("server"))
                set(MESSAGE, "Set Mode to server to edit the layout.");
            else if (px >= 0 && py >= 0 && px < cols * cw && py < rows * ch)
                click(minx + px / cw, miny + py / ch);
            return 0;
        }
        case WM_HSCROLL: case WM_VSCROLL:
            scroll(msg == WM_HSCROLL ? SB_HORZ : SB_VERT, LOWORD(wp));
            return 0;
    }
    return DefWindowProcA(w, msg, wp, lp);
}

/* Marks connected clients and the pointer from the server's status lines. */
static void track(const char *line)
{
    char name[NAMELEN], text[FIELD];
    int n = 0;
    if (sscanf(line, "client %32s %n", name, &n) == 1 && n) {
        int i = find(placed, nplaced, name);
        if (!strncmp(line + n, "connected", 9) && strstr(line + n, "not placed")) {
            snprintf(text, sizeof text, "%s connected but is not placed: type its name, click a cell, "
                     "Save and restart.", name);
            set(MESSAGE, text);
        } else if (i >= 0 && !strncmp(line + n, "connected", 9)) {
            placed[i].online = 1;
        } else if (!strncmp(line + n, "left", 4)) {
            if (i >= 0)
                placed[i].online = 0;
            if (!strcmp(pointer, name)) {  /* the core sends the pointer home */
                pointer_home = 1;
                pointer[0] = '\0';
            }
        }
    } else if (!strcmp(line, "pointer on server")) {
        pointer_home = 1;
        pointer[0] = '\0';
    } else if (sscanf(line, "pointer on %32s", name) == 1) {
        pointer_home = 0;
        memcpy(pointer, name, sizeof pointer);
    } else {
        return;
    }
    InvalidateRect(grid, NULL, FALSE);
}

/* What `saakvm config` printed at the last load or save. Save compares it with the file
 * now, so it never silently overwrites a change made from the shell meanwhile. */
static char on_disk[1 << 16];  /* 1024 screen lines are about 55 KB */

static int read_config(char *out)
{
    const char *argv[] = {"config", NULL};
    return run_core(argv, out, sizeof on_disk);
}

static void load(void)
{
    static char out[sizeof on_disk];
    char key[FIELD];
    default_key(key);
    set(KEY, key);
    int status = read_config(out);
    memcpy(on_disk, out, sizeof out);
    if (status != 0) {
        first_line(out[0] ? out : "Cannot run " CORE_EXE " next to this program.");
        return;
    }
    for (char *line = strtok(out, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char *eq = strstr(line, " = ");
        if (!eq)
            continue;
        *eq = '\0';
        const char *value = eq + 3;
        if (!strcmp(line, "mode"))
            select_text(MODE, value);
        else if (!strcmp(line, "connect"))
            set(PEER, value);
        else if (!strcmp(line, "listen"))
            set(LISTEN, value);
        else if (!strcmp(line, "key"))
            set(KEY, value);
        else if (!strcmp(line, "toggle_key"))
            select_text(TOGGLE, value);
        else if (!strcmp(line, "quit_key"))
            select_text(QUIT, value);
        else if (!strcmp(line, "name"))
            set(SELF, value);
        else if (!strcmp(line, "screen") && nplaced < SCREENS) {
            Screen *s = &placed[nplaced];
            s->online = 0;
            nplaced += sscanf(value, "%32s %d %d", s->name, &s->x, &s->y) == 3;
        }
    }
    memcpy(stored, placed, sizeof *placed * (size_t)nplaced);
    nstored = nplaced;
}

/* Screens that moved or went away are removed first, so a swap never collides. all = 0 sends
 * only the changes, for layouts too big to restate in one command line. */
static const char **save_args(const char *const head[], int nhead, int all)
{
    static const char *argv[2 * (SCREENS + 16) + 8];
    static char where[SCREENS][NAMELEN + 16];
    const int last = 2 + 2 * (SCREENS + 16);  /* config -w, then options */
    int n = nhead;
    memcpy(argv, head, sizeof *head * (size_t)nhead);
    for (int i = 0; i < nstored && n < last; ++i) {
        int j = find(placed, nplaced, stored[i].name);
        if (j < 0 || placed[j].x != stored[i].x || placed[j].y != stored[i].y) {
            argv[n++] = "-s";
            argv[n++] = stored[i].name;
        }
    }
    for (int j = 0; j < nplaced && n < last; ++j) {
        int i = find(stored, nstored, placed[j].name);
        if (all || i < 0 || placed[j].x != stored[i].x || placed[j].y != stored[i].y) {
            snprintf(where[j], sizeof where[j], "%s %d %d", placed[j].name, placed[j].x, placed[j].y);
            argv[n++] = "-s";
            argv[n++] = where[j];
        }
    }
    argv[n] = NULL;
    /* Filled up means more options than the core takes; report it as not fitting. */
    return n < last && command(argv) ? argv : NULL;
}

static int save(void)
{
    char out[OUTPUT], mode[16], peer[FIELD], listen[FIELD], key[FIELD], toggle[16], quit[16], self[FIELD];
    selected(MODE, mode);
    get(PEER, peer);
    get(LISTEN, listen);
    get(KEY, key);
    selected(TOGGLE, toggle);
    selected(QUIT, quit);
    get(SELF, self);
    int send = !strcmp(mode, "client");
    const char *const head[] = {"config", "-w", "-m", mode, "-k", key, "-t", toggle, "-q", quit,
                                send ? "-c" : "-l", send ? peer : listen, "-n", self};
    const int nhead = sizeof head / sizeof *head;
    const char **argv = save_args(head, nhead, 1);
    if (!argv && !(argv = save_args(head, nhead, 0))) {
        first_line("Too much layout for one Windows command line: use shorter client names "
                   "or save after fewer changes.");
        return 0;
    }
    static char now[sizeof on_disk];
    read_config(now);
    if (strcmp(now, on_disk) != 0) {
        memcpy(on_disk, now, sizeof now);
        first_line("Changed outside this window. Save again to overwrite.");
        return 0;
    }
    int code = run_core(argv, out, sizeof out);
    first_line(code == 0 ? "Saved." : out[0] ? out : "Cannot run " CORE_EXE " next to this program.");
    if (code == 0) {
        read_config(on_disk);
        memcpy(stored, placed, sizeof *placed * (size_t)nplaced);
        nstored = nplaced;
    }
    return code == 0;
}

static void new_key(void)
{
    char out[OUTPUT], key[FIELD], dir[FIELD];
    get(KEY, key);
    if (!key[0]) {
        default_key(key);
        set(KEY, key);
    }
    /* keygen refuses to overwrite; make %APPDATA%\saakvm first. */
    snprintf(dir, sizeof dir, "%s", key);
    char *slash = strrchr(dir, '\\');
    if (slash) {
        *slash = '\0';
        CreateDirectoryA(dir, NULL);
    }
    const char *argv[] = {"keygen", key, NULL};
    if (run_core(argv, out, sizeof out) == 0)
        first_line("New key written. Copy it to the peer securely.");
    else
        first_line(out);
}

static void show_state(int running)
{
    set(RUN, running ? "Stop" : "Start");
    snprintf(tray.szTip, sizeof tray.szTip, "Saakvm - %s", running ? "running" : "stopped");
    Shell_NotifyIconA(NIM_MODIFY, &tray);
}

/* Forwards the core's stderr to the window one line at a time. */
static DWORD WINAPI reader(LPVOID unused)
{
    (void)unused;
    char buf[512], line[FIELD];
    size_t used = 0;
    DWORD n;
    while (ReadFile(child_err, buf, sizeof buf, &n, NULL) && n)
        for (DWORD i = 0; i < n; ++i) {
            if (buf[i] == '\n' || buf[i] == '\r') {
                if (used) {
                    line[used] = '\0';
                    char *copy = _strdup(line);
                    if (copy && !PostMessageA(window, CORE_LINE, 0, (LPARAM)copy))
                        free(copy);
                }
                used = 0;
            } else if (used < sizeof line - 1) {
                line[used++] = buf[i];
            }
        }
    PostMessageA(window, CORE_EXIT, 0, 0);
    return 0;
}

static void start_core(void)
{
    if (child || !save())
        return;
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE w;
    if (!CreatePipe(&child_err, &w, &sa, 0))
        return;
    SetHandleInformation(child_err, HANDLE_FLAG_INHERIT, 0);
    PROCESS_INFORMATION pi;
    const char *argv[] = {"run", NULL};
    int started = spawn(argv, w, &pi);
    CloseHandle(w);
    HANDLE thread = started ? CreateThread(NULL, 0, reader, NULL, 0, NULL) : NULL;
    if (!thread) {
        if (started) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
        CloseHandle(child_err);
        child_err = NULL;
        first_line("Cannot start " CORE_EXE ".");
        return;
    }
    CloseHandle(thread);
    CloseHandle(pi.hThread);
    child = pi.hProcess;
    child_id = pi.dwProcessId;
    set(STATUS, "Running");
    show_state(1);
}

/* Ctrl-C lets the core release held input and send RESET; kill only if it hangs. */
static void stop_core(void)
{
    if (!child)
        return;
    if (AttachConsole(child_id)) {
        SetConsoleCtrlHandler(NULL, TRUE);
        GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0);
        FreeConsole();
    }
    if (WaitForSingleObject(child, 3000) != WAIT_OBJECT_0)
        TerminateProcess(child, 1);
    WaitForSingleObject(child, INFINITE);
}

static void reaped(void)
{
    DWORD code = 0;
    GetExitCodeProcess(child, &code);
    CloseHandle(child);
    CloseHandle(child_err);
    child = child_err = NULL;
    for (int i = 0; i < nplaced; ++i)
        placed[i].online = 0;
    pointer[0] = '\0';
    pointer_home = 0;
    InvalidateRect(grid, NULL, FALSE);
    if (code) {
        char text[FIELD], last[FIELD];
        GetDlgItemTextA(window, STATUS, last, sizeof last);
        snprintf(text, sizeof text, "Stopped: %s", last);
        set(MESSAGE, text);
    }
    set(STATUS, "Stopped");
    show_state(0);
}

static void sync_mode(void)
{
    int connects = mode_is("client"), server = mode_is("server");
    EnableWindow(GetDlgItem(window, PEER), connects);
    EnableWindow(GetDlgItem(window, LISTEN), !connects);
    EnableWindow(GetDlgItem(window, SELF), mode_is("client"));
    EnableWindow(GetDlgItem(window, CLIENT), server);
    EnableWindow(GetDlgItem(window, REMOVE), server);
}

static HWND control(const char *cls, const char *text, DWORD style, int id, int x, int y, int w, int h)
{
    HWND c = CreateWindowExA(!strcmp(cls, "EDIT") ? WS_EX_CLIENTEDGE : 0, cls, text,
                             WS_CHILD | WS_VISIBLE | style, x, y, w, h, window,
                             (HMENU)(INT_PTR)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    return c;
}

static void fkeys(int id, int none)
{
    char name[8];
    if (none)
        SendDlgItemMessageA(window, id, CB_ADDSTRING, 0, (LPARAM)"none");
    for (int i = 1; i <= 20; ++i) {
        snprintf(name, sizeof name, "f%d", i);
        SendDlgItemMessageA(window, id, CB_ADDSTRING, 0, (LPARAM)name);
    }
}

static void build(void)
{
    const DWORD drop = CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, edit = ES_AUTOHSCROLL | WS_TABSTOP;
    static const char *labels[] = {"Mode", "Server", "Listen port", "Pairing key", "Toggle key",
                                   "Name (client)", "Place client"};
    for (int i = 0; i < 7; ++i)
        control("STATIC", labels[i], 0, -1, 12, 15 + 32 * i, 100, 20);
    control("COMBOBOX", "", drop, MODE, 120, 12, 110, 200);
    SendDlgItemMessageA(window, MODE, CB_ADDSTRING, 0, (LPARAM)"server");
    SendDlgItemMessageA(window, MODE, CB_ADDSTRING, 0, (LPARAM)"client");
    control("EDIT", "", edit, PEER, 120, 44, 300, 22);
    control("EDIT", "24801", edit | ES_NUMBER, LISTEN, 120, 76, 80, 22);
    control("EDIT", "", edit, KEY, 120, 108, 240, 22);
    control("BUTTON", "New", BS_PUSHBUTTON | WS_TABSTOP, NEWKEY, 366, 107, 54, 24);
    control("COMBOBOX", "", drop, TOGGLE, 120, 140, 70, 300);
    control("STATIC", "Quit key", 0, -1, 220, 143, 60, 20);
    control("COMBOBOX", "", drop, QUIT, 286, 140, 70, 300);
    fkeys(TOGGLE, 0);
    fkeys(QUIT, 1);
    select_text(MODE, "server");
    select_text(TOGGLE, "f8");
    select_text(QUIT, "f12");
    control("EDIT", "", edit, SELF, 120, 172, 180, 22);
    control("EDIT", "", edit, CLIENT, 120, 204, 180, 22);
    SendDlgItemMessageA(window, SELF, EM_LIMITTEXT, 32, 0);
    SendDlgItemMessageA(window, CLIENT, EM_LIMITTEXT, 32, 0);
    control("BUTTON", "Remove", BS_PUSHBUTTON | WS_TABSTOP, REMOVE, 306, 203, 70, 24);
    grid = CreateWindowExA(WS_EX_CLIENTEDGE, "SaakvmGrid", "", WS_CHILD | WS_VISIBLE | WS_HSCROLL | WS_VSCROLL,
                           12, 236, 408, 150, window, (HMENU)(INT_PTR)GRID, GetModuleHandleA(NULL), NULL);
    control("STATIC", "Stopped", SS_LEFTNOWORDWRAP, STATUS, 12, 394, 408, 20);
    control("STATIC", "", 0, MESSAGE, 12, 416, 408, 34);
    control("BUTTON", "Save", BS_PUSHBUTTON | WS_TABSTOP, SAVE, 236, 454, 88, 26);
    control("BUTTON", "Start", BS_DEFPUSHBUTTON | WS_TABSTOP, RUN, 332, 454, 88, 26);
}

static void tray_menu(void)
{
    POINT at;
    GetCursorPos(&at);
    HMENU menu = CreatePopupMenu();
    AppendMenuA(menu, MF_STRING, MENU_RUN, child ? "Stop" : "Start");
    AppendMenuA(menu, MF_STRING, MENU_SHOW, "Settings...");
    AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(menu, MF_STRING, MENU_QUIT, "Quit");
    SetForegroundWindow(window);  /* otherwise the menu never closes on outside clicks */
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, at.x, at.y, 0, window, NULL);
    DestroyMenu(menu);
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == taskbar_created && msg) {  /* Explorer restarted and forgot the icon */
        Shell_NotifyIconA(NIM_ADD, &tray);
        return 0;
    }
    switch (msg) {
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case MODE: if (HIWORD(wp) == CBN_SELCHANGE) sync_mode(); return 0;
                case NEWKEY: new_key(); return 0;
                case REMOVE: remove_chosen(); return 0;
                case SAVE: save(); return 0;
                case RUN: case MENU_RUN: if (child) stop_core(); else start_core(); return 0;
                case MENU_SHOW: ShowWindow(w, SW_SHOW); SetForegroundWindow(w); return 0;
                case MENU_QUIT: DestroyWindow(w); return 0;
            }
            break;
        case TRAY:
            if (lp == WM_RBUTTONUP)
                tray_menu();
            else if (lp == WM_LBUTTONDBLCLK)
                SendMessageA(w, WM_COMMAND, MENU_SHOW, 0);
            return 0;
        case CORE_LINE:
            set(STATUS, (const char *)lp);
            track((const char *)lp);
            free((void *)lp);
            return 0;
        case CORE_EXIT:
            reaped();
            return 0;
        case WM_MOUSEWHEEL:  /* bubbles up from any control; the grid is all that scrolls */
            scroll(SB_VERT, (short)HIWORD(wp) > 0 ? SB_LINEUP : SB_LINEDOWN);
            return 0;
        case WM_CLOSE:
            ShowWindow(w, SW_HIDE);  /* keeps running in the tray */
            return 0;
        case WM_DESTROY:
            stop_core();
            Shell_NotifyIconA(NIM_DELETE, &tray);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(w, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE self, HINSTANCE prev, LPSTR args, int show)
{
    (void)prev;
    (void)args;
    char *slash;
    /* The A path is lossy outside the ANSI code page; the 8.3 one is plain ASCII when short names exist. */
    WCHAR wide[MAX_PATH], brief[MAX_PATH];
    BOOL lossy = FALSE;
    DWORD n = GetModuleFileNameW(NULL, wide, MAX_PATH);
    if (!n || n >= MAX_PATH || !(n = GetShortPathNameW(wide, brief, MAX_PATH)) || n >= MAX_PATH
        || !WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, brief, -1, core, sizeof core, NULL, &lossy) || lossy)
        n = GetModuleFileNameA(NULL, core, sizeof core);
    if (!n || n >= sizeof core || !(slash = strrchr(core, '\\'))
        || (size_t)(slash + 1 - core) + sizeof CORE_EXE > sizeof core)
        return 1;
    memcpy(slash + 1, CORE_EXE, sizeof CORE_EXE);
    /* The core quits when this process dies, so a crashed GUI never leaves input shared headless. */
    char id[16];
    snprintf(id, sizeof id, "%lu", (unsigned long)GetCurrentProcessId());
    SetEnvironmentVariableA("SAAKVM_PARENT", id);
    taskbar_created = RegisterWindowMessageA("TaskbarCreated");

    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = self;
    wc.hIcon = LoadIconA(NULL, (LPCSTR)IDI_APPLICATION);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "SaakvmSettings";
    if (!RegisterClassA(&wc))
        return 1;
    wc.lpfnWndProc = grid_proc;
    wc.hIcon = NULL;
    wc.hbrBackground = NULL;
    wc.lpszClassName = "SaakvmGrid";
    if (!RegisterClassA(&wc))
        return 1;
    online_brush = CreateSolidBrush(RGB(160, 230, 160));
    pointer_brush = CreateSolidBrush(RGB(0, 128, 0));
    RECT r = {0, 0, 432, 492};  /* fits an 800x600 desktop with the taskbar */
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    window = CreateWindowExA(0, "SaakvmSettings", "Saakvm", style, CW_USEDEFAULT, CW_USEDEFAULT,
                             r.right - r.left, r.bottom - r.top, NULL, NULL, self, NULL);
    if (!window)
        return 1;
    build();
    load();
    grid_layout();
    sync_mode();

    memset(&tray, 0, sizeof tray);
    tray.cbSize = NOTIFYICONDATAA_V2_SIZE;
    tray.hWnd = window;
    tray.uID = 1;
    tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    tray.uCallbackMessage = TRAY;
    tray.hIcon = LoadIconA(NULL, (LPCSTR)IDI_APPLICATION);
    snprintf(tray.szTip, sizeof tray.szTip, "Saakvm - stopped");
    Shell_NotifyIconA(NIM_ADD, &tray);

    ShowWindow(window, show);
    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0)
        if (!IsDialogMessageA(window, &m)) {  /* Tab, Enter and Esc like a dialog */
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
    return 0;
}
