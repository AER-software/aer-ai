/* aer ai for Linux (Wayland), in C17: xdg-shell toplevel with client-side aer decorations,
 * wl_shm software rendering (sw_canvas.c), xkbcommon keyboard, wayland-cursor pointer.
 * The UI is the portable core (src/ui). `--snapshot FILE` renders headless (no compositor). */
/* memfd_create, pipe2: _GNU_SOURCE comes from the build flags */
#include "ui/sw_canvas.h"
#include "aer_ai/aer_ai.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

typedef struct {
    struct wl_display *dpy; struct wl_registry *reg; struct wl_compositor *comp; struct wl_shm *shm;
    struct xdg_wm_base *wm; struct wl_seat *seat; struct wl_pointer *ptr; struct wl_keyboard *kbd;
    struct wl_surface *surf, *csurf; struct xdg_surface *xs; struct xdg_toplevel *top;
    struct wl_cursor_theme *ctheme;
    struct xkb_context *xkb; struct xkb_keymap *km; struct xkb_state *xst;
    int w, h, scale; bool configured, dirty, closed, maximized;
    double px, py; uint32_t ptr_serial;
    aa_ui *ui; aa_sw *sw; int wake_r, wake_w;
    int rep_fd, rep_rate, rep_delay; uint32_t rep_key; /* key repeat: compositor rate (Hz) and delay (ms) */
} app;

/* ---- shm buffers: one per frame, released by the compositor ---- */
static void buf_release(void *d, struct wl_buffer *b) { (void)d; wl_buffer_destroy(b); }
static const struct wl_buffer_listener buf_l = { buf_release };
static void draw(app *a) {
    if (!a->configured || a->w <= 0 || a->h <= 0) return;
    int pw = a->w * a->scale, ph = a->h * a->scale, stride = pw * 4;
    size_t sz = (size_t)stride * (size_t)ph;
    int fd = memfd_create("aer-ai", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)sz)) { if (fd >= 0) close(fd); return; }
    uint32_t *px = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) { close(fd); return; }
    memset(px, 0, sz);
    aa_canvas cv; aa_sw_begin(a->sw, px, pw, ph, stride, &cv);
    aa_ui_draw(a->ui, &cv, a->w, a->h);
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)sz);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, pw, ph, stride, WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(b, &buf_l, NULL);
    wl_shm_pool_destroy(pool); munmap(px, sz); close(fd);
    wl_surface_set_buffer_scale(a->surf, a->scale);
    wl_surface_attach(a->surf, b, 0, 0);
    wl_surface_damage_buffer(a->surf, 0, 0, pw, ph);
    wl_surface_commit(a->surf);
    a->dirty = false;
}

/* ---- xdg ---- */
static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t s) { (void)d; xdg_wm_base_pong(wm, s); }
static const struct xdg_wm_base_listener wm_l = { wm_ping };
static void xs_configure(void *d, struct xdg_surface *xs, uint32_t s) { app *a = d; xdg_surface_ack_configure(xs, s); a->configured = true; a->dirty = true; }
static const struct xdg_surface_listener xs_l = { xs_configure };
static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    (void)t; app *a = d;
    if (w > 0) a->w = w;
    if (h > 0) a->h = h;
    a->maximized = false;
    uint32_t *st; wl_array_for_each(st, states) if (*st == XDG_TOPLEVEL_STATE_MAXIMIZED) a->maximized = true;
    a->dirty = true;
}
static void top_close(void *d, struct xdg_toplevel *t) { (void)t; ((app *)d)->closed = true; }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) { (void)d; (void)t; (void)w; (void)h; }
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) { (void)d; (void)t; (void)c; }
static const struct xdg_toplevel_listener top_l = { top_configure, top_close, top_bounds, top_caps };

static void wm_act(app *a) {
    switch (aa_ui_take_wm_action(a->ui)) {
    case AA_WM_MINIMIZE: xdg_toplevel_set_minimized(a->top); break;
    case AA_WM_MAXIMIZE: if (a->maximized) xdg_toplevel_unset_maximized(a->top); else xdg_toplevel_set_maximized(a->top); break;
    case AA_WM_CLOSE: a->closed = true; break;
    default: break;
    }
}

