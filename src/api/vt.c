/* F035/F036 terminal screen, selection, links, paste, path drop and clipboard. The emulator is
 * aer-terminal's own core (linked from its checkout); a session's screen is rebuilt from its
 * persisted pty log, so every client sees the same cells, cursor and modes. */
#include "cmd_int.h"
#include <ctype.h>
#include <sys/stat.h>

static bool agent_caller(const aa_caller *c) { return c && c->session_id; }

/* paths dropped onto a terminal become one shell word each */
static int quote_path(const char *p, aa_buf *out) {
    if (!p || !*p || strlen(p) > 4096) return -1;
    for (const char *q = p; *q; q++) if ((unsigned char)*q < 0x20 || *q == 0x7f) return -1; /* a newline would run a command */
    bool plain = true;
    for (const char *q = p; *q; q++) if (!(isalnum((unsigned char)*q) || strchr("_./-+=:,@%", *q))) plain = false;
    if (plain && *p != '-') { aa_buf_puts(out, p); return 0; }
    aa_buf_putc(out, '\'');
    for (const char *q = p; *q; q++) { if (*q == '\'') aa_buf_puts(out, "'\\''"); else aa_buf_putc(out, *q); }
    aa_buf_putc(out, '\'');
    return 0;
}

/* bytes that paste text into a terminal: CR line ends, and inside bracketed paste the text cannot
 * end the bracket early (ESC is dropped, so "ESC[201~" in the clipboard cannot inject keystrokes) */
static void paste_bytes(const char *text, bool bracketed, aa_buf *out) {
    if (bracketed) aa_buf_puts(out, "\x1b[200~");
    for (const char *q = text; *q; q++) {
        if (*q == '\r' && q[1] == '\n') continue;
        if (*q == '\n') aa_buf_putc(out, '\r');
        else if (*q == 0x1b || (bracketed && (*q == 0x03 || *q == 0x04))) continue;
        else aa_buf_putc(out, *q);
    }
    if (bracketed) aa_buf_puts(out, "\x1b[201~");
}

CMD(c_terminal_drop_paths) {
    const aj *ps = aj_get(a, "paths");
    if (!ps || ps->t != AJ_ARR || !ps->len || ps->len > 64) FAIL(E_INVALID, "paths: 1-64 paths");
    aa_buf o = {0};
    for (const aj *p = ps->child; p; p = p->next) {
        if (p->t != AJ_STR || p->s[0] != '/') { aa_buf_free(&o); FAIL(E_INVALID, "each path is absolute"); }
        if (o.n) aa_buf_putc(&o, ' ');
        if (quote_path(p->s, &o)) { aa_buf_free(&o); FAIL(E_INVALID, "a path with control characters cannot be dropped"); }
    }
    jw_kstr(w, "text", aa_buf_cstr(&o)); aa_buf_free(&o);
    return 0;
}

#ifdef AA_HAVE_AER_VT
#include <aer/term.h>

