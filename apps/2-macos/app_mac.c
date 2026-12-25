/* aer ai for macOS, in C17: AppKit is driven through the Objective-C runtime (objc_msgSend), drawing
 * through CoreGraphics/CoreText (cg_canvas.c). The UI itself is the portable core in src/ui. */
#include "ui/cg_canvas.h"
#include "aer_ai/aer_ai.h"
#include <objc/message.h>
#include <objc/runtime.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef id (*msg_id)(id, SEL);
#define C(n) ((id)objc_getClass(n))
#define S(n) sel_registerName(n)
#define MSG(T, ...) ((T)objc_msgSend)(__VA_ARGS__)
static id str(const char *s) { return MSG(id (*)(id, SEL, const char *), C("NSString"), S("stringWithUTF8String:"), s); }
static const char *cstr(id s) { return s ? MSG(const char *(*)(id, SEL), s, S("UTF8String")) : ""; }

static aa_ui *g_ui;
static aa_cg *g_cg;
static id g_view;
static bool g_dark;
static aa_ui_watch g_watch;

static bool sys_dark(void) {
    id app = MSG(id (*)(id, SEL), C("NSApplication"), S("sharedApplication"));
    id ap = MSG(id (*)(id, SEL), app, S("effectiveAppearance"));
    return strstr(cstr(MSG(id (*)(id, SEL), ap, S("name"))), "Dark") != NULL;
}
static void redraw(void) { MSG(void (*)(id, SEL, BOOL), g_view, S("setNeedsDisplay:"), YES); }