/* ---- pointer ---- */
static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)s; app *a = d; a->px = wl_fixed_to_double(x); a->py = wl_fixed_to_double(y);
    if (a->ctheme) {
        struct wl_cursor *c = wl_cursor_theme_get_cursor(a->ctheme, "left_ptr");
        if (!c) c = wl_cursor_theme_get_cursor(a->ctheme, "default");
        if (c && c->image_count) {
            struct wl_cursor_image *im = c->images[0];
            wl_pointer_set_cursor(p, serial, a->csurf, (int32_t)im->hotspot_x, (int32_t)im->hotspot_y);
            wl_surface_attach(a->csurf, wl_cursor_image_get_buffer(im), 0, 0);
            wl_surface_damage_buffer(a->csurf, 0, 0, (int32_t)im->width, (int32_t)im->height);
            wl_surface_commit(a->csurf);
        }
    }
    if (aa_ui_pointer(a->ui, AA_PTR_MOVE, a->px, a->py)) a->dirty = true;
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)p; (void)s; (void)sf; app *a = d; if (aa_ui_pointer(a->ui, AA_PTR_LEAVE, 0, 0)) a->dirty = true; }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)t; app *a = d; a->px = wl_fixed_to_double(x); a->py = wl_fixed_to_double(y);
    if (aa_ui_pointer(a->ui, AA_PTR_MOVE, a->px, a->py)) a->dirty = true;
}
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state) {
    (void)p; (void)t; app *a = d;
    if (button != BTN_LEFT) return;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED && aa_ui_is_drag_area(a->ui, a->px, a->py)) { xdg_toplevel_move(a->top, a->seat, serial); return; }
    if (a->xst) aa_ui_set_pointer_mods(a->ui, (xkb_state_mod_name_is_active(a->xst, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0 ? AA_MOD_SHIFT : 0) |
                                             (xkb_state_mod_name_is_active(a->xst, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ? AA_MOD_CTRL : 0));
    aa_ui_pointer(a->ui, state == WL_POINTER_BUTTON_STATE_PRESSED ? AA_PTR_DOWN : AA_PTR_UP, a->px, a->py);
    wm_act(a);
    a->dirty = true;
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) {
    (void)p; (void)t; app *a = d;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL && aa_ui_scroll(a->ui, a->px, a->py, -wl_fixed_to_double(v))) a->dirty = true;
}
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_src(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t ax) { (void)d; (void)p; (void)t; (void)ax; }
static void p_discrete(void *d, struct wl_pointer *p, uint32_t ax, int32_t v) { (void)d; (void)p; (void)ax; (void)v; }
static const struct wl_pointer_listener ptr_l = { p_enter, p_leave, p_motion, p_button, p_axis, p_frame, p_src, p_stop, p_discrete, NULL, NULL };

