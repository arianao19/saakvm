/* macOS backend: Quartz event tap for capture, CGEventPost for injection.
 * Builds against the 10.6 SDK and runs through current macOS. */
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <IOKit/hidsystem/IOLLEvent.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "keymap.h"
#include "plat.h"

#define ACCESS_HELP "Allow Saakvm in System Settings > Privacy & Security > Accessibility, then start again.\n"

/* Tags our own injected events so a sender on the same session ignores them. */
#define EVENT_MARK INT64_C(0x5341414b564d)

typedef struct {
    CGEventFlags device, group;
} Modifier;

/* Indexed by HID usage - 0xE0 (left ctrl, shift, alt, gui, then right). */
static const Modifier modifiers[8] = {
    {NX_DEVICELCTLKEYMASK, kCGEventFlagMaskControl},
    {NX_DEVICELSHIFTKEYMASK, kCGEventFlagMaskShift},
    {NX_DEVICELALTKEYMASK, kCGEventFlagMaskAlternate},
    {NX_DEVICELCMDKEYMASK, kCGEventFlagMaskCommand},
    {NX_DEVICERCTLKEYMASK, kCGEventFlagMaskControl},
    {NX_DEVICERSHIFTKEYMASK, kCGEventFlagMaskShift},
    {NX_DEVICERALTKEYMASK, kCGEventFlagMaskAlternate},
    {NX_DEVICERCMDKEYMASK, kCGEventFlagMaskCommand},
};

static int is_modifier(uint16_t hid)
{
    return hid >= HID_LEFT_CTRL && hid <= HID_RIGHT_GUI;
}

uint64_t plat_now_ms(void)
{
    static mach_timebase_info_data_t timebase;
    if (!timebase.denom && (mach_timebase_info(&timebase) != KERN_SUCCESS || !timebase.denom))
        abort();
    uint64_t ticks = mach_absolute_time();
    /* Split the scaling so neither precision (arm64 ticks are 41.67 ns) nor range is lost. */
    uint64_t ns = ticks / timebase.denom * timebase.numer + ticks % timebase.denom * timebase.numer / timebase.denom;
    return ns / 1000000;
}

/* ---- desktop ---- */

/* Union of the active displays; layout coordinates are relative to its top-left. */
static CGRect desktop(void)
{
    CGDirectDisplayID ids[32];
    uint32_t count = 0;
    CGRect all = CGRectNull;
    if (CGGetActiveDisplayList(32, ids, &count) == kCGErrorSuccess)
        for (uint32_t i = 0; i < count; ++i)
            all = CGRectUnion(all, CGDisplayBounds(ids[i]));
    return CGRectIsNull(all) ? CGDisplayBounds(CGMainDisplayID()) : all;
}

int plat_screen(int32_t *width, int32_t *height)
{
    CGRect all = desktop();
    *width = (int32_t)CGRectGetWidth(all);
    *height = (int32_t)CGRectGetHeight(all);
    return *width > 0 && *height > 0;
}

static CGPoint home;  /* where the cursor was before it was parked */
static int parked;    /* and it has to go back there */

int plat_pointer(int32_t *x, int32_t *y)
{
    CGEventRef now = CGEventCreate(NULL);
    if (!now)
        return 0;
    CGPoint point = parked ? home : CGEventGetLocation(now);  /* a client may have gone since */
    CFRelease(now);
    CGRect all = desktop();
    *x = (int32_t)(point.x - CGRectGetMinX(all));
    *y = (int32_t)(point.y - CGRectGetMinY(all));
    return 1;
}

/* The first move after a warp has the way from before it in its delta: see moved. */
static CGPoint warped;
static int warping;

static void warp(CGPoint to)
{
    if (CGWarpMouseCursorPosition(to) == kCGErrorSuccess) {
        warped = to;
        warping = 1;
    }
}

void plat_warp(int32_t x, int32_t y)
{
    CGRect all = desktop();
    parked = 0;
    warp(CGPointMake(CGRectGetMinX(all) + x, CGRectGetMinY(all) + y));
}

/* ---- clipboard ---- */

#define UTF8_TEXT CFSTR("public.utf8-plain-text")

static int has_flavor(PasteboardRef board, PasteboardItemID id, CFStringRef type)
{
    PasteboardFlavorFlags flags;
    return PasteboardGetItemFlavorFlags(board, id, type, &flags) == noErr;
}

