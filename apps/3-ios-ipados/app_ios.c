/* aer ai for iPhone and iPad, in C17: UIKit through the Objective-C runtime, drawing through
 * CoreGraphics/CoreText (cg_canvas.c), the portable UI core in companion mode (src/ui). The
 * device token lives in the iOS keychain; nothing else is stored. */
#include "ui/cg_canvas.h"
#include "aer_ai/aer_ai.h"
#include <objc/message.h>
#include <objc/runtime.h>
#include <CoreGraphics/CoreGraphics.h>
#include <Security/Security.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define C(n) ((id)objc_getClass(n))
#define S(n) sel_registerName(n)
#define MSG(T, ...) ((T)objc_msgSend)(__VA_ARGS__)
typedef struct { double top, left, bottom, right; } insets;
extern CGContextRef UIGraphicsGetCurrentContext(void);
extern int UIApplicationMain(int argc, char *argv[], id principal, id delegate);

static id str(const char *s) { return MSG(id (*)(id, SEL, const char *), C("NSString"), S("stringWithUTF8String:"), s); }
static const char *cstr(id s) { return s ? MSG(const char *(*)(id, SEL), s, S("UTF8String")) : ""; }

static aa_ui *g_ui;
static aa_cg *g_cg;
static id g_view;
static double g_kb;          /* on-screen keyboard height over the view */
static aa_ui_watch g_watch;
static bool g_watching, g_dark;
static double g_touch_y, g_touch_x, g_pinch_d; static bool g_scrolling, g_pinching; /* g_pinch_d: finger distance at the last pinch step */

/* ---- keychain: one generic-password item holding "url\ntoken" ---- */
static CFMutableDictionaryRef kc_query(void) {
    CFMutableDictionaryRef q = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(q, kSecAttrService, CFSTR("dev.aer.ai"));
    CFDictionarySetValue(q, kSecAttrAccount, CFSTR("paired-host"));
    return q;
}
static bool kc_load(char *url, size_t un, char *tok, size_t tn) {
    CFMutableDictionaryRef q = kc_query();
    CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
    CFTypeRef out = NULL;
    OSStatus st = SecItemCopyMatching(q, &out);
    CFRelease(q);
    if (st != errSecSuccess || !out) return false;
    char buf[400] = { 0 }; CFIndex n = CFDataGetLength(out);
    if (n > 0 && n < (CFIndex)sizeof buf) memcpy(buf, CFDataGetBytePtr(out), (size_t)n);
    CFRelease(out);
    char *nl = strchr(buf, '\n'); if (!nl) return false;
    *nl = 0; snprintf(url, un, "%s", buf); snprintf(tok, tn, "%s", nl + 1);
    memset(buf, 0, sizeof buf);
    return url[0] && tok[0];
}
static void kc_save(void *ctx, const char *url, const char *tok) {
    (void)ctx;
    char buf[400]; int n = snprintf(buf, sizeof buf, "%s\n%s", url, tok);
    CFMutableDictionaryRef q = kc_query();
    SecItemDelete(q);
    CFDataRef d = CFDataCreate(NULL, (const UInt8 *)buf, n);
    CFDictionarySetValue(q, kSecValueData, d);
    CFDictionarySetValue(q, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly); /* never in backups or on other devices */
    SecItemAdd(q, NULL);
    CFRelease(d); CFRelease(q);
    memset(buf, 0, sizeof buf);
    /* start push updates now that a host is known */
    aa_ui_watch_target(g_ui, &g_watch);
}

static void open_web(const char *u) { /* F055: a forwarded port, in the browser */
    id ns = MSG(id (*)(id, SEL, const char *), (id)objc_getClass("NSString"), S("stringWithUTF8String:"), u);
    id url = ns ? MSG(id (*)(id, SEL, id), (id)objc_getClass("NSURL"), S("URLWithString:"), ns) : NULL;
    id app = MSG(id (*)(id, SEL), (id)objc_getClass("UIApplication"), S("sharedApplication"));
    id opts = MSG(id (*)(id, SEL), (id)objc_getClass("NSDictionary"), S("dictionary"));
    if (url && app) MSG(void (*)(id, SEL, id, id, id), app, S("openURL:options:completionHandler:"), url, opts, NULL);
}
static void redraw(void) { const char *ou = aa_ui_take_open_url(g_ui); if (ou) open_web(ou); MSG(void (*)(id, SEL), g_view, S("setNeedsDisplay")); }
static insets safe(void) { return MSG(insets (*)(id, SEL), g_view, S("safeAreaInsets")); }

