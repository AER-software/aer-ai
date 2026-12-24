/* F011 pane layouts for a workspace: aer-terminal's own layout engine (linked), panes holding one
 * or more items (chat, terminal, note, diff, preview) as a stack; undo, cancellable drags, edge
 * drop with preview, maximize/restore, equalize, rows/columns/grid/main-and-stack, close and reopen
 * in place. Geometry is computed for the area the client gives. */
#include "cmd_int.h"
#ifdef AA_HAVE_AER_VT
#include <aer/layout.h>

typedef struct { aer_layout l; aj *panes; uint32_t next; } ws;

static bool name_ok(const char *n) { if (!n || !*n || strlen(n) > 64) return false; for (; *n; n++) if (!(isalnum((unsigned char)*n) || strchr("-_.", *n))) return false; return true; }
static void key_of(const char *name, char k[96]) { snprintf(k, 96, "layout:%s", name); }

static int load(aa_host *h, const char *name, ws *s) {
    memset(s, 0, sizeof *s);
    char k[96]; key_of(name, k); const aj *r = obj_get(h, AC_COLL_SETTINGS, k);
    s->panes = r && aj_get(r, "panes") ? aj_clone(aj_get(r, "panes")) : aj_new(AJ_OBJ);
    s->next = r ? (uint32_t)aj_num(r, "next", 1) : 1;
    if (!r || !*aj_str(r, "tree", "") || aer_layout_load(&s->l, aj_str(r, "tree", ""))) { aer_layout_init(&s->l, 0); return r ? 0 : 1; } /* 1 = new and empty */
    s->l.zoomed = -1; /* the text form has no zoom; it is restored below */
    if (aj_num(r, "zoomed", -1) >= 0) { uint32_t f = aer_layout_focused(&s->l); aer_layout_focus_pane(&s->l, (uint32_t)aj_num(r, "zoomed", 0)); aer_layout_toggle_zoom(&s->l); aer_layout_focus_pane(&s->l, f); }
    if (aj_num(r, "focus", -1) >= 0) aer_layout_focus_pane(&s->l, (uint32_t)aj_num(r, "focus", 0));
    return 0;
}
static aj *snapshot(const ws *s) {
    char t[8192]; aer_layout_save(&s->l, t, sizeof t);
    aj *o = aj_new(AJ_OBJ); aj_set_str(o, "tree", s->panes->len ? t : ""); aj_set(o, "panes", aj_clone(s->panes)); aj_set_num(o, "next", s->next);
    aj_set_num(o, "focus", s->panes->len ? (double)aer_layout_focused(&s->l) : -1.0); /* (double): -1 must not become a uint32 */
    aj_set_num(o, "zoomed", s->l.zoomed >= 0 ? (double)s->l.n[s->l.zoomed].pane : -1.0);
    return o;
}
static void save(aa_host *h, const char *name, const ws *s, const aj *undo, const aj *drag) {
    char k[96]; key_of(name, k); aj *o = snapshot(s);
    if (undo) aj_set(o, "undo", aj_clone(undo));
    if (drag) aj_set(o, "drag", aj_clone(drag));
    aa_host_put(h, AC_COLL_SETTINGS, k, o);
}
static void out(aa_jw *w, const ws *s, const aj *a) {
    aer_rect area = { 0, 0, AJ_INT(int, a, "w", 1600), AJ_INT(int, a, "h", 1000) }; int gap = AJ_INT(int, a, "gap", 2);
    aer_pane_rect pr[AER_LAYOUT_MAX_PANES]; size_t n = s->panes->len ? aer_layout_rects(&s->l, area, gap, pr, AER_LAYOUT_MAX_PANES) : 0;
    char t[8192]; aer_layout_save(&s->l, t, sizeof t); jw_kstr(w, "tree", s->panes->len ? t : "");
    jw_kint(w, "focus", s->panes->len ? (long long)aer_layout_focused(&s->l) : -1); jw_kbool(w, "maximized", s->l.zoomed >= 0);
    jw_key(w, "panes"); jw_arr(w);
    for (size_t i = 0; i < n; i++) {
        char id[16]; snprintf(id, sizeof id, "%u", pr[i].pane); const aj *p = aj_get(s->panes, id);
        jw_obj(w); jw_kint(w, "pane", pr[i].pane); jw_kint(w, "x", pr[i].r.x); jw_kint(w, "y", pr[i].r.y); jw_kint(w, "w", pr[i].r.w); jw_kint(w, "h", pr[i].r.h);
        if (p) { jw_key(w, "items"); jw_value(w, aj_get(p, "items")); jw_kint(w, "active", (long long)aj_num(p, "active", 0)); }
        jw_end_obj(w);
    }
    jw_end_arr(w);
}

