/* Settings and control window for Wayland, speaking the protocol directly: only
 * libwayland-client, libxkbcommon and, for the tray icon, libdbus-1, which every
 * Wayland desktop already has.
 * It draws with an embedded 8x8 font into shared-memory buffers; gui.c holds everything
 * but the drawing and the events. It sleeps in poll() on the display socket, the core's
 * stderr pipe and, only while a key is held, the key repeat deadline. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "gui.h"
#include "sni.h"

/* GLYPH: font8x8 drawn at 2x. TITLE: our own bar when the compositor will not decorate. */
enum { WIDTH = 720, HEIGHT = 640, MIN_W = 700, MIN_H = 520, ROW = 36, FIELD_X = 200, FIELD_H = 28 };
enum { GLYPH = 16, TITLE = 32 };
const struct GridArea grid_area = {16, 16 + 6 * ROW, 100};  /* below the last field row */
/* Linux input event codes; the BSDs use the same values on Wayland. */
enum { BTN_LEFT = 0x110, BTN_RIGHT = 0x111 };

#define WHITE 0xffffffffu
#define BLACK 0xff000000u
#define GREY 0xffd9d9d9u
#define LIGHT_GREEN 0xff98fb98u
#define DARK_GREEN 0xff228b22u
#define BAR 0xff2e3436u
#define BAR_CLOSE 0xff555753u

/* Glyphs U+0020..U+007E of font8x8_basic.h by Daniel Hepper
 * (https://github.com/dhepper/font8x8), public domain, itself from Marcel
 * Sondaar's public-domain font and the public-domain IBM VGA fonts. Bit 0 of each
 * row byte is the leftmost pixel. */
