#ifndef SAAKVM_CONFIG_H
#define SAAKVM_CONFIG_H

#include <stdio.h>

enum { MODE_SERVER = 1, MODE_CLIENT };
enum { SCREENS = 1024, GRID = 1000 };  /* layout limits: clients, cells from the server */

/* A client screen placed on the server's grid; the server itself is at 0,0. */
typedef struct {
    char name[33];
    int x, y;
} Screen;

typedef struct {
    int mode;           /* 0 until set */
    char host[256];     /* client: server host */
    char port[6];       /* client: server port; server: listen port */
    char key[1024];     /* pairing key file */
    int toggle;         /* F-key number 1..20 */
    int quit;           /* F-key number 1..20, 0 = none */
    char name[33];      /* client: name the server knows it by; "" = host name */
    int screens;        /* server: layout */
    Screen screen[SCREENS];
} Config;

/* 1..32 of A-Z a-z 0-9 . _ - */
int config_name_ok(const char *name);

/* Defaults: toggle F8, quit F12, port 24801. */
void config_default(Config *config);
/* Applies one "name = value"; returns NULL or a static error string. */
const char *config_set(Config *config, const char *name, const char *value);
/* Reads FILE line by line; on error writes "file:line: reason" to err. */
int config_read(Config *config, FILE *file, const char *label, FILE *err);
/* Returns NULL when the config can run, else what is missing. */
const char *config_check(const Config *config);
/* Writes the canonical form that config_read accepts. */
int config_write(const Config *config, FILE *file);
/* $XDG_CONFIG_HOME/saakvm/saakvm.conf or $HOME/.config/saakvm/saakvm.conf;
 * %APPDATA%\saakvm\saakvm.conf on Windows. */
int config_path(char *out, size_t size);

#endif
