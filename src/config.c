#include "config.h"
#ifdef _WIN32
#include <windows.h>
#endif

#include <stdlib.h>
#include <string.h>

static const char *const NAMES[] = {"mode", "connect", "listen", "key", "toggle_key", "quit_key", "name"};
static const char *const MODES[] = {"", "server", "client"};

void config_default(Config *config)
{
    memset(config, 0, sizeof *config);
    memcpy(config->port, "24801", sizeof "24801");
    config->toggle = 8;
    config->quit = 12;
}

static int is_space(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int printable(const char *text)
{
    for (; *text; ++text)
        if ((unsigned char)*text < 0x20 || *text == 0x7f)
            return 0;
    return 1;
}

static const char *set_port(char out[6], const char *text)
{
    unsigned long value = 0;
    size_t length = strlen(text);
    if (!length || length > 5 || strspn(text, "0123456789") != length)
        return "port must be 1-65535";
    value = strtoul(text, NULL, 10);
    if (!value || value > 65535)
        return "port must be 1-65535";
    memcpy(out, text, length + 1);
    return NULL;
}

static const char *set_fkey(int *out, const char *text, int allow_none)
{
    if (allow_none && strcmp(text, "none") == 0) {
        *out = 0;
        return NULL;
    }
    size_t length = strlen(text);
    if ((text[0] != 'f' && text[0] != 'F') || length < 2 || length > 3
        || strspn(text + 1, "0123456789") != length - 1 || text[1] == '0')
        return allow_none ? "key must be f1-f20 or none" : "key must be f1-f20";
    int value = atoi(text + 1);
    if (value > 20)
        return allow_none ? "key must be f1-f20 or none" : "key must be f1-f20";
    *out = value;
    return NULL;
}

static const char *set_address(Config *config, const char *text)
{
    const char *colon = strrchr(text, ':');
    if (!colon || colon == text)
        return "connect must be HOST:PORT";
    const char *start = text, *end = colon;
    if (*start == '[' && end[-1] == ']') {
        ++start;
        --end;
    }
    size_t length = (size_t)(end - start);
    if (!length || length >= sizeof config->host || memchr(start, ' ', length))
        return "bad host";
    char port[6] = "";
    const char *error = set_port(port, colon + 1);
    if (error)
        return error;
    memcpy(config->host, start, length);
    config->host[length] = '\0';
    memcpy(config->port, port, sizeof port);
    return NULL;
}

int config_name_ok(const char *name)
{
    size_t length = strlen(name);
    return length && length <= 32
        && strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == length;
}

static const char *set_int(int *out, const char *text)
{
    char *end;
    long value = strtol(text, &end, 10);
    if (end == text || *end || value < -GRID || value > GRID)
        return "position must be -1000..1000";
    *out = (int)value;
    return NULL;
}

/* "NAME X Y" places or moves NAME; "NAME" alone removes it. */
static const char *set_screen(Config *config, const char *value)
{
    char name[64], x[16], y[16], extra[2];
    int fields = sscanf(value, "%63s %15s %15s %1s", name, x, y, extra);
    /* A full-width field means sscanf split a longer token: "a 0000000000000001" is not "a 0 1". */
    if ((fields != 1 && fields != 3) || !config_name_ok(name)
        || (fields == 3 && (strlen(x) == sizeof x - 1 || strlen(y) == sizeof y - 1)))
        return "screen must be NAME X Y (name: 1-32 of A-Z a-z 0-9 . _ -)";
    int index = 0;
    while (index < config->screens && strcmp(config->screen[index].name, name) != 0)
        ++index;
    if (fields == 1) {
        if (index < config->screens) {
            config->screen[index] = config->screen[--config->screens];
            memset(&config->screen[config->screens], 0, sizeof *config->screen);
        }
        return NULL;
    }
    Screen screen = {{0}, 0, 0};  /* zeroed tail keeps Config byte-comparable */
    memcpy(screen.name, name, strlen(name) + 1);
    const char *error = set_int(&screen.x, x);
    if (error || (error = set_int(&screen.y, y)))
        return error;
    if (!screen.x && !screen.y)
        return "0 0 is the server";
    for (int i = 0; i < config->screens; ++i)
        if (i != index && config->screen[i].x == screen.x && config->screen[i].y == screen.y)
            return "another screen is already there";
    if (index == config->screens) {
        if (config->screens == SCREENS)
            return "too many screens";
        ++config->screens;
    }
    config->screen[index] = screen;
    return NULL;
}

const char *config_set(Config *config, const char *name, const char *value)
{
    if (!printable(value))
        return "control character in value";
    if (strcmp(name, "mode") == 0) {
        for (int i = MODE_SERVER; i <= MODE_CLIENT; ++i)
            if (strcmp(value, MODES[i]) == 0) {
                config->mode = i;
                return NULL;
            }
        return "mode must be server or client";
    }
    if (strcmp(name, "connect") == 0)
        return set_address(config, value);
    if (strcmp(name, "listen") == 0)
        return set_port(config->port, value);
    if (strcmp(name, "key") == 0) {
        size_t length = strlen(value);
        /* The reader trims spaces at the ends, so such a path would not survive a save. */
        if (!length || length >= sizeof config->key || is_space((unsigned char)value[0])
            || is_space((unsigned char)value[length - 1]))
            return "bad key path";
        memcpy(config->key, value, length + 1);
        return NULL;
    }
    if (strcmp(name, "toggle_key") == 0)
        return set_fkey(&config->toggle, value, 0);
    if (strcmp(name, "quit_key") == 0)
        return set_fkey(&config->quit, value, 1);
    if (strcmp(name, "name") == 0) {
        if (*value && !config_name_ok(value))
            return "name must be 1-32 of A-Z a-z 0-9 . _ -";
        memcpy(config->name, value, strlen(value) + 1);
        return NULL;
    }
    if (strcmp(name, "screen") == 0)
        return set_screen(config, value);
    return "unknown setting";
}

int config_read(Config *config, FILE *file, const char *label, FILE *err)
{
    char line[1280];
    unsigned seen = 0;
    for (unsigned long number = 1; fgets(line, sizeof line, file); ++number) {
        size_t length = strlen(line);
        if (length == sizeof line - 1 && line[length - 1] != '\n') {
            int next = getc(file);  /* a full last line without a newline is fine */
            if (next != EOF) {
                fprintf(err, "%s:%lu: line too long\n", label, number);
                return 0;
            }
        }
        if (number == 1 && memcmp(line, "\xEF\xBB\xBF", 3) == 0) {  /* Notepad's UTF-8 mark */
            memmove(line, line + 3, length - 2);
            length -= 3;
        }
        while (length && is_space((unsigned char)line[length - 1]))
            line[--length] = '\0';
        char *name = line;
        while (is_space((unsigned char)*name))
            ++name;
        if (!*name || *name == '#')
            continue;
        char *equal = strchr(name, '=');
        if (!equal) {
            fprintf(err, "%s:%lu: expected name = value\n", label, number);
            return 0;
        }
        char *value = equal + 1, *tail = equal;
        while (tail > name && is_space((unsigned char)tail[-1]))
            --tail;
        *tail = '\0';
        while (is_space((unsigned char)*value))
            ++value;
        unsigned bit = 0;
        for (size_t i = 0; i < sizeof NAMES / sizeof *NAMES; ++i)
            if (strcmp(name, NAMES[i]) == 0)
                bit = 1u << i;
        if (bit & seen) {
            fprintf(err, "%s:%lu: duplicate %s\n", label, number, name);
            return 0;
        }
        seen |= bit;
        const char *error = config_set(config, name, value);
        if (error) {
            fprintf(err, "%s:%lu: %s: %s\n", label, number, name, error);
            return 0;
        }
    }
    if (ferror(file)) {
        fprintf(err, "%s: read error\n", label);
        return 0;
    }
    return 1;
}

const char *config_check(const Config *config)
{
    if (!config->mode)
        return "mode is not set";
    if (config->mode == MODE_CLIENT && !config->host[0])
        return "client needs connect = HOST:PORT";
    if (!config->key[0])
        return "key is not set";
    if (config->toggle == config->quit)
        return "toggle_key and quit_key must differ";
    return NULL;
}

int config_write(const Config *config, FILE *file)
{
    int ok = fprintf(file, "mode = %s\n", MODES[config->mode < 0 || config->mode > MODE_CLIENT ? 0 : config->mode]) > 0;
    if (config->mode == MODE_CLIENT)
        ok &= fprintf(file, strchr(config->host, ':') ? "connect = [%s]:%s\n" : "connect = %s:%s\n",
                      config->host, config->port) > 0;
    else
        ok &= fprintf(file, "listen = %s\n", config->port) > 0;
    if (config->key[0])
        ok &= fprintf(file, "key = %s\n", config->key) > 0;
    ok &= fprintf(file, "toggle_key = f%d\n", config->toggle) > 0;
    ok &= (config->quit ? fprintf(file, "quit_key = f%d\n", config->quit)
                        : fprintf(file, "quit_key = none\n")) > 0;
    if (config->name[0])
        ok &= fprintf(file, "name = %s\n", config->name) > 0;
    /* Kept for every mode so switching modes in the GUI does not lose the layout. */
    for (int i = 0; i < config->screens; ++i)
        ok &= fprintf(file, "screen = %s %d %d\n", config->screen[i].name,
                      config->screen[i].x, config->screen[i].y) > 0;
    return ok;
}

#ifdef _WIN32
/* The ANSI copy of %APPDATA% turns letters outside the code page into '?'; its 8.3 form is
 * plain ASCII and opens with the ANSI file functions. */
static const char *appdata(char *buf, size_t size)
{
    const char *base = getenv("APPDATA");
    if (base && strchr(base, '?')) {
        const wchar_t *wide = _wgetenv(L"APPDATA");
        wchar_t brief[MAX_PATH];
        BOOL lossy = FALSE;
        DWORD n = wide ? GetShortPathNameW(wide, brief, MAX_PATH) : 0;
        if (n && n < MAX_PATH
            && WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, brief, -1, buf, (int)size, NULL, &lossy) > 0
            && !lossy)
            return buf;
    }
    return base;
}
#endif

int config_path(char *out, size_t size)
{
#ifdef _WIN32
    char short_base[MAX_PATH * 2];
    const char *base = appdata(short_base, sizeof short_base);
    const char *suffix = "\\saakvm\\saakvm.conf";
    if (!base || !base[0])
        return 0;
#else
    const char *base = getenv("XDG_CONFIG_HOME");
    const char *suffix = "/saakvm/saakvm.conf";
    if (!base || base[0] != '/') {
        base = getenv("HOME");
        suffix = "/.config/saakvm/saakvm.conf";
    }
    if (!base || base[0] != '/')
        return 0;
#endif
    int length = snprintf(out, size, "%s%s", base, suffix);
    return length > 0 && (size_t)length < size;
}
