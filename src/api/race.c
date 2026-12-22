/* F046 races: one prompt, several agents, each in its own worktree on the same base commit.
 * Every candidate's full result is kept as a snapshot under refs/aer/race/<id>/<n>, so taking one
 * leaves the others recoverable (their branches and worktrees also stay). Taking stages the chosen
 * result in the (clean, unmoved) root checkout without committing; combining builds the mix in a
 * new review worktree, conflicts left marked there for a person or agent to resolve. */
#include "cmd_int.h"
#include "git/git.h"
#include <unistd.h>

static bool local_person(const aa_caller *c) { return c && !c->session_id && c->kind && (!strcmp(c->kind, "cli") || !strcmp(c->kind, "ui") || !strcmp(c->kind, "sdk")); }
static void trim(aa_buf *b) { while (b->n && (b->p[b->n - 1] == '\n' || b->p[b->n - 1] == ' ')) b->n--; if (b->p) b->p[b->n] = 0; }
static aj *race_get_raw(aa_host *h, const char *id) { char k[80]; snprintf(k, sizeof k, "race:%s", id ? id : ""); return obj_get(h, AC_COLL_SETTINGS, k); }
static bool vis(aa_host *h, const aa_caller *c, const char *sid) { aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; return s && cmd_visible(h, c, s); }
/* a race exists for a caller only if every candidate is visible to them (same org and principal rules as sessions) */
static aj *race_get(aa_host *h, const aa_caller *c, const char *id) {
    aj *rec = race_get_raw(h, id); if (!rec) return NULL;
    for (const aj *x = aj_get(rec, "sessions") ? aj_get(rec, "sessions")->child : NULL; x; x = x->next) if (!vis(h, c, x->s)) return NULL;
    return rec;
}

CMD(c_race_start) {
    const char *cwd = sarg(a, "cwd"), *prompt = sarg(a, "prompt");
    const aj *cands = aj_get(a, "candidates");
    if (!cwd || !prompt) FAIL(E_INVALID, "cwd and prompt are required");
    if (!cands || cands->t != AJ_ARR || cands->len < 2 || cands->len > 6) FAIL(E_INVALID, "candidates: 2 to 6 entries ({agent, model_id, ...})");
    aa_repo repo; if (aa_git_inspect(cwd, &repo) || !repo.is_git) FAIL(E_INVALID, "a race needs a git repository (each candidate gets its own worktree)");
    char rev[300]; snprintf(rev, sizeof rev, "%s^{commit}", sarg(a, "base") ? sarg(a, "base") : "HEAD");
    if (rev[0] == '-') FAIL(E_INVALID, "base is not a commit");
    aa_buf o = {0}; const char *rp[] = { "rev-parse", "--verify", "--quiet", rev, NULL };
    if (aa_git(repo.root, rp, &o, 10000)) { aa_buf_free(&o); FAIL(E_INVALID, "base is not a commit"); }
    trim(&o); char base[64]; snprintf(base, sizeof base, "%s", aa_buf_cstr(&o)); aa_buf_free(&o);
    char rid[48]; aa_host_new_id(h, "r", rid);
    aj *rec = aj_new(AJ_OBJ); aj_set_str(rec, "repo_root", repo.root); aj_set_str(rec, "base", base); aj_set_str(rec, "prompt", prompt);
    aj_set_str(rec, "state", "running"); aj_set_num(rec, "created", (double)aa_now_ms()); aj_set(rec, "sessions", aj_new(AJ_ARR));
    int n = 0;
    for (const aj *cd = cands->child; cd; cd = cd->next, n++) {
        if (cd->t != AJ_OBJ) { aj_free(rec); FAIL(E_INVALID, "each candidate is an object"); }
        aj *oa = aj_clone(cd);
        aj_set_str(oa, "cwd", repo.root); aj_set_str(oa, "prompt", prompt); aj_set_bool(oa, "worktree", true); aj_set_str(oa, "base", base);
        char t[200]; snprintf(t, sizeof t, "Race %d: %s", n + 1, aj_str(cd, "agent", "agent")); if (!sarg(cd, "title")) aj_set_str(oa, "title", t);
        char sid[48]; aa_buf e2 = {0};
        int r = cmd_open_session(h, c, oa, sid, &e2); aj_free(oa);
        if (r) { /* candidates already started keep running: they are listed in the race */
            aa_buf_printf(err, "candidate %d: %s", n + 1, aa_buf_cstr(&e2)); aa_buf_free(&e2);
            if (aj_get(rec, "sessions")->len) { char k[80]; snprintf(k, sizeof k, "race:%s", rid); aa_host_put(h, AC_COLL_SETTINGS, k, rec); } else aj_free(rec);
            return r;
        }
        aa_buf_free(&e2);
        aj_push(aj_get(rec, "sessions"), aj_new_str(sid));
        aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_str(s, "race", rid); aj_set_num(s, "race_index", n + 1); aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    }
    char k[80]; snprintf(k, sizeof k, "race:%s", rid); aa_host_put(h, AC_COLL_SETTINGS, k, rec);
    jw_kstr(w, "race_id", rid); jw_kstr(w, "base", base);
    jw_key(w, "sessions"); jw_value(w, aj_get(race_get_raw(h, rid), "sessions"));
    return 0;
}