static const unsigned char font[95][8] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  /*   */
    {0x18, 0x3c, 0x3c, 0x18, 0x18, 0x00, 0x18, 0x00},  /* ! */
    {0x36, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  /* " */
    {0x36, 0x36, 0x7f, 0x36, 0x7f, 0x36, 0x36, 0x00},  /* # */
    {0x0c, 0x3e, 0x03, 0x1e, 0x30, 0x1f, 0x0c, 0x00},  /* $ */
    {0x00, 0x63, 0x33, 0x18, 0x0c, 0x66, 0x63, 0x00},  /* % */
    {0x1c, 0x36, 0x1c, 0x6e, 0x3b, 0x33, 0x6e, 0x00},  /* & */
    {0x06, 0x06, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00},  /* ' */
    {0x18, 0x0c, 0x06, 0x06, 0x06, 0x0c, 0x18, 0x00},  /* ( */
    {0x06, 0x0c, 0x18, 0x18, 0x18, 0x0c, 0x06, 0x00},  /* ) */
    {0x00, 0x66, 0x3c, 0xff, 0x3c, 0x66, 0x00, 0x00},  /* 0x2a */
    {0x00, 0x0c, 0x0c, 0x3f, 0x0c, 0x0c, 0x00, 0x00},  /* + */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c, 0x06},  /* , */
    {0x00, 0x00, 0x00, 0x3f, 0x00, 0x00, 0x00, 0x00},  /* - */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c, 0x00},  /* . */
    {0x60, 0x30, 0x18, 0x0c, 0x06, 0x03, 0x01, 0x00},  /* 0x2f */
    {0x3e, 0x63, 0x73, 0x7b, 0x6f, 0x67, 0x3e, 0x00},  /* 0 */
    {0x0c, 0x0e, 0x0c, 0x0c, 0x0c, 0x0c, 0x3f, 0x00},  /* 1 */
    {0x1e, 0x33, 0x30, 0x1c, 0x06, 0x33, 0x3f, 0x00},  /* 2 */
    {0x1e, 0x33, 0x30, 0x1c, 0x30, 0x33, 0x1e, 0x00},  /* 3 */
    {0x38, 0x3c, 0x36, 0x33, 0x7f, 0x30, 0x78, 0x00},  /* 4 */
    {0x3f, 0x03, 0x1f, 0x30, 0x30, 0x33, 0x1e, 0x00},  /* 5 */
    {0x1c, 0x06, 0x03, 0x1f, 0x33, 0x33, 0x1e, 0x00},  /* 6 */
    {0x3f, 0x33, 0x30, 0x18, 0x0c, 0x0c, 0x0c, 0x00},  /* 7 */
    {0x1e, 0x33, 0x33, 0x1e, 0x33, 0x33, 0x1e, 0x00},  /* 8 */
    {0x1e, 0x33, 0x33, 0x3e, 0x30, 0x18, 0x0e, 0x00},  /* 9 */
    {0x00, 0x0c, 0x0c, 0x00, 0x00, 0x0c, 0x0c, 0x00},  /* : */
    {0x00, 0x0c, 0x0c, 0x00, 0x00, 0x0c, 0x0c, 0x06},  /* ; */
    {0x18, 0x0c, 0x06, 0x03, 0x06, 0x0c, 0x18, 0x00},  /* < */
    {0x00, 0x00, 0x3f, 0x00, 0x00, 0x3f, 0x00, 0x00},  /* = */
    {0x06, 0x0c, 0x18, 0x30, 0x18, 0x0c, 0x06, 0x00},  /* > */
    {0x1e, 0x33, 0x30, 0x18, 0x0c, 0x00, 0x0c, 0x00},  /* ? */
    {0x3e, 0x63, 0x7b, 0x7b, 0x7b, 0x03, 0x1e, 0x00},  /* @ */
    {0x0c, 0x1e, 0x33, 0x33, 0x3f, 0x33, 0x33, 0x00},  /* A */
    {0x3f, 0x66, 0x66, 0x3e, 0x66, 0x66, 0x3f, 0x00},  /* B */
    {0x3c, 0x66, 0x03, 0x03, 0x03, 0x66, 0x3c, 0x00},  /* C */
    {0x1f, 0x36, 0x66, 0x66, 0x66, 0x36, 0x1f, 0x00},  /* D */
    {0x7f, 0x46, 0x16, 0x1e, 0x16, 0x46, 0x7f, 0x00},  /* E */
    {0x7f, 0x46, 0x16, 0x1e, 0x16, 0x06, 0x0f, 0x00},  /* F */
    {0x3c, 0x66, 0x03, 0x03, 0x73, 0x66, 0x7c, 0x00},  /* G */
    {0x33, 0x33, 0x33, 0x3f, 0x33, 0x33, 0x33, 0x00},  /* H */
    {0x1e, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x1e, 0x00},  /* I */
    {0x78, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1e, 0x00},  /* J */
    {0x67, 0x66, 0x36, 0x1e, 0x36, 0x66, 0x67, 0x00},  /* K */
    {0x0f, 0x06, 0x06, 0x06, 0x46, 0x66, 0x7f, 0x00},  /* L */
    {0x63, 0x77, 0x7f, 0x7f, 0x6b, 0x63, 0x63, 0x00},  /* M */
    {0x63, 0x67, 0x6f, 0x7b, 0x73, 0x63, 0x63, 0x00},  /* N */
    {0x1c, 0x36, 0x63, 0x63, 0x63, 0x36, 0x1c, 0x00},  /* O */
    {0x3f, 0x66, 0x66, 0x3e, 0x06, 0x06, 0x0f, 0x00},  /* P */
    {0x1e, 0x33, 0x33, 0x33, 0x3b, 0x1e, 0x38, 0x00},  /* Q */
    {0x3f, 0x66, 0x66, 0x3e, 0x36, 0x66, 0x67, 0x00},  /* R */
    {0x1e, 0x33, 0x07, 0x0e, 0x38, 0x33, 0x1e, 0x00},  /* S */
    {0x3f, 0x2d, 0x0c, 0x0c, 0x0c, 0x0c, 0x1e, 0x00},  /* T */
    {0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x3f, 0x00},  /* U */
    {0x33, 0x33, 0x33, 0x33, 0x33, 0x1e, 0x0c, 0x00},  /* V */
    {0x63, 0x63, 0x63, 0x6b, 0x7f, 0x77, 0x63, 0x00},  /* W */
    {0x63, 0x63, 0x36, 0x1c, 0x1c, 0x36, 0x63, 0x00},  /* X */
    {0x33, 0x33, 0x33, 0x1e, 0x0c, 0x0c, 0x1e, 0x00},  /* Y */
    {0x7f, 0x63, 0x31, 0x18, 0x4c, 0x66, 0x7f, 0x00},  /* Z */
    {0x1e, 0x06, 0x06, 0x06, 0x06, 0x06, 0x1e, 0x00},  /* [ */
    {0x03, 0x06, 0x0c, 0x18, 0x30, 0x60, 0x40, 0x00},  /* 0x5c */
    {0x1e, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1e, 0x00},  /* ] */
    {0x08, 0x1c, 0x36, 0x63, 0x00, 0x00, 0x00, 0x00},  /* ^ */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff},  /* _ */
    {0x0c, 0x0c, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00},  /* ` */
    {0x00, 0x00, 0x1e, 0x30, 0x3e, 0x33, 0x6e, 0x00},  /* a */
    {0x07, 0x06, 0x06, 0x3e, 0x66, 0x66, 0x3b, 0x00},  /* b */
    {0x00, 0x00, 0x1e, 0x33, 0x03, 0x33, 0x1e, 0x00},  /* c */
    {0x38, 0x30, 0x30, 0x3e, 0x33, 0x33, 0x6e, 0x00},  /* d */
    {0x00, 0x00, 0x1e, 0x33, 0x3f, 0x03, 0x1e, 0x00},  /* e */
    {0x1c, 0x36, 0x06, 0x0f, 0x06, 0x06, 0x0f, 0x00},  /* f */
    {0x00, 0x00, 0x6e, 0x33, 0x33, 0x3e, 0x30, 0x1f},  /* g */
    {0x07, 0x06, 0x36, 0x6e, 0x66, 0x66, 0x67, 0x00},  /* h */
    {0x0c, 0x00, 0x0e, 0x0c, 0x0c, 0x0c, 0x1e, 0x00},  /* i */
    {0x30, 0x00, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1e},  /* j */
    {0x07, 0x06, 0x66, 0x36, 0x1e, 0x36, 0x67, 0x00},  /* k */
    {0x0e, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x1e, 0x00},  /* l */
    {0x00, 0x00, 0x33, 0x7f, 0x7f, 0x6b, 0x63, 0x00},  /* m */
    {0x00, 0x00, 0x1f, 0x33, 0x33, 0x33, 0x33, 0x00},  /* n */
    {0x00, 0x00, 0x1e, 0x33, 0x33, 0x33, 0x1e, 0x00},  /* o */
    {0x00, 0x00, 0x3b, 0x66, 0x66, 0x3e, 0x06, 0x0f},  /* p */
    {0x00, 0x00, 0x6e, 0x33, 0x33, 0x3e, 0x30, 0x78},  /* q */
    {0x00, 0x00, 0x3b, 0x6e, 0x66, 0x06, 0x0f, 0x00},  /* r */
    {0x00, 0x00, 0x3e, 0x03, 0x1e, 0x30, 0x1f, 0x00},  /* s */
    {0x08, 0x0c, 0x3e, 0x0c, 0x0c, 0x2c, 0x18, 0x00},  /* t */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x33, 0x6e, 0x00},  /* u */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x1e, 0x0c, 0x00},  /* v */
    {0x00, 0x00, 0x63, 0x6b, 0x7f, 0x7f, 0x36, 0x00},  /* w */
    {0x00, 0x00, 0x63, 0x36, 0x1c, 0x36, 0x63, 0x00},  /* x */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x3e, 0x30, 0x1f},  /* y */
    {0x00, 0x00, 0x3f, 0x19, 0x0c, 0x26, 0x3f, 0x00},  /* z */
    {0x38, 0x0c, 0x0c, 0x07, 0x0c, 0x0c, 0x38, 0x00},  /* { */
    {0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x00},  /* | */
    {0x07, 0x0c, 0x0c, 0x38, 0x0c, 0x0c, 0x07, 0x00},  /* } */
    {0x6e, 0x3b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  /* ~ */
};