/* ---- keyboard ---- */
static void arm_repeat(app *a, uint32_t key, bool on);
static void k_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int fd, uint32_t size) {
    (void)k; app *a = d;
    if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(a->xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) return;
    xkb_state_unref(a->xst); xkb_keymap_unref(a->km);
    a->km = km; a->xst = xkb_state_new(km);
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) { (void)d; (void)k; (void)s; (void)sf; (void)keys; }
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { (void)k; (void)s; (void)sf; arm_repeat(d, 0, false); }
/* shortcut: no clipboard paste yet; add wl_data_device when needed */
static void arm_repeat(app *a, uint32_t key, bool on) {
    struct itimerspec it = { 0 };
    if (on && a->rep_rate > 0) {
        it.it_value.tv_sec = a->rep_delay / 1000; it.it_value.tv_nsec = (long)(a->rep_delay % 1000) * 1000000L;
        it.it_interval.tv_nsec = 1000000000L / a->rep_rate;
        if (a->rep_rate == 1) { it.it_interval.tv_sec = 1; it.it_interval.tv_nsec = 0; }
    }
    a->rep_key = on ? key : 0;
    timerfd_settime(a->rep_fd, 0, &it, NULL);
}
static void key_press(app *a, uint32_t key);
static void k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t key, uint32_t state) {
    (void)k; (void)serial; (void)t; app *a = d;
    if (!a->xst) return;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) { if (key == a->rep_key) arm_repeat(a, 0, false); return; }
    key_press(a, key);
    if (a->km && xkb_keymap_key_repeats(a->km, key + 8)) arm_repeat(a, key, true);
}
static void key_press(app *a, uint32_t key) {
    xkb_keycode_t kc = key + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xst, kc);
    int mods = (xkb_state_mod_name_is_active(a->xst, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0 ? AA_MOD_SHIFT : 0) |
               (xkb_state_mod_name_is_active(a->xst, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ? AA_MOD_CTRL : 0) |
               (xkb_state_mod_name_is_active(a->xst, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0 ? AA_MOD_ALT : 0);
    static const struct { xkb_keysym_t s; aa_key k; } map[] = {
        { XKB_KEY_Return, AA_KEY_ENTER }, { XKB_KEY_KP_Enter, AA_KEY_ENTER }, { XKB_KEY_BackSpace, AA_KEY_BACKSPACE }, { XKB_KEY_Delete, AA_KEY_DELETE },
        { XKB_KEY_Left, AA_KEY_LEFT }, { XKB_KEY_Right, AA_KEY_RIGHT }, { XKB_KEY_Up, AA_KEY_UP }, { XKB_KEY_Down, AA_KEY_DOWN }, { XKB_KEY_Tab, AA_KEY_TAB },
        { XKB_KEY_Escape, AA_KEY_ESCAPE }, { XKB_KEY_Home, AA_KEY_HOME }, { XKB_KEY_End, AA_KEY_END }, { XKB_KEY_Prior, AA_KEY_PAGEUP }, { XKB_KEY_Next, AA_KEY_PAGEDOWN } };
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (map[i].s == sym) { if (aa_ui_key(a->ui, map[i].k, mods)) a->dirty = true; return; }
    if (mods & AA_MOD_CTRL) {
        char k8[8]; int kn = xkb_keysym_to_utf8(xkb_keysym_to_lower(sym), k8, sizeof k8);
        if (kn > 1 && aa_ui_shortcut(a->ui, k8, mods)) { a->dirty = true; return; }
        if (sym == XKB_KEY_q || sym == XKB_KEY_w) a->closed = true;
        return;
    }
    char u8[16]; int n = xkb_state_key_get_utf8(a->xst, kc, u8, sizeof u8);
    if (n > 0 && (unsigned char)u8[0] >= 0x20 && u8[0] != 0x7f && aa_ui_text(a->ui, u8)) a->dirty = true;
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    (void)k; (void)s; app *a = d; if (a->xst) xkb_state_update_mask(a->xst, dep, lat, lock, 0, 0, grp);
}
static void k_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) { (void)k; app *a = d; a->rep_rate = r > 0 && r <= 100 ? r : 0; a->rep_delay = dl >= 0 && dl <= 5000 ? dl : 600; }
static const struct wl_keyboard_listener kbd_l = { k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat };

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
    app *a = d;
    bool rel = wl_seat_get_version(s) >= 3; /* release (v3+) or destroy: a device that went away needs a fresh object when it returns */
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->ptr) { a->ptr = wl_seat_get_pointer(s); wl_pointer_add_listener(a->ptr, &ptr_l, a); }
    else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && a->ptr) { if (rel) wl_pointer_release(a->ptr); else wl_pointer_destroy(a->ptr); a->ptr = NULL; aa_ui_pointer(a->ui, AA_PTR_LEAVE, 0, 0); a->dirty = true; }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->kbd) { a->kbd = wl_seat_get_keyboard(s); wl_keyboard_add_listener(a->kbd, &kbd_l, a); }
    else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && a->kbd) { arm_repeat(a, 0, false); if (rel) wl_keyboard_release(a->kbd); else wl_keyboard_destroy(a->kbd); a->kbd = NULL; }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = { seat_caps, seat_name };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    app *a = d;
    if (!strcmp(iface, wl_compositor_interface.name)) a->comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    else if (!strcmp(iface, wl_shm_interface.name)) a->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) { a->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(a->wm, &wm_l, a); }
    else if (!strcmp(iface, wl_seat_interface.name)) { a->seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5); wl_seat_add_listener(a->seat, &seat_l, a); }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

static app *g_app;
static void on_wake(void *ctx) { (void)ctx; char c = 1; ssize_t k = write(g_app->wake_w, &c, 1); (void)k; }

