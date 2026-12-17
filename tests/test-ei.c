/* ei.c against a scripted EIS server (libeis) in a child process.
 * Build: make test-ei (needs libei-dev and libeis-dev; not part of make test). */
#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <libeis.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ei.h"
#include "plat.h"

/* The two platform calls ei.c makes. */
uint64_t plat_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

int plat_screen(int32_t *width, int32_t *height)
{
    *width = 1024;
    *height = 768;
    return 1;
}

static void say(int out, const char *line)
{
    if (write(out, line, strlen(line)) < 0)
        _exit(3);
}

/* One seat, three devices; the keyboard pauses when the client stops emulating (RESET) and
 * resumes 300 ms later; the server quits after key 32 is released. */
static void server(const char *path, int out)
{
    struct eis *eis = eis_new(NULL);
    assert(eis && eis_setup_backend_socket(eis, path) == 0);
    struct eis_device *keyboard = NULL;
    uint64_t resume_at = 0;
    int bound = 0, paused = 0;
    for (;;) {
        struct pollfd p = {eis_get_fd(eis), POLLIN, 0};
        poll(&p, 1, 20);
        if (resume_at && plat_now_ms() >= resume_at) {
            eis_device_resume(keyboard);
            resume_at = 0;
        }
        eis_dispatch(eis);
        struct eis_event *e;
        while ((e = eis_get_event(eis))) {
            char line[96] = "";
            switch (eis_event_get_type(e)) {
                case EIS_EVENT_CLIENT_CONNECT: {
                    struct eis_client *client = eis_event_get_client(e);
                    eis_client_connect(client);
                    struct eis_seat *seat = eis_client_new_seat(client, "seat");
                    eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER);
                    eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
                    eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
                    eis_seat_configure_capability(seat, EIS_DEVICE_CAP_BUTTON);
                    eis_seat_configure_capability(seat, EIS_DEVICE_CAP_SCROLL);
                    eis_seat_add(seat);
                    break;
                }
                case EIS_EVENT_SEAT_BIND: {
                    if (bound++)
                        break;
                    struct eis_seat *seat = eis_event_get_seat(e);
                    struct eis_device *pointer = eis_seat_new_device(seat);
                    eis_device_configure_name(pointer, "pointer");
                    eis_device_configure_capability(pointer, EIS_DEVICE_CAP_POINTER);
                    eis_device_configure_capability(pointer, EIS_DEVICE_CAP_BUTTON);
                    eis_device_configure_capability(pointer, EIS_DEVICE_CAP_SCROLL);
                    eis_device_add(pointer);
                    eis_device_resume(pointer);
                    keyboard = eis_seat_new_device(seat);
                    eis_device_configure_name(keyboard, "keyboard");
                    eis_device_configure_capability(keyboard, EIS_DEVICE_CAP_KEYBOARD);
                    eis_device_add(keyboard);
                    eis_device_resume(keyboard);
                    /* Twice the announced desktop, offset: ABS must scale and shift. */
                    struct eis_device *tablet = eis_seat_new_device(seat);
                    eis_device_configure_name(tablet, "tablet");
                    eis_device_configure_capability(tablet, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
                    struct eis_region *region = eis_device_new_region(tablet);
                    eis_region_set_size(region, 2048, 1536);
                    eis_region_set_offset(region, 100, 50);
                    eis_region_add(region);
                    eis_device_add(tablet);
                    eis_device_resume(tablet);
                    break;
                }
                case EIS_EVENT_DEVICE_STOP_EMULATING:  /* the pointer left: pause like a locked screen */
                    if (eis_event_get_device(e) == keyboard && !paused++) {
                        eis_device_pause(keyboard);
                        resume_at = plat_now_ms() + 300;
                    }
                    break;
                case EIS_EVENT_POINTER_MOTION:
                    snprintf(line, sizeof line, "motion %g %g\n", eis_event_pointer_get_dx(e),
                             eis_event_pointer_get_dy(e));
                    break;
                case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
                    snprintf(line, sizeof line, "abs %g %g\n", eis_event_pointer_get_absolute_x(e),
                             eis_event_pointer_get_absolute_y(e));
                    break;
                case EIS_EVENT_BUTTON_BUTTON:
                    snprintf(line, sizeof line, "button %u %d\n", eis_event_button_get_button(e),
                             eis_event_button_get_is_press(e));
                    break;
                case EIS_EVENT_SCROLL_DISCRETE:
                    snprintf(line, sizeof line, "scroll %d %d\n", eis_event_scroll_get_discrete_dx(e),
                             eis_event_scroll_get_discrete_dy(e));
                    break;
                case EIS_EVENT_KEYBOARD_KEY: {
                    unsigned key = eis_event_keyboard_get_key(e);
                    int press = eis_event_keyboard_get_key_is_press(e);
                    snprintf(line, sizeof line, "key %u %d\n", key, press);

                    if (key == 32 && !press) {
                        say(out, line);
                        eis_event_unref(e);
                        eis_unref(eis);
                        _exit(0);
                    }
                    break;
                }
                default:
                    break;
            }
            say(out, line);
            eis_event_unref(e);
        }
    }
}