static long text_of(PasteboardRef board, char *buf, size_t size)
{
    PasteboardSynchronize(board);
    ItemCount count = 0;
    PasteboardItemID id;
    CFDataRef data = NULL;
    long result = 0;
    if (PasteboardGetItemCount(board, &count) == noErr && count >= 1
        && PasteboardGetItemIdentifier(board, 1, &id) == noErr
        /* nspasteboard.org: what password managers put on secrets, and on text of a moment */
        && !has_flavor(board, id, CFSTR("org.nspasteboard.ConcealedType"))
        && !has_flavor(board, id, CFSTR("org.nspasteboard.TransientType"))
        && PasteboardCopyItemFlavorData(board, id, UTF8_TEXT, &data) == noErr) {
        CFIndex n = CFDataGetLength(data);
        if ((size_t)n > size)
            result = -1;
        else {
            CFDataGetBytes(data, CFRangeMake(0, n), (UInt8 *)buf);
            result = (long)n;
        }
        CFRelease(data);
    }
    return result;
}

long plat_clip_get(void *context, char *buf, size_t size)
{
    (void)context;
    PasteboardRef board;
    if (PasteboardCreate(kPasteboardClipboard, &board) != noErr)
        return -1;
    long result = text_of(board, buf, size);
    CFRelease(board);
    return result;
}

void plat_clip_set(void *context, const char *text, size_t size)
{
    (void)context;
    PasteboardRef board;
    if (PasteboardCreate(kPasteboardClipboard, &board) != noErr)
        return;
    CFDataRef data = CFDataCreate(NULL, (const UInt8 *)text, (CFIndex)size);
    if (data && PasteboardClear(board) == noErr) {
        PasteboardSynchronize(board);
        PasteboardPutItemFlavor(board, (PasteboardItemID)1, UTF8_TEXT, data, 0);
    }
    if (data)
        CFRelease(data);
    CFRelease(board);
}

/* ---- capture ---- */

typedef struct {
    CFMachPortRef tap;
    CFRunLoopTimerRef timer;
    const Capture *capture;
    int frozen;
    uint8_t local[256 + 32];  /* key codes, then buttons, whose press the local OS saw: it must get the release too */
} Tap;

/* To the edge of the rightmost display, where an arrow shows one pixel: a program without
 * windows cannot hide the cursor. */
static void park(void)
{
    CGDirectDisplayID ids[32];
    uint32_t count = 0;
    CGRect last = CGDisplayBounds(CGMainDisplayID());
    if (CGGetActiveDisplayList(32, ids, &count) == kCGErrorSuccess)
        for (uint32_t i = 0; i < count; ++i)
            if (CGRectGetMaxX(CGDisplayBounds(ids[i])) > CGRectGetMaxX(last))
                last = CGDisplayBounds(ids[i]);
    CGEventRef now = CGEventCreate(NULL);
    if (!now)
        return;
    home = CGEventGetLocation(now);
    CFRelease(now);
    parked = 1;
    warp(CGPointMake(CGRectGetMaxX(last) - 1, CGRectGetMidY(last)));
}

/* While input belongs to a peer the cursor stays put, out of the way; deltas keep arriving. */
static void freeze(Tap *tap, int on)
{
    if (tap->frozen == on)
        return;
    if (CGAssociateMouseAndMouseCursorPosition(on ? false : true) != kCGErrorSuccess)
        return;
    tap->frozen = on;
    int held = 0;  /* a drag here would go along */
    for (int button = 0; button < 32; ++button)
        held |= tap->local[256 + button];
    if (on && !held)
        park();
    if (!on && parked)
        warp(home);
    if (!on)
        parked = 0;
}

static int32_t delta(CGEventRef event, CGEventField field)
{
    int64_t value = CGEventGetIntegerValueField(event, field);
    return value < -32768 ? -32768 : value > 32767 ? 32767 : (int32_t)value;
}