static void put_utf8(aa_buf *b, uint32_t cp) {
    char u[4]; size_t n;
    if (cp < 0x80) { u[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { u[0] = (char)(0xc0 | (cp >> 6)); u[1] = (char)(0x80 | (cp & 0x3f)); n = 2; }
    else if (cp < 0x10000) { u[0] = (char)(0xe0 | (cp >> 12)); u[1] = (char)(0x80 | ((cp >> 6) & 0x3f)); u[2] = (char)(0x80 | (cp & 0x3f)); n = 3; }
    else { u[0] = (char)(0xf0 | (cp >> 18)); u[1] = (char)(0x80 | ((cp >> 12) & 0x3f)); u[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); u[3] = (char)(0x80 | (cp & 0x3f)); n = 4; }
    aa_buf_put(b, u, n);
}

typedef struct { aer_term *t; bool partial; long long total; long long clip_at; uint8_t *clip; size_t clip_n; } screen;

/* shortcut: replays at most the newest 8 MiB of the log on each call; keep a live per-session
 * terminal in the host if screens are asked for often on long sessions */
#define REPLAY_MAX (8ll << 20)
static int replay(aa_host *h, const char *sid, uint16_t cols, uint16_t rows, screen *sc) {
    memset(sc, 0, sizeof *sc); sc->clip_at = -1;
    sc->t = aer_term_new(cols, rows, 4u << 20); if (!sc->t) return -1;
    char dp[1200]; aa_host_term_path(h, sid, 2, dp, sizeof dp);
    unsigned long long dropped = 0; FILE *df = fopen(dp, "r"); if (df) { if (fscanf(df, "%llu", &dropped) != 1) dropped = 0; fclose(df); }
    long long size[2] = { 0, 0 }; char lp[2][1200];
    for (int i = 0; i < 2; i++) { aa_host_term_path(h, sid, i, lp[i], sizeof lp[i]); struct stat st; if (!stat(lp[i], &st)) size[i] = st.st_size; }
    long long all = size[0] + size[1], skip = all > REPLAY_MAX ? all - REPLAY_MAX : 0;
    sc->partial = dropped || skip; sc->total = (long long)dropped + all;
    long long pos = (long long)dropped;
    uint8_t *buf = malloc(65536); if (!buf) return -1;
    for (int which = 1; which >= 0; which--) {
        FILE *f = fopen(lp[which], "rb"); if (!f) continue;
        long long s0 = skip > size[which] ? size[which] : skip; skip -= s0; pos += s0;
        if (s0) fseeko(f, (off_t)s0, SEEK_SET);
        size_t n;
        while ((n = fread(buf, 1, 65536, f)) > 0) {
            aer_term_feed(sc->t, buf, n); pos += (long long)n;
            size_t cn; uint8_t *cb = aer_term_take_clipboard(sc->t, &cn);
            if (cb) { free(sc->clip); sc->clip = cb; sc->clip_n = cn; sc->clip_at = pos; }
            uint8_t sink[256]; while (aer_term_take_response(sc->t, sink, sizeof sink)) {} /* replies went to the program long ago */
        }
        fclose(f);
    }
    free(buf);
    return 0;
}
static void screen_free(screen *sc) { if (sc->t) aer_term_free(sc->t); free(sc->clip); }

/* text of a row; col_of[i] = column of byte i (for links); trailing blanks trimmed */
static void row_text(const aer_term *t, const aer_cell *r, uint16_t n, aa_buf *out, uint16_t *col_of, size_t cap) {
    size_t start = out->n, keep = out->n;
    for (uint16_t x = 0; x < n; x++) {
        const aer_cell *c = &r[x];
        if (aer_cell_flags(c) & AER_CELL_WIDE_SPACER) continue;
        uint32_t cp = aer_cell_cp(c); size_t b0 = out->n;
        put_utf8(out, cp ? cp : ' ');
        uint32_t m[AER_MAX_MARKS]; size_t k = aer_term_marks(t, c, m, AER_MAX_MARKS);
        for (size_t i = 0; i < k; i++) put_utf8(out, m[i]);
        if (col_of) for (size_t i = b0; i < out->n && i - start < cap; i++) col_of[i - start] = x;
        if (cp && cp != ' ') keep = out->n;
    }
    out->n = keep; if (out->p) out->p[out->n] = 0;
}
static const aer_cell *row_at(const aer_term *t, long y, uint16_t *n) { /* y < 0: history, -1 = newest */
    if (y >= 0) { *n = aer_term_cols(t); return y < aer_term_rows(t) ? aer_term_row(t, (uint16_t)y) : NULL; }
    size_t hl = aer_term_history_lines(t); if ((size_t)(-y) > hl) return NULL;
    return aer_term_history_row(t, hl - (size_t)(-y), n);
}
static bool row_wrapped(const aer_term *t, long y) {
    if (y >= 0) return y < aer_term_rows(t) && (aer_term_row_flags(t, (uint16_t)y, NULL) & AER_LINE_WRAPPED);
    size_t hl = aer_term_history_lines(t); return (size_t)(-y) <= hl && (aer_term_history_flags(t, hl - (size_t)(-y), NULL) & AER_LINE_WRAPPED);
}

static aj *sess_for(aa_host *h, const aa_caller *c, const aj *a, aa_buf *err, int *rc) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s) || (agent_caller(c) && strcmp(c->session_id, sid))) { aa_buf_puts(err, "session not found"); *rc = E_NOT_FOUND; return NULL; }
    return s;
}
static int dims(const aj *a, uint16_t *cols, uint16_t *rows, aa_buf *err) {
    int cc = AJ_INT(int, a, "cols", 120), rr = AJ_INT(int, a, "rows", 40); /* the size sessions are spawned with */
    if (cc < 2 || cc > 1000 || rr < 1 || rr > 500) { aa_buf_puts(err, "cols 2-1000, rows 1-500"); return E_INVALID; }
    *cols = (uint16_t)cc; *rows = (uint16_t)rr; return 0;
}

