/* Windows backend (XP SP3 and later): low-level keyboard and mouse hooks for
 * capture, SendInput for injection. Both need only user32 and run without
 * administrator rights, though Windows keeps hooks and injection away from
 * elevated windows unless saakvm runs elevated too. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "keymap.h"
#include "plat.h"

#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL 0x020E
#endif
#ifndef MOUSEEVENTF_HWHEEL
#define MOUSEEVENTF_HWHEEL 0x1000
#endif

/* Marks our own SendInput events so a capture on the same machine skips them. */
#define MAGIC ((ULONG_PTR)0x53414B56)
/* An event slower than this may have outrun LowLevelHooksTimeout; REHOOK_MS bounds the rest. */
#define SLOW_MS 100
#define REHOOK_MS 5000

uint64_t plat_now_ms(void)
{
    /* GetTickCount64 is Vista+; the performance counter is monotonic on XP too. */
    static LARGE_INTEGER frequency;
    LARGE_INTEGER now;
    if (!frequency.QuadPart)
        QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    uint64_t ticks = (uint64_t)now.QuadPart, rate = (uint64_t)frequency.QuadPart;
    return ticks / rate * 1000 + ticks % rate * 1000 / rate;
}

/* ---- capture ---- */

/* Hook procedures get no user pointer, so capture state is file-scope. */
static struct {
    const Capture *capture;
    long delay;          /* last tick() result; -1 ends the loop */
    uint64_t deadline;   /* when tick() wants to run next */
    int active;
    POINT centre;        /* cursor parks here while forwarding */
    int wheel[2];        /* partial notches from high-resolution wheels */
    uint8_t down[512];   /* by win_to_hid index: 0 up, 1 down for the peer, 2 down here */
    int flat;            /* pointer acceleration is off and saved[] holds the user's */
    int saved[3], saved_speed;
    POINT last;          /* local pointer from the hook, for the server's edge test */
    int tracking;        /* last is valid */
    HHOOK keys, pointer;
    uint64_t hooked;     /* when the hooks were last installed */
    unsigned buttons;    /* a bit per button whose press local apps saw */
    int slow;            /* an event took long enough that Windows may have dropped the hooks */
} cap;

/* Hook points and SendInput use physical pixels per monitor; anything less than per-monitor
 * awareness makes the screen size disagree with them when monitors differ in scale. Newest
 * API first, each looked up at run time so the same binary still starts on XP. */
static void dpi_aware(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    HMODULE user = GetModuleHandleA("user32.dll");
    FARPROC context = GetProcAddress(user, "SetProcessDpiAwarenessContext");  /* 10 1607+ */
    if (context) {
        BOOL (WINAPI *set)(HANDLE) = (BOOL (WINAPI *)(HANDLE))(void (*)(void))context;
        if (set((HANDLE)(INT_PTR)-4) || set((HANDLE)(INT_PTR)-3))  /* per-monitor v2, then v1 */
            return;
    }
    HMODULE shcore = LoadLibraryA("shcore.dll");  /* 8.1 */
    FARPROC awareness = shcore ? GetProcAddress(shcore, "SetProcessDpiAwareness") : NULL;
    if (awareness && ((HRESULT (WINAPI *)(int))(void (*)(void))awareness)(2) == S_OK)
        return;
    FARPROC aware = GetProcAddress(user, "SetProcessDPIAware");  /* Vista */
    if (aware)
        ((BOOL (WINAPI *)(void))(void (*)(void))aware)();
}

/* ---- desktop: the virtual screen spanning every monitor ---- */

int plat_screen(int32_t *width, int32_t *height)
{
    dpi_aware();
    *width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    *height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return *width > 0 && *height > 0;
}

int plat_pointer(int32_t *x, int32_t *y)
{
    POINT p;
    /* Inside the hook GetCursorPos still has the previous position. */
    if (cap.tracking)
        p = cap.last;
    else if (!GetCursorPos(&p))
        return 0;
    *x = p.x - GetSystemMetrics(SM_XVIRTUALSCREEN);
    *y = p.y - GetSystemMetrics(SM_YVIRTUALSCREEN);
    return 1;
}

