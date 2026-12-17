#ifndef SAAKVM_KEYMAP_H
#define SAAKVM_KEYMAP_H

#include <stdint.h>

/* Wire key codes are USB HID usages (page 0x07); 0 means unmapped. */
enum { HID_F1 = 0x3A, HID_F13 = 0x68, HID_LEFT_CTRL = 0xE0, HID_RIGHT_GUI = 0xE7 };

extern const uint8_t mac_to_hid[128];   /* macOS virtual key code */
extern const uint16_t hid_to_mac[256];  /* 0xFFFF = none */
extern const uint8_t x11_to_hid[256];   /* X11 keycode (evdev + 8) */
extern const uint8_t hid_to_x11[256];
extern const uint8_t win_to_hid[512];   /* scan code, +256 when E0-extended */
extern const uint16_t hid_to_win[256];  /* 0xE0xx = extended */

/* F1..F24 to HID usage; 0 for anything else. */
static inline uint8_t hid_fkey(int number)
{
    return number >= 1 && number <= 12 ? (uint8_t)(HID_F1 + number - 1)
         : number >= 13 && number <= 24 ? (uint8_t)(HID_F13 + number - 13) : 0;
}

#endif
