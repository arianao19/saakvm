#define _POSIX_C_SOURCE 200112L
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"

#ifdef _WIN32
/* msvcrt tmpfile() creates in the drive root, which non-admins cannot write on Vista+. */
#define scratch(name) fopen(name, "w+bD")
#else
#define scratch(name) tmpfile()
#endif

static char last_err[256];  /* what the last parse() reported */

static int parse(Config *config, const char *text)
{
    FILE *in = scratch("tc-in.tmp"), *err = scratch("tc-err.tmp");
    assert(in && err);
    fputs(text, in);
    rewind(in);
    config_default(config);
    int ok = config_read(config, in, "t", err);
    rewind(err);
    last_err[fread(last_err, 1, sizeof last_err - 1, err)] = '\0';
    fclose(in);
    fclose(err);
    return ok;
}

int main(void)
{
    Config c;
    assert(parse(&c, "# c\n\n  mode = client  \nconnect=host.lan:9000\nkey = /k f\ntoggle_key=F9\nquit_key = none\n"));
    assert(c.mode == MODE_CLIENT && !strcmp(c.host, "host.lan") && !strcmp(c.port, "9000"));
    assert(!strcmp(c.key, "/k f") && c.toggle == 9 && c.quit == 0 && !config_check(&c));

    assert(parse(&c, "mode = client\nconnect = [fe80::1]:24801\nkey = k\n") && !strcmp(c.host, "fe80::1"));
    assert(parse(&c, "mode = server\nkey = k\n") && !strcmp(c.port, "24801") && !config_check(&c));
    assert(parse(&c, "mode = client\nkey = k\n") && config_check(&c));
    assert(parse(&c, "mode = server\nkey = k\ntoggle_key = f12\n") && config_check(&c));
    assert(parse(&c, "") && config_check(&c));

    const char *bad[] = {
        "mode = sen\n", "mode = send\n", "mode = receive\n", "mode = trace\n", "mode\n",
        "colour = red\n", "listen = 0\n", "listen = 65536\n",
        "listen = 80a\n", "connect = host\n", "connect = :80\n", "connect = a b:80\n",
        "toggle_key = f0\n", "toggle_key = f21\n", "toggle_key = none\n", "quit_key = g1\n",
        "key = \n", "mode = client\nmode = server\n", "key = a\033b\n",
        "name = a b\n", "name = a/b\n", "name = 123456789012345678901234567890123\n",
        "name = a\nname = b\n", "screen = a\x01 1 0\n", "screen = a 1\n", "screen = a 1 0 2\n",
        "screen = a 0 0\n", "screen = a 1001 0\n", "screen = a 1 x\n",
        "screen = a 1 0\nscreen = b 1 0\n", "connect = [h\n", "screen = a 0000000000000001\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i)
        assert(!parse(&c, bad[i]));

    char longline[2000];
    memset(longline, 'a', sizeof longline - 2);
    memcpy(longline, "key=", 4);
    longline[sizeof longline - 2] = '\n';
    longline[sizeof longline - 1] = '\0';
    assert(!parse(&c, longline));

    /* The limit the manual states: 1279 bytes per line, line ending included. */
    memset(longline, 'a', sizeof longline);
    longline[0] = '#';
    memcpy(longline + 1278, "\nmode = client\n", 16);
    assert(parse(&c, longline) && c.mode == MODE_CLIENT);
    memcpy(longline + 1278, "a\nmode = client\n", 17);
    assert(!parse(&c, longline));
    longline[1279] = '\0';  /* a last line without a newline */
    assert(parse(&c, longline));

    /* Edges: the top port, a 32-byte name, the UTF-8 mark Notepad writes. */
    assert(parse(&c, "listen = 65535\n") && !strcmp(c.port, "65535"));
    assert(parse(&c, "name = 12345678901234567890123456789012\n"));
    assert(parse(&c, "\xEF\xBB\xBFmode = client\nkey = k\n") && c.mode == MODE_CLIENT && !strcmp(c.key, "k"));
    /* Errors name the file and line. */
    assert(!parse(&c, "mode = client\nmode = client\n") && !strcmp(last_err, "t:2: duplicate mode\n"));
    assert(!parse(&c, "connect = h:0\n") && !strcmp(last_err, "t:1: connect: port must be 1-65535\n"));
    assert(parse(&c, "mode = server\n") && !strcmp(config_check(&c), "key is not set"));
    /* Set directly (as the GUI does): the same rules as in a file, no leftovers. */
    char trailing[4] = "k ";  /* the byte after its NUL is not a space either */
    assert(config_set(&c, "key", trailing) && config_set(&c, "key", " k"));
    assert(!config_set(&c, "name", "longer") && !config_set(&c, "name", "ab") && !strcmp(c.name, "ab"));
#ifndef _WIN32
    /* A directory opens but does not read: an error, not an empty config. */
    FILE *dir = fopen(".", "r"), *err = scratch("tc-err.tmp");
    assert(dir && err);
    config_default(&c);
    assert(!config_read(&c, dir, ".", err));
    fclose(dir);
    fclose(err);
#else
    assert(!fopen(".", "r"));
    puts("skipped: config read from a directory; Windows fopen() cannot open one");
#endif

    /* Layout: place, move, swap cells through moves, remove. */
    assert(parse(&c, "mode = server\nkey = k\nscreen = a 1 0\nscreen = b -1 0\nscreen = a 0 1\n"
                     "screen = c 1 0\nscreen = b\n") && !config_check(&c));
    assert(c.mode == MODE_SERVER && c.screens == 2);
    assert(!strcmp(c.screen[0].name, "a") && c.screen[0].x == 0 && c.screen[0].y == 1);
    assert(!strcmp(c.screen[1].name, "c") && c.screen[1].x == 1 && c.screen[1].y == 0);
    Config fresh;  /* removing a screen leaves no trace */
    assert(parse(&fresh, "screen = a 1 0\n"));
    assert(parse(&c, "screen = a 1 0\nscreen = b 2 0\nscreen = b\n") && !memcmp(&c, &fresh, sizeof c));
    assert(parse(&c, "mode = client\nkey = k\n") && config_check(&c));
    assert(parse(&c, "mode = client\nconnect = s:1\nkey = k\nname = Lap-top_1.x\n") && !config_check(&c));
    for (int i = 0; i < SCREENS; ++i) {
        char line[64];
        snprintf(line, sizeof line, "n%d %d %d", i, i % 40 - 20, i / 40 + 1);
        assert(!config_set(&c, "screen", line));
    }
    assert(c.screens == SCREENS && config_set(&c, "screen", "extra 999 999"));

    /* Canonical output reads back to the same settings. */
    const char *round[] = {
        "mode = client\nconnect = [::1]:7\nkey = /x\ntoggle_key = f3\nquit_key = f20\n",
        "mode = server\nlisten = 9\nkey = /y\ntoggle_key = f8\nquit_key = none\n",
        ("mode = server\nlisten = 9\nkey = /y\ntoggle_key = f8\nquit_key = none\n"
         "screen = left -1 0\nscreen = up 0 -1\n"),
        "mode = client\nconnect = srv:9\nkey = /y\ntoggle_key = f8\nquit_key = none\nname = pc2\n",
    };
    for (size_t i = 0; i < sizeof round / sizeof *round; ++i) {
        Config again;
        char text[512];
        FILE *out = scratch("tc-out.tmp");
        assert(parse(&c, round[i]) && config_write(&c, out));
        rewind(out);
        size_t n = fread(text, 1, sizeof text - 1, out);
        text[n] = '\0';
        fclose(out);
        assert(!strcmp(text, round[i]) && parse(&again, text) && !memcmp(&again, &c, sizeof c));
    }

    char path[1024];
#ifdef _WIN32
    assert(_putenv("APPDATA=C:\\a") == 0);
    assert(config_path(path, sizeof path) && !strcmp(path, "C:\\a\\saakvm\\saakvm.conf"));
    assert(_putenv("APPDATA=") == 0);
    assert(!config_path(path, sizeof path));
#else
    setenv("XDG_CONFIG_HOME", "/x", 1);
    assert(config_path(path, sizeof path) && !strcmp(path, "/x/saakvm/saakvm.conf"));
    setenv("XDG_CONFIG_HOME", "rel", 1);
    setenv("HOME", "/h", 1);
    assert(config_path(path, sizeof path) && !strcmp(path, "/h/.config/saakvm/saakvm.conf"));
    unsetenv("HOME");
    assert(!config_path(path, sizeof path));
#endif
    puts("config tests passed");
    return 0;
}
