/* Settings and control window for X11 (and Wayland via XWayland). Core Xlib
 * with the server's "fixed" font, so it runs on any X11R6 server without
 * toolkits. gui.c holds everything but the drawing and the events. It sleeps in
 * poll() on the X socket and the core's stderr pipe; there are no timers. */
#define _POSIX_C_SOURCE 200809L

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "gui.h"

enum { WIDTH = 520, HEIGHT = 520, ROW = 34, FIELD_X = 140 };
const struct GridArea grid_area = {20, 20 + 6 * ROW, 84};  /* below the last field row */

Widget widgets[WIDGETS] = {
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

static unsigned long light_green, dark_green, grey;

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
    XRectangle area = {(short)grid_area.margin, (short)grid_area.top, (unsigned short)(g.aw + 1), (unsigned short)(g.ah + 1)};  /* + the closing lines */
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
    char line[TEXT];
    message_line(line);
    XDrawString(d, win, gc, 20, win_h - 70, line, (int)strlen(line));
    int room = (widgets[SAVE].x - 30) / (font->max_bounds.width ? font->max_bounds.width : 6);
    int len = (int)strlen(status);  /* stop short of the Save button */
    XDrawString(d, win, gc, 20, win_h - 26, status, len < room ? len : room);
}

static void key_press(XKeyEvent *key)
{
    char buf[8];
    KeySym sym;
    int n = XLookupString(key, buf, sizeof buf, &sym, NULL);
    type(sym == XK_Tab || sym == XK_ISO_Left_Tab   ? '\t'
         : sym == XK_BackSpace                      ? '\b'
         : sym == XK_Return || sym == XK_KP_Enter   ? '\n'
         : n == 1 && (unsigned char)buf[0] >= 0x20  ? (unsigned char)buf[0]
                                                    : 0,
         (key->state & ShiftMask) != 0);
}

/* Tray icon over the XEmbed system tray protocol, which X11 panels speak and KDE and GNOME
 * (with its AppIndicator extension) bridge from XWayland. Without a tray the window is
 * the whole program, as before. Left click shows or hides the window, right click opens
 * a menu. */
enum { MENU_W = 120, MENU_ROW = 22, MENU_ITEMS = 3 };
static Window tray, menu;
static int docked, tray_w = 22, tray_h = 22;
static Atom tray_selection, tray_opcode;

/* The tray can take its window, with our icon in it, or its selection away at any moment;
 * Xlib's default handler would end this program, and the core with it. */
static int ignore_error(Display *d, XErrorEvent *e)
{
    (void)d;
    (void)e;
    return 0;
}

static void make_tray(Display *d)
{
    int screen = DefaultScreen(d);
    Atom xembed_info = XInternAtom(d, "_XEMBED_INFO", False);
    tray = XCreateSimpleWindow(d, RootWindow(d, screen), 0, 0, (unsigned)tray_w, (unsigned)tray_h, 0,
                               BlackPixel(d, screen), WhitePixel(d, screen));
    XStoreName(d, tray, "Saakvm");
    long info[2] = {0, 1};  /* XEmbed version 0, XEMBED_MAPPED: the tray maps it */
    XChangeProperty(d, tray, xembed_info, xembed_info, 32, PropModeReplace, (unsigned char *)info, 2);
    XSelectInput(d, tray, ExposureMask | ButtonPressMask | StructureNotifyMask);
}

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
    Atom manager = XInternAtom(d, "MANAGER", False);
    XSetErrorHandler(ignore_error);
    make_tray(d);
    XSetWindowAttributes popup = {0};
    popup.override_redirect = True;
    menu = XCreateWindow(d, RootWindow(d, screen), 0, 0, MENU_W, MENU_ROW * MENU_ITEMS, 0, CopyFromParent,
                         InputOutput, CopyFromParent, CWOverrideRedirect, &popup);
    XSelectInput(d, menu, ExposureMask | ButtonPressMask);
    XSelectInput(d, RootWindow(d, screen), StructureNotifyMask);  /* MANAGER: a tray started */
    dock(d);
    win_w = WIDTH;
    win_h = HEIGHT;
    load();
    XMapWindow(d, win);
    for (int running = 1; running;) {
        while (running && XPending(d)) {
            XEvent e;
            XNextEvent(d, &e);
            int w = -1;
            if (e.type == ButtonPress && e.xbutton.button > 3)
                continue;  /* the wheel is no click */
            if (e.xany.window == menu) {
                if (e.type == ButtonPress) {
                    XUngrabPointer(d, CurrentTime);
                    XUnmapWindow(d, menu);
                    int x = e.xbutton.x, y = e.xbutton.y, i = y / MENU_ROW;
                    if (x < 0 || x >= MENU_W || y < 0 || i >= MENU_ITEMS)
                        continue;
                    if (i == 0) {
                        int stop = child > 0;
                        click(RUN, 1);
                        if (!stop && child <= 0)
                            show_window(d, win, 1);  /* its message says why */
                    } else if (i == 1)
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
                } else if (e.type == DestroyNotify) {  /* the tray died without returning it */
                    docked = 0;
                    make_tray(d);
                    show_window(d, win, 1);
                    dock(d);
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
                key_press(&e.xkey);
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
