/* Tray icon for Wayland desktops: a StatusNotifierItem with a com.canonical.dbusmenu
 * menu, over the D-Bus session bus. Wayland itself has no tray protocol. */
#ifndef SNI_H
#define SNI_H

#include <stdint.h>

/* Menu ids, also what sni_dispatch returns; a click on the icon itself is SNI_TOGGLE. */
enum { SNI_SHOW = 1, SNI_RUN, SNI_QUIT, SNI_TOGGLE };
enum { SNI_ICON = 24 };  /* the icon's side in pixels */

/* Connects and registers. */
void sni_open(void);
/* The bus socket to poll, or -1 without a session bus or after losing it. */
int sni_fd(void);
/* Handles what arrived on the socket. Returns a SNI_ action to run, or 0. */
int sni_dispatch(void);
/* 1 while a tray shows the icon, so closing the window may only hide it. */
int sni_shown(void);
/* New state: running selects Start or Stop, argb is the icon, status the tooltip. */
void sni_update(int running, const uint32_t argb[SNI_ICON * SNI_ICON], const char *status);

#endif
