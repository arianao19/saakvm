/* The macOS backend: its event callback fed with events that are made but never posted, and its
 * clipboard on a pasteboard nobody else reads. */
#undef NDEBUG
#include <ApplicationServices/ApplicationServices.h>
#define CGAssociateMouseAndMouseCursorPosition(on) ((void)(on), refused)  /* the real one holds the cursor */
static CGError refused;
#define CGWarpMouseCursorPosition(at) (warps++, put = (at), kCGErrorSuccess)     /* and would move it */
static int warps;
static CGPoint put;
#include "../src/mac.c"

#include <assert.h>
#include <string.h>

static int active;  /* a peer has the input */
static Event last;  /* what the core was told */

/* As the core does: a peer gets everything, also what has no code of ours. */
static int verdict(Event event)
{
    last = event;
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

static int move_to(double x, int dx)
{
    CGEventRef event = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, CGPointMake(x, put.y), 0);
    assert(event);
    CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, dx);
    CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, 0);
    return passes(kCGEventMouseMoved, event);
}

static int move(void)
{
    return move_to(700, 1);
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

    CGRect all = desktop();
    /* The cursor goes out of the way once, and the move that comes back with it stays unseen:
     * it has the place where the cursor would be by now. */
    for (int i = 0; i < 3; ++i) {
        active = 1;
        assert(!move() && !move() && warps == 2 * i + 1 && tap.frozen);
        int32_t x, y;
        home = CGPointMake(CGRectGetMinX(all) + 123, CGRectGetMinY(all) + 45);
        assert(plat_pointer(&x, &y) && x == 123 && y == 45);  /* a client may drop now: not at the edge */
        assert(put.x == CGRectGetMaxX(all) - 1 && put.y > CGRectGetMinY(all) + 9 && put.y < CGRectGetMaxY(all) - 9);
        active = 0;
        assert(!move() && move() && warps == 2 * i + 2 && !tap.frozen);
        assert(put.x == home.x && put.y == home.y);  /* nobody else placed it: back where it was */
    }
    /* A client drops and a click is the first to come: it goes where the cursor is again. */
    active = 1;
    assert(!move() && put.x == CGRectGetMaxX(all) - 1);
    home = CGPointMake(CGRectGetMinX(all) + 123, CGRectGetMinY(all) + 45);
    active = 0;
    CGEventRef click = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseDown, put, kCGMouseButtonLeft);
    assert(click && on_tap(NULL, kCGEventLeftMouseDown, click, &tap) == click);
    assert(CGEventGetLocation(click).x == home.x && CGEventGetLocation(click).y == home.y);
    CFRelease(click);
    assert(button(0, 0));
    warps = 6;
    active = 1;
    assert(!move() && warps == 7);
    plat_warp(5, 300);  /* as the core does when it knows where */
    active = 0;
    assert(!move() && warps == 8 && put.x == CGRectGetMinX(all) + 5);
    assert(button(0, 1));  /* the cursor does not go aside in the middle of a drag, nor back */
    active = 1;
    assert(!move() && button(0, 0) && warps == 8);
    active = 0;
    assert(!move() && warps == 8);
    refused = kCGErrorFailure;
    active = 1;
    assert(!move() && !move() && warps == 8 && !tap.frozen);
    active = 0;
    refused = kCGErrorSuccess;

    /* As macOS reports them: one move from before the warp, then the first after it, whose delta
     * has the whole way, then the next. */
    plat_warp(0, 300);
    assert(put.x == CGRectGetMinX(all) && move_to(1200, -7) && last.kind == MOVE && last.x == -7);
    assert(move_to(put.x + 5, 5 - 2539) && last.x == 5 && last.y == 0);
    assert(move_to(put.x + 2, -3) && last.x == -3);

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