Widget widgets[WIDGETS] = {
    {"Mode", FIELD_X, 16, 128, FIELD_H, 0, "server"},
    {"Server/peer", FIELD_X, 16 + ROW, 480, FIELD_H, 1, ""},
    {"Listen port", FIELD_X, 16 + 2 * ROW, 96, FIELD_H, 1, "24801"},
    {"Name", FIELD_X + 192, 16 + 2 * ROW, 288, FIELD_H, 1, ""},
    {"Pairing key", FIELD_X, 16 + 3 * ROW, 400, FIELD_H, 1, ""},
    {NULL, FIELD_X + 408, 16 + 3 * ROW, 72, FIELD_H, 0, "New"},
    {"Toggle key", FIELD_X, 16 + 4 * ROW, 64, FIELD_H, 0, "f8"},
    {"Quit key", FIELD_X + 232, 16 + 4 * ROW, 80, FIELD_H, 0, "f12"},
    {"Client name", FIELD_X, 16 + 5 * ROW, 320, FIELD_H, 1, ""},
    {NULL, FIELD_X + 328, 16 + 5 * ROW, 112, FIELD_H, 0, "Remove"},
    {NULL, WIDTH - 232, HEIGHT - 44, 100, 32, 0, "Save"},
    {NULL, WIDTH - 120, HEIGHT - 44, 100, 32, 0, "Start"},
};

/* Wayland state. top is the height of our own title bar: 0 when the compositor decorates. */
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct wl_surface *surface, *cursor_surface;
static struct wl_buffer *cursor_buffer;
static struct xdg_wm_base *wm_base;
static struct xdg_surface *xsurface;
static struct xdg_toplevel *toplevel;
static struct zxdg_decoration_manager_v1 *deco_manager;
static struct zxdg_toplevel_decoration_v1 *decoration;
static uint32_t compositor_version, seat_version;
static int running = 1, configured, dirty = 1, top = TITLE, csd = 1, cfg_w, cfg_h, min_top = -1;
static int ptr_x, ptr_y;
/* SIGTERM/SIGINT/SIGHUP wake poll() through this pipe so the core is stopped on the way out. */
static int signal_pipe[2] = {-1, -1};

/* Outputs the window is on; the buffer scale is the largest of their scales. */
enum { OUTPUTS = 16 };
static struct { struct wl_output *output; int scale; uint32_t id; } outputs[OUTPUTS];
static unsigned entered;
static int scale = 1;

static struct xkb_context *xkb;
static struct xkb_keymap *keymap;
static struct xkb_state *kstate;
static int repeat_rate = 25, repeat_delay = 600;
static xkb_keycode_t repeat_code;
static long long repeat_at;

typedef struct {
    struct wl_buffer *buffer;
    uint32_t *data;
    size_t size;
    int w, h, busy;
} Buffer;

static Buffer buffers[2];
/* The buffer being painted, in device pixels, and the clip rectangle within it. */
static uint32_t *px;
static int pw, ph, clip_x0, clip_y0, clip_x1, clip_y1, org_y;

/* Drawing, in logical pixels: sc device pixels each, org_y down from the surface top. */
static void clip(int x, int y, int w, int h)
{
    clip_x0 = x < 0 ? 0 : x * scale;
    clip_y0 = y + org_y < 0 ? 0 : (y + org_y) * scale;
    clip_x1 = (x + w) * scale > pw ? pw : (x + w) * scale;
    clip_y1 = (y + org_y + h) * scale > ph ? ph : (y + org_y + h) * scale;
}

static void fill(int x, int y, int w, int h, uint32_t color)
{
    int x0 = x * scale, y0 = (y + org_y) * scale, x1 = x0 + w * scale, y1 = y0 + h * scale;
    if (x0 < clip_x0) x0 = clip_x0;
    if (y0 < clip_y0) y0 = clip_y0;
    if (x1 > clip_x1) x1 = clip_x1;
    if (y1 > clip_y1) y1 = clip_y1;
    if (x1 <= x0)
        return;
    for (int r = y0; r < y1; ++r)
        for (uint32_t *p = px + (size_t)r * (size_t)pw + x0, *end = p + (x1 - x0); p < end; ++p)
            *p = color;
}

static void frame(int x, int y, int w, int h, uint32_t color)
{
    fill(x, y, w, 1, color);
    fill(x, y + h - 1, w, 1, color);
    fill(x, y, 1, h, color);
    fill(x + w - 1, y, 1, h, color);
}

/* dot: logical pixels per font pixel (1 in grid cells, 2 elsewhere). */
static void text(int x, int y, const char *s, int len, int dot, uint32_t color)
{
    for (int i = 0; i < len; ++i, x += 8 * dot) {
        unsigned char c = (unsigned char)s[i];
        const unsigned char *g = font[c >= 0x20 && c < 0x7f ? c - 0x20 : '?' - 0x20];
        for (int r = 0; r < 8; ++r)
            for (int b = 0; b < 8; ++b)
                if (g[r] >> b & 1)
                    fill(x + b * dot, y + r * dot, dot, dot, color);
    }
}