static void draw_rect(id self, SEL _c, CGRect r) {
    (void)_c; (void)r;
    id tc = MSG(id (*)(id, SEL), self, S("traitCollection"));
    bool d = MSG(long (*)(id, SEL), tc, S("userInterfaceStyle")) == 2;
    g_dark = d; aa_ui_set_dark(g_ui, d); /* follow the system appearance on every frame */
    CGRect b = MSG(CGRect (*)(id, SEL), self, S("bounds"));
    insets in = safe();
    aa_ui_set_compact(g_ui, b.size.width < 700);
    CGContextRef ctx = UIGraphicsGetCurrentContext();
    aa_theme th; aa_theme_init(&th, g_dark);
    CGContextSetRGBFillColor(ctx, th.surface.r, th.surface.g, th.surface.b, 1); /* status bar area matches the title strip */
    CGContextFillRect(ctx, b);
    CGContextSaveGState(ctx);
    CGContextTranslateCTM(ctx, in.left, in.top);
    double h = b.size.height - in.top - (g_kb > in.bottom ? g_kb : in.bottom);
    aa_canvas cv; aa_cg_begin(g_cg, ctx, &cv);
    aa_ui_draw(g_ui, &cv, b.size.width - in.left - in.right, h);
    CGContextRestoreGState(ctx);
}
static BOOL yes(id self, SEL _c) { (void)self; (void)_c; return YES; }
static CGPoint touch_pt(id self, id touches) {
    id t = MSG(id (*)(id, SEL), touches, S("anyObject"));
    CGPoint p = MSG(CGPoint (*)(id, SEL, id), t, S("locationInView:"), self);
    insets in = safe(); p.x -= in.left; p.y -= in.top;
    return p;
}
/* F012 two fingers: their middle and distance; false unless exactly two touch the view */
static bool two_pts(id self, id ev, double *mx, double *my, double *d) {
    id all = MSG(id (*)(id, SEL), ev, S("allTouches")); if (!all || MSG(unsigned long (*)(id, SEL), all, S("count")) != 2) return false;
    id arr = MSG(id (*)(id, SEL), all, S("allObjects"));
    CGPoint a = MSG(CGPoint (*)(id, SEL, id), MSG(id (*)(id, SEL, unsigned long), arr, S("objectAtIndex:"), 0ul), S("locationInView:"), self);
    CGPoint b = MSG(CGPoint (*)(id, SEL, id), MSG(id (*)(id, SEL, unsigned long), arr, S("objectAtIndex:"), 1ul), S("locationInView:"), self);
    insets in = safe(); *mx = (a.x + b.x) / 2 - in.left; *my = (a.y + b.y) / 2 - in.top;
    double dx = a.x - b.x, dy = a.y - b.y; *d = dx * dx + dy * dy; *d = *d > 0 ? __builtin_sqrt(*d) : 0;
    return true;
}
static void keyboard_for_focus(id self) {
    if (aa_ui_input_focused(g_ui)) MSG(BOOL (*)(id, SEL), self, S("becomeFirstResponder"));
    else MSG(BOOL (*)(id, SEL), self, S("resignFirstResponder"));
}
static void t_began(id self, SEL _c, id touches, id ev) {
    (void)_c; double mx, my, d;
    if (two_pts(self, ev, &mx, &my, &d)) { g_pinching = true; g_pinch_d = d; g_scrolling = true; aa_ui_pointer(g_ui, AA_PTR_LEAVE, 0, 0); redraw(); return; } /* a second finger: no tap */
    if (g_pinching) return;
    CGPoint p = touch_pt(self, touches);
    g_touch_x = p.x; g_touch_y = p.y; g_scrolling = false;
    aa_ui_pointer(g_ui, AA_PTR_MOVE, p.x, p.y); /* pressed state shows like hover */
    aa_ui_pointer(g_ui, AA_PTR_DOWN, p.x, p.y);
    redraw();
}
static void t_moved(id self, SEL _c, id touches, id ev) {
    (void)_c; double mx, my, d;
    if (g_pinching) { if (two_pts(self, ev, &mx, &my, &d) && g_pinch_d > 1 && d > 1) { if (aa_ui_pinch(g_ui, d / g_pinch_d, mx, my)) redraw(); g_pinch_d = d; } return; }
    CGPoint p = touch_pt(self, touches);
    if (!g_scrolling) { aa_ui_pointer(g_ui, AA_PTR_MOVE, p.x, p.y); if (aa_ui_dragging(g_ui)) { redraw(); return; } } /* F012 a held tile follows the finger */
    double dy = p.y - g_touch_y;
    if (!g_scrolling && (dy > 8 || dy < -8)) { g_scrolling = true; aa_ui_pointer(g_ui, AA_PTR_LEAVE, 0, 0); }
    if (g_scrolling) { aa_ui_scroll(g_ui, g_touch_x, p.y, dy); g_touch_y = p.y; redraw(); }
}
static void t_ended(id self, SEL _c, id touches, id ev) {
    (void)_c;
    if (g_pinching) { /* over when the last finger lifts */
        if (MSG(unsigned long (*)(id, SEL), touches, S("count")) >= MSG(unsigned long (*)(id, SEL), MSG(id (*)(id, SEL), ev, S("allTouches")), S("count"))) { g_pinching = false; g_scrolling = false; }
        return;
    }
    CGPoint p = touch_pt(self, touches);
    if (!g_scrolling) { aa_ui_pointer(g_ui, AA_PTR_UP, p.x, p.y); keyboard_for_focus(self); }
    aa_ui_pointer(g_ui, AA_PTR_LEAVE, 0, 0);
    g_scrolling = false;
    redraw();
}
static void t_cancelled(id self, SEL _c, id touches, id ev) { (void)self; (void)_c; (void)touches; (void)ev; g_scrolling = false; g_pinching = false; aa_ui_pointer(g_ui, AA_PTR_LEAVE, 0, 0); redraw(); }
/* UIKeyInput */
static BOOL has_text(id self, SEL _c) { (void)self; (void)_c; return YES; }
static void insert_text(id self, SEL _c, id text) {
    (void)_c; const char *t = cstr(text);
    if (!strcmp(t, "\n")) { aa_ui_key(g_ui, AA_KEY_ENTER, 0); keyboard_for_focus(self); }
    else aa_ui_text(g_ui, t);
    redraw();
}
static void delete_backward(id self, SEL _c) { (void)self; (void)_c; aa_ui_key(g_ui, AA_KEY_BACKSPACE, 0); redraw(); }
/* F008 hardware keyboards (iPad, or a keyboard paired with an iPhone): Cmd/Ctrl shortcuts go to the shared
 * bindings; Escape and the arrows to the UI; everything else goes on to UIKit (typing arrives as insertText:) */