static void draw_rect(id self, SEL _c, CGRect r) {
    (void)_c; (void)r;
    bool d = sys_dark();
    if (d != g_dark) { g_dark = d; aa_ui_set_dark(g_ui, d); }
    id gc = MSG(id (*)(id, SEL), C("NSGraphicsContext"), S("currentContext"));
    CGContextRef ctx = MSG(CGContextRef (*)(id, SEL), gc, S("CGContext"));
    CGRect b = MSG(CGRect (*)(id, SEL), self, S("bounds"));
    aa_canvas cv; aa_cg_begin(g_cg, ctx, &cv);
    aa_ui_draw(g_ui, &cv, b.size.width, b.size.height);
}
static BOOL yes(id self, SEL _c) { (void)self; (void)_c; return YES; }
static CGPoint loc(id self, id ev) {
    CGPoint p = MSG(CGPoint (*)(id, SEL), ev, S("locationInWindow"));
    return MSG(CGPoint (*)(id, SEL, CGPoint, id), self, S("convertPoint:fromView:"), p, nil);
}
static void ptr(id self, id ev, aa_ptr k) {
    CGPoint p = loc(self, ev);
    unsigned long fl = MSG(unsigned long (*)(id, SEL), ev, S("modifierFlags"));
    aa_ui_set_pointer_mods(g_ui, (fl & (1ul << 17) ? AA_MOD_SHIFT : 0) | (fl & (1ul << 18) ? AA_MOD_CTRL : 0) | (fl & (1ul << 19) ? AA_MOD_ALT : 0) | (fl & (1ul << 20) ? AA_MOD_CMD : 0));
    if (aa_ui_pointer(g_ui, k, p.x, p.y)) redraw();
}
static void mouse_down(id self, SEL _c, id ev) { (void)_c; ptr(self, ev, AA_PTR_DOWN); }
static void mouse_up(id self, SEL _c, id ev) { (void)_c; ptr(self, ev, AA_PTR_UP); }
static void mouse_moved(id self, SEL _c, id ev) { (void)_c; ptr(self, ev, AA_PTR_MOVE); }
static void mouse_exited(id self, SEL _c, id ev) { (void)_c; (void)ev; (void)self; if (aa_ui_pointer(g_ui, AA_PTR_LEAVE, 0, 0)) redraw(); }
static void scroll(id self, SEL _c, id ev) {
    (void)_c; CGPoint p = loc(self, ev);
    double dy = MSG(double (*)(id, SEL), ev, S("scrollingDeltaY"));
    if (!MSG(BOOL (*)(id, SEL), ev, S("hasPreciseScrollingDeltas"))) dy *= 16;
    unsigned long fl = MSG(unsigned long (*)(id, SEL), ev, S("modifierFlags"));
    aa_ui_set_pointer_mods(g_ui, (fl & (1ul << 17) ? AA_MOD_SHIFT : 0) | (fl & (1ul << 18) ? AA_MOD_CTRL : 0) | (fl & (1ul << 19) ? AA_MOD_ALT : 0) | (fl & (1ul << 20) ? AA_MOD_CMD : 0));
    if (aa_ui_scroll(g_ui, p.x, p.y, dy)) redraw();
}
static void magnify(id self, SEL _c, id ev) { /* trackpad pinch */
    (void)_c; CGPoint p = loc(self, ev);
    double m = MSG(double (*)(id, SEL), ev, S("magnification"));
    if (aa_ui_pinch(g_ui, 1 + m, p.x, p.y)) redraw();
}
static void paste(void) {
    id pb = MSG(id (*)(id, SEL), C("NSPasteboard"), S("generalPasteboard"));
    id s = MSG(id (*)(id, SEL, id), pb, S("stringForType:"), str("public.utf8-plain-text"));
    if (s) aa_ui_text(g_ui, cstr(s));
}
static void copy_sel(void) { /* F072: the editor's selection to the general pasteboard */
    const char *p; size_t n; if (!aa_ui_selection(g_ui, &p, &n)) return;
    id s = MSG(id (*)(id, SEL), C("NSString"), S("alloc"));
    s = MSG(id (*)(id, SEL, const void *, unsigned long, unsigned long), s, S("initWithBytes:length:encoding:"), p, (unsigned long)n, 4ul); /* NSUTF8StringEncoding */
    if (!s) return;
    id pb = MSG(id (*)(id, SEL), C("NSPasteboard"), S("generalPasteboard"));
    MSG(long (*)(id, SEL), pb, S("clearContents"));
    MSG(BOOL (*)(id, SEL, id, id), pb, S("setString:forType:"), s, str("public.utf8-plain-text"));
    MSG(void (*)(id, SEL), s, S("release"));
}
static void key_down(id self, SEL _c, id ev) {
    (void)self; (void)_c;
    unsigned short code = MSG(unsigned short (*)(id, SEL), ev, S("keyCode"));
    unsigned long fl = MSG(unsigned long (*)(id, SEL), ev, S("modifierFlags"));
    int mods = (fl & (1ul << 17) ? AA_MOD_SHIFT : 0) | (fl & (1ul << 18) ? AA_MOD_CTRL : 0) | (fl & (1ul << 19) ? AA_MOD_ALT : 0) | (fl & (1ul << 20) ? AA_MOD_CMD : 0);
    static const struct { unsigned short c; aa_key k; } map[] = { { 36, AA_KEY_ENTER }, { 76, AA_KEY_ENTER }, { 51, AA_KEY_BACKSPACE }, { 117, AA_KEY_DELETE }, { 123, AA_KEY_LEFT },
        { 124, AA_KEY_RIGHT }, { 125, AA_KEY_DOWN }, { 126, AA_KEY_UP }, { 48, AA_KEY_TAB }, { 53, AA_KEY_ESCAPE }, { 115, AA_KEY_HOME }, { 119, AA_KEY_END }, { 116, AA_KEY_PAGEUP }, { 121, AA_KEY_PAGEDOWN } };
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (map[i].c == code) { if (aa_ui_key(g_ui, map[i].k, mods)) redraw(); return; }
    const char *t = cstr(MSG(id (*)(id, SEL), ev, S("characters")));
    if (mods & AA_MOD_CMD) {
        const char *ci = cstr(MSG(id (*)(id, SEL), ev, S("charactersIgnoringModifiers")));
        if (!strcmp(ci, "c") || !strcmp(ci, "x")) copy_sel(); /* before the UI cuts it */
        if (aa_ui_shortcut(g_ui, ci, mods)) { redraw(); return; }
        if (!strcmp(t, "v")) { paste(); redraw(); }
        else if (!strcmp(t, "q")) MSG(void (*)(id, SEL, id), MSG(id (*)(id, SEL), C("NSApplication"), S("sharedApplication")), S("terminate:"), nil);
        else if (!strcmp(t, "w")) MSG(void (*)(id, SEL, id), MSG(id (*)(id, SEL), self, S("window")), S("performClose:"), nil);
        return;
    }
    /* shortcut: plain key text, no IME composition (NSTextInputClient); needed for CJK input */
    if ((unsigned char)t[0] >= 0x20 && t[0] != 0x7f && !((unsigned char)t[0] == 0xEF && (unsigned char)t[1] == 0x9C)) { if (aa_ui_text(g_ui, t)) redraw(); }
}
static id ax_label(id self, SEL _c) { (void)self; (void)_c; char b[1024]; aa_ui_describe(g_ui, b, sizeof b); return str(b); }
static id ax_role(id self, SEL _c) { (void)self; (void)_c; return str("AXGroup"); }
static void update_tracking(id self, SEL _c) {
    struct objc_super sup = { self, (Class)objc_getClass("NSView") };
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _c);
    id areas = MSG(id (*)(id, SEL), self, S("trackingAreas"));
    unsigned long n = MSG(unsigned long (*)(id, SEL), areas, S("count"));
    for (unsigned long i = n; i-- > 0;) MSG(void (*)(id, SEL, id), self, S("removeTrackingArea:"), MSG(id (*)(id, SEL, unsigned long), areas, S("objectAtIndex:"), i));
    id ta = MSG(id (*)(id, SEL), C("NSTrackingArea"), S("alloc"));
    /* mouseEnteredAndExited | mouseMoved | activeInKeyWindow | inVisibleRect */
    ta = MSG(id (*)(id, SEL, CGRect, unsigned long, id, id), ta, S("initWithRect:options:owner:userInfo:"), CGRectZero, 0x01 | 0x02 | 0x20 | 0x200, self, nil);
    MSG(void (*)(id, SEL, id), self, S("addTrackingArea:"), ta);
}
static BOOL last_window(id self, SEL _c, id app) { (void)self; (void)_c; (void)app; return YES; }
/* F068 aerai:// links (registered in Info.plist): they only navigate; the UI refuses anything it does not know.
 * macOS delivers them once the run loop is going, after the window and UI exist. */