/* full result of candidate i (tracked + untracked) as a snapshot, pinned by a ref so it survives */
static int snap(aa_host *h, const aj *rec, const char *rid, int i, const char *sid, char out[64]) {
    aj *s = obj_get(h, AC_COLL_SESSIONS, sid);
    const char *wt = s ? aj_str(s, "worktree", "") : "";
    if (!*wt || access(wt, F_OK)) { /* worktree gone: the last pinned snapshot, if any */
        char ref[160]; snprintf(ref, sizeof ref, "refs/aer/race/%s/%d", rid, i);
        aa_buf o = {0}; const char *rp[] = { "rev-parse", "--verify", "--quiet", ref, NULL };
        int r = aa_git(aj_str(rec, "repo_root", ""), rp, &o, 10000); trim(&o); snprintf(out, 64, "%s", aa_buf_cstr(&o)); aa_buf_free(&o);
        return r ? -1 : 0;
    }
    if (aa_git_checkpoint(wt, out)) return -1;
    char ref[160]; snprintf(ref, sizeof ref, "refs/aer/race/%s/%d", rid, i);
    const char *ur[] = { "update-ref", ref, out, NULL };
    return aa_git(aj_str(rec, "repo_root", ""), ur, NULL, 10000) ? -1 : 0;
}