static void draw_cell(const Grid *g, int x, int y, uint32_t fill_color, uint32_t ink, const char *label)
{
    int cx = g->ox + (x - g->minx) * g->cw, cy = g->oy + (y - g->miny) * g->ch;
    fill(cx + 1, cy + 1, g->cw - 1, g->ch - 1, fill_color);
    int room = (g->cw - 4) / 8, len = (int)strlen(label);
    if (g->ch >= 10 && room > 0)
        text(cx + 3, cy + (g->ch - 8) / 2, label, len < room ? len : room, 1, ink);
}

static void draw_grid(void)
{
    Grid g;
    grid(&g);
    clip(grid_area.margin, grid_area.top, g.aw + 1, g.ah + 1);  /* + the closing lines */
    int right = g.ox + g.cols * g.cw, bottom = g.oy + g.rows * g.ch;
    for (int c = 0; c <= g.cols; ++c)
        fill(g.ox + c * g.cw, g.oy, 1, bottom - g.oy + 1, BLACK);
    for (int r = 0; r <= g.rows; ++r)
        fill(g.ox, g.oy + r * g.ch, right - g.ox + 1, 1, BLACK);
    draw_cell(&g, 0, 0, server_pointer ? DARK_GREEN : GREY, server_pointer ? WHITE : BLACK, "this computer");
    for (int i = 0; i < nscreens; ++i) {
        const Place *s = &screens[i];
        draw_cell(&g, s->x, s->y, s->on == 2 ? DARK_GREEN : s->on ? LIGHT_GREEN : WHITE,
                  s->on == 2 ? WHITE : BLACK, s->name);
    }
    if (selected >= 0) {
        int cx = g.ox + (screens[selected].x - g.minx) * g.cw, cy = g.oy + (screens[selected].y - g.miny) * g.ch;
        frame(cx + 1, cy + 1, g.cw - 1, g.ch - 1, BLACK);
        frame(cx + 2, cy + 2, g.cw - 3, g.ch - 3, BLACK);
    }
    clip(0, -org_y, pw, ph);
}

static void paint(void)
{
    int surf_w = win_w, surf_h = win_h + top;
    org_y = 0;
    clip(0, 0, pw, ph);
    if (top) {
        fill(0, 0, surf_w, TITLE, BAR);
        text(12, (TITLE - GLYPH) / 2, "Saakvm", 6, 2, WHITE);
        fill(surf_w - TITLE, 0, TITLE, TITLE, BAR_CLOSE);
        text(surf_w - TITLE + (TITLE - GLYPH) / 2, (TITLE - GLYPH) / 2 - 2, "x", 1, 2, WHITE);
    }
    org_y = top;
    fill(0, 0, win_w, win_h, WHITE);
    if (server_mode())
        draw_grid();
    for (int i = 0; i < WIDGETS; ++i) {
        const Widget *w = &widgets[i];
        if (!shown(i))
            continue;
        int ty = w->y + (w->h - GLYPH) / 2 + 1;  /* glyphs leave their last row empty */
        if (w->label) {
            int len = (int)strlen(w->label);
            text(w->x > FIELD_X ? w->x - 8 - len * GLYPH : 16, ty, w->label, len, 2, BLACK);
        }
        frame(w->x, w->y, w->w, w->h, BLACK);
        if (!w->editable)
            frame(w->x + 2, w->y + 2, w->w - 4, w->h - 4, BLACK);
        /* Show the tail of long values so the end of a path stays visible. */
        int len = (int)strlen(w->text), room = (w->w - 12) / GLYPH;
        int shown_len = len > room ? room : len;
        text(w->x + 6, ty, w->text + len - shown_len, shown_len, 2, BLACK);
        if (i == focus && w->editable)
            fill(w->x + 6 + shown_len * GLYPH, w->y + 4, 2, w->h - 8, BLACK);
    }
    char line[TEXT];
    message_line(line);
    text(16, win_h - 92, line, (int)strlen(line), 2, BLACK);
    int room = (widgets[SAVE].x - 24) / GLYPH, len = (int)strlen(status);  /* stop short of Save */
    text(16, win_h - 36, status, len < room ? len : room, 2, BLACK);
    if (top) {
        org_y = 0;
        frame(0, 0, surf_w, surf_h, BAR);  /* no compositor frame either */
        fill(surf_w - 12, surf_h - 4, 8, 2, BAR_CLOSE);  /* resize grip */
        fill(surf_w - 6, surf_h - 10, 2, 8, BAR_CLOSE);
    }
}

/* shm_open with a random name, unlinked at once: memfd_create is Linux-only. */
static int shm_file(size_t size)
{
    static unsigned counter;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    for (int tries = 0; tries < 64; ++tries) {
        char name[64];
        snprintf(name, sizeof name, "/saakvm-%ld-%lx-%u", (long)getpid(), (unsigned long)ts.tv_nsec, counter++);
        int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 && errno == EEXIST)
            continue;
        if (fd < 0)
            break;
        shm_unlink(name);
        if (ftruncate(fd, (off_t)size) == 0)
            return fd;
        close(fd);
        return -1;
    }
    /* No POSIX shm (e.g. /dev/shm missing): a file in the runtime directory works too. */
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[1024];
    snprintf(path, sizeof path, "%s/saakvm-shm-XXXXXX", dir && dir[0] ? dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0)
        return -1;
    unlink(path);
    if (ftruncate(fd, (off_t)size) == 0)
        return fd;
    close(fd);
    return -1;
}