static bool press_one(id press) {
    id key = MSG(id (*)(id, SEL), press, S("key")); if (!key) return false; /* iOS 13.4+ */
    long flags = MSG(long (*)(id, SEL), key, S("modifierFlags"));
    long code = MSG(long (*)(id, SEL), key, S("keyCode"));
    int mods = (flags & (1L << 20) ? AA_MOD_CMD : 0) | (flags & (1L << 18) ? AA_MOD_CTRL : 0) | (flags & (1L << 17) ? AA_MOD_SHIFT : 0);
    if (code == 41) return aa_ui_key(g_ui, AA_KEY_ESCAPE, mods);               /* UIKeyboardHIDUsage values */
    if (code == 82) return aa_ui_key(g_ui, AA_KEY_UP, mods);
    if (code == 81) return aa_ui_key(g_ui, AA_KEY_DOWN, mods);
    if (code == 40 && (mods & (AA_MOD_CMD | AA_MOD_CTRL))) return aa_ui_key(g_ui, AA_KEY_ENTER, mods); /* plain Return arrives as insertText: */
    if (mods & (AA_MOD_CMD | AA_MOD_CTRL)) {
        const char *ch = cstr(MSG(id (*)(id, SEL), key, S("charactersIgnoringModifiers")));
        return ch && ch[0] && aa_ui_shortcut(g_ui, ch, mods);
    }
    return false;
}
static void presses_began(id self, SEL _c, id presses, id event) {
    id all = MSG(id (*)(id, SEL), presses, S("allObjects")); long n = MSG(long (*)(id, SEL), all, S("count"));
    bool used = false;
    for (long i = 0; i < n; i++) used |= press_one(MSG(id (*)(id, SEL, unsigned long), all, S("objectAtIndex:"), (unsigned long)i));
    if (used) { redraw(); return; }
    struct objc_super sup = { self, (Class)objc_getClass("UIView") };
    ((void (*)(struct objc_super *, SEL, id, id))objc_msgSendSuper)(&sup, _c, presses, event);
}
static id ax_label(id self, SEL _c) { (void)self; (void)_c; char b[1024]; aa_ui_describe(g_ui, b, sizeof b); return str(b); }
static void trait_changed(id self, SEL _c, id prev) {
    (void)prev; struct objc_super sup = { self, (Class)objc_getClass("UIView") };
    ((void (*)(struct objc_super *, SEL, id))objc_msgSendSuper)(&sup, _c, prev);
    redraw();
}
static void layout(id self, SEL _c) {
    struct objc_super sup = { self, (Class)objc_getClass("UIView") };
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _c);
    redraw();
}
static void kb_changed(id self, SEL _c, id note) {
    (void)self; (void)_c;
    id info = MSG(id (*)(id, SEL), note, S("userInfo"));
    id v = MSG(id (*)(id, SEL, id), info, S("objectForKey:"), str("UIKeyboardFrameEndUserInfoKey"));
    CGRect kr = MSG(CGRect (*)(id, SEL), v, S("CGRectValue"));
    CGRect vb = MSG(CGRect (*)(id, SEL), g_view, S("bounds"));
    id win = MSG(id (*)(id, SEL), g_view, S("window"));
    CGRect local = MSG(CGRect (*)(id, SEL, CGRect, id), g_view, S("convertRect:fromView:"), kr, win);
    double over = vb.size.height - local.origin.y;
    g_kb = over > 0 ? over : 0;
    redraw();
}