CMD(c_race_compare) {
    const char *rid = sarg(a, "race_id"); aj *rec = race_get(h, c, rid);
    if (!rec) FAIL(E_NOT_FOUND, "race not found");
    const char *root = aj_str(rec, "repo_root", ""), *base = aj_str(rec, "base", "");
    jw_kstr(w, "race_id", rid); jw_kstr(w, "base", base); jw_kstr(w, "state", aj_str(rec, "state", ""));
    if (sarg(rec, "taken")) jw_kstr(w, "taken", aj_str(rec, "taken", ""));
    jw_key(w, "candidates"); jw_arr(w);
    int i = 0;
    for (const aj *x = aj_get(rec, "sessions")->child; x; x = x->next) {
        i++; const char *sid = x->s; aj *s = obj_get(h, AC_COLL_SESSIONS, sid);
        jw_obj(w); jw_kint(w, "index", i); jw_kstr(w, "session_id", sid);
        if (!s) { jw_kstr(w, "state", "purged"); jw_end_obj(w); continue; }
        jw_kstr(w, "agent", aj_str(s, "agent", "")); jw_kstr(w, "model", aj_str(s, "model", aj_str(s, "model_reported", "")));
        jw_kstr(w, "state", aj_str(s, "state", "")); jw_kbool(w, "result_ok", aj_bool(s, "result_ok", false)); jw_kstr(w, "result", aj_str(s, "last_result", ""));
        jw_kint(w, "elapsed_ms", (long long)(aj_num(s, "updated", 0) - aj_num(s, "created", 0)));
        const aj *u = aj_get(s, "usage"); aj *cu = u ? aj_get(u, "cost_usd") : NULL;
        jw_key(w, "cost_usd"); if (cu && cu->t == AJ_NUM) jw_num(w, cu->num); else jw_null(w);
        jw_kint(w, "tokens", (long long)(aj_num(u, "input_tokens", 0) + aj_num(u, "output_tokens", 0)));
        jw_kstr(w, "branch", aj_str(s, "branch", ""));
        char sh[64];
        if (!snap(h, rec, rid, i, sid, sh)) {
            jw_kstr(w, "snapshot", sh);
            aa_buf st = {0}, names = {0};
            aa_git_diff(root, base, sh, true, &st); trim(&st); jw_kstr(w, "diff_stat", aa_buf_cstr(&st));
            aa_git_changed_paths(root, base, sh, &names);
            jw_key(w, "files"); jw_arr(w);
            for (char *p = names.p, *e; p && *p; p = *e ? e + 1 : e) { e = strchr(p, '\n'); if (!e) e = p + strlen(p); if (e > p) { char f[1024]; snprintf(f, sizeof f, "%.*s", (int)(e - p), p); jw_str(w, f); } }
            jw_end_arr(w); aa_buf_free(&st); aa_buf_free(&names);
        } else jw_kstr(w, "snapshot_error", "could not snapshot this candidate");
        jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}

CMD(c_race_take) {
    if (!local_person(c)) FAIL(E_DENIED, "taking a candidate changes the root checkout: a person at this computer only");
    const char *rid = sarg(a, "race_id"), *sid = sarg(a, "session_id"); aj *rec = race_get(h, c, rid);
    if (!rec) FAIL(E_NOT_FOUND, "race not found");
    const char *root = aj_str(rec, "repo_root", ""), *base = aj_str(rec, "base", "");
    int pick = 0, i = 0; for (const aj *x = aj_get(rec, "sessions")->child; x; x = x->next) { i++; if (sid && !strcmp(x->s, sid)) pick = i; }
    if (!pick) FAIL(E_NOT_FOUND, "that session is not a candidate of this race");
    i = 0; for (const aj *x = aj_get(rec, "sessions")->child; x; x = x->next) { i++; if (aa_host_find_run(h, x->s) && i == pick) FAIL(E_CONFLICT, "the candidate is still running; stop it or wait"); }
    aa_repo r; aa_git_inspect(root, &r);
    if (r.dirty) FAIL(E_CONFLICT, "the root checkout has changes; commit or stash them first");
    if (strcmp(r.head, base)) FAIL(E_CONFLICT, "the root moved since the race started (%.12s, was %.12s); combine or merge the candidate branch yourself", r.head, base);
    /* pin every candidate first: the ones not taken stay recoverable */
    char shas[6][64] = {{0}}; i = 0;
    for (const aj *x = aj_get(rec, "sessions")->child; x && i < 6; x = x->next) { if (snap(h, rec, rid, i + 1, x->s, shas[i])) shas[i][0] = 0; i++; }
    if (!shas[pick - 1][0]) FAIL(E_INTERNAL, "could not snapshot the chosen candidate");
    jw_key(w, "kept"); jw_arr(w); i = 0;
    for (const aj *x = aj_get(rec, "sessions")->child; x; x = x->next) { i++; if (i == pick || !shas[i - 1][0]) continue; jw_obj(w); jw_kstr(w, "session_id", x->s); char ref[160]; snprintf(ref, sizeof ref, "refs/aer/race/%s/%d", rid, i); jw_kstr(w, "ref", ref); jw_end_obj(w); }
    jw_end_arr(w);
    if (aj_bool(a, "dry_run", false)) { jw_kbool(w, "dry_run", true); aa_buf st = {0}; aa_git_diff(root, base, shas[pick - 1], true, &st); trim(&st); jw_kstr(w, "diff_stat", aa_buf_cstr(&st)); aa_buf_free(&st); return 0; }
    char tree[80]; snprintf(tree, sizeof tree, "%s^{tree}", shas[pick - 1]);
    aa_buf o = {0}; const char *rt[] = { "read-tree", "-m", "-u", "HEAD", tree, NULL };
    int x = aa_git(root, rt, &o, 60000);
    if (x) { aa_buf_printf(err, "could not stage the candidate: %s", aa_buf_cstr(&o)); aa_buf_free(&o); return E_CONFLICT; }
    aa_buf_free(&o);
    aj *nr = aj_clone(rec); aj_set_str(nr, "state", "taken"); aj_set_str(nr, "taken", sid);
    char k[80]; snprintf(k, sizeof k, "race:%s", rid); aa_host_put(h, AC_COLL_SETTINGS, k, nr);
    jw_kstr(w, "taken", sid); jw_kbool(w, "staged", true);
    jw_kstr(w, "note", "the candidate's changes are staged in the root checkout, not committed: review and commit (git.commit_preview)");
    return 0;
}

CMD(c_race_combine) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer only");
    const char *rid = sarg(a, "race_id"); aj *rec = race_get(h, c, rid);
    const aj *ids = aj_get(a, "session_ids");
    if (!rec) FAIL(E_NOT_FOUND, "race not found");
    if (!ids || ids->t != AJ_ARR || ids->len < 2) FAIL(E_INVALID, "session_ids: two or more candidates");
    char root[1100], base[64]; /* copies: opening the review session rewrites stored records */
    snprintf(root, sizeof root, "%s", aj_str(rec, "repo_root", "")); snprintf(base, sizeof base, "%s", aj_str(rec, "base", ""));
    char shas[6][64]; int n = 0;
    for (const aj *y = ids->child; y && n < 6; y = y->next) {
        int i = 0, pick = 0; for (const aj *x = aj_get(rec, "sessions")->child; x; x = x->next) { i++; if (y->s && !strcmp(x->s, y->s)) pick = i; }
        if (!pick) FAIL(E_NOT_FOUND, "not a candidate of this race: %s", y->s ? y->s : "?");
        if (snap(h, rec, rid, pick, y->s, shas[n])) FAIL(E_INTERNAL, "could not snapshot %s", y->s);
        n++;
    }
    /* the mix is built in a new review worktree, never in the root */
    aj *oa = aj_new(AJ_OBJ); aj_set_str(oa, "cwd", root); aj_set_bool(oa, "worktree", true); aj_set_str(oa, "base", base);
    aj_set_str(oa, "agent", sarg(a, "agent") ? sarg(a, "agent") : aj_str(obj_get(h, AC_COLL_SESSIONS, ids->child->s), "agent", "fixture"));
    char t[160]; snprintf(t, sizeof t, "Review: combine %d race candidates", n); aj_set_str(oa, "title", t);
    char rsid[48]; int r = cmd_open_session(h, c, oa, rsid, err); aj_free(oa);
    if (r) return r;
    aj *rs = obj_copy(h, AC_COLL_SESSIONS, rsid); aj_set_str(rs, "race", rid); aj_set_bool(rs, "race_review", true); aa_host_put(h, AC_COLL_SESSIONS, rsid, rs);
    const char *wt = aj_str(obj_get(h, AC_COLL_SESSIONS, rsid), "worktree", "");
    char tree[80]; snprintf(tree, sizeof tree, "%s^{tree}", shas[0]);
    const char *rt[] = { "read-tree", "-m", "-u", "HEAD", tree, NULL };
    aa_buf o = {0}; int x = aa_git(wt, rt, &o, 60000);
    bool conflict = x != 0;
    char pf[1100]; snprintf(pf, sizeof pf, "%s/.git-aer-combine.patch", aa_host_dir(h));
    for (int i = 1; i < n && !conflict; i++) {
        aa_buf d = {0}; const char *df[] = { "diff", "--no-color", "--no-ext-diff", "--no-textconv", "--binary", base, shas[i], NULL };
        int dx = aa_git(root, df, &d, 60000);
        if (dx) { aa_buf_printf(&o, "could not diff candidate %d (git %d)", i + 1, dx); aa_buf_free(&d); conflict = true; break; }
        FILE *f = fopen(pf, "wb"); if (!f) { aa_buf_printf(&o, "cannot write %s", pf); aa_buf_free(&d); conflict = true; break; }
        fwrite(d.p ? d.p : "", 1, d.n, f); fclose(f); aa_buf_free(&d);
        const char *ap[] = { "apply", "--3way", "--index", pf, NULL };
        if (aa_git(wt, ap, &o, 60000)) conflict = true;
        unlink(pf);
    }
    aa_buf u = {0}; const char *un[] = { "diff", "--name-only", "--diff-filter=U", NULL }; aa_git(wt, un, &u, 10000); trim(&u);
    jw_kstr(w, "review_session_id", rsid); jw_kbool(w, "conflicts", conflict);
    trim(&o); if (conflict && o.n) jw_kstr(w, "detail", aa_buf_cstr(&o)); aa_buf_free(&o);
    jw_key(w, "conflicted_files"); jw_arr(w);
    for (char *p = u.p, *e; p && *p; p = *e ? e + 1 : e) { e = strchr(p, '\n'); if (!e) e = p + strlen(p); if (e > p) { char f2[1024]; snprintf(f2, sizeof f2, "%.*s", (int)(e - p), p); jw_str(w, f2); } }
    jw_end_arr(w);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status");
    char m[400]; snprintf(m, sizeof m, conflict ? "Combined %d race candidates: conflicts need review (%s). Nothing was committed." : "Combined %d race candidates cleanly; staged for review, nothing committed.%s", n, conflict ? (u.n ? aa_buf_cstr(&u) : "see the diff") : "");
    aj_set_str(ev, "t", m); aa_host_event(h, rsid, ev); aa_buf_free(&u);
    return 0;
}