static struct wl_buffer *shm_buffer(int w, int h, uint32_t format, uint32_t **data, size_t *size)
{
    *size = (size_t)w * (size_t)h * 4;
    int fd = shm_file(*size);
    if (fd < 0)
        return NULL;
    void *map = mmap(NULL, *size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)*size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, format);
    wl_shm_pool_destroy(pool);  /* the buffer keeps the memory */
    close(fd);
    *data = map;
    return buffer;
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    ((Buffer *)data)->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = {buffer_release};

/* Paints into whichever buffer the compositor has released; with both busy, the next
 * release brings us back here. Buffers are only reallocated when the size changes. */
static void redraw(void)
{
    Buffer *b = !buffers[0].busy ? &buffers[0] : !buffers[1].busy ? &buffers[1] : NULL;
    if (!b)
        return;
    int w = win_w * scale, h = (win_h + top) * scale;
    if (b->w != w || b->h != h) {
        if (b->buffer) {
            wl_buffer_destroy(b->buffer);
            munmap(b->data, b->size);
        }
        b->buffer = shm_buffer(w, h, WL_SHM_FORMAT_XRGB8888, &b->data, &b->size);
        if (!b->buffer) {
            fputs("Cannot allocate shared memory for the window.\n", stderr);
            b->w = b->h = 0;
            running = 0;
            return;
        }
        wl_buffer_add_listener(b->buffer, &buffer_listener, b);
        b->w = w;
        b->h = h;
    }
    px = b->data;
    pw = w;
    ph = h;
    paint();
    if (compositor_version >= 3)
        wl_surface_set_buffer_scale(surface, scale);
    wl_surface_attach(surface, b->buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(surface);
    b->busy = 1;
    dirty = 0;
}

static int visible = 1;
static void close_window(void);

/* The tray icon: the X11 GUI's grey or green square with a K. */
static void tray_icon(void)
{
    enum { SIDE = SNI_ICON };
    static uint32_t argb[SIDE * SIDE];
    int on = child > 0;
    for (int y = 0; y < SIDE; ++y)
        for (int x = 0; x < SIDE; ++x) {
            int edge = x == 2 || y == 2 || x == SIDE - 3 || y == SIDE - 3;
            int inside = x >= 2 && y >= 2 && x <= SIDE - 3 && y <= SIDE - 3;
            argb[y * SIDE + x] = !inside ? 0 : edge ? BLACK : on ? DARK_GREEN : GREY;
        }
    const unsigned char *k = font['K' - 0x20];
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            if (k[y / 2] >> (x / 2) & 1)
                argb[(y + 4) * SIDE + x + 4] = on ? WHITE : BLACK;
    sni_update(on, argb, on ? "Running" : "Stopped");
}

/* Surface coordinates; our title bar moves the window and its x closes it. */
static void press(int x, int y, uint32_t button, uint32_t serial)
{
    int surf_w = win_w, surf_h = win_h + top;
    if (!visible)
        return;  /* a click queued before the window went: its toplevel is gone */
    if (y < top) {
        if (x >= surf_w - TITLE && button == BTN_LEFT)
            close_window();
        else if (button == BTN_LEFT && seat)
            xdg_toplevel_move(toplevel, seat, serial);
        else if (button == BTN_RIGHT && seat)
            xdg_toplevel_show_window_menu(toplevel, seat, serial, x, y);
        return;
    }
    if (top && x >= surf_w - 16 && y >= surf_h - 16 && button == BTN_LEFT && seat) {
        xdg_toplevel_resize(toplevel, seat, serial, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT);
        return;
    }
    y -= top;
    int w = hit(x, y);
    if (w < 0 && server_mode())
        click_grid(x, y);
    else
        click(w, button == BTN_RIGHT ? 3 : 1);
    dirty = 1;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void key_press(xkb_keycode_t code)
{
    xkb_keysym_t sym = xkb_state_key_get_one_sym(kstate, code);
    int ctrl = xkb_state_mod_name_is_active(kstate, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    int shift = xkb_state_mod_name_is_active(kstate, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
    uint32_t cp = ctrl ? 0 : xkb_state_key_get_utf32(kstate, code);
    int tab = sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab;
    type(tab                                                       ? '\t'
         : sym == XKB_KEY_BackSpace                                ? '\b'
         : sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter        ? '\n'
         : cp >= 0x20 && cp < 0x7f                                 ? (int)cp
                                                                   : 0,
         shift || sym == XKB_KEY_ISO_Left_Tab);
    dirty = 1;
}

/* Listeners. Every event of the bound versions needs a function, even an empty one;
 * designated initializers leave the members of newer versions, never sent, NULL. */
static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {wm_base_ping};

static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
    (void)data, (void)t, (void)states;
    cfg_w = w;
    cfg_h = h;
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)data, (void)t;
    close_window();
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close,
};

static void decoration_configure(void *data, struct zxdg_toplevel_decoration_v1 *d, uint32_t mode)
{
    (void)data, (void)d;
    csd = mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
}

static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {decoration_configure};

/* The configure sequence is complete: apply the size and decoration mode it carried.
 * A zero size leaves the choice to us; the floor keeps the layout arithmetic sane. */
static void xsurface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(s, serial);
    top = csd ? TITLE : 0;
    if (top != min_top) {
        xdg_toplevel_set_min_size(toplevel, MIN_W, MIN_H + top);
        min_top = top;
    }
    if (cfg_w > 0)
        win_w = cfg_w < 200 ? 200 : cfg_w;
    if (cfg_h > 0)
        win_h = cfg_h - top < 200 ? 200 : cfg_h - top;
    widgets[SAVE].x = win_w - 232;
    widgets[RUN].x = win_w - 120;
    widgets[SAVE].y = widgets[RUN].y = win_h - 44;
    configured = 1;
    dirty = 1;
}

static const struct xdg_surface_listener xsurface_listener = {xsurface_configure};

/* The window's roles. Hiding destroys them, which every compositor takes as unmap;
 * showing makes them again, and the commit without a buffer asks for a configure. */
static void make_window(void)
{
    xsurface = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xsurface, &xsurface_listener, NULL);
    toplevel = xdg_surface_get_toplevel(xsurface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_title(toplevel, "Saakvm");
    xdg_toplevel_set_app_id(toplevel, "saakvm");
    if (deco_manager) {
        decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(deco_manager, toplevel);
        zxdg_toplevel_decoration_v1_add_listener(decoration, &decoration_listener, NULL);
        zxdg_toplevel_decoration_v1_set_mode(decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    min_top = -1;
    wl_surface_commit(surface);
}

static void show_window(int show)
{
    if (show == visible)
        return;
    visible = show;
    configured = 0;
    dirty = 1;
    if (show) {
        make_window();
        return;
    }
    if (decoration)
        zxdg_toplevel_decoration_v1_destroy(decoration);
    decoration = NULL;
    xdg_toplevel_destroy(toplevel);
    xdg_surface_destroy(xsurface);
    wl_surface_attach(surface, NULL, 0, 0);
    wl_surface_commit(surface);
}

/* With a tray icon, closing only hides the window. */
static void close_window(void)
{
    if (sni_shown())
        show_window(0);
    else
        running = 0;
}

static void update_scale(void)
{
    int s = 1;
    for (int i = 0; i < OUTPUTS; ++i)
        if ((entered >> i & 1) && outputs[i].scale > s)
            s = outputs[i].scale;
    if (s != scale && compositor_version >= 3) {
        scale = s;
        dirty = 1;
    }
}

static int output_index(struct wl_output *o)
{
    for (int i = 0; i < OUTPUTS; ++i)
        if (outputs[i].output == o)
            return i;
    return -1;
}

static void surface_enter(void *data, struct wl_surface *s, struct wl_output *o)
{
    (void)data, (void)s;
    int i = output_index(o);
    if (i >= 0)
        entered |= 1u << i;
    update_scale();
}

static void surface_leave(void *data, struct wl_surface *s, struct wl_output *o)
{
    (void)data, (void)s;
    int i = output_index(o);
    if (i >= 0)
        entered &= ~(1u << i);
    update_scale();
}

static const struct wl_surface_listener surface_listener = {.enter = surface_enter, .leave = surface_leave};

static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw_mm, int32_t ph_mm,
                            int32_t subpixel, const char *make, const char *model, int32_t transform)
{
    (void)data, (void)o, (void)x, (void)y, (void)pw_mm, (void)ph_mm, (void)subpixel, (void)make, (void)model,
        (void)transform;
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh)
{
    (void)data, (void)o, (void)flags, (void)w, (void)h, (void)refresh;
}

static void output_done(void *data, struct wl_output *o)
{
    (void)data, (void)o;
    update_scale();
}

static void output_scale(void *data, struct wl_output *o, int32_t factor)
{
    (void)o;
    outputs[(intptr_t)data].scale = factor;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done, .scale = output_scale,
};

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                          wl_fixed_t x, wl_fixed_t y)
{
    (void)data, (void)s;
    ptr_x = wl_fixed_to_int(x);
    ptr_y = wl_fixed_to_int(y);
    wl_pointer_set_cursor(p, serial, cursor_buffer ? cursor_surface : NULL, 0, 0);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    (void)data, (void)p, (void)serial, (void)s;
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data, (void)p, (void)time;
    ptr_x = wl_fixed_to_int(x);
    ptr_y = wl_fixed_to_int(y);
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)data, (void)p, (void)time;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED)
        press(ptr_x, ptr_y, button, serial);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)data, (void)p, (void)time, (void)axis, (void)value;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion, .button = pointer_button,
    .axis = pointer_axis,
};

