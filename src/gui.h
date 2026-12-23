/* The part of the X11 and Wayland settings windows that does not draw. */
#ifndef SAAKVM_GUI_H
#define SAAKVM_GUI_H

#include <sys/types.h>

enum { MODE, PEER, LISTEN, NAME, KEY, NEWKEY, TOGGLE, QUIT, LNAME, REMOVE, SAVE, RUN, WIDGETS };
enum { TEXT = 1024, NAME_LEN = 32 };  /* a key path and a client name, as in the core */

typedef struct {
    const char *label;
    int x, y, w, h, editable;
    char text[TEXT];
} Widget;

/* on: 0 offline, 1 connected, 2 connected with the pointer (from the core's status lines). */
typedef struct {
    char name[NAME_LEN + 1];
    int x, y, on;
} Place;

/* The grid covers the placed screens plus one empty ring, so a neighbour can always be
 * added; cells shrink to fit the area down to a floor, past which the grid is clipped. */
typedef struct {
    int minx, miny, cols, rows, cw, ch, ox, oy, aw, ah;
} Grid;

/* Each window defines these: its form, and the pixels it keeps free around the grid. */
extern Widget widgets[WIDGETS];
extern const struct GridArea { int margin, top, bottom; } grid_area;

extern char core[1024], message[TEXT], status[TEXT];
extern int focus, win_w, win_h;
extern pid_t child;       /* the running core, <= 0 when none */
extern int child_err;     /* its stderr: call core_output when readable */
extern Place screens[];   /* nscreens of them, at most SCREENS (config.h) */
extern int nscreens, selected, server_pointer;

int server_mode(void);
int shown(int w);                    /* the mode uses widget w */
int find_cell(int x, int y);         /* screen there, -1 if none */
void load(void);
int save(void);
void stop_core(void);
void core_line(const char *line);
void core_output(void);
void grid(Grid *g);
int hit(int x, int y);               /* widget there, -1 if none */
void click(int w, int button);
void click_grid(int px, int py);
void type(int c, int back);          /* a character, \t (back: Shift-Tab), \b, \n or 0 */
void message_line(char line[TEXT]);  /* the message, else the clients without a place */

#endif