static void on_wake_main(void *ctx) { (void)ctx; aa_ui_refresh(g_ui); redraw(); }
static void on_wake(void *ctx) { dispatch_async_f(dispatch_get_main_queue(), ctx, on_wake_main); }
static void *watch_thread(void *a) {
    while (!g_watch.url[0]) { struct timespec t = { 0, 500000000 }; nanosleep(&t, NULL); } /* wait until paired */
    return aa_ui_watch_main(a);
}

static id load_view(id self, SEL _c) {
    (void)_c;
    Class vc = (Class)objc_getClass("AAView");
    CGRect fr = { { 0, 0 }, { 390, 844 } };
    g_view = MSG(id (*)(id, SEL, CGRect), MSG(id (*)(id, SEL), (id)vc, S("alloc")), S("initWithFrame:"), fr);
    MSG(void (*)(id, SEL, BOOL), g_view, S("setMultipleTouchEnabled:"), YES); /* F012 pinch; a second finger never taps */
    MSG(void (*)(id, SEL, id), self, S("setView:"), g_view);
    id nc = MSG(id (*)(id, SEL), C("NSNotificationCenter"), S("defaultCenter"));
    MSG(void (*)(id, SEL, id, SEL, id, id), nc, S("addObserver:selector:name:object:"), g_view, S("aaKeyboard:"), str("UIKeyboardWillChangeFrameNotification"), nil);
    return nil;
}
static BOOL did_finish(id self, SEL _c, id app, id opts) {
    (void)_c; (void)app; (void)opts;
    char url[160] = { 0 }, tok[128] = { 0 };
    bool have = kc_load(url, sizeof url, tok, sizeof tok);
    g_cg = aa_cg_new(15); /* phone reading size */
    g_ui = aa_ui_new_remote(have ? url : NULL, have ? tok : NULL, true, true, true, kc_save, NULL);
    { const char *home = getenv("HOME"); char cd[1024]; /* the app's own container: Library/Caches is private to it and may be purged by the system */
      if (home && snprintf(cd, sizeof cd, "%s/Library/Caches/aer-offline", home) < (int)sizeof cd) aa_ui_set_cache_dir(g_ui, cd); } /* F101 */
    memset(tok, 0, sizeof tok);
    id screen = MSG(id (*)(id, SEL), C("UIScreen"), S("mainScreen"));
    CGRect b = MSG(CGRect (*)(id, SEL), screen, S("bounds"));
    id win = MSG(id (*)(id, SEL, CGRect), MSG(id (*)(id, SEL), C("UIWindow"), S("alloc")), S("initWithFrame:"), b);
    id vc = MSG(id (*)(id, SEL), MSG(id (*)(id, SEL), (id)objc_getClass("AAViewController"), S("alloc")), S("init"));
    MSG(void (*)(id, SEL, id), win, S("setRootViewController:"), vc);
    MSG(void (*)(id, SEL), win, S("makeKeyAndVisible"));
    MSG(void (*)(id, SEL, id), self, S("setAaWindow:"), win);
    /* automation hook for simulators and device tests: the launcher (simctl/Xcode) may pass
     * "ADDR:PORT CODE"; a code is single use, so this grants nothing a typed code would not */
    const char *ap = getenv("AER_AI_PAIR");
    if (!have && ap && *ap) { aa_ui_text(g_ui, ap); aa_ui_key(g_ui, AA_KEY_ENTER, 0); }
    aa_ui_watch_target(g_ui, &g_watch);
    g_watch.wake = on_wake;
    if (!g_watching) { g_watching = true; pthread_t th; pthread_create(&th, NULL, watch_thread, &g_watch); pthread_detach(th); }
    return YES;
}
/* aerai://pair links (from scanning the host's QR with the camera) only fill the form */
static BOOL open_url(id self, SEL _c, id app, id url, id opts) {
    (void)self; (void)_c; (void)app; (void)opts;
    id str = MSG(id (*)(id, SEL), url, S("absoluteString"));
    const char *u = str ? MSG(const char *(*)(id, SEL), str, S("UTF8String")) : NULL;
    if (!u || !aa_ui_open_link(g_ui, u)) return NO;
    MSG(void (*)(id, SEL), g_view, S("setNeedsDisplay"));
    return YES;
}
static id g_win_keep;
static void set_window(id self, SEL _c, id w) { (void)self; (void)_c; g_win_keep = w; }

