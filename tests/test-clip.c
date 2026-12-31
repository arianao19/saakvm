/* The X11 and Wayland backends against a clipboard that a password manager has marked, or not.
 * Built with src/x11.c it needs a display (Xvfb); with src/evdev.c it runs a wl-paste of its own. */
#define _POSIX_C_SOURCE 200809L
#undef NDEBUG
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "plat.h"

/* How the owner answers x-kde-passwordManagerHint. FIRST: only until the text was asked for.
 * SLOW: every question takes it so long that each has time, but not all. */
enum { NO_HINT, OTHER, LONG, SECRET, FIRST, SILENT, SLOW, KINDS };
static const char *const hint[KINDS] = {NULL, "public", "secretive", "secret", "secret", NULL, "public"};

#ifdef X11
#include <X11/Xatom.h>
#include <X11/Xlib.h>

/* X11 only: owners that have no list of targets, answer nothing at all, give their text as any
 * target, as xclip does, the list too or not, list a mark they refuse, list as many targets as we
 * read, the mark last, or one more, lose the clipboard while the text is asked for, or let go
 * then, as xclip -l 1 does. */
enum { NO_LIST = KINDS, MUTE, XCLIP, ANY, REFUSED, MANY, TOO_MANY, LOST, GONE };

/* Owns the clipboard until it is killed. */
static void own(int kind, const char *words, int ready)
{
    Display *d = XOpenDisplay(NULL);
    assert(d);
    Atom clipboard = XInternAtom(d, "CLIPBOARD", False), targets = XInternAtom(d, "TARGETS", False);
    Atom marked = XInternAtom(d, "x-kde-passwordManagerHint", False);
    enum { TARGETS_MAX = 1024 };
    Atom list[TARGETS_MAX + 1] = {targets, XInternAtom(d, "UTF8_STRING", False), marked};
    int listed = kind == NO_HINT || kind == XCLIP || kind >= LOST ? 2 : 3, given = 0;
    if (kind == MANY || kind == TOO_MANY) {
        listed = TARGETS_MAX + (kind == TOO_MANY);
        for (int i = 2; i < listed; ++i)
            list[i] = XA_STRING;
        list[listed - 1] = marked;
    }
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
    XSetSelectionOwner(d, clipboard, w, CurrentTime);
    XSync(d, False);
    assert(write(ready, "", 1) == 1);
    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type != SelectionRequest)
            continue;
        XSelectionRequestEvent *q = &e.xselectionrequest;
        int is_list = q->target == targets && kind != ANY && kind != NO_LIST;
        const char *text = words;
        if (q->target == targets && kind == NO_LIST)
            text = NULL;
        if (q->target == marked && kind < KINDS)
            text = kind == FIRST && given ? NULL : hint[kind];
        if (q->target == marked && kind >= REFUSED)
            text = kind == REFUSED ? NULL : "secret";
        given |= q->target == list[1];
        if (kind == MUTE || (q->target == marked && kind == SILENT))
            continue;
        if (kind == SLOW)
            nanosleep(&(struct timespec){0, 200000000}, NULL);
        if (kind == LOST && q->target == list[1]) {
            XSetSelectionOwner(d, clipboard, XCreateSimpleWindow(d, w, 0, 0, 1, 1, 0, 0, 0), CurrentTime);
            XSync(d, False);
        }
        if (kind == GONE && q->target == list[1])
            XSetSelectionOwner(d, clipboard, None, CurrentTime);
        if (is_list)
            XChangeProperty(d, q->requestor, q->property, XA_ATOM, 32, PropModeReplace,
                            (const unsigned char *)list, listed);
        else if (text)
            XChangeProperty(d, q->requestor, q->property, XA_STRING, 8, PropModeReplace,
                            (const unsigned char *)text, (int)strlen(text));
        XEvent answer;
        memset(&answer, 0, sizeof answer);
        answer.xselection.type = SelectionNotify;
        answer.xselection.requestor = q->requestor;
        answer.xselection.selection = q->selection;
        answer.xselection.target = q->target;
        answer.xselection.property = is_list || text ? q->property : None;
        XSendEvent(d, q->requestor, False, 0, &answer);
        XFlush(d);
    }
}

