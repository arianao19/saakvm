/* gui.c, what the X11 and Wayland windows share, against the real core ./saakvm and a config
 * in a scratch directory. No display is needed. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE  /* mkdtemp */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "gui.h"

Widget widgets[WIDGETS] = {
    [MODE] = {.text = "server"}, [LISTEN] = {.text = "24801", .editable = 1}, [TOGGLE] = {.text = "f8"},
    [QUIT] = {.text = "f12"}, [PEER] = {.editable = 1}, [NAME] = {.editable = 1}, [KEY] = {.editable = 1},
    [LNAME] = {.editable = 1},
};
const struct GridArea grid_area = {0, 0, 0};

static char conf[300];

static void shell(const char *command)
{
    assert(system(command) == 0);
}

static void write_conf(const char *text)
{
    FILE *f = fopen(conf, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static int in_conf(const char *line)
{
    char row[TEXT];
    int found = 0;
    FILE *f = fopen(conf, "r");
    assert(f);
    while (fgets(row, sizeof row, f)) {
        row[strcspn(row, "\n")] = '\0';
        found |= !strcmp(row, line);
    }
    fclose(f);
    return found;
}

static void place(int i, const char *name, int x, int y)
{
    snprintf(screens[i].name, sizeof screens[i].name, "%s", name);
    screens[i].x = x;
    screens[i].y = y;
    if (i >= nscreens)
        nscreens = i + 1;
}

int main(void)
{
    char dir[] = "/tmp/saakvm-gui-XXXXXX";
    assert(mkdtemp(dir) && setenv("XDG_CONFIG_HOME", dir, 1) == 0);
    snprintf(conf, sizeof conf, "%s/saakvm", dir);
    assert(mkdir(conf, 0700) == 0);
    snprintf(conf, sizeof conf, "%s/saakvm/saakvm.conf", dir);
    snprintf(core, sizeof core, "./saakvm");

    /* A change from the shell stops one Save; the next puts back what this window shows. */
    write_conf("mode = server\nkey = /k\nscreen = a 1 0\n");
    load();
    shell("./saakvm config -w -l 25000 -s 'a 3 0' -s 'z 2 0' >/dev/null");
    place(1, "b", 2, 0);  /* the cell the shell gave to z */
    assert(!save() && in_conf("listen = 25000") && in_conf("screen = a 3 0") && in_conf("screen = z 2 0"));
    assert(save() && in_conf("listen = 24801") && in_conf("screen = a 1 0") && in_conf("screen = b 2 0"));
    assert(!in_conf("screen = z 2 0"));
    assert(save());

    /* Screens that swap cells, and one that goes. */
    place(0, "a", 2, 0);
    place(1, "b", 1, 0);
    assert(save() && in_conf("screen = a 2 0") && in_conf("screen = b 1 0"));
    --nscreens;
    assert(save() && in_conf("screen = a 2 0") && !in_conf("screen = b 1 0"));

    /* The core prints a full layout, about 50 KB, while it saves: all of it must be read. */
    write_conf("mode = server\nkey = /k\n");
    load();
    assert(nscreens == 0);
    for (int i = 0; i < SCREENS; ++i) {
        char name[33];
        snprintf(name, sizeof name, "client-with-a-long-name-%d", i);
        place(i, name, 1 + i % 900, i / 900);
    }
    assert(save());
    for (int y = 5; y < 25; ++y) {
        screens[0].y = y;
        assert(save());
    }
    assert(in_conf("screen = client-with-a-long-name-0 1 24"));

    unlink(conf);
    *strrchr(conf, '/') = '\0';
    rmdir(conf);
    rmdir(dir);
    puts("GUI save tests passed");
    return 0;
}
