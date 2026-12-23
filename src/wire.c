#include "wire.h"

#include <string.h>

static void put32(uint8_t *out, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        out[i] = (uint8_t)(value >> (24 - 8 * i));
}

static int32_t get32(const uint8_t *in)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value = (value << 8) | in[i];
    if (value <= INT32_MAX)
        return (int32_t)value;
    return -1 - (int32_t)(UINT32_MAX - value);
}

void encode(uint8_t out[FRAME_SIZE], Event event)
{
    out[0] = WIRE_VERSION;
    out[1] = event.kind;
    out[2] = (uint8_t)(event.code >> 8);
    out[3] = (uint8_t)event.code;
    put32(out + 4, (uint32_t)event.x);
    put32(out + 8, (uint32_t)event.y);
}

void pack(Event *event, const uint8_t *data, size_t size)
{
    uint8_t bytes[8] = {0};
    memcpy(bytes, data, size < 8 ? size : 8);
    event->x = get32(bytes);
    event->y = get32(bytes + 4);
}

void unpack(uint8_t *out, size_t size, Event event)
{
    uint8_t bytes[8];
    put32(bytes, (uint32_t)event.x);
    put32(bytes + 4, (uint32_t)event.y);
    memcpy(out, bytes, size < 8 ? size : 8);
}

static int valid(Event event)
{
    if (event.kind == MOVE || event.kind == SCROLL)
        return event.code == 0 && event.x >= -32768 && event.x <= 32767
            && event.y >= -32768 && event.y <= 32767;
    if (event.kind == ABS)
        return event.code == 0 && event.x >= 0 && event.x <= SCREEN_MAX
            && event.y >= 0 && event.y <= SCREEN_MAX;
    if (event.kind == HELLO)
        return event.code > 0 && event.code <= NAME_BYTES && event.x > 0 && event.x <= SCREEN_MAX
            && event.y > 0 && event.y <= SCREEN_MAX;
    if (event.kind == NAME)
        return event.code < NAME_BYTES && event.code % 8 == 0;
    if (event.kind == CLIP)
        return event.code == 0 && event.x >= 0 && event.x <= CLIP_MAX && event.y == 0;
    if (event.kind == CLIP_DATA)
        return event.code == 0;
    if (event.x || event.y)
        return 0;
    if (event.kind >= KEY_DOWN && event.kind <= KEY_REPEAT)
        return event.code > 0 && event.code < 256;
    if (event.kind == BUTTON_DOWN || event.kind == BUTTON_UP)
        return event.code < 3;
    return (event.kind == PING || event.kind == RESET) && event.code == 0;
}

/* Peer text reaches other programs labelled UTF-8: accept only well-formed UTF-8 (RFC 3629:
 * shortest form, no surrogates, at most U+10FFFF) without NUL, which would cut it short. */
int text_valid(const uint8_t *s, size_t size)
{
    for (size_t i = 0; i < size;) {
        unsigned c = s[i], n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2
                             : (c & 0xF8) == 0xF0 ? 3 : 4;
        if (c == 0 || n == 4 || size - i <= n)
            return 0;
        uint32_t code = n ? c & (0x3F >> n) : c;
        for (unsigned k = 1; k <= n; ++k) {
            if ((s[i + k] & 0xC0) != 0x80)
                return 0;
            code = code << 6 | (s[i + k] & 0x3F);
        }
        static const uint32_t least[4] = {0, 0x80, 0x800, 0x10000};
        if (code < least[n] || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
            return 0;
        i += n + 1;
    }
    return 1;
}

int decode(Event *out, const uint8_t in[FRAME_SIZE])
{
    Event event = {in[1], (uint16_t)((uint16_t)in[2] << 8 | in[3]),
                   get32(in + 4), get32(in + 8)};
    if (in[0] != WIRE_VERSION || !valid(event))
        return 0;
    *out = event;
    return 1;
}

int release(Held *held, Emit emit, void *context)
{
    int ok = 1;
    for (uint16_t i = 0; i < 256; ++i) {
        if (held->keys[i] &&
            !apply(held, (Event){KEY_UP, i, 0, 0}, emit, context))
            ok = 0;
    }
    for (uint16_t i = 0; i < 3; ++i) {
        if (held->buttons[i] &&
            !apply(held, (Event){BUTTON_UP, i, 0, 0}, emit, context))
            ok = 0;
    }
    return ok;
}

int apply(Held *held, Event event, Emit emit, void *context)
{
    if (!valid(event))
        return 0;
    if (event.kind == RESET)  /* also passed on: libei ends its emulation sequence there */
        return release(held, emit, context) && emit(context, event);
    if (event.kind == PING || event.kind == HELLO || event.kind == NAME
        || event.kind == CLIP || event.kind == CLIP_DATA)
        return 1;  /* session control, handled by core */
    if (event.kind == KEY_REPEAT)
        return !held->keys[event.code] || emit(context, event);
    if (event.kind == MOVE || event.kind == SCROLL || event.kind == ABS)
        return emit(context, event);

    int down = event.kind == KEY_DOWN || event.kind == BUTTON_DOWN;
    uint8_t *state = event.kind <= KEY_UP ? held->keys : held->buttons;
    if (state[event.code] != down && !emit(context, event))
        return 0;
    state[event.code] = (uint8_t)down;
    return 1;
}