static const struct { uint32_t bit; const char *name; } MODES[] = {
    { AER_MODE_ALT_SCREEN, "alt_screen" }, { AER_MODE_BRACKETED_PASTE, "bracketed_paste" }, { AER_MODE_CURSOR_KEYS_APP, "app_cursor_keys" },
    { AER_MODE_MOUSE_X10, "mouse_x10" }, { AER_MODE_MOUSE_PRESS, "mouse_press" }, { AER_MODE_MOUSE_DRAG, "mouse_drag" }, { AER_MODE_MOUSE_MOTION, "mouse_motion" },
    { AER_MODE_MOUSE_SGR, "mouse_sgr" }, { AER_MODE_FOCUS_EVENTS, "focus_events" }, { AER_MODE_SYNC_OUTPUT, "sync_output" },
};
#define MOUSE_ANY (AER_MODE_MOUSE_X10 | AER_MODE_MOUSE_PRESS | AER_MODE_MOUSE_DRAG | AER_MODE_MOUSE_MOTION)

CMD(c_terminal_screen) {
    int rc = 0; aj *s = sess_for(h, c, a, err, &rc); if (!s) return rc;
    uint16_t cols, rows; if ((rc = dims(a, &cols, &rows, err))) return rc;
    screen sc; if (replay(h, aj_str(s, "id", sarg(a, "session_id")), cols, rows, &sc)) { screen_free(&sc); FAIL(E_INTERNAL, "out of memory"); }
    aer_cursor cu = aer_term_get_cursor(sc.t); uint32_t md = aer_term_modes(sc.t);
    jw_kint(w, "cols", cols); jw_kint(w, "rows", rows);
    jw_key(w, "cursor"); jw_obj(w); jw_kint(w, "x", cu.x); jw_kint(w, "y", cu.y); jw_kbool(w, "visible", (md & AER_MODE_CURSOR_VISIBLE) != 0); jw_end_obj(w);
    jw_key(w, "modes"); jw_arr(w); for (size_t i = 0; i < sizeof MODES / sizeof MODES[0]; i++) if (md & MODES[i].bit) jw_str(w, MODES[i].name); jw_end_arr(w);
    /* while a program reads the mouse, a plain drag goes to it; Shift-drag still selects text */
    jw_kbool(w, "selection_needs_shift", (md & MOUSE_ANY) != 0);
    bool ch; jw_kstr(w, "title", aer_term_title(sc.t, &ch));
    jw_key(w, "lines"); jw_arr(w);
    for (uint16_t y = 0; y < rows; y++) { aa_buf b = {0}; uint16_t n; const aer_cell *r = row_at(sc.t, y, &n); row_text(sc.t, r, n, &b, NULL, 0); jw_str(w, aa_buf_cstr(&b)); aa_buf_free(&b); }
    jw_end_arr(w);
    int cr = AJ_INT(int, a, "cells_row", -1);
    if (cr >= 0 && cr < rows) { /* one row's cells, for golden comparisons */
        jw_key(w, "cells"); jw_arr(w); uint16_t n; const aer_cell *r = row_at(sc.t, cr, &n);
        for (uint16_t x = 0; x < n; x++) {
            const aer_cell *ce = &r[x]; unsigned fl = aer_cell_flags(ce);
            aa_buf u = {0}; if (aer_cell_cp(ce)) put_utf8(&u, aer_cell_cp(ce));
            uint32_t m[AER_MAX_MARKS]; size_t k = aer_term_marks(sc.t, ce, m, AER_MAX_MARKS); for (size_t i = 0; i < k; i++) put_utf8(&u, m[i]);
            jw_obj(w); jw_kstr(w, "ch", aa_buf_cstr(&u)); jw_kint(w, "width", fl & AER_CELL_WIDE ? 2 : fl & AER_CELL_WIDE_SPACER ? 0 : 1);
            jw_kint(w, "fg", aer_cell_fg(ce)); jw_kint(w, "bg", aer_cell_bg(ce)); jw_kint(w, "attrs", aer_cell_attrs(ce)); jw_end_obj(w); aa_buf_free(&u);
        }
        jw_end_arr(w);
    }
    jw_kint(w, "history_lines", (long long)aer_term_history_lines(sc.t));
    if (sc.clip && sc.clip_at > (long long)aj_num(s, "clipboard_seen", 0)) { jw_key(w, "clipboard_request"); jw_obj(w); jw_kint(w, "bytes", (long long)sc.clip_n); jw_end_obj(w); }
    if (sc.partial) jw_kstr(w, "note", "older output was trimmed; modes set before it may be missing");
    screen_free(&sc);
    return 0;
}

