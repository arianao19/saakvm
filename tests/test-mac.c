/* The macOS backend: its event callback fed with events that are made but never posted, and its
 * clipboard on a pasteboard nobody else reads. */
#undef NDEBUG
#include <ApplicationServices/ApplicationServices.h>
#define CGAssociateMouseAndMouseCursorPosition(on) ((void)(on), kCGErrorSuccess)  /* the real one holds the cursor */
#include "../src/mac.c"

#include <assert.h>
#include <string.h>

static int active;  /* a peer has the input */

/* As the core does: a peer gets everything, also what has no code of ours. */
static int verdict(Event event)
{
    (void)event;
    return active ? CAPTURE_SWALLOW | CAPTURE_ACTIVE : 0;
}

static long tick(void)
{
    return 1000;
}

static void ignore(CFRunLoopTimerRef timer, void *context)
{
    (void)timer;
    (void)context;
}

static Tap tap;

/* Returns 1 when the event goes on to local programs. */
static int passes(CGEventType type, CGEventRef event)
{
    assert(event);
    int result = on_tap(NULL, type, event, &tap) != NULL;
    CFRelease(event);
    return result;
}

static int key(int code, int down)
{
    return passes(down ? kCGEventKeyDown : kCGEventKeyUp, CGEventCreateKeyboardEvent(NULL, (CGKeyCode)code, down));
}

static int button(int number, int down)
{
    CGEventType type = number == 0 ? (down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp)
                     : number == 1 ? (down ? kCGEventRightMouseDown : kCGEventRightMouseUp)
                                   : (down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp);
    return passes(type, CGEventCreateMouseEvent(NULL, type, CGPointMake(0, 0), (CGMouseButton)number));
}

/* On a pasteboard of its own: the user's is not touched. */
static void clipboard(void)
{
    static const CFStringRef marks[] = {NULL, CFSTR("org.example.other"), CFSTR("org.nspasteboard.ConcealedType"),
                                        CFSTR("org.nspasteboard.TransientType")};
    PasteboardRef board;
    assert(PasteboardCreate(kPasteboardUniqueName, &board) == noErr);
    CFDataRef text = CFDataCreate(NULL, (const UInt8 *)"hunter2", 7), empty = CFDataCreate(NULL, NULL, 0);
    char got[8];
    for (int i = 0; i < 4; ++i) {
        assert(PasteboardClear(board) == noErr);
        PasteboardSynchronize(board);
        assert(PasteboardPutItemFlavor(board, (PasteboardItemID)1, UTF8_TEXT, text, 0) == noErr);
        assert(!marks[i] || PasteboardPutItemFlavor(board, (PasteboardItemID)1, marks[i], empty, 0) == noErr);
        assert(text_of(board, got, sizeof got) == (i < 2 ? 7 : 0));
    }
    assert(PasteboardClear(board) == noErr);
    PasteboardSynchronize(board);
    assert(PasteboardPutItemFlavor(board, (PasteboardItemID)1, UTF8_TEXT, text, 0) == noErr);
    assert(text_of(board, got, 7) == 7 && !memcmp(got, "hunter2", 7) && text_of(board, got, 6) == -1);
    assert(PasteboardClear(board) == noErr);
    CFRelease(empty);
    CFRelease(text);
    CFRelease(board);
}

int main(void)
{
    clipboard();
    static const Capture capture = {verdict, tick, {0x41, 0x45}, 1, 0};
    tap.capture = &capture;
    tap.timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 3600, 3600, 0, 0, ignore, NULL);
    assert(tap.timer);

    /* Nothing pressed on a peer reaches local programs, mapped or not; at home all does. */
    for (active = 0; active <= 1; ++active) {
        for (int code = 0; code < 128; ++code)
            assert(key(code, 1) == !active && key(code, 0) == !active);
        for (int number = 0; number < 32; ++number)
            assert(button(number, 1) == !active && button(number, 0) == !active);
    }

    /* A release goes where its press went. */
    for (int code = 0; code < 128; ++code) {
        active = 0;
        assert(key(code, 1));
        active = 1;
        assert(key(code, 0) && !key(code, 1) && !key(code, 0));
    }
    for (int number = 0; number < 32; ++number) {
        active = 0;
        assert(button(number, 1));
        active = 1;
        assert(button(number, 0) && !button(number, 1) && !button(number, 0));
    }

    CFRelease(tap.timer);
    puts("macOS event and clipboard tests passed");
    return 0;
}