int main(int argc, char **argv) {
    const char *state = getenv("AER_AI_STATE"), *snap = NULL, *th = getenv("AER_AI_THEME");
    double sw = 1100, sh = 720; bool compact = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--state") && i + 1 < argc) state = argv[++i];
        else if (!strcmp(argv[i], "--snapshot") && i + 1 < argc) snap = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%lfx%lf", &sw, &sh);
        else if (!strcmp(argv[i], "--compact")) compact = true;
    }
    /* shortcut: theme from AER_AI_THEME (default dark); following the desktop needs the XDG portal over D-Bus */
    bool dark = !th || strcmp(th, "light");
    if (snap) {
        aa_ui *u = aa_ui_new(state, dark, compact, false);
        if (!u) return 1;
        aa_ui_set_window_controls(u, true);
        int r = aa_sw_snapshot(u, sw, sh, 2, snap);
        for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--click") && i + 1 < argc) {
            double x, y; if (sscanf(argv[++i], "%lf,%lf", &x, &y) == 2) { aa_ui_pointer(u, AA_PTR_DOWN, x, y); aa_ui_pointer(u, AA_PTR_UP, x, y); r = aa_sw_snapshot(u, sw, sh, 2, snap); }
        }
        if (getenv("AER_AI_DESCRIBE")) { char b[2048]; aa_ui_describe(u, b, sizeof b); puts(b); }
        aa_ui_free(u);
        if (r) fprintf(stderr, "aer ai: could not render (is a font installed? fontconfig found none)\n");
        return r ? 1 : 0;
    }

    app a = { .w = 1100, .h = 720, .scale = 1, .rep_rate = 25, .rep_delay = 600 };
    a.rep_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (a.rep_fd < 0) return 1;
    const char *sc = getenv("AER_AI_SCALE"); if (sc && atoi(sc) > 0 && atoi(sc) <= 4) a.scale = atoi(sc); /* shortcut: no wl_output scale tracking yet */
    g_app = &a;
    a.dpy = wl_display_connect(NULL);
    if (!a.dpy) { fprintf(stderr, "aer ai: no Wayland display (WAYLAND_DISPLAY unset?)\n"); return 1; }
    a.reg = wl_display_get_registry(a.dpy);
    wl_registry_add_listener(a.reg, &reg_l, &a);
    wl_display_roundtrip(a.dpy);
    if (!a.comp || !a.shm || !a.wm) { fprintf(stderr, "aer ai: the compositor lacks wl_compositor, wl_shm or xdg_wm_base\n"); return 1; }
    a.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    a.sw = aa_sw_new(13, a.scale);
    if (!a.sw) { fprintf(stderr, "aer ai: no usable font (install a sans-serif font)\n"); return 1; }
    a.ui = aa_ui_new(state, dark, false, false);
    if (!a.ui) return 1;
    aa_ui_set_window_controls(a.ui, true);
    a.ctheme = wl_cursor_theme_load(NULL, 24, a.shm);
    a.csurf = wl_compositor_create_surface(a.comp);
    a.surf = wl_compositor_create_surface(a.comp);
    a.xs = xdg_wm_base_get_xdg_surface(a.wm, a.surf);
    xdg_surface_add_listener(a.xs, &xs_l, &a);
    a.top = xdg_surface_get_toplevel(a.xs);
    xdg_toplevel_add_listener(a.top, &top_l, &a);
    xdg_toplevel_set_title(a.top, "aer ai");
    xdg_toplevel_set_app_id(a.top, "dev.aer.ai");
    xdg_toplevel_set_min_size(a.top, 560, 420);
    wl_surface_commit(a.surf);

    int pf[2]; if (pipe2(pf, O_CLOEXEC | O_NONBLOCK)) return 1;
    a.wake_r = pf[0]; a.wake_w = pf[1];
    static aa_ui_watch watch; watch = (aa_ui_watch){ .state_dir = state, .wake = on_wake };
    pthread_t thr; pthread_create(&thr, NULL, aa_ui_watch_main, &watch); pthread_detach(thr);

    while (!a.closed) {
        if (a.dirty) draw(&a);
        while (wl_display_prepare_read(a.dpy) != 0) wl_display_dispatch_pending(a.dpy);
        wl_display_flush(a.dpy);
        struct pollfd fds[3] = { { wl_display_get_fd(a.dpy), POLLIN, 0 }, { a.wake_r, POLLIN, 0 }, { a.rep_fd, POLLIN, 0 } };
        if (poll(fds, 3, -1) < 0 && errno != EINTR) { wl_display_cancel_read(a.dpy); break; }
        if (fds[0].revents & POLLIN) { if (wl_display_read_events(a.dpy) < 0) break; } else wl_display_cancel_read(a.dpy);
        if (wl_display_dispatch_pending(a.dpy) < 0) break;
        if (fds[2].revents & POLLIN) { uint64_t n; if (read(a.rep_fd, &n, sizeof n) == (ssize_t)sizeof n && a.rep_key) key_press(&a, a.rep_key); }
        if (fds[1].revents & POLLIN) { char b[64]; while (read(a.wake_r, b, sizeof b) > 0) {} aa_ui_refresh(a.ui); a.dirty = true; }
    }
    watch.stop = 1;
    aa_ui_free(a.ui); aa_sw_free(a.sw);
    wl_display_disconnect(a.dpy);
    return 0;
}
