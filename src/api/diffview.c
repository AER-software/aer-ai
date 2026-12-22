/* F059 structured diff for review: files and hunks in order (for next/previous file and hunk),
 * unified or split rows, whitespace ignored on request, more context on request. Each hunk has an
 * id made from its path and changed content, not its line numbers, so after the underlying file
 * changes a viewer's anchor is reported as current, moved (same hunk, new place) or stale. */
#include "cmd_int.h"
#include "platform/digest.h"

typedef struct { aj *files; aj *cur_file; aj *cur_hunk; aa_buf idsrc; } dv;
static void close_hunk(dv *d) {
    if (!d->cur_hunk) return;
    char id[65]; aa_sha256_hex(d->idsrc.p ? d->idsrc.p : "", d->idsrc.n, id); id[16] = 0;
    aj_set_str(d->cur_hunk, "id", id); d->idsrc.n = 0; d->cur_hunk = NULL;
}
static void parse(dv *d, const char *p, size_t n) {
    long ol = 0, nl = 0;
    for (size_t i = 0; i < n; ) {
        const char *e = memchr(p + i, '\n', n - i); size_t L = e ? (size_t)(e - (p + i)) : n - i; const char *ln = p + i; i += L + 1;
        if (L >= 11 && !strncmp(ln, "diff --git ", 11)) {
            close_hunk(d); d->cur_file = aj_new(AJ_OBJ); aj_set(d->cur_file, "hunks", aj_new(AJ_ARR)); aj_set_str(d->cur_file, "status", "modified"); aj_push(d->files, d->cur_file);
            const char *b = NULL; for (size_t k = L; k > 13; k--) if (!strncmp(ln + k - 3, " b/", 3)) { b = ln + k; break; }
            char path[1024]; snprintf(path, sizeof path, "%.*s", b ? (int)(L - (size_t)(b - ln)) : 0, b ? b : ""); aj_set_str(d->cur_file, "path", path);
            continue;
        }
        if (!d->cur_file) continue;
        if (!strncmp(ln, "new file mode", 13)) { aj_set_str(d->cur_file, "status", "added"); continue; }
        if (!strncmp(ln, "deleted file mode", 17)) { aj_set_str(d->cur_file, "status", "deleted"); continue; }
        if (!strncmp(ln, "rename from ", 12)) { char o[1024]; snprintf(o, sizeof o, "%.*s", (int)(L - 12), ln + 12); aj_set_str(d->cur_file, "old_path", o); aj_set_str(d->cur_file, "status", "renamed"); continue; }
        if (!strncmp(ln, "Binary files", 12)) { aj_set_bool(d->cur_file, "binary", true); continue; }
        if (L >= 2 && !strncmp(ln, "@@", 2)) {
            close_hunk(d);
            long a = 0, b = 1, c = 0, dd = 1; const char *q = ln + 3;
            a = strtol(q + 1, (char **)&q, 10); if (*q == ',') b = strtol(q + 1, (char **)&q, 10);
            while (*q == ' ') q++;
            c = strtol(q + 1, (char **)&q, 10); if (*q == ',') dd = strtol(q + 1, (char **)&q, 10);
            const char *hdr = strstr(ln + 2, "@@"); hdr = hdr && (size_t)(hdr - ln) + 2 < L ? hdr + 2 : NULL;
            d->cur_hunk = aj_new(AJ_OBJ); aj_set_num(d->cur_hunk, "old_start", (double)a); aj_set_num(d->cur_hunk, "old_lines", (double)b); aj_set_num(d->cur_hunk, "new_start", (double)c); aj_set_num(d->cur_hunk, "new_lines", (double)dd);
            if (hdr) { char hb[300]; snprintf(hb, sizeof hb, "%.*s", (int)(L - (size_t)(hdr - ln)), hdr); aj_set_str(d->cur_hunk, "header", hb); }
            aj_set(d->cur_hunk, "lines", aj_new(AJ_ARR)); aj_push(aj_get(d->cur_file, "hunks"), d->cur_hunk);
            aa_buf_printf(&d->idsrc, "%s\n", aj_str(d->cur_file, "path", ""));
            ol = a; nl = c; continue;
        }
        if (!d->cur_hunk || !L || (ln[0] != ' ' && ln[0] != '+' && ln[0] != '-')) continue;
        aj *x = aj_new(AJ_OBJ); char t[2] = { ln[0], 0 }; aj_set_str(x, "t", t);
        char txt[4096]; snprintf(txt, sizeof txt, "%.*s", (int)(L - 1 > 4095 ? 4095 : L - 1), ln + 1); aj_set_str(x, "text", txt);
        if (ln[0] != '+') aj_set_num(x, "old", (double)ol++);
        if (ln[0] != '-') aj_set_num(x, "new", (double)nl++);
        aj_push(aj_get(d->cur_hunk, "lines"), x);
        if (ln[0] != ' ') { aa_buf_put(&d->idsrc, ln, L); aa_buf_putc(&d->idsrc, '\n'); } /* changed lines only: context and positions may shift */
    }
    close_hunk(d);
}
/* split layout: rows of (left, right); a run of - followed by + pairs up line by line */
static aj *split_rows(const aj *lines) {
    aj *rows = aj_new(AJ_ARR); const aj *x = lines->child;
    while (x) {
        if (!strcmp(aj_str(x, "t", ""), " ")) { aj *r = aj_new(AJ_OBJ); aj_set(r, "left", aj_clone(x)); aj_set(r, "right", aj_clone(x)); aj_push(rows, r); x = x->next; continue; }
        const aj *dels[512]; const aj *adds[512]; int nd = 0, na = 0;
        while (x && !strcmp(aj_str(x, "t", ""), "-") && nd < 512) { dels[nd++] = x; x = x->next; }
        while (x && !strcmp(aj_str(x, "t", ""), "+") && na < 512) { adds[na++] = x; x = x->next; }
        if (!nd && !na) { x = x->next; continue; }
        for (int i = 0; i < (nd > na ? nd : na); i++) {
            aj *r = aj_new(AJ_OBJ); if (i < nd) aj_set(r, "left", aj_clone(dels[i])); if (i < na) aj_set(r, "right", aj_clone(adds[i])); aj_push(rows, r);
        }
    }
    return rows;
}