void plat_warp(int32_t x, int32_t y)
{
    POINT p = {x + GetSystemMetrics(SM_XVIRTUALSCREEN), y + GetSystemMetrics(SM_YVIRTUALSCREEN)};
    SetCursorPos(p.x, p.y);
    cap.last = p;
}

/* Hook positions are already accelerated and the peer accelerates again, so
 * while forwarding the pointer runs 1:1. Without SPIF_UPDATEINIFILE the change
 * lasts only for this session and never reaches the registry. */
static void flatten(int on)
{
    if (on == cap.flat)
        return;
    if (on) {
        if (!SystemParametersInfoA(SPI_GETMOUSE, 0, cap.saved, 0)
            || !SystemParametersInfoA(SPI_GETMOUSESPEED, 0, &cap.saved_speed, 0))
            return;
        int linear[3] = {0, 0, 0};
        SystemParametersInfoA(SPI_SETMOUSE, 0, linear, 0);
        SystemParametersInfoA(SPI_SETMOUSESPEED, 0, (PVOID)(INT_PTR)10, 0);
    } else {
        SystemParametersInfoA(SPI_SETMOUSE, 0, cap.saved, 0);
        SystemParametersInfoA(SPI_SETMOUSESPEED, 0, (PVOID)(INT_PTR)cap.saved_speed, 0);
    }
    cap.flat = on;
}

static void tick(void)
{
    cap.delay = cap.capture->tick();
    cap.deadline = plat_now_ms() + (uint64_t)(cap.delay > 0 ? cap.delay : 0);
}

/* Returns 1 when the event must not reach local applications. */
static int dispatch(Event event)
{
    if (cap.delay < 0)
        return 0;
    uint64_t start = plat_now_ms();
    int verdict = cap.capture->event(event);
    cap.slow |= plat_now_ms() - start > SLOW_MS;
    if (verdict & CAPTURE_STOP) {
        cap.delay = -1;
        cap.active = 0;
        flatten(0);
        return verdict & CAPTURE_SWALLOW;
    }
    if ((verdict & CAPTURE_ACTIVE) && !cap.active) {
        /* Swallowed moves leave the cursor still, so deltas are measured
         * from a fixed point away from the screen edges that would clamp them. */
        cap.centre.x = GetSystemMetrics(SM_CXSCREEN) / 2;
        cap.centre.y = GetSystemMetrics(SM_CYSCREEN) / 2;
        SetCursorPos(cap.centre.x, cap.centre.y);
    }
    cap.active = (verdict & CAPTURE_ACTIVE) != 0;
    flatten(cap.active);
    tick();
    return verdict & CAPTURE_SWALLOW;
}

static LRESULT CALLBACK keyboard(int code, WPARAM message, LPARAM data)
{
    const KBDLLHOOKSTRUCT *key = (const KBDLLHOOKSTRUCT *)data;
    if (code != HC_ACTION || ((key->flags & LLKHF_INJECTED) && key->dwExtraInfo == MAGIC))
        return CallNextHookEx(NULL, code, message, data);
    /* Scan codes above 0xFF are synthetic, such as the left Ctrl that AltGr adds. */
    unsigned index = key->scanCode > 0xFF ? 0 : key->scanCode + (key->flags & LLKHF_EXTENDED ? 256 : 0);
    int press = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    int repeat = press && cap.down[index];
    uint8_t hid = win_to_hid[index];
    int swallow = hid ? dispatch((Event){repeat ? KEY_REPEAT : press ? KEY_DOWN : KEY_UP, hid, 0, 0})
                      : cap.active;  /* unmapped keys still belong to the peer */
    /* An UP whose DOWN reached local apps goes there too, or the key sticks (hold Shift, cross, release). */
    if (!press && cap.down[index] == 2)
        swallow = 0;
    if (!repeat)
        cap.down[index] = (uint8_t)(!press ? 0 : swallow ? 1 : 2);
    return swallow ? 1 : CallNextHookEx(NULL, code, message, data);
}

static int wheel_steps(int axis, int delta)
{
    cap.wheel[axis] += delta;
    int steps = cap.wheel[axis] / WHEEL_DELTA;
    cap.wheel[axis] -= steps * WHEEL_DELTA;
    return steps;
}

