#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "wire.h"

typedef struct {
    Event events[32];
    size_t count;
    int fail;
} Log;

static int record(void *context, Event event)
{
    Log *log = context;
    if (log->fail == event.kind)
        return 0;
    assert(log->count < sizeof log->events / sizeof log->events[0]);
    log->events[log->count++] = event;
    return 1;
}

static void codec(void)
{
    uint8_t frame[FRAME_SIZE];
    const uint8_t reference[FRAME_SIZE] = {WIRE_VERSION, MOVE, 0, 0, 255, 255, 128, 0, 0, 0, 127, 255};
    Event result = {0};
    encode(frame, (Event){MOVE, 0, -32768, 32767});
    assert(memcmp(frame, reference, sizeof frame) == 0);
    assert(decode(&result, frame));
    assert(result.kind == MOVE && result.x == -32768 && result.y == 32767);
    const int32_t invalid[] = {INT32_MIN, -32769, 32768, INT32_MAX};
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        encode(frame, (Event){MOVE, 0, invalid[i], 0});
        assert(!decode(&result, frame));
        assert(result.x == -32768 && result.y == 32767);
    }
    encode(frame, (Event){BUTTON_DOWN, 3, 0, 0});
    assert(!decode(&result, frame));
    encode(frame, (Event){KEY_DOWN, 256, 0, 0});
    assert(!decode(&result, frame));
    encode(frame, (Event){KEY_DOWN, 0, 0, 0});
    assert(!decode(&result, frame));
    encode(frame, (Event){KEY_DOWN, 255, 0, 0});
    assert(decode(&result, frame) && result.code == 255);
    encode(frame, (Event){PING, 0, 0, 0});
    frame[0] = 1;
    assert(!decode(&result, frame));
    frame[0] = WIRE_VERSION;
    frame[1] = 255;
    assert(!decode(&result, frame));
    /* server/client kinds */
    const Event good[] = {{ABS, 0, 0, 0}, {ABS, 0, SCREEN_MAX, SCREEN_MAX}, {HELLO, 1, 1, 1},
                          {HELLO, NAME_BYTES, SCREEN_MAX, SCREEN_MAX}, {NAME, 0, -1, INT32_MIN},
                          {NAME, NAME_BYTES - 8, 0x41424344, 0}, {CLIP, 0, 0, 0},
                          {CLIP, 0, CLIP_MAX, 0}, {CLIP_DATA, 0, INT32_MIN, -1},
                          {MOVE, 0, 32767, -32768}, {KEY_DOWN, 1, 0, 0}};
    const Event bad[] = {{ABS, 0, -1, 0}, {ABS, 0, 0, SCREEN_MAX + 1}, {ABS, 1, 0, 0},
                         {HELLO, 0, 1, 1}, {HELLO, NAME_BYTES + 1, 1, 1}, {HELLO, 1, 0, 1},
                         {NAME, 4, 0, 0}, {NAME, NAME_BYTES, 0, 0}, {CLIP, 0, -1, 0},
                         {CLIP, 0, CLIP_MAX + 1, 0}, {CLIP, 1, 1, 0}, {CLIP, 0, 1, 1}, {CLIP_DATA, 1, 0, 0}};
    for (size_t i = 0; i < sizeof good / sizeof good[0]; ++i) {
        encode(frame, good[i]);
        assert(decode(&result, frame) && result.kind == good[i].kind && result.code == good[i].code
               && result.x == good[i].x && result.y == good[i].y);
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        encode(frame, bad[i]);
        assert(!decode(&result, frame));
    }
}