CMD(c_layout_get) {
    if (c && c->session_id) FAIL(E_DENIED, "layouts belong to people");
    if (!name_ok(sarg(a, "name"))) FAIL(E_INVALID, "name: letters, digits, - _ .");
    ws s; load(h, sarg(a, "name"), &s); out(w, &s, a); aj_free(s.panes);
    return 0;
}

static enum aer_dir dir_of(const char *d, bool *ok) { *ok = true; if (!strcmp(d, "left")) return AER_DIR_LEFT; if (!strcmp(d, "right")) return AER_DIR_RIGHT; if (!strcmp(d, "up") || !strcmp(d, "top")) return AER_DIR_UP; if (!strcmp(d, "down") || !strcmp(d, "bottom")) return AER_DIR_DOWN; *ok = false; return AER_DIR_LEFT; }
static aj *item_of(const aj *a) {
    static const char *const K[] = { "chat", "terminal", "note", "diff", "preview", "browser", "files", NULL };
    const char *k = sarg(a, "kind"); bool ok = false; for (int i = 0; K[i]; i++) if (k && !strcmp(k, K[i])) ok = true;
    if (!ok || !sarg(a, "ref") || strlen(sarg(a, "ref")) > 200) return NULL;
    aj *it = aj_new(AJ_OBJ); aj_set_str(it, "kind", k); aj_set_str(it, "ref", sarg(a, "ref")); return it;
}
/* moves pane p next to target t at an edge (the drop of a drag) */
static int drop_at(ws *s, aer_rect area, int gap, uint32_t p, uint32_t t, enum aer_dir e) {
    if (p == t || aer_layout_count(&s->l) < 2 || aer_layout_remove(&s->l, p)) return -1;
    if (!aer_layout_focus_pane(&s->l, t)) return -1;
    if (aer_layout_split(&s->l, e == AER_DIR_LEFT || e == AER_DIR_RIGHT ? AER_SPLIT_H : AER_SPLIT_V, p)) return -1;
    if (e == AER_DIR_LEFT || e == AER_DIR_UP) aer_layout_swap_dir(&s->l, area, gap, e); /* the new pane goes first */
    return 0;
}

