/* F022 turn inspection: one step per page plus the final answer. A long turn is indexed by scanning
 * event kinds only (no full parse of every event); a page or one step is parsed on demand. The
 * summary names failing steps so a client can jump to one and its related patch directly. */
#include "cmd_int.h"
#include "git/git.h"
#include <ctype.h>
#include <strings.h>

/* events of this attempt that count as steps: tool calls (k:"tool") */
static bool is_step_json(const char *j) { return !strncmp(j, "{\"attempt\":", 11) ? strstr(j, "\"k\":\"tool\"") != NULL : !strncmp(j, "{\"k\":\"tool\"", 11); }
static int attempt_of(const char *j) { const char *p = strstr(j, "\"attempt\":"); return p ? atoi(p + 10) : 0; }
static int last_attempt(const aj *s) { return (int)aj_num(s, "attempt", 1); }

/* Test results read from command output: the last summary line wins. Understood: "N passed/passing",
 * "N failed/failing/failures/errors" on one line (pytest, jest, cargo, mocha, this project's own),
 * ctest's "P% tests passed, M tests failed out of T", and go's per-test "--- PASS:" / "--- FAIL:".
 * shortcut: summary lines in English only; add a framework when its output is not recognised. */
typedef struct { long passed, failed; bool found; } test_counts;
static bool word_at(const char *p, const char *const *ws) { for (int i = 0; ws[i]; i++) if (!strncasecmp(p, ws[i], strlen(ws[i]))) return true; return false; }
static void scan_line(const char *b, const char *e, test_counts *tc, long *gopass, long *gofail) {
    char ln[1024]; size_t n = 0;
    for (const char *p = b; p < e && n + 1 < sizeof ln; p++) { /* drop ANSI escapes */
        if (*p == 0x1b) { p++; if (p < e && *p == '[') { while (p + 1 < e && !((p[1] >= '@' && p[1] <= '~'))) p++; p++; } continue; }
        ln[n++] = *p;
    }
    ln[n] = 0;
    if (strstr(ln, "--- PASS:")) (*gopass)++;
    if (strstr(ln, "--- FAIL:")) (*gofail)++;
    const char *ct = strstr(ln, "% tests passed, ");
    if (ct) { long m = 0, t = 0; if (sscanf(ct, "%% tests passed, %ld tests failed out of %ld", &m, &t) == 2 && t >= m) { tc->passed = t - m; tc->failed = m; tc->found = true; } return; }
    static const char *const PASSW[] = { "passed", "passing", NULL }, *const FAILW[] = { "failed", "failing", "failures", "failure", "errors", "error", NULL };
    long ps = -1, fs = -1;
    for (const char *p = ln; *p; p++) {
        if (!isdigit((unsigned char)*p) || (p > ln && isalnum((unsigned char)p[-1]))) continue;
        char *q; long v = strtol(p, &q, 10); const char *wd = q; while (*wd == ' ') wd++;
        if (word_at(wd, PASSW)) ps = v; else if (word_at(wd, FAILW)) fs = v;
        p = q - 1;
    }
    if (ps >= 0 && fs >= 0) { tc->passed = ps; tc->failed = fs; tc->found = true; }
    else if (ps >= 0 || fs >= 0) { if (ps >= 0) tc->passed = ps; if (fs >= 0) tc->failed = fs; tc->found = true; } /* mocha puts passing and failing on separate lines */
}
static void scan_tests(const char *text, test_counts *tc, long *gopass, long *gofail) {
    for (const char *b = text; *b;) { const char *e = b + strcspn(b, "\r\n"); scan_line(b, e, tc, gopass, gofail); b = *e ? e + 1 : e; }
}
/* counts for the output events in [from, to) */
static test_counts tests_in(aa_transcript *t, size_t from, size_t to) {
    test_counts tc = {0}; long gp = 0, gf = 0;
    for (size_t i = from; i < to && i < t->n; i++) {
        const char *j = t->e[i].json;
        if (!strcasestr(j, "pass") && !strcasestr(j, "fail") && !strcasestr(j, "error")) continue; /* most events: no parse */
        const char *e2; aj *ev = aj_parse(j, strlen(j), &e2); if (!ev) continue;
        if (*aj_str(ev, "t", "")) scan_tests(aj_str(ev, "t", ""), &tc, &gp, &gf);
        aj_free(ev);
    }
    if (!tc.found && (gp || gf)) { tc.passed = gp; tc.failed = gf; tc.found = true; }
    return tc;
}
int cmd_steps_selftest(void) {
    static const struct { const char *out; long p, f; } C[] = {
        { "===== 3 passed, 1 failed in 0.12s =====", 3, 1 }, { "Tests:       2 failed, 5 passed, 7 total", 5, 2 },
        { "test result: FAILED. 8 passed; 1 failed; 0 ignored", 8, 1 }, { "  4 passing (20ms)\n  2 failing", 4, 2 },
        { "--- PASS: TestA (0.00s)\n--- FAIL: TestB (0.01s)\n--- PASS: TestC", 2, 1 },
        { "\x1b[32m100% tests passed, 0 tests failed out of 6\x1b[0m", 6, 0 }, { "/x/test_host.c: 1300 passed, 0 failed", 1300, 0 },
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof C / sizeof *C; i++) { test_counts tc = {0}; long gp = 0, gf = 0; scan_tests(C[i].out, &tc, &gp, &gf);
        if (!tc.found && (gp || gf)) { tc.passed = gp; tc.failed = gf; tc.found = true; }
        if (!tc.found || tc.passed != C[i].p || tc.failed != C[i].f) bad++; }
    test_counts tc = {0}; long gp = 0, gf = 0; scan_tests("compiled 12 files", &tc, &gp, &gf); if (tc.found) bad++; /* no summary: no claim */
    return bad;
}
typedef struct { size_t ev; } step_ix;
/* indexes of step events for one attempt; caller frees */
static step_ix *index_steps(aa_transcript *t, int attempt, size_t *n) {
    *n = 0; if (!t) return NULL;
    step_ix *v = NULL; size_t cap = 0;
    for (size_t i = 0; i < t->n; i++) {
        const char *j = t->e[i].json;
        if (!is_step_json(j) || attempt_of(j) != attempt) continue;
        if (*n == cap) { cap = cap ? cap * 2 : 64; step_ix *nv = realloc(v, cap * sizeof *v); if (!nv) break; v = nv; }
        v[(*n)++].ev = i;
    }
    return v;
}
static void write_step(aa_jw *w, aa_transcript *t, size_t idx, size_t ev) {
    const char *err; aj *e = aj_parse(t->e[ev].json, strlen(t->e[ev].json), &err);
    jw_obj(w); jw_kint(w, "index", (long long)idx); jw_kint(w, "seq", t->e[ev].seq);
    jw_kstr(w, "op", aj_str(e, "op", "")); jw_kbool(w, "ok", aj_bool(e, "ok", true));
    if (sarg(e, "detail")) jw_kstr(w, "detail", aj_str(e, "detail", ""));
    if (ev + 1 < t->n) { const aj *nx = NULL; const char *e2; aj *n2 = aj_parse(t->e[ev + 1].json, strlen(t->e[ev + 1].json), &e2); nx = n2; long long d = (long long)(aj_num(nx, "ts", 0) - aj_num(e, "ts", 0)); if (d >= 0) jw_kint(w, "duration_ms", d); aj_free(n2); }
    jw_end_obj(w); aj_free(e);
}