static Event translate_key(CGEventType type, CGEventRef event)
{
    int64_t code = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    uint16_t hid = code >= 0 && code < 128 ? mac_to_hid[code] : 0;
    if (!hid)
        return (Event){0};
    if (type == kCGEventFlagsChanged) {
        if (hid == 0x39)  /* caps lock reports toggles only; on_tap sends down+up */
            return (Event){KEY_DOWN, hid, 0, 0};
        if (!is_modifier(hid))
            return (Event){0};
        /* Keyboards set a per-side bit; virtual sources (remote tools, scripts) may set only the
         * group bit, so with no side bit for either key the group bit decides. */
        const Modifier *m = &modifiers[hid - HID_LEFT_CTRL], *other = &modifiers[(hid - HID_LEFT_CTRL) ^ 4];
        CGEventFlags flags = CGEventGetFlags(event);
        int down = (flags & m->device) || (!(flags & (m->device | other->device)) && (flags & m->group));
        return (Event){down ? KEY_DOWN : KEY_UP, hid, 0, 0};
    }
    if (type == kCGEventKeyUp)
        return (Event){KEY_UP, hid, 0, 0};
    return (Event){CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat)
                   ? KEY_REPEAT : KEY_DOWN, hid, 0, 0};
}

/* A move that was on its way before the warp still has a true delta, and it is the shorter one. */
static Event moved(CGEventRef event)
{
    Event move = {MOVE, 0, delta(event, kCGMouseEventDeltaX), delta(event, kCGMouseEventDeltaY)};
    CGPoint at = CGEventGetLocation(event);
    double x = at.x - warped.x, y = at.y - warped.y;
    if (warping && fabs(x) + fabs(y) <= fabs((double)move.x) + fabs((double)move.y)) {
        move.x = (int32_t)x;
        move.y = (int32_t)y;
        warping = 0;
    }
    return move;
}

static Event translate_mouse(CGEventType type, CGEventRef event)
{
    switch (type) {
        case kCGEventMouseMoved: case kCGEventLeftMouseDragged:
        case kCGEventRightMouseDragged: case kCGEventOtherMouseDragged:
            return moved(event);
        case kCGEventScrollWheel:
            return (Event){SCROLL, 0, delta(event, kCGScrollWheelEventDeltaAxis2),
                                      delta(event, kCGScrollWheelEventDeltaAxis1)};
        default: break;
    }
    int64_t button = CGEventGetIntegerValueField(event, kCGMouseEventButtonNumber);
    int down = type == kCGEventLeftMouseDown || type == kCGEventRightMouseDown
        || type == kCGEventOtherMouseDown;
    return button >= 0 && button < 3
        ? (Event){down ? BUTTON_DOWN : BUTTON_UP, (uint16_t)button, 0, 0} : (Event){0};
}

static void rearm(Tap *tap, long delay)
{
    if (delay < 0)
        CFRunLoopStop(CFRunLoopGetCurrent());
    else
        CFRunLoopTimerSetNextFireDate(tap->timer, CFAbsoluteTimeGetCurrent() + delay / 1000.0);
}

static CGEventRef on_tap(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *context)
{
    (void)proxy;
    Tap *tap = context;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        /* Releases may have passed unseen meanwhile, and a peer would hold those keys for good. */
        tap->capture->event((Event){RESET, 0, 0, 0});
        CGEventTapEnable(tap->tap, true);
        return event;
    }
    if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) == EVENT_MARK)
        return event;
    int keyboard = type == kCGEventKeyDown || type == kCGEventKeyUp || type == kCGEventFlagsChanged;
    Event translated = keyboard ? translate_key(type, event) : translate_mouse(type, event);
    int verdict = tap->capture->event(translated);
    int caps = type == kCGEventFlagsChanged && translated.code == 0x39;
    if (caps && !(verdict & CAPTURE_STOP))
        verdict = tap->capture->event((Event){KEY_UP, 0x39, 0, 0});
    int was = tap->frozen;
    freeze(tap, (verdict & CAPTURE_ACTIVE) != 0);
    if (was && !tap->frozen && translated.kind == MOVE)
        verdict |= CAPTURE_SWALLOW;  /* back here the cursor was placed; this move has where it would be without us */
    else if (was && !tap->frozen && warping)
        CGEventSetLocation(event, warped);  /* a click goes there too, not to the place aside */
    if (verdict & CAPTURE_STOP) {
        CGEventTapEnable(tap->tap, false);
        CFRunLoopStop(CFRunLoopGetCurrent());
    } else {
        rearm(tap, tap->capture->tick());
    }
    if (type == kCGEventFlagsChanged && !translated.kind)
        return event;  /* Fn: a state of this keyboard, not a key */
    int press = type == kCGEventFlagsChanged ? translated.kind == KEY_DOWN && !caps
              : type == kCGEventKeyDown ? !CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat)
              : type == kCGEventLeftMouseDown || type == kCGEventRightMouseDown || type == kCGEventOtherMouseDown;
    int release = type == kCGEventFlagsChanged ? translated.kind == KEY_UP
                : type == kCGEventKeyUp || type == kCGEventLeftMouseUp || type == kCGEventRightMouseUp
                  || type == kCGEventOtherMouseUp;
    if (press || release) {
        int64_t code = CGEventGetIntegerValueField(event, keyboard ? kCGKeyboardEventKeycode
                                                                   : kCGMouseEventButtonNumber);
        uint8_t *local = &tap->local[keyboard ? code & 0xFF : 256 + (code & 31)];
        int seen = *local;
        *local = press && !(verdict & CAPTURE_SWALLOW);
        if (release && seen)
            return event;
    }
    return verdict & CAPTURE_SWALLOW ? NULL : event;
}