CMD(c_layout_edit) {
    if (c && c->session_id) FAIL(E_DENIED, "layouts belong to people");
    const char *name = sarg(a, "name"), *op = aj_str(a, "op", "");
    if (!name_ok(name)) FAIL(E_INVALID, "name: letters, digits, - _ .");
    ws s; int fresh = load(h, name, &s);
    char k[96]; key_of(name, k); const aj *r0 = obj_get(h, AC_COLL_SETTINGS, k);
    aj *undo = r0 && aj_get(r0, "undo") ? aj_clone(aj_get(r0, "undo")) : aj_new(AJ_ARR);
    aj *drag = r0 && aj_get(r0, "drag") ? aj_clone(aj_get(r0, "drag")) : NULL;
    aer_rect area = { 0, 0, AJ_INT(int, a, "w", 1600), AJ_INT(int, a, "h", 1000) }; int gap = AJ_INT(int, a, "gap", 2);
    uint32_t pane = aj_get(a, "pane") ? (uint32_t)AJ_INT(long, a, "pane", 0) : aer_layout_focused(&s.l); char pid[16]; snprintf(pid, sizeof pid, "%u", pane);
    bool record = true, preview = aj_bool(a, "preview", false), ok = true; const char *bad = NULL;
    aj *before = snapshot(&s);
    if (strcmp(op, "open") && strcmp(op, "undo") && strcmp(op, "drag_cancel") && !s.panes->len) bad = "the layout is empty; open something first";
    else if (!strcmp(op, "open")) {
        aj *it = item_of(a);
        if (!it) bad = "open needs kind (chat, terminal, note, diff, preview, browser, files) and ref";
        else if (s.panes->len >= AER_LAYOUT_MAX_PANES) { aj_free(it); bad = "a layout holds at most 64 panes"; }
        else {
            uint32_t np = s.next++; char nid[16]; snprintf(nid, sizeof nid, "%u", np);
            const char *sp = aj_str(a, "split", "auto");
            if (fresh || !s.panes->len) aer_layout_init(&s.l, np);
            else if (!strcmp(sp, "h") ? aer_layout_split(&s.l, AER_SPLIT_H, np) : !strcmp(sp, "v") ? aer_layout_split(&s.l, AER_SPLIT_V, np) : aer_layout_split_auto(&s.l, area, gap, np) < 0) { aj_free(it); bad = "no room for another pane"; }
            if (!bad) { aj *pn = aj_new(AJ_OBJ); aj *its = aj_new(AJ_ARR); aj_push(its, it); aj_set(pn, "items", its); aj_set_num(pn, "active", 0); aj_set(s.panes, nid, pn); }
        }
    } else if (!aj_get(s.panes, pid)) bad = "no such pane";
    else if (!strcmp(op, "close")) {
        if (aer_layout_count(&s.l) == 1) { aj_del(s.panes, pid); aer_layout_init(&s.l, 0); }
        else if (aer_layout_remove(&s.l, pane)) bad = "could not close it"; else aj_del(s.panes, pid);
    } else if (!strcmp(op, "focus")) { aer_layout_focus_pane(&s.l, pane); record = false; }
    else if (!strcmp(op, "maximize")) { aer_layout_focus_pane(&s.l, pane); if (s.l.zoomed < 0) aer_layout_toggle_zoom(&s.l); }
    else if (!strcmp(op, "restore_all")) { if (s.l.zoomed >= 0) aer_layout_toggle_zoom(&s.l); }
    else if (!strcmp(op, "equalize")) aer_layout_balance(&s.l);
    else if (!strcmp(op, "arrange")) {
        const char *m = aj_str(a, "mode", ""); enum aer_arrange ar = !strcmp(m, "columns") ? AER_ARRANGE_COLUMNS : !strcmp(m, "rows") ? AER_ARRANGE_ROWS : !strcmp(m, "grid") ? AER_ARRANGE_GRID : AER_ARRANGE_MAIN;
        if (strcmp(m, "columns") && strcmp(m, "rows") && strcmp(m, "grid") && strcmp(m, "main_stack")) bad = "mode is rows, columns, grid or main_stack";
        else { aer_layout_focus_pane(&s.l, pane); if (aer_layout_arrange(&s.l, ar)) bad = "could not arrange"; }
    } else if (!strcmp(op, "resize")) { enum aer_dir d = dir_of(aj_str(a, "dir", ""), &ok); aer_layout_focus_pane(&s.l, pane); if (!ok || !aer_layout_resize(&s.l, d, (float)aj_numr(a, "delta", 0.05, 0.01, 0.5))) bad = "resize needs dir (left, right, up, down) and room to grow"; }
    else if (!strcmp(op, "drop")) { /* drag a pane to an edge of another; preview shows the result without keeping it */
        bool okd; enum aer_dir e = dir_of(aj_str(a, "edge", ""), &okd); uint32_t t = (uint32_t)AJ_INT(long, a, "target", -1); char tid[16]; snprintf(tid, sizeof tid, "%u", t);
        if (!okd || !aj_get(s.panes, tid) || drop_at(&s, area, gap, pane, t, e)) bad = "drop needs another pane as target and an edge (left, right, top, bottom)";
    } else if (!strcmp(op, "stack")) { /* put this pane's items on top of the target's stack */
        uint32_t t = (uint32_t)AJ_INT(long, a, "target", -1); char tid[16]; snprintf(tid, sizeof tid, "%u", t); aj *tp = aj_get(s.panes, tid);
        if (!tp || t == pane || aer_layout_remove(&s.l, pane)) bad = "stack needs another pane as target";
        else { aj *its = aj_get(tp, "items"); for (const aj *x = aj_get(aj_get(s.panes, pid), "items")->child; x; x = x->next) aj_push(its, aj_clone(x)); aj_set_num(tp, "active", (double)(its->len - 1)); aj_del(s.panes, pid); aer_layout_focus_pane(&s.l, t); }
    } else if (!strcmp(op, "activate")) { /* a tab of the pane's stack comes to the front; the pane gets focus */
        aj *pp = aj_get(s.panes, pid), *its = aj_get(pp, "items"); long ix = AJ_INT(long, a, "index", -1);
        if (!its || ix < 0 || (size_t)ix >= its->len) bad = "activate needs index: one of the pane's items";
        else { aj_set_num(pp, "active", (double)ix); aer_layout_focus_pane(&s.l, pane); record = false; }
    } else if (!strcmp(op, "move_item")) { /* one tab to another pane, in front there; a pane left empty closes */
        uint32_t t = (uint32_t)AJ_INT(long, a, "target", -1); char tid[16]; snprintf(tid, sizeof tid, "%u", t);
        aj *pp = aj_get(s.panes, pid), *its = aj_get(pp, "items"), *tp = aj_get(s.panes, tid); long ix = AJ_INT(long, a, "index", -1);
        if (!its || !tp || t == pane || ix < 0 || (size_t)ix >= its->len) bad = "move_item needs index (one of the pane's items) and another pane as target";
        else if (its->len == 1 && aer_layout_remove(&s.l, pane)) bad = "cannot close the emptied pane";
        else {
            aj *ti = aj_get(tp, "items"); aj_push(ti, aj_detach_at(its, (size_t)ix)); aj_set_num(tp, "active", (double)(ti->len - 1));
            if (!its->len) aj_del(s.panes, pid);
            else { long act = AJ_INT(long, pp, "active", 0); if (act >= ix && act > 0) act--; aj_set_num(pp, "active", (double)act); }
            aer_layout_focus_pane(&s.l, t);
        }
    } else if (!strcmp(op, "tile")) { /* every item of a stack in its own pane */
        aj *pp = aj_get(s.panes, pid); aj *its = aj_get(pp, "items");
        while (!bad && its->len > 1) {
            uint32_t np = s.next++; char nid[16]; snprintf(nid, sizeof nid, "%u", np);
            aer_layout_focus_pane(&s.l, pane);
            if (aer_layout_split_auto(&s.l, area, gap, np) < 0) { bad = "no room to tile"; break; }
            aj *pn = aj_new(AJ_OBJ); aj *one = aj_new(AJ_ARR); aj_push(one, aj_detach_at(its, its->len - 1)); aj_set(pn, "items", one); aj_set_num(pn, "active", 0); aj_set(s.panes, nid, pn);
        }
        aj_set_num(pp, "active", 0);
    } else if (!strcmp(op, "drag_begin")) { /* a divider drag; drag_cancel puts everything back */
        int node = aer_layout_divider_at(&s.l, area, gap, AJ_INT(int, a, "x", 0), AJ_INT(int, a, "y", 0), 4);
        if (node < 0) bad = "no divider there";
        else { aj_free(drag); drag = aj_new(AJ_OBJ); aj_set_num(drag, "node", node); aj_set(drag, "before", aj_clone(before)); record = false; }
    } else if (!strcmp(op, "drag_move")) {
        if (!drag) bad = "no drag in progress";
        else { aer_layout_drag(&s.l, area, gap, (int)aj_num(drag, "node", 0), AJ_INT(int, a, "x", 0), AJ_INT(int, a, "y", 0)); record = false; }
    } else if (!strcmp(op, "drag_end")) {
        if (!drag) bad = "no drag in progress";
        else { aj_free(before); before = aj_clone(aj_get(drag, "before")); aj_free(drag); drag = NULL; }
    } else bad = "op is open, close, focus, activate, maximize, restore_all, equalize, arrange, resize, drop, stack, tile, drag_begin, drag_move, drag_end, drag_cancel or undo";
    if (!bad && !strcmp(op, "drag_cancel")) bad = NULL;
    if (!strcmp(op, "undo") || !strcmp(op, "drag_cancel")) {
        bad = NULL;
        const aj *back = !strcmp(op, "drag_cancel") ? (drag ? aj_get(drag, "before") : NULL) : (undo->len ? aj_at(undo, undo->len - 1) : NULL);
        if (!back) bad = !strcmp(op, "undo") ? "nothing to undo" : "no drag in progress";
        else {
            aj_free(s.panes); s.panes = aj_clone(aj_get(back, "panes")); s.next = (uint32_t)aj_num(back, "next", 1);
            if (!*aj_str(back, "tree", "") || aer_layout_load(&s.l, aj_str(back, "tree", ""))) aer_layout_init(&s.l, 0);
            s.l.zoomed = -1;
            if (aj_num(back, "zoomed", -1) >= 0) { aer_layout_focus_pane(&s.l, (uint32_t)aj_num(back, "zoomed", 0)); aer_layout_toggle_zoom(&s.l); }
            if (aj_num(back, "focus", -1) >= 0) aer_layout_focus_pane(&s.l, (uint32_t)aj_num(back, "focus", 0));
            if (!strcmp(op, "undo")) aj_free(aj_detach_at(undo, undo->len - 1));
            aj_free(drag); drag = NULL; record = false;
        }
    }
    if (bad) { aj_free(before); aj_free(undo); aj_free(drag); aj_free(s.panes); FAIL(E_INVALID, "%s", bad); }
    if (!preview) {
        if (record) { aj_push(undo, before); before = NULL; while (undo->len > 50) aj_free(aj_detach_at(undo, 0)); }
        save(h, name, &s, undo, drag);
    }
    jw_kbool(w, "preview", preview); out(w, &s, a);
    aj_free(before); aj_free(undo); aj_free(drag); aj_free(s.panes);
    return 0;
}
#else
CMD(c_layout_get) { (void)h; (void)c; (void)a; (void)w; FAIL(E_UNAVAILABLE, "this build has no layout engine (aer-terminal was not found)"); }
CMD(c_layout_edit) { (void)h; (void)c; (void)a; (void)w; FAIL(E_UNAVAILABLE, "this build has no layout engine (aer-terminal was not found)"); }
#endif