static void keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
    (void)data, (void)k;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !xkb) {
        close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return;
    struct xkb_keymap *km = xkb_keymap_new_from_buffer(xkb, map, strnlen(map, size), XKB_KEYMAP_FORMAT_TEXT_V1,
                                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    struct xkb_state *st = km ? xkb_state_new(km) : NULL;
    if (!st) {
        xkb_keymap_unref(km);
        return;
    }
    xkb_state_unref(kstate);
    xkb_keymap_unref(keymap);
    keymap = km;
    kstate = st;
    repeat_code = 0;
}

static void keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                           struct wl_array *keys)
{
    (void)data, (void)k, (void)serial, (void)s, (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
    (void)data, (void)k, (void)serial, (void)s;
    repeat_code = 0;
}

static void keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state)
{
    (void)data, (void)k, (void)serial, (void)time;
    if (!kstate)
        return;
    xkb_keycode_t code = key + 8;  /* evdev scan codes are offset by 8 in XKB */
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (code == repeat_code)
            repeat_code = 0;
        return;
    }
    key_press(code);
    if (repeat_rate > 0 && xkb_keymap_key_repeats(keymap, code)) {
        repeat_code = code;
        repeat_at = now_ms() + repeat_delay;
    } else
        repeat_code = 0;
}

static void keyboard_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group)
{
    (void)data, (void)k, (void)serial;
    if (kstate)
        xkb_state_update_mask(kstate, depressed, latched, locked, 0, 0, group);
}

static void keyboard_repeat(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
    (void)data, (void)k;
    repeat_rate = rate;
    repeat_delay = delay;
    if (rate <= 0)
        repeat_code = 0;  /* repeat turned off while a key is held */
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter, .leave = keyboard_leave, .key = keyboard_key,
    .modifiers = keyboard_modifiers, .repeat_info = keyboard_repeat,
};