static LRESULT CALLBACK mouse(int code, WPARAM message, LPARAM data)
{
    const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)data;
    if (code != HC_ACTION || ((m->flags & LLMHF_INJECTED) && m->dwExtraInfo == MAGIC))
        return CallNextHookEx(NULL, code, message, data);
    Event event = {0, 0, 0, 0};
    int delta = (short)HIWORD(m->mouseData);
    switch (message) {
        case WM_MOUSEMOVE:
            if (cap.active && (m->pt.x != cap.centre.x || m->pt.y != cap.centre.y))
                event = (Event){MOVE, 0, m->pt.x - cap.centre.x, m->pt.y - cap.centre.y};
            else if (!cap.active && cap.capture->track_pointer) {
                if (cap.tracking && (m->pt.x != cap.last.x || m->pt.y != cap.last.y))
                    event = (Event){MOVE, 0, m->pt.x - cap.last.x, m->pt.y - cap.last.y};
                /* The hook sees the point before Windows clips it to the screen; keeping the
                 * unclipped one would turn the next push at an edge into a move away from it. */
                LONG left = GetSystemMetrics(SM_XVIRTUALSCREEN), top = GetSystemMetrics(SM_YVIRTUALSCREEN);
                LONG right = left + GetSystemMetrics(SM_CXVIRTUALSCREEN) - 1;
                LONG bottom = top + GetSystemMetrics(SM_CYVIRTUALSCREEN) - 1;
                cap.last.x = m->pt.x < left ? left : m->pt.x > right ? right : m->pt.x;
                cap.last.y = m->pt.y < top ? top : m->pt.y > bottom ? bottom : m->pt.y;
                cap.tracking = 1;
            }
            break;
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
            event = (Event){message == WM_LBUTTONDOWN ? BUTTON_DOWN : BUTTON_UP, 0, 0, 0};
            break;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            event = (Event){message == WM_RBUTTONDOWN ? BUTTON_DOWN : BUTTON_UP, 1, 0, 0};
            break;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
            event = (Event){message == WM_MBUTTONDOWN ? BUTTON_DOWN : BUTTON_UP, 2, 0, 0};
            break;
        case WM_MOUSEWHEEL: {
            int steps = wheel_steps(1, delta);
            if (steps)
                event = (Event){SCROLL, 0, 0, steps};
            break;
        }
        case WM_MOUSEHWHEEL: {
            /* Windows counts right as positive; the wire, like X11 button 6, counts left. */
            int steps = wheel_steps(0, delta);
            if (steps)
                event = (Event){SCROLL, 0, -steps, 0};
            break;
        }
    }
    int was = cap.active, swallow = event.kind ? dispatch(event) : cap.active;
    if (event.kind == MOVE && was && !cap.active)
        swallow = 1;  /* back here plat_warp placed the cursor; this move would put it at the centre */
    /* As for keys: a release goes where its press went, or a drag never ends. */
    unsigned bit = event.kind == BUTTON_DOWN || event.kind == BUTTON_UP ? 1u << event.code : 0;
    if (event.kind == BUTTON_UP && (cap.buttons & bit))
        swallow = 0;
    cap.buttons = event.kind == BUTTON_DOWN && !swallow ? cap.buttons | bit : cap.buttons & ~bit;
    return swallow ? 1 : CallNextHookEx(NULL, code, message, data);
}

/* Windows 7+ silently removes a hook that overruns LowLevelHooksTimeout, as a clipboard read
 * at a crossing can when the owner renders slowly. Removal cannot be queried, so the loop
 * reinstalls after a slow event and every REHOOK_MS. New hooks go in before the old come out;
 * nothing runs them in between because hooks are only called while this thread waits. */
static int hook(void)
{
    HINSTANCE self = GetModuleHandleA(NULL);
    HHOOK keys = SetWindowsHookExA(WH_KEYBOARD_LL, keyboard, self, 0);
    HHOOK pointer = keys ? SetWindowsHookExA(WH_MOUSE_LL, mouse, self, 0) : NULL;
    if (!pointer) {
        DWORD error = GetLastError();
        if (keys)
            UnhookWindowsHookEx(keys);
        SetLastError(error);
        return 0;
    }
    if (cap.keys)
        UnhookWindowsHookEx(cap.keys);
    if (cap.pointer)
        UnhookWindowsHookEx(cap.pointer);
    cap.keys = keys;
    cap.pointer = pointer;
    cap.hooked = plat_now_ms();
    cap.slow = 0;
    return 1;
}