static bool word_char(uint32_t cp) { return cp && cp != ' ' && cp != '\t' && !(cp < 0x80 && strchr("()[]{}<>\"'`|;,", (int)cp)); }

/* word, line (logical: soft-wrapped rows joined) or range selection; y < 0 reaches into history */
CMD(c_terminal_select) {
    int rc = 0; aj *s = sess_for(h, c, a, err, &rc); if (!s) return rc;
    uint16_t cols, rows; if ((rc = dims(a, &cols, &rows, err))) return rc;
    const char *unit = sarg(a, "unit") ? sarg(a, "unit") : "word";
    long y = AJ_INT(long, a, "y", 0); int x = AJ_INT(int, a, "x", 0);
    screen sc; if (replay(h, aj_str(s, "id", sarg(a, "session_id")), cols, rows, &sc)) { screen_free(&sc); FAIL(E_INTERNAL, "out of memory"); }
    uint16_t n; const aer_cell *r = row_at(sc.t, y, &n);
    if (!r || x < 0 || x >= cols) { screen_free(&sc); FAIL(E_INVALID, "no such cell"); }
    aa_buf out = {0};
    if (!strcmp(unit, "word")) {
        if (x >= n) { x = n ? n - 1 : 0; }
        while (x > 0 && (aer_cell_flags(&r[x]) & AER_CELL_WIDE_SPACER)) x--;
        int x0 = x, x1 = x;
        if (x < n && word_char(aer_cell_cp(&r[x]))) {
            while (x0 > 0 && ((aer_cell_flags(&r[x0 - 1]) & AER_CELL_WIDE_SPACER) || word_char(aer_cell_cp(&r[x0 - 1])))) x0--;
            while (x1 + 1 < n && ((aer_cell_flags(&r[x1 + 1]) & AER_CELL_WIDE_SPACER) || word_char(aer_cell_cp(&r[x1 + 1])))) x1++;
            row_text(sc.t, r + x0, (uint16_t)(x1 - x0 + 1), &out, NULL, 0);
        }
        jw_kint(w, "x0", x0); jw_kint(w, "x1", x1);
    } else if (!strcmp(unit, "line")) {
        long y0 = y, y1 = y; long top = -(long)aer_term_history_lines(sc.t);
        while (y0 - 1 >= top && row_wrapped(sc.t, y0 - 1)) y0--;
        while (y1 + 1 < rows && row_wrapped(sc.t, y1)) y1++;
        for (long yy = y0; yy <= y1; yy++) { uint16_t m; const aer_cell *rr = row_at(sc.t, yy, &m); if (rr) row_text(sc.t, rr, m, &out, NULL, 0); }
        jw_kint(w, "y0", y0); jw_kint(w, "y1", y1);
    } else if (!strcmp(unit, "range")) {
        long y2 = aj_get(a, "y2") ? AJ_INT(long, a, "y2", 0) : y; int x2 = AJ_INT(int, a, "x2", x);
        if (y2 < y || (y2 == y && x2 < x) || y2 >= rows || y2 - y > 100000) { screen_free(&sc); FAIL(E_INVALID, "the range ends before it starts or past the screen"); }
        for (long yy = y; yy <= y2; yy++) {
            uint16_t m; const aer_cell *rr = row_at(sc.t, yy, &m); if (!rr) continue;
            int a0 = yy == y ? x : 0, a1 = yy == y2 ? x2 : m - 1; if (a1 >= m) a1 = m - 1;
            if (a0 <= a1) row_text(sc.t, rr + a0, (uint16_t)(a1 - a0 + 1), &out, NULL, 0);
            if (yy < y2 && !row_wrapped(sc.t, yy)) aa_buf_putc(&out, '\n');
        }
    } else { screen_free(&sc); FAIL(E_INVALID, "unit is word, line or range"); }
    jw_kstr(w, "text", aa_buf_cstr(&out)); aa_buf_free(&out);
    screen_free(&sc);
    return 0;
}