static void pause_ms(long ms)
{
    struct timespec t = {ms / 1000, ms % 1000 * 1000000};
    nanosleep(&t, NULL);
}

int main(void)
{
    char path[64];
    snprintf(path, sizeof path, "/tmp/saakvm-ei-%ld", (long)getpid());
    unlink(path);
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(pipefd[0]);
        server(path, pipefd[1]);
    }
    close(pipefd[1]);
    for (int i = 0; i < 100 && access(path, F_OK) != 0; ++i)
        pause_ms(10);
    setenv("LIBEI_SOCKET", path, 1);

    void *e = ei_open();
    assert(e);
    assert(ei_inject(e, (Event){MOVE, 0, 10, -5}));
    assert(ei_inject(e, (Event){BUTTON_DOWN, 0, 0, 0}));
    assert(ei_inject(e, (Event){BUTTON_UP, 0, 0, 0}));
    assert(ei_inject(e, (Event){SCROLL, 0, 0, 1}));   /* one notch up */
    assert(ei_inject(e, (Event){SCROLL, 0, 1, 0}));   /* one notch left */
    assert(ei_inject(e, (Event){ABS, 0, 512, 384}));  /* centre of the 1024x768 desktop */
    assert(ei_inject(e, (Event){KEY_DOWN, 30, 0, 0}));
    assert(ei_inject(e, (Event){KEY_REPEAT, 30, 0, 0}));
    assert(ei_inject(e, (Event){KEY_UP, 30, 0, 0}));
    assert(ei_inject(e, (Event){RESET, 0, 0, 0}));  /* pointer left: emulation ends */
    pause_ms(100);
    assert(ei_inject(e, (Event){KEY_DOWN, 31, 0, 0}));  /* paused: dropped, session kept */
    assert(ei_inject(e, (Event){KEY_UP, 31, 0, 0}));
    pause_ms(500);
    assert(ei_inject(e, (Event){KEY_DOWN, 32, 0, 0}));  /* resumed: emulation restarts */
    assert(ei_inject(e, (Event){KEY_UP, 32, 0, 0}));
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    pause_ms(50);
    assert(!ei_inject(e, (Event){MOVE, 0, 1, 1}));  /* compositor gone: injection fails */
    ei_close(e);
    unlink(path);

    char got[1024] = "";
    size_t used = 0;
    ssize_t n;
    while (used < sizeof got - 1 && (n = read(pipefd[0], got + used, sizeof got - 1 - used)) > 0)
        used += (size_t)n;
    got[used] = '\0';
    const char *want =
        "motion 10 -5\n"
        "button 272 1\n"
        "button 272 0\n"
        "scroll 0 -120\n"
        "scroll -120 0\n"
        "abs 1124 818\n"
        "key 30 1\n"
        "key 30 0\n"
        "key 32 1\n"
        "key 32 0\n";
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "got:\n%swant:\n%s", got, want);
        return 1;
    }
    puts("libei injection tests passed");
    return 0;
}