static void seat_capabilities(void *data, struct wl_seat *s, uint32_t caps)
{
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) {
        if (seat_version >= 3)
            wl_pointer_release(pointer);
        else
            wl_pointer_destroy(pointer);
        pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) {
        if (seat_version >= 3)
            wl_keyboard_release(keyboard);
        else
            wl_keyboard_destroy(keyboard);
        keyboard = NULL;
        repeat_code = 0;
    }
}

static void seat_name(void *data, struct wl_seat *s, const char *name)
{
    (void)data, (void)s, (void)name;
}

static const struct wl_seat_listener seat_listener = {.capabilities = seat_capabilities, .name = seat_name};

/* Versions are capped at what the listeners above implement. */
static void global(void *data, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version)
{
    (void)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        compositor_version = version < 4 ? version : 4;
        compositor = wl_registry_bind(r, id, &wl_compositor_interface, compositor_version);
    } else if (strcmp(iface, wl_shm_interface.name) == 0)
        shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (strcmp(iface, wl_seat_interface.name) == 0 && !seat) {
        seat_version = version < 4 ? version : 4;
        seat = wl_registry_bind(r, id, &wl_seat_interface, seat_version);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        wm_base = wl_registry_bind(r, id, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    } else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0)
        deco_manager = wl_registry_bind(r, id, &zxdg_decoration_manager_v1_interface, 1);
    else if (strcmp(iface, wl_output_interface.name) == 0 && version >= 2) {
        for (intptr_t i = 0; i < OUTPUTS; ++i)
            if (!outputs[i].output) {
                outputs[i].output = wl_registry_bind(r, id, &wl_output_interface, 2);
                outputs[i].scale = 1;
                outputs[i].id = id;
                wl_output_add_listener(outputs[i].output, &output_listener, (void *)i);
                break;
            }
    }
}

