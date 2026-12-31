#ifndef EI_H
#define EI_H

#include "plat.h"

/* Wayland input emulation through libei, or NULL when libei or a compositor connection is
 * missing. Key codes given to ei_inject are evdev codes. */
void *ei_open(void);
int ei_inject(void *context, Event event);
void ei_desktop(void *context, int32_t width, int32_t height);  /* the size ABS is in from now on */
void ei_close(void *context);

/* Wayland capture through the InputCapture portal; plat_capture's contract, except that
 * hotkeys reach the server only while input is captured. ei_pointer and ei_warp back
 * plat_pointer and plat_warp meanwhile. */
int ei_capture(const Capture *capture);
int ei_pointer(int32_t *x, int32_t *y);
void ei_warp(int32_t x, int32_t y);

#endif