/* web links shown on screen; only http and https are ever offered as clickable */
CMD(c_terminal_links) {
    int rc = 0; aj *s = sess_for(h, c, a, err, &rc); if (!s) return rc;
    uint16_t cols, rows; if ((rc = dims(a, &cols, &rows, err))) return rc;
    screen sc; if (replay(h, aj_str(s, "id", sarg(a, "session_id")), cols, rows, &sc)) { screen_free(&sc); FAIL(E_INTERNAL, "out of memory"); }
    jw_key(w, "links"); jw_arr(w);
    uint16_t *col_of = malloc(sizeof(uint16_t) * (size_t)cols * 16);
    for (uint16_t y = 0; col_of && y < rows; y++) {
        aa_buf b = {0}; uint16_t n; const aer_cell *r = row_at(sc.t, y, &n); row_text(sc.t, r, n, &b, col_of, (size_t)cols * 16);
        const char *t = aa_buf_cstr(&b);
        for (const char *p = t; (p = strstr(p, "http")); ) {
            size_t pre = !strncmp(p, "https://", 8) ? 8 : !strncmp(p, "http://", 7) ? 7 : 0;
            if (!pre || (p > t && (isalnum((unsigned char)p[-1]) || p[-1] == '/'))) { p++; continue; }
            size_t L = pre; while (p[L] && (unsigned char)p[L] > ' ' && (unsigned char)p[L] < 0x7f && !strchr("<>\"'`{}|\\^", p[L])) L++;
            while (L > pre && strchr(".,;:!?)]", p[L - 1])) L--;
            if (L > pre + 1 && p[pre] != '/' && p[pre] != '@') {
                jw_obj(w); jw_kint(w, "y", y); jw_kint(w, "x", col_of[p - t]); jw_kint(w, "x_end", col_of[p - t + (long)L - 1]);
                jw_key(w, "url"); jw_strn(w, p, L); jw_end_obj(w);
            }
            p += L;
        }
        aa_buf_free(&b);
    }
    free(col_of);
    jw_end_arr(w); screen_free(&sc);
    return 0;
}

/* types text into a terminal session as a paste; multi-line text without bracketed paste would
 * run each line, so it needs confirm_multiline */