int plat_capture(const Capture *capture)
{
    memset(&cap, 0, sizeof cap);
    cap.capture = capture;
    dpi_aware();
    cap.tracking = capture->track_pointer && GetCursorPos(&cap.last);
    int failed = !hook();
    if (failed)
        fprintf(stderr, "Cannot install input hooks (error %lu).\n", (unsigned long)GetLastError());
    if (failed)
        cap.delay = -1;
    else
        tick();
    /* Low-level hooks run inside this thread's message retrieval, so the
     * thread sleeps in MsgWaitForMultipleObjects until input or the next beat. */
    while (cap.delay >= 0) {
        uint64_t now = plat_now_ms();
        if (cap.slow || now - cap.hooked >= REHOOK_MS)
            hook();  /* on failure the old hooks stay and the next pass retries */
        DWORD wait = now >= cap.deadline ? 0 : (DWORD)(cap.deadline - now);
        DWORD woke = MsgWaitForMultipleObjects(0, NULL, FALSE, wait, QS_ALLINPUT);
        if (woke == WAIT_FAILED) {
            failed = 1;
            break;
        }
        if (woke == WAIT_TIMEOUT) {
            tick();
            continue;
        }
        MSG message;
        while (cap.delay >= 0 && PeekMessageA(&message, NULL, 0, 0, PM_REMOVE))
            DispatchMessageA(&message);
    }
    flatten(0);
    if (cap.keys)
        UnhookWindowsHookEx(cap.keys);
    if (cap.pointer)
        UnhookWindowsHookEx(cap.pointer);
    return failed;
}

/* ---- clipboard ---- */

/* The marks password managers set for clipboard histories and for sync to other machines. */
static int clip_secret(void)
{
    if (IsClipboardFormatAvailable(RegisterClipboardFormatA("ExcludeClipboardContentFromMonitorProcessing"))
        || IsClipboardFormatAvailable(RegisterClipboardFormatA("Clipboard Viewer Ignore")))
        return 1;
    HANDLE handle = GetClipboardData(RegisterClipboardFormatA("CanUploadToCloudClipboard"));
    const DWORD *may = handle && GlobalSize(handle) >= sizeof *may ? GlobalLock(handle) : NULL;
    int secret = may && !*may;
    if (may)
        GlobalUnlock(handle);
    return secret;
}

long plat_clip_get(void *context, char *buf, size_t size)
{
    (void)context;
    if (!OpenClipboard(NULL))
        return -1;
    long result = 0;
    HANDLE handle = clip_secret() ? NULL : GetClipboardData(CF_UNICODETEXT);
    const WCHAR *text = handle ? GlobalLock(handle) : NULL;
    if (text) {
        /* n counts the NUL and CRLFs, so size is checked after conversion; CRLF -> LF at most halves it. */
        int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
        char *utf8 = n > 0 && (size_t)n <= 2 * size + 1 ? malloc((size_t)n) : NULL;
        result = -1;
        if (utf8) {
            WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, n, NULL, NULL);
            size_t used = 0;
            for (int i = 0; i < n - 1; ++i)  /* CRLF -> LF, the wire's line end */
                if (utf8[i] != '\r' || utf8[i + 1] != '\n')
                    utf8[used++] = utf8[i];
            if (used <= size) {
                memcpy(buf, utf8, used);
                result = (long)used;
            }
            free(utf8);
        }
        GlobalUnlock(handle);
    }
    CloseClipboard();
    return result;
}