static void on_timer(CFRunLoopTimerRef timer, void *context)
{
    (void)timer;
    Tap *tap = context;
    rearm(tap, tap->capture->tick());
}

static CGEventMask capture_mask(void)
{
    return CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp)
        | CGEventMaskBit(kCGEventFlagsChanged) | CGEventMaskBit(kCGEventMouseMoved)
        | CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp)
        | CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp)
        | CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp)
        | CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged)
        | CGEventMaskBit(kCGEventOtherMouseDragged) | CGEventMaskBit(kCGEventScrollWheel);
}

int plat_capture(const Capture *capture)
{
    Tap tap = {NULL, NULL, capture, 0, {0}};
    tap.tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap,
                               kCGEventTapOptionDefault, capture_mask(), on_tap, &tap);
    if (!tap.tap) {
#if defined(MAC_OS_X_VERSION_10_15) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_X_VERSION_10_15
        /* A filtering tap needs Accessibility, the same grant as posting. */
        if (__builtin_available(macOS 10.15, *)) {
            if (!CGPreflightPostEventAccess()) {
                CGRequestPostEventAccess();
                fputs(ACCESS_HELP, stderr);
                return 1;
            }
        }
#endif
        fputs("Cannot create Quartz event tap. Check input permissions and GUI session.\n", stderr);
        return 1;
    }
    /* Else the mouse is dead for a quarter of a second after each warp. */
    CGEventSourceRef session = CGEventSourceCreate(kCGEventSourceStateCombinedSessionState);
    if (session) {
        CGEventSourceSetLocalEventsSuppressionInterval(session, 0);
        CFRelease(session);
    }
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, tap.tap, 0);
    CFRunLoopTimerContext context = {0, &tap, NULL, NULL, NULL};
    /* Fires once now; every later date comes from tick(), so idle sleeps without polling. */
    tap.timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent(), 3600.0, 0, 0, on_timer, &context);
    int ready = source && tap.timer;
    if (ready) {
        CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
        CFRunLoopAddTimer(CFRunLoopGetCurrent(), tap.timer, kCFRunLoopCommonModes);
        CFRunLoopRun();
    }
    CGEventTapEnable(tap.tap, false);
    freeze(&tap, 0);
    if (source) {
        CFRunLoopSourceInvalidate(source);
        CFRelease(source);
    }
    if (tap.timer) {
        CFRunLoopTimerInvalidate(tap.timer);
        CFRelease(tap.timer);
    }
    CFMachPortInvalidate(tap.tap);
    CFRelease(tap.tap);
    return !ready;
}

/* ---- injection ---- */

typedef struct {
    CGEventSourceRef source;
    uint8_t mods[8], buttons[3];
    int64_t clicks[3];
    CFAbsoluteTime last[3], interval;
    CGPoint at[3];
} Injector;

