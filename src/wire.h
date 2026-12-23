#ifndef SAAKVM_WIRE_H
#define SAAKVM_WIRE_H

#include <stddef.h>
#include <stdint.h>

enum {
    FRAME_SIZE = 12, WIRE_VERSION = 2, PING = 1, KEY_DOWN, KEY_UP, KEY_REPEAT,
    MOVE, BUTTON_DOWN, BUTTON_UP, SCROLL, RESET,
    /* Server/client: HELLO x,y = screen size, code = name length, then NAME frames
     * (code = offset, x and y = 8 name bytes); ABS = pointer position on that screen. */
    HELLO, NAME, ABS,
    /* Clipboard text (UTF-8, LF line ends): CLIP x = byte count, then ceil(x / 8) CLIP_DATA
     * frames with 8 bytes each in x and y. */
    CLIP, CLIP_DATA,
    NAME_BYTES = 32, SCREEN_MAX = 65535, CLIP_MAX = 256 * 1024
};

typedef struct {
    uint8_t kind;
    uint16_t code;
    int32_t x, y;
} Event;

typedef int (*Emit)(void *context, Event event);

typedef struct {
    uint8_t keys[256];  /* indexed by USB HID usage */
    uint8_t buttons[3];
} Held;

void encode(uint8_t out[FRAME_SIZE], Event event);
int decode(Event *out, const uint8_t in[FRAME_SIZE]);
int apply(Held *held, Event event, Emit emit, void *context);
int release(Held *held, Emit emit, void *context);
/* The 8 bytes a NAME or CLIP_DATA frame carries in x and y; pack pads a short tail with zeros. */
void pack(Event *event, const uint8_t *data, size_t size);
void unpack(uint8_t *out, size_t size, Event event);
int text_valid(const uint8_t *text, size_t size);  /* clipboard text: UTF-8 without NUL */

#endif