CMD(c_diff_view) {
    const char *sid = sarg(a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    if (c && c->session_id && strcmp(c->session_id, sid)) FAIL(E_DENIED, "an agent reads only its own session's changes");
    char wt[4096]; snprintf(wt, sizeof wt, "%s", aj_str(s, "worktree", aj_str(s, "cwd", ".")));
    char from[64] = "";
    if (sarg(a, "from")) { const char *f = sarg(a, "from"); if (strlen(f) > 60 || *f == '-') FAIL(E_INVALID, "from is a commit"); snprintf(from, sizeof from, "%s", f); }
    else { const aj *cps = aj_get(s, "checkpoints"); const char *b = cps && cps->child ? aj_str(cps->child, "before", "") : ""; snprintf(from, sizeof from, "%s", *b ? b : "HEAD"); }
    char live[64]; if (aa_git_checkpoint(wt, live)) FAIL(E_INTERNAL, "could not snapshot the working tree");
    int ctx = AJ_INT(int, a, "context", 3);
    if (ctx < 0) ctx = 0;
    if (ctx > 1000) ctx = 1000;
    char u[16]; snprintf(u, sizeof u, "-U%d", ctx);
    const char *args[16]; int k = 0;
    args[k++] = "diff"; args[k++] = "--no-color"; args[k++] = "--no-ext-diff"; args[k++] = "--no-textconv"; args[k++] = "-M"; args[k++] = u;
    if (aj_bool(a, "ignore_whitespace", false)) args[k++] = "-w";
    args[k++] = from; args[k++] = live; args[k++] = "--";
    if (sarg(a, "path")) args[k++] = sarg(a, "path");
    args[k] = NULL;
    aa_buf o = {0}; if (aa_git(wt, args, &o, 60000)) { aa_buf_free(&o); FAIL(E_INVALID, "cannot diff from %s", from); }
    dv d = { aj_new(AJ_ARR), NULL, NULL, {0} }; parse(&d, o.p ? o.p : "", o.n); aa_buf_free(&o); aa_buf_free(&d.idsrc);
    bool split = sarg(a, "layout") && !strcmp(sarg(a, "layout"), "split");
    if (split) for (aj *f = d.files->child; f; f = f->next) for (aj *hk = aj_get(f, "hunks")->child; hk; hk = hk->next) { aj *rows = split_rows(aj_get(hk, "lines")); aj_del(hk, "lines"); aj_set(hk, "rows", rows); }
    /* where the viewer's anchor is now */
    const aj *an = aj_get(a, "anchor");
    if (an) {
        const char *ap = aj_str(an, "path", ""), *ah = aj_str(an, "hunk_id", ""); const char *st = "stale"; long fi = -1, hi = -1, i = 0;
        for (const aj *f = d.files->child; f; f = f->next, i++) { if (strcmp(aj_str(f, "path", ""), ap)) continue; long j = 0;
            for (const aj *hk = aj_get(f, "hunks")->child; hk; hk = hk->next, j++) if (!strcmp(aj_str(hk, "id", ""), ah)) { fi = i; hi = j;
                st = aj_num(hk, "new_start", 0) == aj_num(an, "new_start", -1) ? "current" : "moved"; } }
        jw_key(w, "anchor"); jw_obj(w); jw_kstr(w, "status", st); if (fi >= 0) { jw_kint(w, "file_index", fi); jw_kint(w, "hunk_index", hi); }
        if (fi < 0) jw_kstr(w, "note", "that change is no longer in the diff as it was (edited or reverted)");
        jw_end_obj(w);
    }
    jw_kstr(w, "from", from); jw_kstr(w, "to", live); jw_kstr(w, "layout", split ? "split" : "unified");
    jw_key(w, "files"); jw_value(w, d.files); aj_free(d.files);
    return 0;
}