static void global_remove(void *data, struct wl_registry *r, uint32_t id)
{
    (void)data, (void)r;
    for (int i = 0; i < OUTPUTS; ++i)
        if (outputs[i].output && outputs[i].id == id) {
            wl_output_destroy(outputs[i].output);  /* wl_output v2 has no release request */
            outputs[i].output = NULL;
            entered &= ~(1u << i);
            update_scale();
        }
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

/* A plain arrow: the compositor shows no cursor over a surface that sets none, and
 * the cursor-theme library would be a third dependency. */
static void make_cursor(void)
{
    static const char *const arrow[] = {
        "X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X", "X......X", "X.......X",
        "X........X", "X.....XXXXX", "X..X..X", "X.X X..X", "XX  X..X", "X    X..X", "      XX",
    };
    enum { CW = 12, CH = 16 };
    uint32_t *data;
    size_t size;
    cursor_buffer = shm_buffer(CW, CH, WL_SHM_FORMAT_ARGB8888, &data, &size);
    if (!cursor_buffer)
        return;
    for (int r = 0; r < CH; ++r)
        for (int c = 0; c < CW; ++c) {
            char ch = c < (int)strlen(arrow[r]) ? arrow[r][c] : ' ';
            data[r * CW + c] = ch == 'X' ? BLACK : ch == '.' ? WHITE : 0;
        }
    munmap(data, size);
    cursor_surface = wl_compositor_create_surface(compositor);
    wl_surface_attach(cursor_surface, cursor_buffer, 0, 0);
    wl_surface_damage(cursor_surface, 0, 0, CW, CH);
    wl_surface_commit(cursor_surface);
}

#ifdef GUI_SELFTEST
/* Test-only (never in normal builds): drives the same handlers that pointer and keyboard
 * events reach, then checks the result through `saakvm config`. */
static int selftest_fail;

static void st_check(int ok, const char *what)
{
    fprintf(stderr, "selftest: %s %s\n", ok ? "ok  " : "FAIL", what);
    selftest_fail |= !ok;
}

static void st_widget(int w, uint32_t button)
{
    press(widgets[w].x + 4, widgets[w].y + 4 + top, button, 0);
}

static void st_cell(int x, int y)
{
    Grid g;
    grid(&g);
    press(g.ox + (x - g.minx) * g.cw + g.cw / 2, g.oy + (y - g.miny) * g.ch + g.ch / 2 + top, BTN_LEFT, 0);
}

static void st_type(const char *s)
{
    for (; *s; ++s)
        type((unsigned char)*s, 0);
}

static void st_clear(void)
{
    while (widgets[focus].text[0])
        type('\b', 0);
}

static void selftest(void)
{
    while (!server_mode())
        st_widget(MODE, BTN_LEFT);
    st_widget(LISTEN, BTN_LEFT);
    st_clear();
    st_type("24900");
    st_widget(LNAME, BTN_LEFT);
    st_clear();
    st_type("laptop");
    st_cell(1, 0);
    st_check(find_cell(1, 0) >= 0 && strcmp(screens[find_cell(1, 0)].name, "laptop") == 0, "laptop placed at 1,0");
    st_clear();
    st_type("tv");
    st_cell(0, -1);
    st_check(find_cell(0, -1) >= 0, "tv placed at 0,-1");
    st_cell(0, 0);
    st_check(strcmp(message, "That cell is this computer.") == 0, "server cell refused");
    st_clear();
    st_type("bad name");
    st_cell(-1, 0);
    st_check(find_cell(-1, 0) < 0 && strncmp(message, "Client name:", 12) == 0, "invalid name refused");
    st_clear();
    type('\n', 0);
    st_check(strcmp(message, "Saved.") == 0, "Return saves");
    nscreens = 0;
    snprintf(widgets[MODE].text, TEXT, "client");
    load();
    st_check(server_mode() && strcmp(widgets[LISTEN].text, "24900") == 0, "mode and port reloaded");
    st_check(nscreens == 2 && find_cell(1, 0) >= 0 && find_cell(0, -1) >= 0, "layout reloaded");
    st_cell(1, 0);
    st_check(selected >= 0 && strcmp(widgets[LNAME].text, "laptop") == 0, "click selects laptop");
    st_widget(REMOVE, BTN_LEFT);
    st_widget(SAVE, BTN_LEFT);
    load();
    st_check(nscreens == 1 && find_cell(1, 0) < 0, "laptop removed after save");
    core_line("client tv connected 1920x1080 at 0,-1");
    core_line("pointer on tv");
    core_line("client desk connected 800x600, not placed");
    char line[TEXT];
    message_line(line);
    st_check(screens[find_cell(0, -1)].on == 2 && strcmp(line, "Not placed: desk") == 0, "status lines mark the grid");
    if (top) {
        press(win_w - 4, 4, BTN_LEFT, 0);
        st_check(!running, "title bar close button");
        running = 1;
    }
    fprintf(stderr, "selftest: %s\n", selftest_fail ? "FAILED" : "passed");
    dirty = 1;
}
#endif

static void on_signal(int sig)
{
    int saved = errno;
    char c = (char)sig;
    if (write(signal_pipe[1], &c, 1) < 0) {
        /* full pipe: a wake-up is already pending */
    }
    errno = saved;
}

int main(int argc, char **argv)
{
    (void)argc;
    /* Prefer the core installed next to this program, else the one on PATH. */
    const char *slash = strrchr(argv[0], '/');
    if (slash && (size_t)(slash - argv[0]) + 8 < sizeof core) {
        snprintf(core, sizeof core, "%.*s/saakvm", (int)(slash - argv[0]), argv[0]);
        if (access(core, X_OK) != 0)
            snprintf(core, sizeof core, "saakvm");
    }
    signal(SIGPIPE, SIG_IGN);
    if (pipe(signal_pipe) == 0) {
        fcntl(signal_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(signal_pipe[1], F_SETFD, FD_CLOEXEC);
        fcntl(signal_pipe[1], F_SETFL, O_NONBLOCK);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGHUP, &sa, NULL);
    }
    display = wl_display_connect(NULL);
    if (!display) {
        fputs("Cannot connect to the Wayland display.\n", stderr);
        return 1;
    }
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (!compositor || !shm || !wm_base) {
        fputs("The Wayland compositor lacks wl_compositor, wl_shm or xdg_wm_base.\n", stderr);
        return 1;
    }
    xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    make_cursor();
    surface = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(surface, &surface_listener, NULL);
    win_w = WIDTH;  /* until the compositor asks for another size */
    win_h = HEIGHT;
    load();
    make_window();
    sni_open();
    int was_on = -1;
#ifdef GUI_SELFTEST
    int tested = 0;
#endif
    while (running) {
        while (wl_display_prepare_read(display) != 0)
            if (wl_display_dispatch_pending(display) < 0)
                goto out;
#ifdef GUI_SELFTEST
        if (configured && !tested) {
            tested = 1;
            selftest();
        }
#endif
        int tray = sni_fd();
        if (tray >= 0 && was_on != (child > 0)) {
            was_on = child > 0;
            tray_icon();
        }
        if (dirty && configured && running && visible)
            redraw();
        int blocked = wl_display_flush(display) < 0 && errno == EAGAIN;
        int timeout = -1;
        if (repeat_code) {
            long long wait = repeat_at - now_ms();
            timeout = wait < 0 ? 0 : wait > 1000 ? 1000 : (int)wait;
        }
        /* poll() skips negative descriptors, so absent ones need no special case. */
        struct pollfd fds[4] = {{wl_display_get_fd(display), (short)(POLLIN | (blocked ? POLLOUT : 0)), 0},
                                {child_err, POLLIN, 0}, {signal_pipe[0], POLLIN, 0}, {tray, POLLIN, 0}};
        int n = poll(fds, 4, running ? timeout : 0);
        if (n < 0 && errno != EINTR) {
            wl_display_cancel_read(display);
            break;
        }
        if (n > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (wl_display_read_events(display) < 0)
                break;
        } else
            wl_display_cancel_read(display);
        if (wl_display_dispatch_pending(display) < 0)
            break;
        if (n > 0 && child_err >= 0 && (fds[1].revents & (POLLIN | POLLHUP))) {
            core_output();
            dirty = 1;
        }
        if (n > 0 && (fds[2].revents & POLLIN))
            running = 0;
        /* Every pass, not only when the socket is readable: libdbus may have queued
         * messages while it waited for a reply. */
        for (int action; tray >= 0 && (action = sni_dispatch()) != 0;) {
            if (action == SNI_TOGGLE)
                show_window(!visible);
            else if (action == SNI_SHOW)
                show_window(1);
            else if (action == SNI_RUN) {
                int stop = child > 0;
                click(RUN, 1);
                if (!stop && child <= 0)
                    show_window(1);  /* its message says why */
            } else
                running = 0;
            dirty = 1;
        }
        if (repeat_code && kstate && now_ms() >= repeat_at) {
            key_press(repeat_code);
            long long step = repeat_rate > 1000 ? 1 : 1000 / repeat_rate;
            long long next = repeat_at + step;
            repeat_at = next > now_ms() ? next : now_ms() + step;
        }
    }
out:
    if (wl_display_get_error(display))
        fprintf(stderr, "Wayland connection lost: %s\n", strerror(wl_display_get_error(display)));
    stop_core();
    xkb_state_unref(kstate);
    xkb_keymap_unref(keymap);
    xkb_context_unref(xkb);
    wl_display_disconnect(display);  /* the compositor frees the rest with the connection */
#ifdef GUI_SELFTEST
    return selftest_fail;
#else
    return 0;
#endif
}