static void ownership(void)
{
    Held held = {{0}, {0}};
    Log log = {0};
    assert(apply(&held, (Event){KEY_UP, 8, 0, 0}, record, &log));
    assert(apply(&held, (Event){KEY_REPEAT, 8, 0, 0}, record, &log));
    assert(log.count == 0);
    assert(apply(&held, (Event){KEY_DOWN, 8, 0, 0}, record, &log));
    assert(apply(&held, (Event){KEY_DOWN, 8, 0, 0}, record, &log));
    assert(apply(&held, (Event){KEY_REPEAT, 8, 0, 0}, record, &log));
    assert(apply(&held, (Event){BUTTON_DOWN, 2, 0, 0}, record, &log));
    assert(log.count == 3);
    assert(log.events[1].kind == KEY_REPEAT);
    log.fail = KEY_UP;
    assert(!release(&held, record, &log));
    assert(held.keys[8] && !held.buttons[2]);
    assert(log.events[3].kind == BUTTON_UP && log.events[3].code == 2);
    log.fail = 0;
    assert(apply(&held, (Event){RESET, 0, 0, 0}, record, &log));
    assert(log.count == 6 && log.events[4].kind == KEY_UP && log.events[4].code == 8);
    assert(log.events[5].kind == RESET);  /* passed on after the releases */
    assert(release(&held, record, &log));
    assert(log.count == 6);

    /* Session control is core's business: accepted, never injected. */
    const Event control[] = {{PING, 0, 0, 0}, {HELLO, 1, 1, 1}, {NAME, 0, 0, 0}, {CLIP, 0, 0, 0},
                             {CLIP_DATA, 0, 0, 0}};
    for (size_t i = 0; i < sizeof control / sizeof control[0]; ++i)
        assert(apply(&held, control[i], record, &log));
    assert(log.count == 6);
    /* Invalid events are refused before anything is injected. */
    assert(!apply(&held, (Event){KEY_DOWN, 9, 1, 0}, record, &log) && log.count == 6 && !held.keys[9]);
    /* A button that cannot be released fails the release like a key does. */
    assert(apply(&held, (Event){BUTTON_DOWN, 1, 0, 0}, record, &log));
    log.fail = BUTTON_UP;
    assert(!release(&held, record, &log) && held.buttons[1]);
}

#define TEXT(s) text_valid((const uint8_t *)(s), sizeof (s) - 1)

static void text(void)
{
    assert(TEXT("") && TEXT("hello\nworld") && TEXT("caf\xc3\xa9") && TEXT("\xe2\x82\xac"));
    assert(TEXT("\xf0\x9f\x98\x80") && TEXT("\xf4\x8f\xbf\xbf"));      /* 4 bytes, U+10FFFF */
    assert(!TEXT("a\0b"));                                               /* NUL cuts text short */
    assert(!TEXT("\xc3") && !TEXT("\xe2\x82") && !TEXT("\x80") && !TEXT("\xc3\x28"));  /* broken */
    assert(!TEXT("\xc0\xaf") && !TEXT("\xe0\x80\xaf"));                  /* overlong '/' */
    assert(!TEXT("\xed\xa0\x80") && !TEXT("\xf4\x90\x80\x80"));          /* surrogate, > U+10FFFF */
    assert(!TEXT("\xf8\x88\x80\x80\x80") && !TEXT("\xff"));
    /* Range edges: U+0080, U+0800, U+10000, U+D7FF, U+E000 in; overlong U+007F, U+07FF, U+FFFF,
     * surrogate U+DFFF and a 5-byte form out. */
    assert(TEXT("\xc2\x80") && TEXT("\xe0\xa0\x80") && TEXT("\xf0\x90\x80\x80"));
    assert(TEXT("\xed\x9f\xbf") && TEXT("\xee\x80\x80"));
    assert(!TEXT("\xc1\xbf") && !TEXT("\xe0\x9f\xbf") && !TEXT("\xf0\x8f\xbf\xbf"));
    assert(!TEXT("\xed\xbf\xbf") && !TEXT("\xf8\x80\x80\x84\x80"));
    /* Cut at the buffer end: the byte past it must not complete the sequence. */
    const uint8_t cut[] = {0xc3, 0xa9};
    assert(!text_valid(cut, 1));
}

int main(void)
{
    codec();
    ownership();
    text();
    puts("wire and held-state tests passed");
    return 0;
}
