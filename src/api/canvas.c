/* F012 project canvas: session tiles on a plane. The client asks for its viewport and gets only
 * the tiles that intersect it (offscreen tiles are never sent, so never painted); fit, search,
 * and each tile's view state (cursor, scroll, focus) saved and given back on selection. */
#include "cmd_int.h"
#include <math.h>

#define TW 320.0
#define TH 200.0
#define GAP 24.0
static bool cname_ok(const char *n) { if (!n || !*n || strlen(n) > 64) return false; for (; *n; n++) if (!(isalnum((unsigned char)*n) || strchr("-_.", *n))) return false; return true; }

/* tiles: explicit positions where a person moved them, else a grid in creation order */
static size_t tiles(aa_host *h, const aa_caller *c, const aj *cv, const char *project, double (*xy)[2], const char **ids, size_t cap) {
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS); size_t n = 0;
    size_t total = 0; for (size_t i = 0; i < ss->n; i++) if (cmd_visible(h, c, ss->o[i].v) && !aj_bool(ss->o[i].v, "archived", false) && (!project || !strcmp(aj_str(ss->o[i].v, "project", ""), project))) total++;
    int cols = (int)ceil(sqrt((double)(total ? total : 1)));
    for (size_t i = 0; i < ss->n && n < cap; i++) {
        const aj *s = ss->o[i].v;
        if (!cmd_visible(h, c, s) || aj_bool(s, "archived", false) || (project && strcmp(aj_str(s, "project", ""), project))) continue;
        const aj *p = aj_get(aj_get(cv, "pos"), ss->o[i].id);
        if (p) { xy[n][0] = aj_num(p, "x", 0); xy[n][1] = aj_num(p, "y", 0); }
        else { xy[n][0] = (double)(n % (size_t)cols) * (TW + GAP); xy[n][1] = (double)(n / (size_t)cols) * (TH + GAP); }
        ids[n++] = ss->o[i].id;
    }
    return n;
}
/* a visible tile's live line: the newest message in its transcript, one line; observers see the outline only */
static void one_line(const char *x, char *out, size_t cap) {
    size_t o = 0; bool sp = false; const char *p = x;
    for (; *p && o + 2 < cap; p++) { unsigned char ch = (unsigned char)*p; if (ch < 0x20 || ch == 0x7f) { sp = o > 0; continue; } if (sp) { out[o++] = ' '; sp = false; } out[o++] = (char)ch; }
    if (*p && ((unsigned char)*p & 0xC0) == 0x80) { while (o && ((unsigned char)out[o - 1] & 0xC0) == 0x80) o--; if (o) o--; } /* cut short mid-character: drop its start */
    out[o] = 0;
}
/* a visible tile's live line: the newest message in its transcript, one line; a turn's result only when
 * no message is near (it repeats the final answer, or is a bare "done"); observers never get the tile */
static void preview(aa_host *h, const aa_caller *c, const aj *s, const char *sid, char *out, size_t cap) {
    out[0] = 0;
    if (!strcmp(cmd_role(h, c, s), "observer")) return;
    aa_transcript *t = aa_host_transcript(h, sid);
    static const char *const kinds[] = { "text", "answer", "question", "error", "user", NULL }; /* not status: the tile shows the state */
    char *res = NULL;
    for (size_t i = t ? t->n : 0, seen = 0; i-- > 0 && seen < 64 && !out[0]; seen++) { /* bounded: a tile is a glance */
        const char *err; aj *e = aj_parse(t->e[i].json, strlen(t->e[i].json), &err); if (!e) continue;
        const char *k = aj_str(e, "k", ""), *x = aj_str(e, "t", "");
        bool want = false; for (int j = 0; kinds[j]; j++) if (!strcmp(k, kinds[j])) want = true;
        if (want && *x) one_line(x, out, cap);
        else if (!res && !strcmp(k, "result") && *x) res = strdup(x);
        aj_free(e);
    }
    if (!out[0] && res) one_line(res, out, cap);
    free(res);
}
static void ckey(const char *name, char k[96]) { snprintf(k, 96, "canvas:%s", name); }

