#ifndef PORTAL_H
#define PORTAL_H

#include <stdint.h>

/* InputCapture portal session (Wayland). barrier ids carry the EDGE_* bit in the low 4 bits. */
enum { PORTAL_NONE, PORTAL_ACTIVATED, PORTAL_DEACTIVATED, PORTAL_DISABLED, PORTAL_ZONES };
typedef struct {
    int kind;
    uint32_t activation, barrier;
    double x, y;  /* cursor position, compositor coordinates */
} PortalSignal;

void *portal_open(unsigned edges);     /* session with barriers set and capture enabled */
int portal_arm(void *portal);          /* re-reads zones, sets barriers, enables */
int portal_eis_fd(void *portal);       /* caller owns the fd */
int portal_fd(void *portal);           /* poll for portal_next */
int portal_next(void *portal, PortalSignal *out);
void portal_bounds(void *portal, int32_t box[4]);  /* x, y, width, height of all zones */
void portal_release(void *portal, uint32_t activation, double x, double y);
void portal_close(void *portal);

#endif