void plat_clip_set(void *context, const char *text, size_t size)
{
    (void)context;
    /* SetClipboardData fails without an owner window. The client never pumps messages, so an
     * owner left alive would stall every app whose EmptyClipboard sends it WM_DESTROYCLIPBOARD;
     * destroying it after Close leaves the (non-delayed) data on the clipboard with no owner. */
    HWND owner = CreateWindowExA(0, "STATIC", "", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
    int wide = size ? MultiByteToWideChar(CP_UTF8, 0, text, (int)size, NULL, 0) : 0;
    int lines = 0;
    for (size_t i = 0; i < size; ++i)
        lines += text[i] == '\n';
    if ((size && wide <= 0) || !OpenClipboard(owner)) {
        if (owner)
            DestroyWindow(owner);
        return;
    }
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (size_t)(wide + lines + 1) * sizeof(WCHAR));
    WCHAR *out = memory ? GlobalLock(memory) : NULL;
    if (out) {
        /* Convert behind the gap, then widen LF to CRLF front to back; reads stay ahead of writes. */
        if (wide)
            MultiByteToWideChar(CP_UTF8, 0, text, (int)size, out + lines, wide);
        int w = 0;
        for (int r = lines; r < lines + wide; ++r) {
            if (out[r] == L'\n')
                out[w++] = L'\r';
            out[w++] = out[r];
        }
        out[w] = 0;
        GlobalUnlock(memory);
        if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, memory))
            GlobalFree(memory);
    } else if (memory) {
        GlobalFree(memory);
    }
    CloseClipboard();
    if (owner)
        DestroyWindow(owner);
}

/* ---- injection ---- */

void *plat_inject_open(void)
{
    static int unused;
    dpi_aware();
    return &unused;  /* SendInput needs no handle */
}

void plat_inject_close(void *context)
{
    (void)context;
}

static INPUT mouse_input(DWORD flags, LONG dx, LONG dy, LONG data)
{
    INPUT in;
    memset(&in, 0, sizeof in);
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.mouseData = (DWORD)data;
    in.mi.dwFlags = flags;
    in.mi.dwExtraInfo = MAGIC;
    return in;
}

int plat_inject(void *context, Event input)
{
    (void)context;
    INPUT in[2];
    UINT count = 1;
    memset(in, 0, sizeof in);
    switch (input.kind) {
        case KEY_DOWN: case KEY_UP: case KEY_REPEAT: {
            uint16_t scan = hid_to_win[input.code & 0xFF];
            if (!scan)
                return 1;  /* no such key on a PC keyboard */
            in[0].type = INPUT_KEYBOARD;
            in[0].ki.wScan = scan & 0xFF;
            in[0].ki.dwFlags = KEYEVENTF_SCANCODE | ((scan >> 8) == 0xE0 ? KEYEVENTF_EXTENDEDKEY : 0)
                             | (input.kind == KEY_UP ? KEYEVENTF_KEYUP : 0);
            in[0].ki.dwExtraInfo = MAGIC;
            /* Pause's scan code is NumLock's without E0; only the virtual key reaches apps as Pause. */
            if (input.code == 0x48) {
                in[0].ki.wVk = VK_PAUSE;
                in[0].ki.wScan = 0;
                in[0].ki.dwFlags &= ~(DWORD)(KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY);
            }
            break;
        }
        case BUTTON_DOWN: case BUTTON_UP: {
            static const DWORD flags[3][2] = {
                {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP},
                {MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP},
                {MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP}};
            in[0] = mouse_input(flags[input.code][input.kind == BUTTON_UP], 0, 0, 0);
            break;
        }
        case MOVE:
            in[0] = mouse_input(MOUSEEVENTF_MOVE, input.x, input.y, 0);
            break;
        case ABS: {
            /* Absolute input is 0..65535 across the virtual desktop. */
            LONG w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            in[0] = mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
                                (LONG)((int64_t)input.x * 65535 / (w > 1 ? w - 1 : 1)),
                                (LONG)((int64_t)input.y * 65535 / (h > 1 ? h - 1 : 1)), 0);
            break;
        }
        case SCROLL: {
            /* Clamped like the X11 backend; HWHEEL is only sent when needed because XP lacks it. */
            LONG y = input.y < -32 ? -32 : input.y > 32 ? 32 : input.y;
            LONG x = input.x < -32 ? -32 : input.x > 32 ? 32 : input.x;
            count = 0;
            if (y)
                in[count++] = mouse_input(MOUSEEVENTF_WHEEL, 0, 0, y * WHEEL_DELTA);
            if (x)
                in[count++] = mouse_input(MOUSEEVENTF_HWHEEL, 0, 0, -x * WHEEL_DELTA);
            break;
        }
        default:
            return 1;
    }
    /* SendInput also fails while UIPI shields an elevated window or a UAC
     * prompt has the desktop; dropping that input beats ending the session. */
    if (count)
        SendInput(count, in, sizeof in[0]);
    return 1;
}
