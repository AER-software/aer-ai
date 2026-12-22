/* F050 multi-repo tasks: one task, one worktree session per repository, each on its own base.
 * Status, diffs and failures are reported per repository. Commits are separate per repository and
 * are never presented as atomic: when one fails, the others stay committed and the result says so. */
#include "cmd_int.h"
#include "git/git.h"

static void trim(aa_buf *b) { while (b->n && (b->p[b->n - 1] == '\n' || b->p[b->n - 1] == ' ')) b->n--; if (b->p) b->p[b->n] = 0; }
static aj *task_get_raw(aa_host *h, const char *id) { char k[80]; snprintf(k, sizeof k, "task:%s", id ? id : ""); return obj_get(h, AC_COLL_SETTINGS, k); }
/* a task exists for a caller only if every session it started is visible to them */
static aj *task_get(aa_host *h, const aa_caller *c, const char *id) {
    aj *rec = task_get_raw(h, id); if (!rec) return NULL;
    bool any = false;
    for (const aj *x = aj_get(rec, "repos") ? aj_get(rec, "repos")->child : NULL; x; x = x->next) {
        const char *sid = sarg(x, "session_id"); if (!sid) continue;
        aj *s = obj_get(h, AC_COLL_SESSIONS, sid); if (s && !cmd_visible(h, c, s)) return NULL;
        any = any || s;
    }
    return any ? rec : NULL;
}
static const char *base_name(const char *p) { const char *b = strrchr(p, '/'); return b && b[1] ? b + 1 : p; }

CMD(c_task_open) {
    const char *title = aj_str(a, "title", "task"), *prompt = sarg(a, "prompt"), *label = sarg(a, "label");
    const aj *repos = aj_get(a, "repos");
    if (!repos || repos->t != AJ_ARR || repos->len < 1 || repos->len > 8) FAIL(E_INVALID, "repos: 1 to 8 entries ({cwd, base})");
    /* resolve every repository first, so nothing starts when one is wrong */
    char roots[8][1024], bases[8][64]; int n = 0;
    for (const aj *x = repos->child; x; x = x->next, n++) {
        aa_repo r; const char *cwd = sarg(x, "cwd");
        if (!cwd || aa_git_inspect(cwd, &r) || !r.is_git) FAIL(E_INVALID, "repos[%d]: not a git repository", n);
        for (int j = 0; j < n; j++) if (!strcmp(roots[j], r.root)) FAIL(E_INVALID, "repos[%d]: the same repository twice", n);
        snprintf(roots[n], sizeof roots[n], "%s", r.root);
        char rev[300]; snprintf(rev, sizeof rev, "%s^{commit}", sarg(x, "base") ? sarg(x, "base") : "HEAD");
        aa_buf o = {0}; const char *rp[] = { "rev-parse", "--verify", "--quiet", rev, NULL };
        if (rev[0] == '-' || aa_git(r.root, rp, &o, 10000)) { aa_buf_free(&o); FAIL(E_INVALID, "repos[%d]: base is not a commit", n); }
        trim(&o); snprintf(bases[n], sizeof bases[n], "%s", aa_buf_cstr(&o)); aa_buf_free(&o);
    }
    char tid[48]; aa_host_new_id(h, "t", tid);
    aj *rec = aj_new(AJ_OBJ); aj_set_str(rec, "title", title); if (label) aj_set_str(rec, "label", label);
    aj_set_num(rec, "created", (double)aa_now_ms()); aj *list = aj_new(AJ_ARR); aj_set(rec, "repos", list);
    aa_buf others = {0};
    for (int i = 0; i < n; i++) aa_buf_printf(&others, "%s- %s (%s)\n", others.n ? "" : "This task spans these repositories, each in its own session:\n", base_name(roots[i]), roots[i]);
    int i = 0; int rc = 0;
    for (const aj *x = repos->child; x; x = x->next, i++) {
        aj *oa = aj_new(AJ_OBJ);
        aj_set_str(oa, "cwd", roots[i]); aj_set_bool(oa, "worktree", true); aj_set_str(oa, "base", bases[i]);
        aj_set_str(oa, "agent", aj_str(x, "agent", aj_str(a, "agent", "claude")));
        if (sarg(a, "mode")) aj_set_str(oa, "mode", sarg(a, "mode"));
        if (aj_get(x, "fixture_scenario")) aj_set(oa, "fixture_scenario", aj_clone(aj_get(x, "fixture_scenario")));
        if (aj_get(x, "fixture_args")) aj_set(oa, "fixture_args", aj_clone(aj_get(x, "fixture_args")));
        char t[300]; snprintf(t, sizeof t, "%s · %s", title, base_name(roots[i])); aj_set_str(oa, "title", t);
        if (prompt) { aa_buf p = {0}; aa_buf_printf(&p, "%s\n\n%sYou are working in %s. Changes to the others happen in their own sessions; commits are per repository, never atomic.", prompt, aa_buf_cstr(&others), base_name(roots[i])); aj_set_str(oa, "prompt", aa_buf_cstr(&p)); aa_buf_free(&p); }
        char sid[48]; aa_buf e2 = {0};
        int r = cmd_open_session(h, c, oa, sid, &e2); aj_free(oa);
        aj *ent = aj_new(AJ_OBJ); aj_set_str(ent, "repo_root", roots[i]); aj_set_str(ent, "base", bases[i]);
        if (r) { aj_set_str(ent, "error", aa_buf_cstr(&e2)); rc = r; } /* the others keep going: reported per repository */
        else { aj_set_str(ent, "session_id", sid); aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_str(s, "task", tid); if (label) aj_set_str(s, "label", label); aa_host_put(h, AC_COLL_SESSIONS, sid, s); }
        aa_buf_free(&e2); aj_push(list, ent);
    }
    aa_buf_free(&others);
    char k[80]; snprintf(k, sizeof k, "task:%s", tid); aa_host_put(h, AC_COLL_SETTINGS, k, rec);
    jw_kstr(w, "task_id", tid); jw_key(w, "repos"); jw_value(w, aj_get(task_get_raw(h, tid), "repos"));
    if (rc) jw_kstr(w, "note", "some repositories could not start; see their errors");
    return 0;
}