CMD(c_canvas_view) {
    if (c && c->session_id) FAIL(E_DENIED, "the canvas belongs to people");
    const char *name = sarg(a, "name") ? sarg(a, "name") : "main"; if (!cname_ok(name)) FAIL(E_INVALID, "name: letters, digits, - _ .");
    char k[96]; ckey(name, k); const aj *cv = obj_get(h, AC_COLL_SETTINGS, k);
    double vx = aj_num(a, "x", 0), vy = aj_num(a, "y", 0), vw = aj_numr(a, "w", 1600, 1, 100000), vh = aj_numr(a, "h", 1000, 1, 100000), z = aj_numr(a, "zoom", 1, 0.02, 8);
    size_t cap = 5000; double (*xy)[2] = malloc(sizeof *xy * cap); const char **ids = malloc(sizeof *ids * cap);
    if (!xy || !ids) { free(xy); free(ids); FAIL(E_INTERNAL, "out of memory"); }
    size_t n = tiles(h, c, cv, sarg(a, "project"), xy, ids, cap);
    const char *q = sarg(a, "search");
    double minx = 1e18, miny = 1e18, maxx = -1e18, maxy = -1e18; size_t shown = 0;
    jw_key(w, "tiles"); jw_arr(w);
    for (size_t i = 0; i < n; i++) {
        if (xy[i][0] < minx) minx = xy[i][0];
        if (xy[i][1] < miny) miny = xy[i][1];
        if (xy[i][0] + TW > maxx) maxx = xy[i][0] + TW;
        if (xy[i][1] + TH > maxy) maxy = xy[i][1] + TH;
        /* world rectangle of the viewport: (vx, vy) is its top-left in world units, w/h in screen pixels */
        bool vis = xy[i][0] < vx + vw / z && xy[i][0] + TW > vx && xy[i][1] < vy + vh / z && xy[i][1] + TH > vy;
        const aj *s = obj_get(h, AC_COLL_SESSIONS, ids[i]);
        bool hit = q && (strcasestr(aj_str(s, "title", ""), q) || strcasestr(aj_str(s, "last_result", ""), q));
        if (!vis && !hit) continue;
        shown++;
        jw_obj(w); jw_kstr(w, "session_id", ids[i]); jw_kstr(w, "title", aj_str(s, "title", "")); jw_kstr(w, "state", aj_str(s, "state", ""));
        jw_kint(w, "x", (long long)xy[i][0]); jw_kint(w, "y", (long long)xy[i][1]); jw_kbool(w, "visible", vis); if (hit) jw_kbool(w, "match", true);
        if (vis) { char pv[161]; preview(h, c, s, ids[i], pv, sizeof pv); if (*pv) jw_kstr(w, "preview", pv); } /* live line for visible tiles only */
        jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kint(w, "total", (long long)n); jw_kint(w, "sent", (long long)shown);
    if (n) { /* the viewport that fits everything */
        double fz = fmin(vw / (maxx - minx + 2 * GAP), vh / (maxy - miny + 2 * GAP)); if (fz > 1) fz = 1;
        if (fz < 0.02) fz = 0.02;
        jw_key(w, "fit"); jw_obj(w); jw_kint(w, "x", (long long)(minx - GAP)); jw_kint(w, "y", (long long)(miny - GAP)); jw_key(w, "zoom"); jw_num(w, floor(fz * 1000) / 1000); jw_end_obj(w);
    }
    free(xy); free(ids);
    return 0;
}

/* move a tile, save a tile's view state, or select one (which gives the saved state back) */
CMD(c_canvas_tile) {
    if (c && c->session_id) FAIL(E_DENIED, "the canvas belongs to people");
    const char *name = sarg(a, "name") ? sarg(a, "name") : "main"; if (!cname_ok(name)) FAIL(E_INVALID, "name: letters, digits, - _ .");
    const char *sid = sarg(a, "session_id"), *op = aj_str(a, "op", "");
    const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    char k[96]; ckey(name, k); const aj *c0 = obj_get(h, AC_COLL_SETTINGS, k);
    aj *cv = c0 ? aj_clone(c0) : aj_new(AJ_OBJ);
    if (!aj_get(cv, "pos")) aj_set(cv, "pos", aj_new(AJ_OBJ));
    if (!aj_get(cv, "views")) aj_set(cv, "views", aj_new(AJ_OBJ));
    if (!strcmp(op, "move")) {
        aj *p = aj_new(AJ_OBJ); aj_set_num(p, "x", aj_numr(a, "x", 0, -1e7, 1e7)); aj_set_num(p, "y", aj_numr(a, "y", 0, -1e7, 1e7)); aj_set(aj_get(cv, "pos"), sid, p);
    } else if (!strcmp(op, "save_view")) {
        aj *v = aj_new(AJ_OBJ);
        aj_set_num(v, "scroll", aj_numr(a, "scroll", 0, 0, 1e12)); aj_set_num(v, "cursor", aj_numr(a, "cursor", 0, 0, 1e12));
        const char *f = aj_str(a, "focus", "composer"); if (strcmp(f, "composer") && strcmp(f, "transcript") && strcmp(f, "terminal") && strcmp(f, "diff")) { aj_free(v); aj_free(cv); FAIL(E_INVALID, "focus is composer, transcript, terminal or diff"); }
        aj_set_str(v, "focus", f); aj_set(aj_get(cv, "views"), sid, v);
    } else if (!strcmp(op, "select")) {
        const aj *v = aj_get(aj_get(cv, "views"), sid);
        jw_key(w, "view"); if (v) jw_value(w, v); else { jw_obj(w); jw_kint(w, "scroll", 0); jw_kint(w, "cursor", 0); jw_kstr(w, "focus", "composer"); jw_end_obj(w); }
        aj_set_str(cv, "selected", sid);
    } else { aj_free(cv); FAIL(E_INVALID, "op is move, save_view or select"); }
    aa_host_put(h, AC_COLL_SETTINGS, k, cv);
    jw_kstr(w, "session_id", sid);
    return 0;
}