int main(int argc, char *argv[]) {
    Class vc = objc_allocateClassPair((Class)objc_getClass("UIView"), "AAView", 0);
    class_addMethod(vc, S("drawRect:"), (IMP)draw_rect, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    class_addMethod(vc, S("canBecomeFirstResponder"), (IMP)yes, "c@:");
    class_addMethod(vc, S("touchesBegan:withEvent:"), (IMP)t_began, "v@:@@");
    class_addMethod(vc, S("touchesMoved:withEvent:"), (IMP)t_moved, "v@:@@");
    class_addMethod(vc, S("touchesEnded:withEvent:"), (IMP)t_ended, "v@:@@");
    class_addMethod(vc, S("touchesCancelled:withEvent:"), (IMP)t_cancelled, "v@:@@");
    class_addMethod(vc, S("hasText"), (IMP)has_text, "c@:");
    class_addMethod(vc, S("insertText:"), (IMP)insert_text, "v@:@");
    class_addMethod(vc, S("deleteBackward"), (IMP)delete_backward, "v@:");
    class_addMethod(vc, S("pressesBegan:withEvent:"), (IMP)presses_began, "v@:@@");
    class_addMethod(vc, S("isAccessibilityElement"), (IMP)yes, "c@:");
    class_addMethod(vc, S("accessibilityLabel"), (IMP)ax_label, "@@:");
    class_addMethod(vc, S("traitCollectionDidChange:"), (IMP)trait_changed, "v@:@");
    class_addMethod(vc, S("layoutSubviews"), (IMP)layout, "v@:");
    class_addMethod(vc, S("aaKeyboard:"), (IMP)kb_changed, "v@:@");
    class_addProtocol(vc, objc_getProtocol("UIKeyInput"));
    objc_registerClassPair(vc);

    Class vcc = objc_allocateClassPair((Class)objc_getClass("UIViewController"), "AAViewController", 0);
    class_addMethod(vcc, S("loadView"), (IMP)load_view, "v@:");
    objc_registerClassPair(vcc);

    Class del = objc_allocateClassPair((Class)objc_getClass("UIResponder"), "AAAppDelegate", 0);
    class_addMethod(del, S("application:didFinishLaunchingWithOptions:"), (IMP)did_finish, "c@:@@");
    class_addMethod(del, S("setAaWindow:"), (IMP)set_window, "v@:@");
    class_addMethod(del, S("application:openURL:options:"), (IMP)open_url, "c@:@@@");
    class_addProtocol(del, objc_getProtocol("UIApplicationDelegate"));
    objc_registerClassPair(del);

    return UIApplicationMain(argc, argv, nil, str("AAAppDelegate"));
}