static void open_urls(id self, SEL _c, id app, id urls) {
    (void)self; (void)_c; (void)app;
    long n = MSG(long (*)(id, SEL), urls, S("count"));
    for (long i = 0; i < n && g_ui; i++) {
        id url = MSG(id (*)(id, SEL, unsigned long), urls, S("objectAtIndex:"), (unsigned long)i);
        id abs_ = MSG(id (*)(id, SEL), url, S("absoluteString"));
        const char *t = abs_ ? MSG(const char *(*)(id, SEL), abs_, S("UTF8String")) : NULL;
        if (t && strlen(t) < 2048) aa_ui_open_link(g_ui, t);
    }
    if (g_view) redraw();
}

static void on_wake_main(void *ctx) { (void)ctx; aa_ui_refresh(g_ui); redraw(); }
static void on_wake(void *ctx) { dispatch_async_f(dispatch_get_main_queue(), ctx, on_wake_main); }

static void add_menu(id app) {
    id bar = MSG(id (*)(id, SEL), MSG(id (*)(id, SEL), C("NSMenu"), S("alloc")), S("init"));
    id item = MSG(id (*)(id, SEL), MSG(id (*)(id, SEL), C("NSMenuItem"), S("alloc")), S("init"));
    MSG(void (*)(id, SEL, id), bar, S("addItem:"), item);
    id m = MSG(id (*)(id, SEL, id), MSG(id (*)(id, SEL), C("NSMenu"), S("alloc")), S("initWithTitle:"), str("aer ai"));
    id q = MSG(id (*)(id, SEL, id, SEL, id), MSG(id (*)(id, SEL), C("NSMenuItem"), S("alloc")), S("initWithTitle:action:keyEquivalent:"), str("Quit aer ai"), S("terminate:"), str("q"));
    MSG(void (*)(id, SEL, id), m, S("addItem:"), q);
    MSG(void (*)(id, SEL, id), item, S("setSubmenu:"), m);
    MSG(void (*)(id, SEL, id), app, S("setMainMenu:"), bar);
}

