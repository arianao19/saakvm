#ifndef SAAKVM_PLAT_H
#define SAAKVM_PLAT_H

#include <stdint.h>

#include "wire.h"

/* One backend per OS implements this; core.c owns protocol, session and policy.
 * Key codes crossing this boundary are USB HID usages (keymap.h). */

/* Monotonic milliseconds. */
uint64_t plat_now_ms(void);

/* Injection. open returns a context or NULL after printing why. */
void *plat_inject_open(void);
int plat_inject(void *context, Event event);  /* matches Emit */
void plat_inject_close(void *context);

/* Capture. The backend calls event() for each local input, then tick(), and
 * also calls tick() when the delay tick() last returned (ms) has passed.
 * A key or button without a code of ours is an event of kind 0.
 * event() returns CAPTURE_* bits; ACTIVE says input now belongs to the peer,
 * so backends that cannot drop single events (X11) grab keyboard and pointer.
 * hotkeys must reach event() even when not active. tick() returns -1 to stop.
 * The backend restores local input before returning 0 (clean) or 1 (failed). */
enum { CAPTURE_SWALLOW = 1, CAPTURE_STOP = 2, CAPTURE_ACTIVE = 4 };
typedef struct {
    int (*event)(Event event);
    long (*tick)(void);
    uint16_t hotkeys[2];  /* HID usages, 0 = unused */
    int track_pointer;    /* server: report MOVE also while local (backends may poll) */
    unsigned edges;       /* server: EDGE_* sides with a neighbour, for pointer barriers */
} Capture;
enum { EDGE_LEFT = 1, EDGE_RIGHT = 2, EDGE_TOP = 4, EDGE_BOTTOM = 8 };
/* Pixels to push on at an edge that the pointer just came over, before it goes back: a hand
 * that is not quite still there would else throw it back and forth. */
enum { EDGE_PUSH = 10 };
int plat_capture(const Capture *capture);

/* Server/client layout. Capture also reports MOVE (deltas) while not ACTIVE.
 * plat_screen: desktop size in pixels, 0 when unknown.
 * plat_pointer: pointer position on that desktop, 0 when it cannot be read.
 * plat_warp: moves the local pointer; a no-op where the OS forbids it.
 * Injection takes ABS: x, y on the desktop. */
int plat_screen(int32_t *width, int32_t *height);
int plat_pointer(int32_t *x, int32_t *y);
void plat_warp(int32_t x, int32_t y);

/* Clipboard as UTF-8 text with LF line ends. context is the inject context on a
 * client and NULL on the server (the capture's own connection). get returns the
 * byte count (0 = empty, not text, or marked as secret by a password manager) or -1 when
 * unavailable or larger than size. */
long plat_clip_get(void *context, char *buf, size_t size);
void plat_clip_set(void *context, const char *text, size_t size);

#endif
