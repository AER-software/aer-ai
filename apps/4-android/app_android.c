/* aer ai for Android phones and tablets, in C17: a NativeActivity (no Java of our own), drawing
 * through the software canvas (sw_canvas.c, FreeType over the system's own fonts), the portable UI
 * core in companion mode (src/ui). Framework calls that have no C API (key characters, the keyboard,
 * light/dark, hiding overlays) go through JNI. There is no aerai:// link handler: any app can claim a
 * custom scheme and read the one-time code, so on Android the address and code are typed. The paired host's address and device token live in one file in the app's
 * private data folder (mode 0600, excluded from backups by the manifest); nothing else is stored. */
#include "ui/sw_canvas.h"
#include "aer_ai/aer_ai.h"
#include <android/api-level.h>
#include <android/configuration.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes" /* the NDK's header declares app_dummy() */
#include <android_native_app_glue.h>
#pragma GCC diagnostic pop
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "aer-ai", __VA_ARGS__)
enum { LOOPER_ID_WAKE = LOOPER_ID_USER };

typedef struct {
    struct android_app *app; JNIEnv *env;
    aa_ui *ui; aa_sw *sw; double scale;
    uint32_t *px; size_t npx;
    aa_ui_watch watch; bool watching;
    int wake_r, wake_w;
    bool have_window, dirty, kb_shown, scrolling, dark, pinching; double pinch_d; /* pinch_d: finger distance at the last pinch step */
    double tx, ty;
} app;
static app g;

/* ---- the paired host: "url\ntoken" in <internal data>/paired ---- */
static void paired_path(char *out, size_t n) { snprintf(out, n, "%s/paired", g.app->activity->internalDataPath); }
static bool paired_load(char *url, size_t un, char *tok, size_t tn) {
    char p[512]; paired_path(p, sizeof p);
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[400] = { 0 };
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    char *nl = r > 0 ? strchr(buf, '\n') : NULL;
    bool ok = false;
    if (nl) { *nl = 0; snprintf(url, un, "%s", buf); snprintf(tok, tn, "%s", nl + 1); ok = url[0] && tok[0]; }
    memset(buf, 0, sizeof buf);
    return ok;
}
static void paired_save(void *ctx, const char *url, const char *tok) {
    (void)ctx;
    char p[512], tmp[520], buf[400];
    paired_path(p, sizeof p); snprintf(tmp, sizeof tmp, "%s.new", p);
    int n = snprintf(buf, sizeof buf, "%s\n%s", url, tok);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && n > 0 && n < (int)sizeof buf && write(fd, buf, (size_t)n) == n && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    if (ok) ok = rename(tmp, p) == 0; else unlink(tmp);
    memset(buf, 0, sizeof buf);
    if (!ok) LOG("could not store the paired host: %s", strerror(errno));
    aa_ui_watch_target(g.ui, &g.watch); /* start push updates now that a host is known */
}

/* ---- JNI: the character a key makes, and the link the app was opened with ---- */
static uint32_t key_char(const AInputEvent *ev) {
    JNIEnv *e = g.env;
    jclass kc = (*e)->FindClass(e, "android/view/KeyEvent");
    if (!kc) { (*e)->ExceptionClear(e); return 0; }
    jmethodID ctor = (*e)->GetMethodID(e, kc, "<init>", "(JJIIII)V"), uc = (*e)->GetMethodID(e, kc, "getUnicodeChar", "(I)I");
    uint32_t ch = 0;
    if (ctor && uc) {
        jobject k = (*e)->NewObject(e, kc, ctor, (jlong)AKeyEvent_getDownTime(ev), (jlong)AKeyEvent_getEventTime(ev), (jint)AKeyEvent_getAction(ev),
                                    (jint)AKeyEvent_getKeyCode(ev), (jint)AKeyEvent_getRepeatCount(ev), (jint)AKeyEvent_getMetaState(ev));
        if (k) { jint c = (*e)->CallIntMethod(e, k, uc, (jint)AKeyEvent_getMetaState(ev)); if (c > 0) ch = (uint32_t)c; (*e)->DeleteLocalRef(e, k); }
    }
    if ((*e)->ExceptionCheck(e)) { (*e)->ExceptionClear(e); ch = 0; }
    (*e)->DeleteLocalRef(e, kc);
    return ch;
}
/* the on-screen keyboard, through InputMethodManager on the window's decor view (the NDK call is ignored on
 * recent Android); typed characters then arrive as key events */
