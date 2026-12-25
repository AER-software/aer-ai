/* Portable UI core (C17): the aer "Agent workspace" surface shared by every native front end.
 * It owns the model (fetched through the C SDK), layout, drawing via an abstract canvas and the
 * mapping from input to commands. Platform layers provide only a canvas, input events and a
 * wake-up when the host reports a change. Visual language: docs/design (aer design system). */
#ifndef AA_UI_H
#define AA_UI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { double r, g, b, a; } aa_rgba;
enum { AA_FONT_UI = 0, AA_FONT_MONO = 1, AA_FONT_BOLD = 2 };

typedef struct aa_canvas {
    void *ctx;
    void (*fill)(void *ctx, double x, double y, double w, double h, double radius, aa_rgba c);
    void (*stroke)(void *ctx, double x, double y, double w, double h, double radius, double lw, aa_rgba c);
    void (*seg)(void *ctx, double x0, double y0, double x1, double y1, double lw, aa_rgba c);
    /* draws UTF-8 text with its baseline at y; returns the advance */
    double (*text)(void *ctx, double x, double y, const char *s, size_t n, int font, aa_rgba c);
    double (*measure)(void *ctx, const char *s, size_t n, int font);
    void (*clip)(void *ctx, double x, double y, double w, double h);
    void (*unclip)(void *ctx);
    double size;          /* font size in logical px */
    double ascent, line;  /* metrics of AA_FONT_UI at size */
} aa_canvas;

typedef struct {
    aa_rgba bg, surface, raised, border, text, muted, accent, accent_text, fg, green, red, selection;
} aa_theme;
void aa_theme_init(aa_theme *t, bool dark);
double aa_contrast(aa_rgba a, aa_rgba b); /* WCAG ratio, for tests */

typedef struct aa_ui aa_ui;
typedef enum { AA_PTR_DOWN, AA_PTR_UP, AA_PTR_MOVE, AA_PTR_LEAVE } aa_ptr;
enum { AA_MOD_SHIFT = 1, AA_MOD_CTRL = 2, AA_MOD_ALT = 4, AA_MOD_CMD = 8 };
typedef enum {
    AA_KEY_NONE, AA_KEY_ENTER, AA_KEY_BACKSPACE, AA_KEY_DELETE, AA_KEY_LEFT, AA_KEY_RIGHT, AA_KEY_UP,
    AA_KEY_DOWN, AA_KEY_TAB, AA_KEY_ESCAPE, AA_KEY_HOME, AA_KEY_END, AA_KEY_PAGEUP, AA_KEY_PAGEDOWN
} aa_key;

/* compact = phone layout (one column, list → detail); touch = 44 px targets */
aa_ui *aa_ui_new(const char *state_dir, bool dark, bool compact, bool touch);
/* Companion mode (phones, tablets): a paired host at url ("http://ADDR:PORT") with a device
 * token. With url or token NULL the UI shows the pairing screen; on success it calls
 * on_paired so the platform can keep the token in its keychain. */
typedef void (*aa_ui_paired_fn)(void *ctx, const char *url, const char *token);
aa_ui *aa_ui_new_remote(const char *url, const char *token, bool dark, bool compact, bool touch, aa_ui_paired_fn on_paired, void *ctx);
/* F101: a folder (the app's own, private) where a companion keeps what it last read from the host,
 * shown when the host cannot be reached, and messages sent meanwhile, sent in order once it is back.
 * Wiped when the host removes this device. */
void aa_ui_set_cache_dir(aa_ui *u, const char *dir);
/* true while showing cached content because the host cannot be reached */
bool aa_ui_offline(const aa_ui *u);
/* F055: a web link the person asked to open (a port forwarded to this device); returned once, then NULL. The platform opens it in the browser. */
const char *aa_ui_take_open_url(aa_ui *u);
bool aa_ui_selection(aa_ui *u, const char **p, size_t *n); /* the open file's selected text (not NUL-ended), for the clipboard on Cmd/Ctrl+C or X before aa_ui_shortcut */
void aa_ui_free(aa_ui *u);
/* true when connected to the host (starts it on demand on desktop) */
bool aa_ui_connected(const aa_ui *u);
const char *aa_ui_status(const aa_ui *u);
void aa_ui_set_dark(aa_ui *u, bool dark);
void aa_ui_set_compact(aa_ui *u, bool compact);
/* Re-reads the model from the host. Call after a wake-up. */
void aa_ui_refresh(aa_ui *u);
void aa_ui_draw(aa_ui *u, aa_canvas *cv, double w, double h);
/* Input. Each returns true if the view needs redrawing. */
bool aa_ui_pointer(aa_ui *u, aa_ptr kind, double x, double y);
void aa_ui_set_pointer_mods(aa_ui *u, int mods); /* modifiers held for the next pointer events (Cmd/Ctrl-click toggles, Shift-click a range) */
bool aa_ui_scroll(aa_ui *u, double x, double y, double dy);
/* F012 a pinch (trackpad or two fingers) on the canvas: scale since the last call, about the point between the fingers */
bool aa_ui_pinch(aa_ui *u, double scale, double x, double y);
/* true while something is being dragged (a canvas tile): touch clients send finger moves as AA_PTR_MOVE
 * first and scroll only when this stays false. On touch a tile drags after it is held 400 ms. */
bool aa_ui_dragging(const aa_ui *u);
bool aa_ui_key(aa_ui *u, aa_key k, int mods);
bool aa_ui_text(aa_ui *u, const char *utf8); /* committed text input */
/* F008: Cmd/Ctrl + key (palette k, new n, inbox i, changes g by default). true if it was a binding. */
bool aa_ui_shortcut(aa_ui *u, const char *key, int mods);
/* rebind an action (palette, new, inbox, changes) to a letter; "" disables. 0 ok, 1 collision
 * (status says with what), -1 unknown action. */
int aa_ui_bind(aa_ui *u, const char *action, const char *key);
void aa_ui_bind_reset(aa_ui *u);
/* Client-side window controls (Linux/Wayland): draws − □ × on the right of the title bar. */
enum { AA_WM_NONE, AA_WM_MINIMIZE, AA_WM_MAXIMIZE, AA_WM_CLOSE };
void aa_ui_set_window_controls(aa_ui *u, bool on);
int aa_ui_take_wm_action(aa_ui *u);               /* the last window control activated, once */
bool aa_ui_is_drag_area(aa_ui *u, double x, double y); /* title bar, not on a control */
/* A scanned pairing link (aerai://pair?h=ADDR:PORT&c=CODE) fills the pairing form; the person
 * still checks the address and taps Pair. Returns false for anything malformed. */
bool aa_ui_pair_link(aa_ui *u, const char *link);
/* any aerai:// link: pair, session/<id>; unknown links are refused (status set) */
bool aa_ui_open_link(aa_ui *u, const char *link);
/* true after a tap on the message field: touch platforms show the on-screen keyboard */
bool aa_ui_input_focused(const aa_ui *u);
/* Accessibility: a plain-text description of what is on screen (VoiceOver/TalkBack labels). */
size_t aa_ui_describe(aa_ui *u, char *out, size_t n);

/* Change notification: blocks in changes.wait on its own connection and calls wake(ctx)
 * after each change. Runs on a thread the platform creates; returns when stop is set. */
typedef struct { const char *state_dir; void (*wake)(void *ctx); void *ctx; volatile int stop; char url[160], token[128]; } aa_ui_watch;
/* fills the remote fields of a watch from the UI's current connection (after pairing) */
void aa_ui_watch_target(const aa_ui *u, aa_ui_watch *w);
void *aa_ui_watch_main(void *arg);
#endif