CMD(c_session_steps) {
    const char *sid = sarg(a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    int att = AJ_INT(int, a, "attempt", last_attempt(s));
    int size = AJ_INT(int, a, "page_size", 20); if (size < 1) size = 1; if (size > 100) size = 100;
    int page = AJ_INT(int, a, "page", 0); if (page < 0) page = 0;
    aa_transcript *t = aa_host_transcript(h, sid);
    size_t n = 0; step_ix *v = index_steps(t, att, &n);
    jw_kint(w, "attempt", att); jw_kint(w, "total_steps", (long long)n); jw_kint(w, "page", page); jw_kint(w, "pages", (long long)((n + (size_t)size - 1) / (size_t)size));
    jw_key(w, "steps"); jw_arr(w);
    for (size_t i = (size_t)page * (size_t)size; i < n && i < (size_t)(page + 1) * (size_t)size; i++) write_step(w, t, i, v[i].ev);
    jw_end_arr(w);
    /* summary: failing steps and the final answer, found without parsing the whole turn */
    jw_key(w, "summary"); jw_obj(w);
    jw_key(w, "failed_steps"); jw_arr(w);
    for (size_t i = 0; i < n; i++) if (strstr(t->e[v[i].ev].json, "\"ok\":false")) jw_int(w, (long long)i);
    jw_end_arr(w);
    const char *final = NULL; bool fin_ok = false;
    for (size_t i = t ? t->n : 0; i-- > 0;) { const char *j = t->e[i].json; if (attempt_of(j) == att && strstr(j, "\"k\":\"result\"")) { const char *e2; aj *r = aj_parse(j, strlen(j), &e2); if (r) { jw_kstr(w, "final_answer", aj_str(r, "t", "")); fin_ok = aj_bool(r, "ok", false); aj_free(r); final = "x"; } break; } }
    if (final) jw_kbool(w, "final_ok", fin_ok); else jw_kstr(w, "final_answer", "");
    jw_key(w, "test_runs"); jw_arr(w); /* steps whose output had a test summary (first 20) */
    for (size_t i = 0, k = 0; i < n && k < 20; i++) {
        test_counts tc = tests_in(t, v[i].ev + 1, i + 1 < n ? v[i + 1].ev : t->n);
        if (!tc.found) continue;
        jw_obj(w); jw_kint(w, "step", (long long)i); jw_kint(w, "passed", tc.passed); jw_kint(w, "failed", tc.failed); jw_end_obj(w); k++;
    }
    jw_end_arr(w);
    jw_end_obj(w);
    free(v);
    return 0;
}

/* one step and what belongs to it: the output events after it (bounded) and the turn's patch for
 * the files it touched (or the whole turn's patch for a failing command) */
CMD(c_session_step) {
    const char *sid = sarg(a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    int att = AJ_INT(int, a, "attempt", last_attempt(s));
    long long idx = AJ_INT(long long, a, "index", -1);
    aa_transcript *t = aa_host_transcript(h, sid);
    size_t n = 0; step_ix *v = index_steps(t, att, &n);
    if (idx < 0 || (size_t)idx >= n) { free(v); FAIL(E_NOT_FOUND, "no step %lld in attempt %d (%zu steps)", idx, att, n); }
    size_t ev = v[idx].ev, end = (size_t)idx + 1 < n ? v[idx + 1].ev : t->n; free(v);
    jw_key(w, "step"); write_step(w, t, (size_t)idx, ev);
    jw_key(w, "output"); jw_arr(w);
    size_t shown = 0, bytes = 0;
    for (size_t i = ev + 1; i < end && shown < 50 && bytes < 64 * 1024; i++) { jw_raw(w, t->e[i].json); shown++; bytes += strlen(t->e[i].json); }
    jw_end_arr(w);
    if (ev + 1 + shown < end) jw_kint(w, "output_more", (long long)(end - ev - 1 - shown));
    { test_counts tc = tests_in(t, ev + 1, end); if (tc.found) { jw_key(w, "tests"); jw_obj(w); jw_kint(w, "passed", tc.passed); jw_kint(w, "failed", tc.failed); jw_end_obj(w); } }
    /* the related patch: this attempt's checkpoints */
    const aj *cps = aj_get(s, "checkpoints"); const char *before = NULL, *after = NULL;
    for (const aj *x = cps ? cps->child : NULL; x; x = x->next) if (aj_num(x, "attempt", 0) == att) { before = sarg(x, "before"); after = sarg(x, "after"); }
    const char *e2; aj *se = aj_parse(t->e[ev].json, strlen(t->e[ev].json), &e2);
    const char *path = sarg(se, "detail") && !strcmp(aj_str(se, "op", ""), "edit") ? sarg(se, "detail") : NULL;
    if (before && after) {
        aa_buf d = {0}; const char *wt = aj_str(s, "worktree", aj_str(s, "cwd", "."));
        const char *args[] = { "diff", "--no-color", "--no-ext-diff", "--no-textconv", before, after, path ? "--" : NULL, path, NULL };
        if (!aa_git(wt, args, &d, 30000)) {
            bool cut = d.n > 64 * 1024; if (cut) { d.n = 64 * 1024; d.p[d.n] = 0; }
            jw_kstr(w, "related_patch", aa_buf_cstr(&d)); jw_kstr(w, "patch_scope", path ? path : "whole turn");
            if (cut) jw_kstr(w, "patch_note", "patch shown up to 64 KiB; session.diff gives all of it");
        }
        aa_buf_free(&d);
    } else jw_kstr(w, "patch_note", "this turn has no checkpoints (not a git folder, or still running)");
    aj_free(se);
    return 0;
}
