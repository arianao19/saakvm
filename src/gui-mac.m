/* Menu-bar front end. It never parses or writes the config itself: every
 * read, validation and atomic write goes through `saakvm config`, so CLI and
 * GUI share one parser. Manual retain/release and 10.6-era AppKit only. */
#import <Cocoa/Cocoa.h>
#include <signal.h>
#include <unistd.h>

static NSString *core_path(void)
{
    NSString *dir = [[[NSBundle mainBundle] executablePath] stringByDeletingLastPathComponent];
    return [dir stringByAppendingPathComponent:@"saakvm"];
}

/* Runs the core synchronously for short commands (config, keygen). */
static int run_core(NSArray *arguments, NSString **output, NSString **error)
{
    NSTask *task = [[NSTask alloc] init];
    NSPipe *out = [NSPipe pipe], *err = [NSPipe pipe];
    [task setLaunchPath:core_path()];
    [task setArguments:arguments];
    [task setStandardOutput:out];
    [task setStandardError:err];
    int status = -1;
    @try {
        [task launch];
        NSData *o = [[out fileHandleForReading] readDataToEndOfFile];
        NSData *e = [[err fileHandleForReading] readDataToEndOfFile];
        [task waitUntilExit];
        status = [task terminationStatus];
        if (output)
            *output = [[[NSString alloc] initWithData:o encoding:NSUTF8StringEncoding] autorelease];
        if (error)
            *error = [[[NSString alloc] initWithData:e encoding:NSUTF8StringEncoding] autorelease];
    } @catch (NSException *exception) {
        if (error)
            *error = [exception reason];
    }
    [task release];
    return status;
}

/* Everything `saakvm config` printed, errors included, to tell whether the file changed. */
static NSString *printed(NSString *out, NSString *err)
{
    return [NSString stringWithFormat:@"%@\n%@", out ? out : @"", err ? err : @""];
}

enum { SCREENS = 1024, GRID = 1000, MIN_CELL = 28, MAX_CELL = 80 };  /* limits match config.h */