static long get(int kind, const char *words, char *text, size_t size)
{
    int ready[2];
    char byte;
    assert(pipe(ready) == 0);
    pid_t owner = fork();
    assert(owner >= 0);
    if (owner == 0)
        own(kind, words, ready[1]);
    close(ready[1]);
    assert(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    void *display = XOpenDisplay(NULL);
    assert(display);
    long n = plat_clip_get(display, text, size);
    XCloseDisplay(display);
    kill(owner, SIGKILL);
    waitpid(owner, NULL, 0);
    return n;
}
#else
static char paste[64];

static long get(int kind, const char *words, char *text, size_t size)
{
    FILE *f = fopen(paste, "w");
    assert(f);
    fprintf(f, "#!/bin/sh\n%scase \"$*\" in *--type\\ text) printf '%s'; : >\"$0.given\"; exit;; esac\n",
            kind == SLOW ? "sleep 0.3\n" : "", words);
    if (kind == FIRST)
        fputs("[ -e \"$0.given\" ] && exit 1\n", f);
    if (hint[kind])
        fprintf(f, "printf %s; exit\n", hint[kind]);
    fputs(kind == SILENT ? "exec sleep 5\n" : "exit 1\n", f);
    assert(fclose(f) == 0 && chmod(paste, 0700) == 0);
    long n = plat_clip_get(NULL, text, size);
    char given[80];
    snprintf(given, sizeof given, "%s.given", paste);
    unlink(given);
    return n;
}
#endif

/* The words come through whole. */
static int shared(int kind, const char *words)
{
    char text[64];
    long n = get(kind, words, text, sizeof text);
    return n == (long)strlen(words) && !memcmp(text, words, (size_t)n);
}

int main(void)
{
#ifdef X11
    Display *kept = XOpenDisplay(NULL);  /* Xvfb starts over when the last client leaves */
    assert(kept);
#else
    char dir[] = "/tmp/saakvm-clip-XXXXXX", path[4096];
    assert(mkdtemp(dir));
    snprintf(paste, sizeof paste, "%s/wl-paste", dir);
    assert(snprintf(path, sizeof path, "%s:%s", dir, getenv("PATH")) < (int)sizeof path);
    assert(setenv("PATH", path, 1) == 0 && setenv("WAYLAND_DISPLAY", "none", 1) == 0);
#endif
    /* A text is no mark, whatever it says and however long. */
    static const char *const words[] = {"hunter2", "secret", "8 bytes.", "9 bytes.."};
    char text[64];
    for (int i = 0; i < 4; ++i) {
        assert(shared(NO_HINT, words[i]) && shared(OTHER, words[i]) && shared(LONG, words[i]));
#ifdef X11
        assert(shared(NO_LIST, words[i]) && shared(XCLIP, words[i]) && shared(ANY, words[i]));
        assert(shared(GONE, words[i]));
#endif
    }
    assert(get(SECRET, "hunter2", text, sizeof text) == 0);
    assert(get(FIRST, "hunter2", text, sizeof text) == 0);
    assert(get(SILENT, "hunter2", text, sizeof text) == -1);  /* unknown is no permission */
#ifdef X11
    assert(get(MUTE, "hunter2", text, sizeof text) == -1);
    assert(get(REFUSED, "hunter2", text, sizeof text) == -1);
    assert(get(MANY, "hunter2", text, sizeof text) == 0 && get(TOO_MANY, "hunter2", text, sizeof text) == -1);
    assert(get(LOST, "hunter2", text, sizeof text) == -1);  /* whose text is it? */
#endif
    assert(get(SLOW, "hunter2", text, sizeof text) == -1);  /* one half second for all */
    assert(get(NO_HINT, "hunter2", text, 8) == 7 && get(NO_HINT, "hunter2", text, 7) == 7);
    assert(get(NO_HINT, "hunter2", text, 6) == -1);
#ifdef X11
    XCloseDisplay(kept);
#else
    unlink(paste);
    rmdir(dir);
#endif
    puts("clipboard tests passed");
    return 0;
}