void *plat_inject_open(void)
{
#if defined(MAC_OS_X_VERSION_10_15) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_X_VERSION_10_15
    if (__builtin_available(macOS 10.15, *)) {
        if (!CGPreflightPostEventAccess()) {
            CGRequestPostEventAccess();  /* shows the system prompt once */
            fputs(ACCESS_HELP, stderr);
            return NULL;
        }
    }
#endif
    Injector *injector = calloc(1, sizeof *injector);
    if (!injector)
        return NULL;
    injector->source = CGEventSourceCreate(kCGEventSourceStatePrivate);
    if (!injector->source) {
        free(injector);
        fputs("Cannot create Quartz event source.\n", stderr);
        return NULL;
    }
    CGEventSourceSetUserData(injector->source, EVENT_MARK);
    injector->interval = 0.5;
    CFPropertyListRef value = CFPreferencesCopyAppValue(CFSTR("com.apple.mouse.doubleClickThreshold"),
                                                        kCFPreferencesAnyApplication);
    if (value) {
        if (CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue(value, kCFNumberDoubleType, &injector->interval);
        CFRelease(value);
    }
    return injector;
}

void plat_inject_close(void *context)
{
    Injector *injector = context;
    CFRelease(injector->source);
    free(injector);
}

static double clamp(double value, double low, double high)
{
    return value < low ? low : value > high ? high : value;
}

static CGEventRef mouse_event(Injector *injector, Event input)
{
    static const CGEventType types[3][3] = {
        {kCGEventLeftMouseDown, kCGEventLeftMouseUp, kCGEventLeftMouseDragged},
        {kCGEventRightMouseDown, kCGEventRightMouseUp, kCGEventRightMouseDragged},
        {kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged},
    };
    CGEventRef cursor = CGEventCreate(NULL);
    if (!cursor)
        return NULL;
    CGPoint point = CGEventGetLocation(cursor);
    CFRelease(cursor);
    if (input.kind == BUTTON_DOWN || input.kind == BUTTON_UP) {
        int b = input.code;
        if (input.kind == BUTTON_DOWN) {
            /* Apps count multi-clicks from the click state field, not from timing. */
            CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
            int near = fabs(point.x - injector->at[b].x) <= 4 && fabs(point.y - injector->at[b].y) <= 4;
            injector->clicks[b] = near && now - injector->last[b] <= injector->interval ? injector->clicks[b] + 1 : 1;
            injector->last[b] = now;
            injector->at[b] = point;
        }
        CGEventRef event = CGEventCreateMouseEvent(injector->source, types[b][input.kind == BUTTON_UP], point, b);
        if (event)
            CGEventSetIntegerValueField(event, kCGMouseEventClickState, injector->clicks[b] ? injector->clicks[b] : 1);
        return event;
    }
    CGRect bounds = desktop();
    if (input.kind == ABS) {
        point.x = CGRectGetMinX(bounds) + input.x;
        point.y = CGRectGetMinY(bounds) + input.y;
    }
    else {
        point.x += input.x;
        point.y += input.y;
    }
    point.x = clamp(point.x, CGRectGetMinX(bounds), CGRectGetMaxX(bounds) - 1);
    point.y = clamp(point.y, CGRectGetMinY(bounds), CGRectGetMaxY(bounds) - 1);
    for (CGMouseButton button = 0; button < 3; ++button)
        if (injector->buttons[button])
            return CGEventCreateMouseEvent(injector->source, types[button][2], point, button);
    return CGEventCreateMouseEvent(injector->source, kCGEventMouseMoved, point, kCGMouseButtonLeft);
}

int plat_inject(void *context, Event input)
{
    Injector *injector = context;
    if (input.kind == RESET)
        return 1;
    int key = input.kind >= KEY_DOWN && input.kind <= KEY_REPEAT;
    CGEventRef event;
    if (key) {
        uint16_t code = hid_to_mac[input.code & 0xFF];
        if (code == 0xFFFF)
            return 1;  /* no such key on a Mac keyboard */
        if (is_modifier(input.code) && input.kind != KEY_REPEAT)
            injector->mods[input.code - HID_LEFT_CTRL] = input.kind == KEY_DOWN;
        event = CGEventCreateKeyboardEvent(injector->source, code, input.kind != KEY_UP);
    } else if (input.kind == SCROLL) {
        event = CGEventCreateScrollWheelEvent(injector->source, kCGScrollEventUnitLine, 2, input.y, input.x);
    } else {
        if (input.kind == BUTTON_DOWN || input.kind == BUTTON_UP)
            injector->buttons[input.code] = input.kind == BUTTON_DOWN;
        event = mouse_event(injector, input);
    }
    if (!event)
        return 0;
    CGEventFlags flags = 0;
    for (int i = 0; i < 8; ++i)
        if (injector->mods[i])
            flags |= modifiers[i].device | modifiers[i].group;
    CGEventSetFlags(event, flags);
    if (key && is_modifier(input.code))
        CGEventSetType(event, kCGEventFlagsChanged);
    if (input.kind == KEY_REPEAT)
        CGEventSetIntegerValueField(event, kCGKeyboardEventAutorepeat, 1);
    CGEventPost(kCGSessionEventTap, event);
    CFRelease(event);
    return 1;
}