CMD(c_terminal_paste) {
    if (agent_caller(c)) FAIL(E_DENIED, "agents do not type into terminals");
    int rc = 0; aj *s = sess_for(h, c, a, err, &rc); if (!s) return rc;
    if (!strcmp(aj_str(s, "agent", ""), "shell") && !local_person(c)) FAIL(E_DENIED, "only a person at this computer types into a shell");
    const char *text = sarg(a, "text"); if (!text || strlen(text) > (1u << 20)) FAIL(E_INVALID, "text: up to 1 MiB");
    const char *sid = sarg(a, "session_id");
    screen sc; if (replay(h, sid, 120, 40, &sc)) { screen_free(&sc); FAIL(E_INTERNAL, "out of memory"); }
    bool br = (aer_term_modes(sc.t) & AER_MODE_BRACKETED_PASTE) != 0; screen_free(&sc);
    if (!br && strpbrk(text, "\r\n") && !aj_bool(a, "confirm_multiline", false))
        FAIL(E_CONFLICT, "this program does not use bracketed paste, so each line would run as a command; resend with confirm_multiline");
    aa_buf b = {0}; paste_bytes(text, br, &b);
    if (aj_bool(a, "dry_run", false)) { jw_kbool(w, "bracketed", br); jw_key(w, "bytes"); jw_strn(w, b.p ? b.p : "", b.n); aa_buf_free(&b); return 0; }
    int r = aa_host_send_input(h, sid, "raw", NULL, false, aa_buf_cstr(&b)); aa_buf_free(&b);
    if (r == -2) FAIL(E_UNAVAILABLE, "this session is not a terminal");
    if (r) FAIL(E_UNAVAILABLE, "the session is not running");
    jw_kbool(w, "bracketed", br);
    return 0;
}

/* OSC 52 clipboard writes from a program reach the system clipboard only through a person who
 * accepts them; a remote client needs the computer's person to allow it for that session */
CMD(c_terminal_clipboard) {
    if (agent_caller(c)) FAIL(E_DENIED, "agents do not use the clipboard of this computer");
    int rc = 0; aj *s = sess_for(h, c, a, err, &rc); if (!s) return rc;
    const char *sid = sarg(a, "session_id");
    if (aj_get(a, "allow_remote")) {
        if (!local_person(c)) FAIL(E_DENIED, "only a person at this computer allows remote clipboard writes");
        aj *m = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_bool(m, "clipboard_remote", aj_bool(a, "allow_remote", false)); aa_host_put(h, AC_COLL_SESSIONS, sid, m);
        jw_kbool(w, "allow_remote", aj_bool(a, "allow_remote", false)); return 0;
    }
    if (!local_person(c) && !aj_bool(s, "clipboard_remote", false)) FAIL(E_DENIED, "clipboard writes from this terminal are not allowed for remote devices; allow them on the computer");
    screen sc; if (replay(h, sid, 120, 40, &sc)) { screen_free(&sc); FAIL(E_INTERNAL, "out of memory"); }
    bool pend = sc.clip && sc.clip_at > (long long)aj_num(s, "clipboard_seen", 0);
    bool accept = aj_bool(a, "accept", false);
    if (pend && accept) { jw_key(w, "text"); jw_strn(w, (const char *)sc.clip, sc.clip_n); }
    jw_kbool(w, "pending", pend && !accept);
    if (pend) { aj *m = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_num(m, "clipboard_seen", (double)sc.clip_at); aa_host_put(h, AC_COLL_SESSIONS, sid, m); }
    screen_free(&sc);
    return 0;
}
#else
#define NOVT(n) CMD(n) { (void)h; (void)c; (void)a; (void)w; FAIL(E_UNAVAILABLE, "this build has no terminal core (aer-terminal was not found)"); }
NOVT(c_terminal_screen)
NOVT(c_terminal_select)
NOVT(c_terminal_links)
NOVT(c_terminal_paste)
NOVT(c_terminal_clipboard)
#endif