int main(int argc, char **argv) {
    const char *state = getenv("AER_AI_STATE"), *snap = NULL; bool compact = false; double sw = 1100, sh = 720;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--state") && i + 1 < argc) state = argv[++i];
        else if (!strcmp(argv[i], "--snapshot") && i + 1 < argc) snap = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%lfx%lf", &sw, &sh);
        else if (!strcmp(argv[i], "--compact")) compact = true;
    }
    if (snap) { /* headless: render one frame to PNG (tests, docs) */
        const char *th = getenv("AER_AI_THEME");
        aa_ui *u = aa_ui_new(state, !th || strcmp(th, "light"), compact, compact);
        if (!u) return 1;
        /* first frame lays out hit targets; actions given by --click x,y run against it */
        int r = aa_cg_snapshot(u, sw, sh, 2, snap);
        for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--click") && i + 1 < argc) {
            double x, y; if (sscanf(argv[++i], "%lf,%lf", &x, &y) == 2) { aa_ui_pointer(u, AA_PTR_DOWN, x, y); aa_ui_pointer(u, AA_PTR_UP, x, y); r = aa_cg_snapshot(u, sw, sh, 2, snap); }
        } else if (!strcmp(argv[i], "--shortcut") && i + 1 < argc) { aa_ui_shortcut(u, argv[++i], AA_MOD_CMD); r = aa_cg_snapshot(u, sw, sh, 2, snap);
        } else if (!strcmp(argv[i], "--type") && i + 1 < argc) { aa_ui_text(u, argv[++i]); r = aa_cg_snapshot(u, sw, sh, 2, snap);
        } else if (!strcmp(argv[i], "--link") && i + 1 < argc) { aa_ui_open_link(u, argv[++i]); r = aa_cg_snapshot(u, sw, sh, 2, snap);
        } else if (!strcmp(argv[i], "--move") && i + 1 < argc) { /* hover */
            double x, y; if (sscanf(argv[++i], "%lf,%lf", &x, &y) == 2) { aa_ui_pointer(u, AA_PTR_MOVE, x, y); r = aa_cg_snapshot(u, sw, sh, 2, snap); }
        } else if (!strcmp(argv[i], "--drag") && i + 1 < argc) { /* press at x1,y1, move in steps, release at x2,y2 (dividers, tiles) */
            double x1, y1, x2, y2;
            if (sscanf(argv[++i], "%lf,%lf,%lf,%lf", &x1, &y1, &x2, &y2) == 4) {
                aa_ui_pointer(u, AA_PTR_DOWN, x1, y1);
                for (int k = 1; k <= 8; k++) aa_ui_pointer(u, AA_PTR_MOVE, x1 + (x2 - x1) * k / 8, y1 + (y2 - y1) * k / 8);
                aa_ui_pointer(u, AA_PTR_UP, x2, y2); r = aa_cg_snapshot(u, sw, sh, 2, snap);
            }
        }
        if (getenv("AER_AI_DESCRIBE")) { char b[2048]; aa_ui_describe(u, b, sizeof b); puts(b); }
        aa_ui_free(u);
        return r ? 1 : 0;
    }

    id app = MSG(id (*)(id, SEL), C("NSApplication"), S("sharedApplication"));
    MSG(void (*)(id, SEL, long), app, S("setActivationPolicy:"), 0L);
    add_menu(app);

    Class del = objc_allocateClassPair((Class)objc_getClass("NSObject"), "AADelegate", 0);
    class_addMethod(del, S("applicationShouldTerminateAfterLastWindowClosed:"), (IMP)last_window, "c@:@");
    class_addMethod(del, S("application:openURLs:"), (IMP)open_urls, "v@:@@");
    objc_registerClassPair(del);
    MSG(void (*)(id, SEL, id), app, S("setDelegate:"), MSG(id (*)(id, SEL), MSG(id (*)(id, SEL), (id)del, S("alloc")), S("init")));

    Class vc = objc_allocateClassPair((Class)objc_getClass("NSView"), "AAView", 0);
    class_addMethod(vc, S("drawRect:"), (IMP)draw_rect, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    class_addMethod(vc, S("isFlipped"), (IMP)yes, "c@:");
    class_addMethod(vc, S("acceptsFirstResponder"), (IMP)yes, "c@:");
    class_addMethod(vc, S("acceptsFirstMouse:"), (IMP)yes, "c@:@");
    class_addMethod(vc, S("mouseDown:"), (IMP)mouse_down, "v@:@");
    class_addMethod(vc, S("mouseUp:"), (IMP)mouse_up, "v@:@");
    class_addMethod(vc, S("mouseMoved:"), (IMP)mouse_moved, "v@:@");
    class_addMethod(vc, S("mouseExited:"), (IMP)mouse_exited, "v@:@");
    class_addMethod(vc, S("scrollWheel:"), (IMP)scroll, "v@:@");
    class_addMethod(vc, S("magnifyWithEvent:"), (IMP)magnify, "v@:@");
    class_addMethod(vc, S("keyDown:"), (IMP)key_down, "v@:@");
    class_addMethod(vc, S("updateTrackingAreas"), (IMP)update_tracking, "v@:");
    class_addMethod(vc, S("isAccessibilityElement"), (IMP)yes, "c@:");
    class_addMethod(vc, S("accessibilityLabel"), (IMP)ax_label, "@@:");
    class_addMethod(vc, S("accessibilityRole"), (IMP)ax_role, "@@:");
    objc_registerClassPair(vc);

    g_dark = sys_dark();
    g_ui = aa_ui_new(state, g_dark, false, false);
    g_cg = aa_cg_new(13);
    if (!g_ui || !g_cg) { fprintf(stderr, "aer ai: out of memory\n"); return 1; }

    CGRect frame = { { 0, 0 }, { 1100, 720 } };
    unsigned long style = 1 | 2 | 4 | 8 | (1ul << 15); /* titled closable miniaturizable resizable fullSizeContentView */
    id win = MSG(id (*)(id, SEL), C("NSWindow"), S("alloc"));
    win = MSG(id (*)(id, SEL, CGRect, unsigned long, unsigned long, BOOL), win, S("initWithContentRect:styleMask:backing:defer:"), frame, style, 2ul, NO);
    MSG(void (*)(id, SEL, BOOL), win, S("setTitlebarAppearsTransparent:"), YES);
    MSG(void (*)(id, SEL, long), win, S("setTitleVisibility:"), 1L);
    MSG(void (*)(id, SEL, id), win, S("setTitle:"), str("aer ai"));
    MSG(void (*)(id, SEL, CGSize), win, S("setContentMinSize:"), (CGSize){ 560, 420 });
    MSG(void (*)(id, SEL, BOOL), win, S("setAcceptsMouseMovedEvents:"), YES);
    MSG(void (*)(id, SEL, id), win, S("setFrameAutosaveName:"), str("aer ai main"));
    g_view = MSG(id (*)(id, SEL, CGRect), MSG(id (*)(id, SEL), (id)vc, S("alloc")), S("initWithFrame:"), frame);
    MSG(void (*)(id, SEL, id), win, S("setContentView:"), g_view);
    MSG(void (*)(id, SEL, id), win, S("makeFirstResponder:"), g_view);
    MSG(void (*)(id, SEL, id), win, S("center"), nil);
    MSG(void (*)(id, SEL, id), win, S("makeKeyAndOrderFront:"), nil);
    MSG(void (*)(id, SEL, BOOL), app, S("activateIgnoringOtherApps:"), YES);

    g_watch = (aa_ui_watch){ .state_dir = state, .wake = on_wake };
    pthread_t th; pthread_create(&th, NULL, aa_ui_watch_main, &g_watch); pthread_detach(th);

    MSG(void (*)(id, SEL), app, S("run"));
    return 0;
}