CMD(c_task_status) {
    aj *rec = task_get(h, c, sarg(a, "task_id"));
    if (!rec) FAIL(E_NOT_FOUND, "task not found");
    jw_kstr(w, "task_id", sarg(a, "task_id")); jw_kstr(w, "title", aj_str(rec, "title", "")); jw_kbool(w, "atomic", false);
    int ok = 0, failed = 0, running = 0, total = 0;
    jw_key(w, "repos"); jw_arr(w);
    for (const aj *x = aj_get(rec, "repos")->child; x; x = x->next) {
        total++; jw_obj(w);
        jw_kstr(w, "repo", base_name(aj_str(x, "repo_root", ""))); jw_kstr(w, "repo_root", aj_str(x, "repo_root", "")); jw_kstr(w, "base", aj_str(x, "base", ""));
        const char *sid = sarg(x, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
        if (!s) { jw_kstr(w, "state", "not_started"); jw_kstr(w, "error", aj_str(x, "error", "session missing")); failed++; jw_end_obj(w); continue; }
        const char *st = aj_str(s, "state", "");
        jw_kstr(w, "session_id", sid); jw_kstr(w, "state", st); jw_kstr(w, "branch", aj_str(s, "branch", ""));
        if (!strcmp(st, "succeeded")) ok++; else if (!strcmp(st, "failed") || !strcmp(st, "cancelled") || !strcmp(st, "interrupted") || !strcmp(st, "uncertain")) { failed++; jw_kstr(w, "error", aj_str(s, "last_result", st)); } else running++;
        const char *wt = aj_str(s, "worktree", aj_str(s, "cwd", ""));
        char sh[64]; aa_buf d = {0};
        if (*wt && !aa_git_checkpoint(wt, sh) && !aa_git_diff(wt, aj_str(x, "base", ""), sh, !aj_bool(a, "patch", false), &d)) { trim(&d); jw_kstr(w, aj_bool(a, "patch", false) ? "diff" : "diff_stat", aa_buf_cstr(&d)); }
        aa_buf_free(&d);
        jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kstr(w, "state", running ? "running" : failed && ok ? "partly_failed" : failed ? "failed" : "succeeded");
    jw_kint(w, "succeeded", ok); jw_kint(w, "failed", failed); jw_kint(w, "running", running); jw_kint(w, "total", total);
    return 0;
}

/* commit each repository's staged changes with its own preview id; independent, never atomic */
CMD(c_task_commit) {
    aj *rec = task_get(h, c, sarg(a, "task_id"));
    const char *msg = sarg(a, "message"); const aj *pv = aj_get(a, "previews");
    if (!rec) FAIL(E_NOT_FOUND, "task not found");
    if (!msg || !pv || pv->t != AJ_OBJ) FAIL(E_INVALID, "message and previews {session_id: preview_id from git.commit_preview} are required");
    int done = 0, bad = 0;
    jw_kbool(w, "atomic", false); jw_key(w, "results"); jw_arr(w);
    for (const aj *x = aj_get(rec, "repos")->child; x; x = x->next) {
        const char *sid = sarg(x, "session_id"); if (!sid) continue;
        const char *p = sarg(pv, sid);
        jw_obj(w); jw_kstr(w, "repo", base_name(aj_str(x, "repo_root", ""))); jw_kstr(w, "session_id", sid);
        if (!p) { jw_kstr(w, "status", "skipped"); jw_kstr(w, "reason", "no preview given"); jw_end_obj(w); continue; }
        aj *ca = aj_new(AJ_OBJ); aj_set_str(ca, "session_id", sid); aj_set_str(ca, "message", msg); aj_set_str(ca, "preview_id", p);
        aa_buf ob = {0}, e = {0}; aa_jw cw; jw_init(&cw, &ob); jw_obj(&cw);
        int r = c_git_commit(h, c, ca, &cw, &e); jw_end_obj(&cw); aj_free(ca);
        if (r) { bad++; jw_kstr(w, "status", "failed"); jw_kstr(w, "reason", aa_buf_cstr(&e)); }
        else { done++; const char *pe; aj *res = aj_parse(ob.p, ob.n, &pe); jw_kstr(w, "status", "committed"); jw_kstr(w, "commit", aj_str(res, "commit", "")); aj_free(res); }
        aa_buf_free(&ob); aa_buf_free(&e);
        jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kint(w, "committed", done); jw_kint(w, "failed", bad);
    if (done && bad) jw_kstr(w, "note", "Partly committed: the repositories marked committed keep their commits; the failed ones have none. Commits are per repository, never atomic.");
    return 0;
}