/* Same rule as the core, checked here so a bad click gets an answer at once. */
static BOOL valid_name(NSString *name)
{
    NSUInteger n = [name length];
    if (n < 1 || n > 32)
        return NO;
    for (NSUInteger i = 0; i < n; ++i) {
        unichar c = [name characterAtIndex:i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return NO;
    }
    return YES;
}

/* Server layout editor. Screen Y grows downward, so the view is flipped. The
 * grid is the bounding box of all screens plus one free ring. */
@interface LayoutView : NSView {
@public
    NSTextField *nameField, *message;
@private
    NSString *names[SCREENS];
    int xs[SCREENS], ys[SCREENS], count, selected;
    int minX, minY, cols, rows;
    CGFloat cell;
    NSMutableDictionary *loaded;            /* name -> "X Y" as last read from the config */
    NSMutableSet *connected, *unplaced;
    NSString *pointer;
    NSColor *line, *serverFill, *screenFill, *connectedFill, *pointerFill, *selection;
    NSDictionary *text, *serverText;
}
- (NSRect)cellX:(int)x y:(int)y;
- (NSString *)labelX:(int)x y:(int)y;
- (void)pressX:(int)x y:(int)y;
- (void)showUnplaced;
@end

/* One grid cell as an accessibility button, made only when assistive tools
 * ask, so VoiceOver and UI scripts can read and press cells. */
@interface LayoutCell : NSObject {
    LayoutView *view;
    int x, y;
}
@end

@implementation LayoutCell

- (id)initWithView:(LayoutView *)v x:(int)cx y:(int)cy
{
    if ((self = [super init]))
        view = v, x = cx, y = cy;
    return self;
}

- (BOOL)isEqual:(id)other
{
    return [other isKindOfClass:[LayoutCell class]] && ((LayoutCell *)other)->view == view &&
           ((LayoutCell *)other)->x == x && ((LayoutCell *)other)->y == y;
}

- (NSUInteger)hash
{
    return (NSUInteger)(x * 4099 + y);
}

- (NSArray *)accessibilityAttributeNames
{
    return [NSArray arrayWithObjects:NSAccessibilityRoleAttribute, NSAccessibilityRoleDescriptionAttribute,
            NSAccessibilityDescriptionAttribute, NSAccessibilityParentAttribute, NSAccessibilityWindowAttribute,
            NSAccessibilityTopLevelUIElementAttribute, NSAccessibilityPositionAttribute,
            NSAccessibilitySizeAttribute, NSAccessibilityEnabledAttribute, NSAccessibilityFocusedAttribute, nil];
}

- (id)accessibilityAttributeValue:(NSString *)attribute
{
    if ([attribute isEqualToString:NSAccessibilityRoleAttribute])
        return NSAccessibilityButtonRole;
    if ([attribute isEqualToString:NSAccessibilityRoleDescriptionAttribute])
        return NSAccessibilityRoleDescription(NSAccessibilityButtonRole, nil);
    if ([attribute isEqualToString:NSAccessibilityDescriptionAttribute])
        return [view labelX:x y:y];
    if ([attribute isEqualToString:NSAccessibilityParentAttribute])
        return NSAccessibilityUnignoredAncestor(view);
    if ([attribute isEqualToString:NSAccessibilityWindowAttribute] ||
        [attribute isEqualToString:NSAccessibilityTopLevelUIElementAttribute])
        return [view window];
    if ([attribute isEqualToString:NSAccessibilityEnabledAttribute])
        return [NSNumber numberWithBool:YES];
    if ([attribute isEqualToString:NSAccessibilityFocusedAttribute])
        return [NSNumber numberWithBool:NO];
    NSRect r = [view convertRect:[view cellX:x y:y] toView:nil];
    if ([attribute isEqualToString:NSAccessibilitySizeAttribute])
        return [NSValue valueWithSize:r.size];
    if ([attribute isEqualToString:NSAccessibilityPositionAttribute])
        return [NSValue valueWithPoint:[[view window] convertBaseToScreen:r.origin]];
    return nil;
}

- (BOOL)accessibilityIsAttributeSettable:(NSString *)attribute
{
    (void)attribute;
    return NO;
}

- (void)accessibilitySetValue:(id)value forAttribute:(NSString *)attribute
{
    (void)value;
    (void)attribute;
}

- (NSArray *)accessibilityActionNames
{
    return [NSArray arrayWithObject:NSAccessibilityPressAction];
}

- (NSString *)accessibilityActionDescription:(NSString *)action
{
    return NSAccessibilityActionDescription(action);
}

- (void)accessibilityPerformAction:(NSString *)action
{
    if ([action isEqualToString:NSAccessibilityPressAction])
        [view pressX:x y:y];
}

- (BOOL)accessibilityIsIgnored
{
    return NO;
}

- (id)accessibilityHitTest:(NSPoint)point
{
    (void)point;
    return self;
}

- (id)accessibilityFocusedUIElement
{
    return self;
}

@end

@implementation LayoutView

- (id)initWithFrame:(NSRect)frame
{
    if (!(self = [super initWithFrame:frame]))
        return nil;
    selected = -1;
    loaded = [[NSMutableDictionary alloc] init];
    connected = [[NSMutableSet alloc] init];
    unplaced = [[NSMutableSet alloc] init];
    /* Built once: drawing allocates nothing. */
    line = [[NSColor colorWithCalibratedWhite:0.75 alpha:1] retain];
    serverFill = [[NSColor colorWithCalibratedWhite:0.3 alpha:1] retain];
    screenFill = [[NSColor colorWithCalibratedWhite:0.95 alpha:1] retain];
    connectedFill = [[NSColor colorWithCalibratedRed:0.6 green:0.9 blue:0.6 alpha:1] retain];
    pointerFill = [[NSColor colorWithCalibratedRed:0.15 green:0.65 blue:0.2 alpha:1] retain];
    selection = [[NSColor colorWithCalibratedRed:0.1 green:0.35 blue:0.9 alpha:1] retain];
    NSMutableParagraphStyle *style = [[NSMutableParagraphStyle alloc] init];
    [style setAlignment:NSCenterTextAlignment];
    [style setLineBreakMode:NSLineBreakByTruncatingTail];
    NSFont *font = [NSFont systemFontOfSize:10];
    text = [[NSDictionary alloc] initWithObjectsAndKeys:font, NSFontAttributeName,
            style, NSParagraphStyleAttributeName, [NSColor blackColor], NSForegroundColorAttributeName, nil];
    serverText = [[NSDictionary alloc] initWithObjectsAndKeys:font, NSFontAttributeName,
                  style, NSParagraphStyleAttributeName, [NSColor whiteColor], NSForegroundColorAttributeName, nil];
    [style release];
    return self;
}

- (void)dealloc
{
    for (int i = 0; i < count; ++i)
        [names[i] release];
    [loaded release];
    [connected release];
    [unplaced release];
    [pointer release];
    [line release];
    [serverFill release];
    [screenFill release];
    [connectedFill release];
    [pointerFill release];
    [selection release];
    [text release];
    [serverText release];
    [super dealloc];
}

- (BOOL)isFlipped
{
    return YES;
}

- (int)find:(NSString *)name
{
    for (int i = 0; i < count; ++i)
        if ([names[i] isEqualToString:name])
            return i;
    return -1;
}

/* Cells shrink to fit the scroll area down to MIN_CELL; past that it scrolls. */
- (void)relayout
{
    int x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    for (int i = 0; i < count; ++i) {
        x0 = MIN(x0, xs[i]), x1 = MAX(x1, xs[i]);
        y0 = MIN(y0, ys[i]), y1 = MAX(y1, ys[i]);
    }
    minX = MAX(x0 - 1, -GRID), minY = MAX(y0 - 1, -GRID);
    cols = MIN(x1 + 1, GRID) - minX + 1, rows = MIN(y1 + 1, GRID) - minY + 1;
    NSSize area = [[[self enclosingScrollView] contentView] bounds].size;
    cell = floor(MIN(area.width / cols, area.height / rows));
    cell = MAX(MIN_CELL, MIN(MAX_CELL, cell));
    [self setFrameSize:NSMakeSize(cols * cell, rows * cell)];
    [self setNeedsDisplay:YES];
}

- (NSRect)cellX:(int)x y:(int)y
{
    return NSMakeRect((x - minX) * cell, (y - minY) * cell, cell, cell);
}

- (void)drawRect:(NSRect)dirty
{
    [[NSColor whiteColor] set];
    NSRectFill(dirty);
    /* Only the visible cells: a 1024-wide row must not cost 3000 strokes per frame. */
    int c0 = MAX(0, (int)(NSMinX(dirty) / cell)), c1 = MIN(cols, (int)ceil(NSMaxX(dirty) / cell));
    int r0 = MAX(0, (int)(NSMinY(dirty) / cell)), r1 = MIN(rows, (int)ceil(NSMaxY(dirty) / cell));
    [line set];
    for (int r = r0; r < r1; ++r)
        for (int c = c0; c < c1; ++c)
            NSFrameRect(NSMakeRect(c * cell, r * cell, cell, cell));
    NSRect server = [self cellX:0 y:0];
    BOOL atServer = [pointer isEqualToString:@"server"];
    [(atServer ? pointerFill : serverFill) set];
    NSRectFill(NSInsetRect(server, 1, 1));
    [@"this computer" drawInRect:NSInsetRect(server, 2, (cell - 13) / 2) withAttributes:serverText];
    for (int i = 0; i < count; ++i) {
        NSRect r = [self cellX:xs[i] y:ys[i]];
        if (!NSIntersectsRect(r, dirty))
            continue;
        BOOL on = [connected member:names[i]] != nil, here = on && [pointer isEqualToString:names[i]];
        [(here ? pointerFill : on ? connectedFill : screenFill) set];
        NSRectFill(NSInsetRect(r, 1, 1));
        [names[i] drawInRect:NSInsetRect(r, 2, (cell - 13) / 2) withAttributes:here ? serverText : text];
        if (i == selected) {
            [selection set];
            NSFrameRectWithWidth(NSInsetRect(r, 1, 1), 2);
        }
    }
}

- (void)mouseDown:(NSEvent *)event
{
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    int x = minX + (int)floor(p.x / cell), y = minY + (int)floor(p.y / cell);
    if (x < minX || y < minY || x >= minX + cols || y >= minY + rows)
        return;
    [self pressX:x y:y];
}

- (NSString *)labelX:(int)x y:(int)y
{
    if (!x && !y)
        return [pointer isEqualToString:@"server"] ? @"this computer, pointer" : @"this computer";
    for (int i = 0; i < count; ++i)
        if (xs[i] == x && ys[i] == y) {
            BOOL on = [connected member:names[i]] != nil;
            return [NSString stringWithFormat:@"%@ at %d,%d%@", names[i], x, y,
                    !on ? @"" : [pointer isEqualToString:names[i]] ? @", pointer" : @", connected"];
        }
    return [NSString stringWithFormat:@"empty %d,%d", x, y];
}

- (void)pressX:(int)x y:(int)y
{
    if (!x && !y) {
        [message setStringValue:@"That cell is this computer."];
        return;
    }
    for (int i = 0; i < count; ++i)
        if (xs[i] == x && ys[i] == y) {
            selected = i;
            [nameField setStringValue:names[i]];
            [self showUnplaced];
            [self setNeedsDisplay:YES];
            return;
        }
    NSString *name = [[nameField stringValue]
                      stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    if (!valid_name(name)) {
        [message setStringValue:@"Type a client name first: 1-32 of A-Z a-z 0-9 . _ -"];
        return;
    }
    int i = [self find:name];
    if (i < 0) {
        if (count == SCREENS) {
            [message setStringValue:@"Too many screens."];
            return;
        }
        i = count++;
        names[i] = [name copy];
    }
    xs[i] = x, ys[i] = y, selected = i;
    [unplaced removeObject:name];
    [self showUnplaced];
    [self relayout];
}

- (void)removeSelected:(id)sender
{
    (void)sender;
    if (selected < 0) {
        [message setStringValue:@"Click a screen to select it first."];
        return;
    }
    [names[selected] release];
    --count;
    names[selected] = names[count], xs[selected] = xs[count], ys[selected] = ys[count];
    selected = -1;
    [self showUnplaced];
    [self relayout];
}

- (void)clear
{
    for (int i = 0; i < count; ++i)
        [names[i] release];
    count = 0, selected = -1;
    [loaded removeAllObjects];
}

/* One `screen = NAME X Y` value from `saakvm config`. */
- (void)load:(NSString *)value
{
    NSArray *f = [value componentsSeparatedByString:@" "];
    if ([f count] != 3 || count == SCREENS)
        return;
    names[count] = [[f objectAtIndex:0] copy];
    xs[count] = [[f objectAtIndex:1] intValue], ys[count] = [[f objectAtIndex:2] intValue];
    [loaded setObject:[NSString stringWithFormat:@"%d %d", xs[count], ys[count]] forKey:names[count]];
    ++count;
}

/* The layout on disk is now the one in `saakvm config`'s output; the one shown stays, so the
   next save undoes the difference. */
- (void)replaced:(NSString *)config
{
    [loaded removeAllObjects];
    for (NSString *row in [config componentsSeparatedByString:@"\n"]) {
        NSArray *f = [row componentsSeparatedByString:@" "];
        if ([f count] == 5 && [row hasPrefix:@"screen = "])
            [loaded setObject:[NSString stringWithFormat:@"%@ %@", [f objectAtIndex:3], [f objectAtIndex:4]]
                       forKey:[f objectAtIndex:2]];
    }
}

/* Removes first, then places: dropping every moved screen before re-placing
   it lets screens swap cells without tripping the core's one-per-cell check.
   Only changes are sent; restating a big layout overflows the core's option limit. */
- (void)addArguments:(NSMutableArray *)args
{
    for (NSString *name in loaded) {
        int i = [self find:name];
        if (i < 0 || ![[loaded objectForKey:name] isEqualToString:
                       [NSString stringWithFormat:@"%d %d", xs[i], ys[i]]]) {
            [args addObject:@"-s"];
            [args addObject:name];
        }
    }
    for (int i = 0; i < count; ++i) {
        NSString *where = [NSString stringWithFormat:@"%d %d", xs[i], ys[i]];
        if ([where isEqualToString:[loaded objectForKey:names[i]]])
            continue;
        [args addObject:@"-s"];
        [args addObject:[NSString stringWithFormat:@"%@ %@", names[i], where]];
    }
}

- (void)showUnplaced
{
    [message setStringValue:![unplaced count] ? @"" : [@"Connected, not placed: " stringByAppendingString:
                             [[unplaced allObjects] componentsJoinedByString:@" "]]];
}

/* Tracks the server's status lines to mark connected screens and the pointer. */
- (void)status:(NSString *)status
{
    NSArray *f = [status componentsSeparatedByString:@" "];
    if ([f count] >= 3 && [[f objectAtIndex:0] isEqualToString:@"pointer"]) {
        [pointer release];
        pointer = [[f objectAtIndex:2] copy];
    } else if ([f count] >= 3 && [[f objectAtIndex:0] isEqualToString:@"client"]) {
        NSString *name = [f objectAtIndex:1], *verb = [f objectAtIndex:2];
        if ([verb isEqualToString:@"connected"]) {
            if ([status hasSuffix:@", not placed"]) {
                [unplaced addObject:name];
                [self showUnplaced];
            } else {
                [connected addObject:name];
            }
        } else if ([verb isEqualToString:@"left"]) {
            [connected removeObject:name];
            if ([unplaced member:name]) {
                [unplaced removeObject:name];
                [self showUnplaced];
            }
        } else {
            return;
        }
    } else {
        return;
    }
    [self setNeedsDisplay:YES];
}

- (void)clearMarks
{
    [connected removeAllObjects];
    [unplaced removeAllObjects];
    [pointer release];
    pointer = nil;
    [self setNeedsDisplay:YES];
}

- (BOOL)accessibilityIsIgnored
{
    return NO;
}

- (NSArray *)accessibilityAttributeNames
{
    NSArray *names_ = [super accessibilityAttributeNames];
    return [names_ containsObject:NSAccessibilityDescriptionAttribute] ? names_ :
           [names_ arrayByAddingObject:NSAccessibilityDescriptionAttribute];
}

- (id)accessibilityAttributeValue:(NSString *)attribute
{
    if ([attribute isEqualToString:NSAccessibilityRoleAttribute])
        return NSAccessibilityGroupRole;
    if ([attribute isEqualToString:NSAccessibilityDescriptionAttribute])
        return [NSString stringWithFormat:@"screen layout, columns %d to %d, rows %d to %d",
                minX, minX + cols - 1, minY, minY + rows - 1];
    if ([attribute isEqualToString:NSAccessibilityChildrenAttribute]) {
        NSMutableArray *cells = [NSMutableArray arrayWithCapacity:(NSUInteger)(cols * rows)];
        for (int y = minY; y < minY + rows; ++y)
            for (int x = minX; x < minX + cols; ++x) {
                LayoutCell *c = [[LayoutCell alloc] initWithView:self x:x y:y];
                [cells addObject:c];
                [c release];
            }
        return cells;
    }
    return [super accessibilityAttributeValue:attribute];
}

- (id)accessibilityHitTest:(NSPoint)point
{
    NSPoint p = [self convertPoint:[[self window] convertScreenToBase:point] fromView:nil];
    int x = minX + (int)floor(p.x / cell), y = minY + (int)floor(p.y / cell);
    if (x < minX || y < minY || x >= minX + cols || y >= minY + rows)
        return [super accessibilityHitTest:point];
    return [[[LayoutCell alloc] initWithView:self x:x y:y] autorelease];
}

@end

@interface Controller : NSObject {
    NSStatusItem *item;
    NSMenuItem *statusLine, *toggleItem;
    NSWindow *window;
    NSPopUpButton *mode, *toggleKey, *quitKey;
    NSTextField *peer, *clientName, *listen, *keyPath, *message;
    LayoutView *layout;
    NSTask *core;
    NSFileHandle *coreErr;
    NSMutableData *coreLine;  /* stderr bytes after the last newline */
    NSString *onDisk;         /* read_config() at the last load or save */
}
@end

@implementation Controller

- (NSTextField *)label:(NSString *)text at:(NSRect)frame in:(NSView *)view
{
    NSTextField *field = [[NSTextField alloc] initWithFrame:frame];
    [field setStringValue:text];
    [field setEditable:NO];
    [field setBordered:NO];
    [field setDrawsBackground:NO];
    [view addSubview:field];
    [field release];
    return field;
}

- (NSTextField *)field:(NSRect)frame in:(NSView *)view
{
    NSTextField *field = [[NSTextField alloc] initWithFrame:frame];
    [view addSubview:field];
    [field release];
    return field;
}

- (NSPopUpButton *)popup:(NSArray *)titles at:(NSRect)frame in:(NSView *)view
{
    NSPopUpButton *button = [[NSPopUpButton alloc] initWithFrame:frame pullsDown:NO];
    [button addItemsWithTitles:titles];
    [view addSubview:button];
    [button release];
    return button;
}

- (NSButton *)button:(NSString *)title action:(SEL)action at:(NSRect)frame in:(NSView *)view
{
    NSButton *button = [[NSButton alloc] initWithFrame:frame];
    [button setTitle:title];
    [button setBezelStyle:NSRoundedBezelStyle];
    [button setTarget:self];
    [button setAction:action];
    [view addSubview:button];
    [button release];
    return button;
}

- (void)setStatus:(NSString *)text
{
    [statusLine setTitle:text];
    [item setTitle:core ? @"KVM●" : @"KVM"];
    [toggleItem setTitle:core ? @"Stop" : @"Start"];
}

- (NSString *)defaultKey
{
    NSString *base = [[[NSProcessInfo processInfo] environment] objectForKey:@"XDG_CONFIG_HOME"];
    if (![base hasPrefix:@"/"])
        base = [NSHomeDirectory() stringByAppendingPathComponent:@".config"];
    return [base stringByAppendingPathComponent:@"saakvm/pair.key"];
}

/* Fills the form from `saakvm config`; a missing file leaves the defaults. */
- (void)loadForm
{
    [mode selectItemWithTitle:@"server"];
    [peer setStringValue:@""];
    [listen setStringValue:@"24801"];
    [keyPath setStringValue:[self defaultKey]];
    [toggleKey selectItemWithTitle:@"f8"];
    [quitKey selectItemWithTitle:@"f12"];
    [clientName setStringValue:@""];
    [layout clear];
    NSString *out = nil, *err = nil;
    int failed = run_core([NSArray arrayWithObject:@"config"], &out, &err) != 0;
    [onDisk release];
    onDisk = [printed(out, err) retain];
    if (!failed) {
        for (NSString *line in [out componentsSeparatedByString:@"\n"]) {
            NSRange eq = [line rangeOfString:@" = "];
            if (eq.location == NSNotFound)
                continue;
            NSString *name = [line substringToIndex:eq.location];
            NSString *value = [line substringFromIndex:NSMaxRange(eq)];
            if ([name isEqualToString:@"mode"])
                [mode selectItemWithTitle:value];
            else if ([name isEqualToString:@"connect"])
                [peer setStringValue:value];
            else if ([name isEqualToString:@"listen"])
                [listen setStringValue:value];
            else if ([name isEqualToString:@"key"])
                [keyPath setStringValue:value];
            else if ([name isEqualToString:@"toggle_key"])
                [toggleKey selectItemWithTitle:value];
            else if ([name isEqualToString:@"quit_key"])
                [quitKey selectItemWithTitle:value];
            else if ([name isEqualToString:@"name"])
                [clientName setStringValue:value];
            else if ([name isEqualToString:@"screen"])
                [layout load:value];
        }
    }
    [layout showUnplaced];  /* a running server's unplaced clients stay listed */
    if (failed)
        [message setStringValue:[err length] ? [[err componentsSeparatedByString:@"\n"] objectAtIndex:0]
                                             : @"Cannot read settings"];
    [layout relayout];
    [self modeChanged:nil];
}

/* Greys out what the chosen mode does not use; the layout stays editable in
   every mode because the config keeps it in every mode. */
- (void)modeChanged:(id)sender
{
    (void)sender;
    NSString *m = [mode titleOfSelectedItem];
    BOOL server = [m isEqualToString:@"server"], client = [m isEqualToString:@"client"];
    [peer setEnabled:client];
    [clientName setEnabled:client];
    [listen setEnabled:server];
}

- (void)buildWindow
{
    window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 460, 560)
                                         styleMask:NSTitledWindowMask | NSClosableWindowMask
                                           backing:NSBackingStoreBuffered defer:YES];
    [window setTitle:@"Saakvm"];
    [window setReleasedWhenClosed:NO];
    NSView *view = [window contentView];
    NSMutableArray *fkeys = [NSMutableArray array];
    for (int i = 1; i <= 20; ++i)
        [fkeys addObject:[NSString stringWithFormat:@"f%d", i]];
    CGFloat y = 520;
    [self label:@"Mode" at:NSMakeRect(20, y, 120, 20) in:view];
    mode = [self popup:[NSArray arrayWithObjects:@"server", @"client", nil]
                    at:NSMakeRect(150, y - 4, 150, 26) in:view];
    [mode setTarget:self];
    [mode setAction:@selector(modeChanged:)];
    y -= 34;
    [self label:@"Server" at:NSMakeRect(20, y, 120, 20) in:view];
    peer = [self field:NSMakeRect(150, y, 290, 22) in:view];
    [[peer cell] setPlaceholderString:@"host:24801"];
    y -= 34;
    [self label:@"Name (client)" at:NSMakeRect(20, y, 120, 20) in:view];
    clientName = [self field:NSMakeRect(150, y, 200, 22) in:view];
    [[clientName cell] setPlaceholderString:@"host name"];
    y -= 34;
    [self label:@"Listen port" at:NSMakeRect(20, y, 120, 20) in:view];
    listen = [self field:NSMakeRect(150, y, 80, 22) in:view];
    y -= 34;
    [self label:@"Pairing key" at:NSMakeRect(20, y, 120, 20) in:view];
    keyPath = [self field:NSMakeRect(150, y, 200, 22) in:view];
    [self button:@"New" action:@selector(generateKey:) at:NSMakeRect(356, y - 6, 90, 32) in:view];
    y -= 34;
    [self label:@"Toggle key" at:NSMakeRect(20, y, 120, 20) in:view];
    toggleKey = [self popup:fkeys at:NSMakeRect(150, y - 4, 80, 26) in:view];
    [self label:@"Quit key" at:NSMakeRect(250, y, 70, 20) in:view];
    [fkeys addObject:@"none"];
    quitKey = [self popup:fkeys at:NSMakeRect(320, y - 4, 80, 26) in:view];
    y -= 34;
    [self label:@"Client name" at:NSMakeRect(20, y, 120, 20) in:view];
    NSTextField *screenName = [self field:NSMakeRect(150, y, 200, 22) in:view];
    [[screenName cell] setPlaceholderString:@"type, then click a cell"];
    NSButton *remove = [self button:@"Remove" action:@selector(removeSelected:)
                                 at:NSMakeRect(356, y - 6, 90, 32) in:view];
    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(20, 96, 420, y - 108)];
    [scroll setHasHorizontalScroller:YES];
    [scroll setHasVerticalScroller:YES];
    [scroll setAutohidesScrollers:YES];
    [scroll setBorderType:NSBezelBorder];
    layout = [[LayoutView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
    [scroll setDocumentView:layout];
    [layout release];
    [view addSubview:scroll];
    [scroll release];
    [remove setTarget:layout];
    message = [self label:@"" at:NSMakeRect(20, 50, 420, 40) in:view];
    [message setTextColor:[NSColor redColor]];
    layout->nameField = screenName;
    layout->message = message;
    [self button:@"Save" action:@selector(save:) at:NSMakeRect(350, 12, 96, 32) in:view];
}

- (void)openSettings:(id)sender
{
    (void)sender;
    if (!window)
        [self buildWindow];
    [self loadForm];
    [window center];
    /* macOS 14 ignores activateIgnoringOtherApps:; -activate is its replacement. */
    if ([NSApp respondsToSelector:@selector(activate)])
        [NSApp performSelector:@selector(activate)];
    else
        [NSApp activateIgnoringOtherApps:YES];
    [window makeKeyAndOrderFront:nil];
}

- (void)generateKey:(id)sender
{
    (void)sender;
    NSString *path = [keyPath stringValue];
    if (![path length])
        path = [self defaultKey];
    [[NSFileManager defaultManager] createDirectoryAtPath:[path stringByDeletingLastPathComponent]
                              withIntermediateDirectories:YES
                                               attributes:[NSDictionary dictionaryWithObject:[NSNumber numberWithShort:0700]
                                                                                      forKey:NSFilePosixPermissions]
                                                    error:NULL];
    NSString *err = nil;
    if (run_core([NSArray arrayWithObjects:@"keygen", path, nil], NULL, &err) == 0) {
        [keyPath setStringValue:path];
        [message setStringValue:@"New key written. Copy it to the other machine over a trusted channel."];
    } else {
        [message setStringValue:[err length] ? err : @"Cannot create key (does the file exist already?)"];
    }
}

- (BOOL)save:(id)sender
{
    (void)sender;
    NSMutableArray *args = [NSMutableArray arrayWithObjects:@"config", @"-w",
        @"-m", [mode titleOfSelectedItem], @"-k", [keyPath stringValue],
        @"-t", [toggleKey titleOfSelectedItem], @"-q", [quitKey titleOfSelectedItem], nil];
    NSString *m = [mode titleOfSelectedItem];
    if ([m isEqualToString:@"client"]) {
        [args addObject:@"-c"];
        [args addObject:[peer stringValue]];
    } else {
        [args addObject:@"-l"];
        [args addObject:[listen stringValue]];
    }
    [args addObject:@"-n"];
    [args addObject:[clientName stringValue]];
    [layout addArguments:args];
    NSString *out = nil, *err = nil;
    run_core([NSArray arrayWithObject:@"config"], &out, &err);
    NSString *now = printed(out, err);
    if (![now isEqualToString:onDisk]) {  /* never silently overwrite a change from the shell */
        [onDisk release];
        onDisk = [now retain];
        [layout replaced:out];
        [message setStringValue:@"Changed outside this window. Save again to overwrite."];
        return NO;
    }
    if (run_core(args, &out, &err) != 0) {
        [message setStringValue:[err length] ? err : @"Cannot save settings"];
        return NO;
    }
    [onDisk release];
    onDisk = [printed(out, err) retain];  /* -w prints what it wrote, as `config` would */
    [window orderOut:nil];
    if (core) {
        [self stop];
        [self start];
    }
    return YES;
}

- (void)coreOutput:(NSNotification *)note
{
    NSData *data = [[note userInfo] objectForKey:NSFileHandleNotificationDataItem];
    BOOL end = ![data length];
    [coreLine appendData:data];
    /* Reads split lines anywhere, even inside a UTF-8 sequence: only whole lines are shown. */
    const char *bytes = [coreLine bytes];
    NSUInteger n = [coreLine length];
    while (n && bytes[n - 1] != '\n')
        --n;
    if (end || [coreLine length] > 4096)
        n = [coreLine length];
    if (n) {
        NSString *text = [[[NSString alloc] initWithBytes:bytes length:n encoding:NSUTF8StringEncoding] autorelease];
        NSArray *lines = [[(text ? text : @"") stringByTrimmingCharactersInSet:[NSCharacterSet newlineCharacterSet]]
                          componentsSeparatedByString:@"\n"];
        for (NSString *line in lines)
            [layout status:line];
        if ([[lines lastObject] length])
            [self setStatus:[lines lastObject]];
        [coreLine replaceBytesInRange:NSMakeRange(0, n) withBytes:NULL length:0];
    }
    /* End of stderr, not task termination, ends the run: the exit notice can
       otherwise arrive before the last error line is read. */
    if (end)
        [self coreEnded];
    else
        [[note object] readInBackgroundAndNotify];
}

- (void)coreEnded
{
    if (!core)
        return;
    /* Detach first: waiting spins the run loop, and a stderr EOF delivered
       there must not end the same task again. */
    NSTask *task = core;
    core = nil;
    [[NSNotificationCenter defaultCenter] removeObserver:self name:nil object:coreErr];
    [coreErr release];
    coreErr = nil;
    [coreLine setLength:0];
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:2];
    while ([task isRunning] && [limit timeIntervalSinceNow] > 0)
        [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                 beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    if ([task isRunning])
        kill([task processIdentifier], SIGKILL);
    [task waitUntilExit];
    int status = [task terminationStatus];
    [task release];
    NSString *last = [[[statusLine title] retain] autorelease];
    [layout clearMarks];
    if (!status)
        [self setStatus:@"Stopped"];
    else if ([last isEqualToString:@"Running"])
        [self setStatus:[NSString stringWithFormat:@"Stopped (exit %d)", status]];
    else
        [self setStatus:[NSString stringWithFormat:@"Stopped: %@", last]];
}

- (void)start
{
    NSString *err = nil;
    if (run_core([NSArray arrayWithObject:@"config"], NULL, &err) != 0) {
        [self openSettings:nil];
        [message setStringValue:[err length] ? err : @"Settings are incomplete"];
        return;
    }
    if (!window)
        [self buildWindow];  /* the layout view tracks status lines even while hidden */
    NSPipe *pipe = [NSPipe pipe];
    core = [[NSTask alloc] init];
    [core setLaunchPath:core_path()];
    [core setArguments:[NSArray arrayWithObject:@"run"]];
    /* The core exits when this pid dies, so a crashed GUI never leaves input grabbed. */
    NSMutableDictionary *env = [[[[NSProcessInfo processInfo] environment] mutableCopy] autorelease];
    [env setObject:[NSString stringWithFormat:@"%d", (int)getpid()] forKey:@"SAAKVM_PARENT"];
    [core setEnvironment:env];
    [core setStandardError:pipe];
    [core setStandardOutput:[NSFileHandle fileHandleWithNullDevice]];
    coreErr = [[pipe fileHandleForReading] retain];
    if (!coreLine)
        coreLine = [[NSMutableData alloc] init];
    [coreLine setLength:0];
    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    [center addObserver:self selector:@selector(coreOutput:)
                   name:NSFileHandleReadCompletionNotification object:coreErr];
    @try {
        [core launch];
    } @catch (NSException *exception) {
        [center removeObserver:self];
        [coreErr release];
        coreErr = nil;
        [core release];
        core = nil;
        [self setStatus:[exception reason]];
        return;
    }
    [coreErr readInBackgroundAndNotify];
    [self setStatus:@"Running"];
}

/* SIGTERM lets the core release held input and wipe keys before exit. */
- (void)stop
{
    if (!core)
        return;
    [core terminate];
    [self coreEnded];
}

- (void)toggle:(id)sender
{
    (void)sender;
    if (core)
        [self stop];
    else
        [self start];
}

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
    (void)note;
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Saakvm"];
    [menu setAutoenablesItems:NO];
    statusLine = [menu addItemWithTitle:@"Stopped" action:NULL keyEquivalent:@""];
    [statusLine setEnabled:NO];
    [menu addItem:[NSMenuItem separatorItem]];
    toggleItem = [menu addItemWithTitle:@"Start" action:@selector(toggle:) keyEquivalent:@""];
    [[menu addItemWithTitle:@"Settings…" action:@selector(openSettings:) keyEquivalent:@","] setTarget:self];
    [menu addItem:[NSMenuItem separatorItem]];
    [[menu addItemWithTitle:@"Quit Saakvm" action:@selector(terminate:) keyEquivalent:@"q"] setTarget:NSApp];
    [toggleItem setTarget:self];
    item = [[[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength] retain];
    [item setHighlightMode:YES];
    [item setMenu:menu];
    [menu release];
    [self setStatus:@"Stopped"];
    if (run_core([NSArray arrayWithObject:@"config"], NULL, NULL) != 0)
        [self openSettings:nil];
}

/* Opening the app again shows the settings, also when the menu bar hides the icon. */
- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)visible
{
    (void)app;
    (void)visible;
    [self openSettings:nil];
    return NO;
}

- (void)applicationWillTerminate:(NSNotification *)note
{
    (void)note;
    [self stop];
}

@end

int main(void)
{
    NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
    NSApplication *app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
    Controller *controller = [[Controller alloc] init];
    [app setDelegate:(id)controller];
    [app run];
    [controller release];
    [pool release];
    return 0;
}