static void soft_kb(bool show) {
    JNIEnv *e = g.env; jobject act = g.app->activity->clazz;
    jclass ac = (*e)->GetObjectClass(e, act);
    jmethodID gs = (*e)->GetMethodID(e, ac, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jmethodID gw = (*e)->GetMethodID(e, ac, "getWindow", "()Landroid/view/Window;");
    jstring name = (*e)->NewStringUTF(e, "input_method");
    jobject imm = gs && name ? (*e)->CallObjectMethod(e, act, gs, name) : NULL;
    jobject win = gw ? (*e)->CallObjectMethod(e, act, gw) : NULL;
    if (imm && win) {
        jclass wc = (*e)->GetObjectClass(e, win), ic = (*e)->GetObjectClass(e, imm);
        jmethodID gd = (*e)->GetMethodID(e, wc, "getDecorView", "()Landroid/view/View;");
        jobject dv = gd ? (*e)->CallObjectMethod(e, win, gd) : NULL;
        if (dv && show) {
            jmethodID ss = (*e)->GetMethodID(e, ic, "showSoftInput", "(Landroid/view/View;I)Z");
            if (ss) (*e)->CallBooleanMethod(e, imm, ss, dv, (jint)0);
        } else if (dv) {
            jclass vc = (*e)->GetObjectClass(e, dv);
            jmethodID gt = (*e)->GetMethodID(e, vc, "getWindowToken", "()Landroid/os/IBinder;");
            jobject tok = gt ? (*e)->CallObjectMethod(e, dv, gt) : NULL;
            jmethodID hs = (*e)->GetMethodID(e, ic, "hideSoftInputFromWindow", "(Landroid/os/IBinder;I)Z");
            if (tok && hs) (*e)->CallBooleanMethod(e, imm, hs, tok, (jint)0);
            if (tok) (*e)->DeleteLocalRef(e, tok);
            (*e)->DeleteLocalRef(e, vc);
        }
        if (dv) (*e)->DeleteLocalRef(e, dv);
        (*e)->DeleteLocalRef(e, wc); (*e)->DeleteLocalRef(e, ic);
    }
    if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
    if (imm) (*e)->DeleteLocalRef(e, imm);
    if (win) (*e)->DeleteLocalRef(e, win);
    if (name) (*e)->DeleteLocalRef(e, name);
    (*e)->DeleteLocalRef(e, ac);
}
/* Android 12+: other apps' overlay windows are hidden while aer ai is in front */
static void hide_overlays(void) {
    if (android_get_device_api_level() < 31) return;
    JNIEnv *e = g.env; jobject act = g.app->activity->clazz;
    jclass ac = (*e)->GetObjectClass(e, act);
    jmethodID gw = (*e)->GetMethodID(e, ac, "getWindow", "()Landroid/view/Window;");
    jobject win = gw ? (*e)->CallObjectMethod(e, act, gw) : NULL;
    if (win) {
        jclass wc = (*e)->GetObjectClass(e, win);
        jmethodID ho = (*e)->GetMethodID(e, wc, "setHideOverlayWindows", "(Z)V");
        if (ho) (*e)->CallVoidMethod(e, win, ho, JNI_TRUE);
        (*e)->DeleteLocalRef(e, wc); (*e)->DeleteLocalRef(e, win);
    }
    if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
    (*e)->DeleteLocalRef(e, ac);
}
/* light or dark from the activity's live configuration (the native copy misses a switch while running) */
static bool night(void) {
    JNIEnv *e = g.env; jobject act = g.app->activity->clazz;
    jclass ac = (*e)->GetObjectClass(e, act);
    jmethodID gr = (*e)->GetMethodID(e, ac, "getResources", "()Landroid/content/res/Resources;");
    jobject res = gr ? (*e)->CallObjectMethod(e, act, gr) : NULL;
    int mode = -1;
    if (res) {
        jclass rc = (*e)->GetObjectClass(e, res);
        jmethodID gc = (*e)->GetMethodID(e, rc, "getConfiguration", "()Landroid/content/res/Configuration;");
        jobject cf = gc ? (*e)->CallObjectMethod(e, res, gc) : NULL;
        if (cf) {
            jclass cc = (*e)->GetObjectClass(e, cf);
            jfieldID um = (*e)->GetFieldID(e, cc, "uiMode", "I");
            if (um) mode = (*e)->GetIntField(e, cf, um) & 0x30; /* UI_MODE_NIGHT_MASK */
            (*e)->DeleteLocalRef(e, cc); (*e)->DeleteLocalRef(e, cf);
        }
        (*e)->DeleteLocalRef(e, rc); (*e)->DeleteLocalRef(e, res);
    }
    if ((*e)->ExceptionCheck(e)) { (*e)->ExceptionClear(e); mode = -1; }
    (*e)->DeleteLocalRef(e, ac);
    if (mode < 0) return AConfiguration_getUiModeNight(g.app->config) != ACONFIGURATION_UI_MODE_NIGHT_NO;
    return mode != 0x10; /* anything but UI_MODE_NIGHT_NO is dark, the app's default */
}

/* ---- drawing: the UI fills the content rectangle (below the status bar, above the keyboard) ---- */
static void open_web(const char *u) { /* F055: a forwarded port, in the browser (ACTION_VIEW) */
    JNIEnv *e = g.env; jobject act = g.app->activity->clazz;
    jclass uc = (*e)->FindClass(e, "android/net/Uri"), ic = (*e)->FindClass(e, "android/content/Intent");
    jmethodID parse = uc ? (*e)->GetStaticMethodID(e, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;") : NULL;
    jmethodID mk = ic ? (*e)->GetMethodID(e, ic, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V") : NULL;
    jstring js = (*e)->NewStringUTF(e, u), av = (*e)->NewStringUTF(e, "android.intent.action.VIEW");
    jobject uri = parse ? (*e)->CallStaticObjectMethod(e, uc, parse, js) : NULL;
    jobject it = mk && uri ? (*e)->NewObject(e, ic, mk, av, uri) : NULL;
    jclass ac = (*e)->GetObjectClass(e, act);
    jmethodID sa = (*e)->GetMethodID(e, ac, "startActivity", "(Landroid/content/Intent;)V");
    if (it && sa) (*e)->CallVoidMethod(e, act, sa, it);
    if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e); /* no browser: nothing opens; the status says what was meant */
    if (it) (*e)->DeleteLocalRef(e, it);
    if (uri) (*e)->DeleteLocalRef(e, uri);
    (*e)->DeleteLocalRef(e, js); (*e)->DeleteLocalRef(e, av); (*e)->DeleteLocalRef(e, ac);
    if (uc) (*e)->DeleteLocalRef(e, uc);
    if (ic) (*e)->DeleteLocalRef(e, ic);
}
static void draw(void) {
    { const char *ou = aa_ui_take_open_url(g.ui); if (ou) open_web(ou); }
    ANativeWindow *win = g.app->window;
    if (!win || !g.sw) return;
    ARect cr = g.app->contentRect;
    int ww = ANativeWindow_getWidth(win), wh = ANativeWindow_getHeight(win);
    if (cr.right <= cr.left || cr.bottom <= cr.top) cr = (ARect){ 0, 0, ww, wh };
    if (cr.right > ww) cr.right = ww;
    if (cr.bottom > wh) cr.bottom = wh;
    int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    if (cw <= 0 || ch <= 0) return;
    size_t need = (size_t)cw * (size_t)ch;
    if (need > g.npx) { uint32_t *np = realloc(g.px, need * 4); if (!np) return; g.px = np; g.npx = need; }
    memset(g.px, 0, need * 4);
    aa_ui_set_dark(g.ui, g.dark);
    aa_ui_set_compact(g.ui, cw / g.scale < 700);
    aa_canvas cv; aa_sw_begin(g.sw, g.px, cw, ch, cw * 4, &cv);
    aa_ui_draw(g.ui, &cv, cw / g.scale, ch / g.scale);
    ANativeWindow_Buffer b;
    if (ANativeWindow_lock(win, &b, NULL)) return;
    uint32_t *dst = b.bits, edge = g.px[0];
    edge = (edge & 0xFF00FF00u) | ((edge >> 16) & 0xFFu) | ((edge & 0xFFu) << 16) | 0xFF000000u; /* status bar area matches the title strip */
    for (int y = 0; y < b.height; y++) {
        uint32_t *row = dst + (size_t)y * (size_t)b.stride;
        bool in_y = y >= cr.top && y < cr.bottom;
        for (int x = 0; x < b.width; x++) {
            if (!in_y || x < cr.left || x >= cr.right) { row[x] = edge; continue; }
            uint32_t v = g.px[(size_t)(y - cr.top) * (size_t)cw + (size_t)(x - cr.left)]; /* ARGB words → RGBA bytes */
            row[x] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16) | 0xFF000000u;
        }
    }
    ANativeWindow_unlockAndPost(win);
    g.dirty = false;
    if (g.kb_shown && !aa_ui_input_focused(g.ui)) { g.kb_shown = false; soft_kb(false); }
}

/* ---- input ---- */
static int32_t on_input(struct android_app *a, AInputEvent *ev) {
    (void)a;
    if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_MOTION) {
        int32_t act = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
        if (AMotionEvent_getFlags(ev) & (AMOTION_EVENT_FLAG_WINDOW_IS_OBSCURED | 0x2 /* MotionEvent.FLAG_WINDOW_IS_PARTIALLY_OBSCURED, not in the NDK header */)) {
            g.scrolling = false; aa_ui_pointer(g.ui, AA_PTR_LEAVE, 0, 0); g.dirty = true; /* another app draws over us: no tap may approve or pair */
            return 1;
        }
        double x = ((double)AMotionEvent_getX(ev, 0) - g.app->contentRect.left) / g.scale, y = ((double)AMotionEvent_getY(ev, 0) - g.app->contentRect.top) / g.scale;
        if (AMotionEvent_getPointerCount(ev) == 2 && (act == AMOTION_EVENT_ACTION_POINTER_DOWN || act == AMOTION_EVENT_ACTION_MOVE)) { /* F012 pinch; a second finger never taps */
            double x1 = ((double)AMotionEvent_getX(ev, 1) - g.app->contentRect.left) / g.scale, y1 = ((double)AMotionEvent_getY(ev, 1) - g.app->contentRect.top) / g.scale;
            double dx = x1 - x, dy = y1 - y, d = sqrt(dx * dx + dy * dy);
            if (act == AMOTION_EVENT_ACTION_POINTER_DOWN || !g.pinching) { g.pinching = true; g.scrolling = true; g.pinch_d = d; aa_ui_pointer(g.ui, AA_PTR_LEAVE, 0, 0); }
            else if (g.pinch_d > 1 && d > 1) { aa_ui_pinch(g.ui, d / g.pinch_d, (x + x1) / 2, (y + y1) / 2); g.pinch_d = d; }
            g.dirty = true; return 1;
        }
        if (g.pinching) { if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_CANCEL) { g.pinching = false; g.scrolling = false; aa_ui_pointer(g.ui, AA_PTR_LEAVE, 0, 0); g.dirty = true; } return 1; } /* until every finger lifts */
        if (act == AMOTION_EVENT_ACTION_DOWN) {
            g.tx = x; g.ty = y; g.scrolling = false;
            aa_ui_pointer(g.ui, AA_PTR_MOVE, x, y); /* pressed state shows like hover */
            aa_ui_pointer(g.ui, AA_PTR_DOWN, x, y);
        } else if (act == AMOTION_EVENT_ACTION_MOVE) {
            if (!g.scrolling) { aa_ui_pointer(g.ui, AA_PTR_MOVE, x, y); if (aa_ui_dragging(g.ui)) { g.dirty = true; return 1; } } /* F012 a held tile follows the finger */
            double dy = y - g.ty;
            if (!g.scrolling && (dy > 8 || dy < -8)) { g.scrolling = true; aa_ui_pointer(g.ui, AA_PTR_LEAVE, 0, 0); }
            if (g.scrolling) { aa_ui_scroll(g.ui, g.tx, y, dy); g.ty = y; }
        } else if (act == AMOTION_EVENT_ACTION_UP) {
            if (!g.scrolling) {
                aa_ui_pointer(g.ui, AA_PTR_UP, x, y);
                if (aa_ui_input_focused(g.ui)) { g.kb_shown = true; soft_kb(true); } /* a tap into a text field asks for the keyboard, like iOS */
            }
            aa_ui_pointer(g.ui, AA_PTR_LEAVE, 0, 0); g.scrolling = false;
        } else if (act == AMOTION_EVENT_ACTION_CANCEL) {
            g.scrolling = false; aa_ui_pointer(g.ui, AA_PTR_LEAVE, 0, 0);
        } else return 0;
        g.dirty = true;
        return 1;
    }
    if (AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_KEY) return 0;
    int32_t code = AKeyEvent_getKeyCode(ev), act = AKeyEvent_getAction(ev), meta = AKeyEvent_getMetaState(ev);
    if (code == AKEYCODE_BACK) { /* back closes what is open (palette, sheet); otherwise it leaves the app */
        if (act != AKEY_EVENT_ACTION_UP) return 1;
        if (aa_ui_key(g.ui, AA_KEY_ESCAPE, 0)) { g.dirty = true; return 1; }
        ANativeActivity_finish(g.app->activity);
        return 1;
    }
    if (act != AKEY_EVENT_ACTION_DOWN) return 0;
    int mods = ((meta & AMETA_SHIFT_ON) ? AA_MOD_SHIFT : 0) | ((meta & AMETA_CTRL_ON) ? AA_MOD_CTRL : 0) | ((meta & AMETA_META_ON) ? AA_MOD_CMD : 0);
    aa_key k = AA_KEY_NONE;
    switch (code) {
    case AKEYCODE_ENTER: case AKEYCODE_NUMPAD_ENTER: k = AA_KEY_ENTER; break;
    case AKEYCODE_DEL: k = AA_KEY_BACKSPACE; break;
    case AKEYCODE_FORWARD_DEL: k = AA_KEY_DELETE; break;
    case AKEYCODE_DPAD_LEFT: k = AA_KEY_LEFT; break;
    case AKEYCODE_DPAD_RIGHT: k = AA_KEY_RIGHT; break;
    case AKEYCODE_DPAD_UP: k = AA_KEY_UP; break;
    case AKEYCODE_DPAD_DOWN: k = AA_KEY_DOWN; break;
    case AKEYCODE_TAB: k = AA_KEY_TAB; break;
    case AKEYCODE_ESCAPE: k = AA_KEY_ESCAPE; break;
    case AKEYCODE_MOVE_HOME: k = AA_KEY_HOME; break;
    case AKEYCODE_MOVE_END: k = AA_KEY_END; break;
    case AKEYCODE_PAGE_UP: k = AA_KEY_PAGEUP; break;
    case AKEYCODE_PAGE_DOWN: k = AA_KEY_PAGEDOWN; break;
    default: break;
    }
    if (k != AA_KEY_NONE) { aa_ui_key(g.ui, k, mods); g.dirty = true; return 1; }
    uint32_t c = key_char(ev);
    if (!c || c < 0x20 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return 0;
    char u[5] = { 0 };
    if (c < 0x80) u[0] = (char)c;
    else if (c < 0x800) { u[0] = (char)(0xC0 | (c >> 6)); u[1] = (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { u[0] = (char)(0xE0 | (c >> 12)); u[1] = (char)(0x80 | ((c >> 6) & 63)); u[2] = (char)(0x80 | (c & 63)); }
    else { u[0] = (char)(0xF0 | (c >> 18)); u[1] = (char)(0x80 | ((c >> 12) & 63)); u[2] = (char)(0x80 | ((c >> 6) & 63)); u[3] = (char)(0x80 | (c & 63)); }
    if (mods & (AA_MOD_CTRL | AA_MOD_CMD)) { if (aa_ui_shortcut(g.ui, u, mods)) g.dirty = true; return 1; }
    aa_ui_text(g.ui, u); g.dirty = true;
    return 1;
}

/* ---- push updates: the watch thread wakes the main looper through a pipe ---- */
static void on_wake(void *ctx) { (void)ctx; char b = 1; if (write(g.wake_w, &b, 1) < 0) { /* full pipe: a wake is already pending */ } }
static void *watch_thread(void *a) {
    while (!g.watch.url[0] && !g.watch.stop) { struct timespec t = { 0, 500000000 }; nanosleep(&t, NULL); } /* wait until paired */
    return g.watch.stop ? NULL : aa_ui_watch_main(a);
}

static void on_cmd(struct android_app *a, int32_t cmd) {
    switch (cmd) {
    case APP_CMD_INIT_WINDOW:
        ANativeWindow_setBuffersGeometry(a->window, 0, 0, WINDOW_FORMAT_RGBA_8888);
        if (!g.sw) {
            int32_t dpi = AConfiguration_getDensity(a->config);
            g.scale = dpi > 0 ? dpi / 160.0 : 2.0;
            g.sw = aa_sw_new(15, g.scale); /* phone reading size */
            if (!g.sw) LOG("no system font found");
        }
        g.have_window = true; g.dirty = true; break;
    case APP_CMD_TERM_WINDOW: g.have_window = false; break;
    case APP_CMD_CONFIG_CHANGED: g.dark = night(); g.dirty = true; break;
    case APP_CMD_WINDOW_RESIZED: case APP_CMD_CONTENT_RECT_CHANGED:
    case APP_CMD_WINDOW_REDRAW_NEEDED: case APP_CMD_GAINED_FOCUS: g.dirty = true; break;
    case APP_CMD_RESUME: g.dark = night(); aa_ui_refresh(g.ui); g.dirty = true; break;
    default: break;
    }
}

void android_main(struct android_app *a) {
    memset(&g, 0, sizeof g);
    g.app = a;
    JavaVM *vm = a->activity->vm;
    if ((*vm)->AttachCurrentThread(vm, &g.env, NULL) != JNI_OK) return;
    a->onAppCmd = on_cmd; a->onInputEvent = on_input;
    g.dark = night();
    hide_overlays();
    char url[160] = { 0 }, tok[128] = { 0 };
    bool have = paired_load(url, sizeof url, tok, sizeof tok);
    g.ui = aa_ui_new_remote(have ? url : NULL, have ? tok : NULL, true, true, true, paired_save, NULL);
    { char cd[1024]; if (snprintf(cd, sizeof cd, "%s/offline", g.app->activity->internalDataPath) < (int)sizeof cd) aa_ui_set_cache_dir(g.ui, cd); } /* F101: app-private storage */
    memset(tok, 0, sizeof tok);
    int p[2];
    if (pipe(p) == 0) {
        for (int i = 0; i < 2; i++) { fcntl(p[i], F_SETFD, FD_CLOEXEC); fcntl(p[i], F_SETFL, O_NONBLOCK); }
        g.wake_r = p[0]; g.wake_w = p[1];
        ALooper_addFd(a->looper, g.wake_r, LOOPER_ID_WAKE, ALOOPER_EVENT_INPUT, NULL, NULL);
        aa_ui_watch_target(g.ui, &g.watch);
        g.watch.wake = on_wake;
        pthread_t th;
        if (pthread_create(&th, NULL, watch_thread, &g.watch) == 0) { g.watching = true; pthread_detach(th); }
    }
    while (!a->destroyRequested) {
        int ev = 0; struct android_poll_source *src = NULL;
        int id = ALooper_pollOnce(g.have_window && g.dirty ? 0 : -1, NULL, &ev, (void **)&src);
        if (id == LOOPER_ID_WAKE) { char b[64]; while (read(g.wake_r, b, sizeof b) > 0) { } aa_ui_refresh(g.ui); g.dirty = true; }
        else if (src) src->process(a, src);
        if (g.have_window && g.dirty) draw();
    }
    g.watch.stop = 1; /* the detached watch thread ends with the process */
    (*vm)->DetachCurrentThread(vm);
}
