#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "keymap.h"

/* A wrong entry types another key on the other computer. Each native table and its HID
 * inverse are exact inverses (one native code per usage), and a few keys every keyboard
 * has must land where HID says. */
int main(void)
{
    for (int u = 0; u < 256; ++u) {
        if (hid_to_mac[u] != 0xFFFF)
            assert(hid_to_mac[u] < 128 && mac_to_hid[hid_to_mac[u]] == u);
        if (hid_to_x11[u])
            assert(x11_to_hid[hid_to_x11[u]] == u);
        if (hid_to_win[u]) {
            unsigned ws = hid_to_win[u];
            assert(ws >> 8 == 0 || ws >> 8 == 0xE0);
            assert(win_to_hid[(ws & 0xFF) | (ws >> 8 ? 0x100 : 0)] == u);
        }
    }
    for (int m = 0; m < 128; ++m)
        if (mac_to_hid[m])
            assert(hid_to_mac[mac_to_hid[m]] == m);
    for (int k = 0; k < 256; ++k)
        if (x11_to_hid[k])
            assert(hid_to_x11[x11_to_hid[k]] == k);
    for (int s = 0; s < 512; ++s)
        if (win_to_hid[s]) {
            unsigned ws = hid_to_win[win_to_hid[s]];
            assert(((ws & 0xFF) | (ws >> 8 ? 0x100u : 0)) == (unsigned)s);
        }

    /* A, Return, Escape, Space, left Ctrl, F1, right arrow. */
    const uint8_t hid[] = {0x04, 0x28, 0x29, 0x2C, 0xE0, 0x3A, 0x4F};
    const uint8_t mac[] = {0x00, 0x24, 0x35, 0x31, 0x3B, 0x7A, 0x7C};
    const uint8_t x11[] = {38, 36, 9, 65, 37, 67, 114};
    const uint16_t win[] = {0x1E, 0x1C, 0x01, 0x39, 0x1D, 0x3B, 0x14D};
    for (int i = 0; i < 7; ++i)
        assert(mac_to_hid[mac[i]] == hid[i] && x11_to_hid[x11[i]] == hid[i] && win_to_hid[win[i]] == hid[i]);
    assert(hid_fkey(1) == HID_F1 && hid_fkey(12) == 0x45 && hid_fkey(13) == HID_F13 && hid_fkey(24) == 0x73);
    assert(!hid_fkey(0) && !hid_fkey(25));
    puts("keymap tests passed");
    return 0;
}
