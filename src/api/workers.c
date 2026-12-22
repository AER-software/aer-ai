/* F047 workers on other hosts: explicit placement on a trusted aer host over ssh, a lease the
 * remote host enforces itself, and no duplicate elsewhere until the old run is reconciled
 * (seen finished) or fenced (its lease provably lapsed, measured on this host's clock). */
#include "cmd_int.h"

CMD(c_session_renew_lease) {
    const char *sid = sarg(a, "session_id");
    const aj *s0 = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s0 || !cmd_visible(h, c, s0) || (c && c->session_id)) FAIL(E_NOT_FOUND, "session not found");
    if (aj_num(s0, "lease_s", 0) <= 0) FAIL(E_CONFLICT, "this session has no lease");
    if (aj_bool(s0, "lease_expired", false)) FAIL(E_CONFLICT, "the lease already expired and the run was stopped");
    int ls = AJ_INT(int, a, "lease_s", (int)aj_num(s0, "lease_s", 300)); if (ls < 30 || ls > 3600) FAIL(E_INVALID, "lease_s is 30-3600");
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_num(s, "lease_until", (double)(aa_now_ms() + (int64_t)ls * 1000)); /* wall clock: the tick enforces it */ aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    jw_kint(w, "lease_s", ls);
    return 0;
}

CMD(c_hosts_set_workers) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer decides where work may run");
    const char *id = sarg(a, "host_id"); const aj *x0 = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x0) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    const aj *pr = aj_get(a, "projects");
    if (pr && (pr->t != AJ_ARR || pr->len > 64)) FAIL(E_INVALID, "projects: up to 64 remote folders");
    for (const aj *p = pr ? pr->child : NULL; p; p = p->next) if (p->t != AJ_STR || p->s[0] != '/' || strstr(p->s, "..")) FAIL(E_INVALID, "projects are absolute remote folders");
    aj *x = aj_clone(x0); aj_set_bool(x, "workers", aj_bool(a, "allow", false));
    if (pr) aj_set(x, "worker_projects", aj_clone(pr));
    if (sarg(a, "aer_path")) { const char *ap = sarg(a, "aer_path"); for (const char *q = ap; *q; q++) if (!(isalnum((unsigned char)*q) || strchr("/._-", *q))) { aj_free(x); FAIL(E_INVALID, "aer_path is a plain path"); } aj_set_str(x, "aer_path", ap); }
    aa_host_put(h, AC_COLL_HOSTS, id, x);
    jw_kbool(w, "workers", aj_bool(a, "allow", false));
    return 0;
}

static void shq(aa_buf *b, const char *s) { aa_buf_putc(b, '\''); for (; *s; s++) { if (*s == '\'') aa_buf_puts(b, "'\\''"); else aa_buf_putc(b, *s); } aa_buf_putc(b, '\''); }

/* runs `aer-ai --json call CMD JSON` on the host; returns the parsed answer or NULL (unreachable) */
static aj *remote_call(aa_host *h, const char *host_id, const char *cmd, const aj *args, aa_buf *err, int *rc) {
    aa_strv v = {0}; *rc = cmd_host_ssh_argv(h, host_id, &v, err); if (*rc) { aa_strv_free(&v); return NULL; }
    const aj *x = obj_get(h, AC_COLL_HOSTS, host_id);
    char *js = aj_dump(args); aa_buf line = {0};
    shq(&line, aj_str(x, "aer_path", "aer-ai")); aa_buf_puts(&line, " --json call "); shq(&line, cmd); aa_buf_putc(&line, ' '); shq(&line, js); free(js);
    aa_strv_push(&v, aa_buf_cstr(&line)); aa_buf_free(&line);
    static char out[1 << 16]; int code = -1;
    int r = aa_run_capture((const char *const *)v.v, NULL, 30000, out, sizeof out, &code); aa_strv_free(&v);
    const char *pe; aj *j = r ? NULL : aj_parse(out, strlen(out), &pe);
    if (!j) { aa_buf_printf(err, "could not reach %s (ssh exit %d)", aj_str(x, "address", host_id), code); *rc = E_UNAVAILABLE; return NULL; }
    return j;
}

/* F094: the root commits identify a repository; a folder of the same name elsewhere is not proof */
static int roots(const char *out, size_t n, char set[8][41]) {
    int k = 0;
    for (size_t i = 0; i + 40 <= n && k < 8; ) {
        size_t j = i; while (j < n && isxdigit((unsigned char)out[j])) j++;
        if (j - i == 40) { memcpy(set[k], out + i, 40); set[k][40] = 0; k++; }
        while (j < n && out[j] != '\n') j++;
        i = j + 1;
    }
    return k;
}
CMD(c_hosts_map_path) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer maps folders to hosts");
    const char *id = sarg(a, "host_id"), *lp = sarg(a, "local_path"), *rp = sarg(a, "remote_path");
    char real[PATH_MAX]; if (!lp || !realpath(lp, real)) FAIL(E_INVALID, "local_path not found");
    if (!rp || rp[0] != '/' || strstr(rp, "/..") || strpbrk(rp, "'\n")) FAIL(E_INVALID, "remote_path: the absolute folder on the host (confirm it; aer does not guess from the name)");
    aa_buf lo = {0}; const char *ga[] = { "rev-list", "--max-parents=0", "HEAD", NULL };
    if (aa_git(real, ga, &lo, 20000)) { aa_buf_free(&lo); FAIL(E_INVALID, "local_path is not a git repository with commits"); }
    char ls[8][41], rs[8][41]; int ln = roots(lo.p ? lo.p : "", lo.n, ls); aa_buf_free(&lo);
    aa_strv v = {0}; int rc = cmd_host_ssh_argv(h, id, &v, err); if (rc) { aa_strv_free(&v); return rc; }
    char line[PATH_MAX + 200]; snprintf(line, sizeof line, "git -c core.fsmonitor=false -c core.hooksPath=/dev/null -C '%s' rev-list --max-parents=0 HEAD", rp);
    aa_strv_push(&v, line);
    static char out[8192]; int code = -1;
    int r = aa_run_capture((const char *const *)v.v, NULL, 30000, out, sizeof out, &code); aa_strv_free(&v);
    if (r || code) FAIL(E_CONFLICT, "%s is not a git repository on that host (or the host is unreachable)", rp);
    int rn = roots(out, strlen(out), rs); bool same = false;
    for (int i = 0; i < ln; i++) for (int j = 0; j < rn; j++) if (!strcmp(ls[i], rs[j])) same = true;
    if (!same) FAIL(E_CONFLICT, "%s on that host is a different repository (no shared root commit); a matching folder name is not enough", rp);
    aj *x = obj_copy(h, AC_COLL_HOSTS, id); aj *m = aj_get(x, "path_map"); if (!m) { aj_set(x, "path_map", aj_new(AJ_OBJ)); m = aj_get(x, "path_map"); }
    aj_set_str(m, real, rp); aa_host_put(h, AC_COLL_HOSTS, id, x);
    jw_kstr(w, "local_path", real); jw_kstr(w, "remote_path", rp); jw_kstr(w, "identity", ls[0]);
    return 0;
}

static bool settled(const char *st) { return !strcmp(st, "succeeded") || !strcmp(st, "failed") || !strcmp(st, "cancelled") || !strcmp(st, "interrupted") || !strcmp(st, "spawn_failed") || !strcmp(st, "timeout"); }
#define MARGIN_MS(ls) ((int64_t)(ls) * 100 + 5000) /* 10% of the lease plus 5 s, for clock rate and delivery */

static int place(aa_host *h, const char *wid, aj *rec, const char *host_id, aa_buf *err) {
    const aj *x = obj_get(h, AC_COLL_HOSTS, host_id);
    if (!x) { aa_buf_printf(err, "no host %s", host_id); return E_NOT_FOUND; }
    if (!aj_bool(x, "workers", false)) { aa_buf_puts(err, "this host does not take workers; allow it with hosts.set_workers"); return E_DENIED; }
    const char *cwd = aj_str(rec, "cwd", ""); bool okp = false;
    for (const aj *p = aj_get(x, "worker_projects") ? aj_get(x, "worker_projects")->child : NULL; p; p = p->next) { size_t n = strlen(p->s); if (!strncmp(cwd, p->s, n) && (cwd[n] == 0 || cwd[n] == '/')) okp = true; }
    if (!okp) { aa_buf_puts(err, "that folder is not one this host allows work in (data policy)"); return E_DENIED; }
    aj *oa = aj_new(AJ_OBJ); aj_set_str(oa, "cwd", cwd); aj_set_str(oa, "prompt", aj_str(rec, "prompt", ""));
    aj_set_num(oa, "lease_s", aj_num(rec, "lease_s", 300)); aj_set_bool(oa, "worktree", false);
    static const char *const PASS[] = { "agent", "model_id", "mode", "fixture_scenario", NULL };
    for (int i = 0; PASS[i]; i++) if (sarg(rec, PASS[i])) aj_set_str(oa, PASS[i], aj_str(rec, PASS[i], ""));
    char t[96]; snprintf(t, sizeof t, "worker %s (epoch %d)", wid, (int)aj_num(rec, "epoch", 1)); aj_set_str(oa, "title", t);
    int64_t sent = aa_host_now(h); int rc = 0;
    aj *j = remote_call(h, host_id, "session.open", oa, err, &rc); aj_free(oa);
    if (!j) return rc ? rc : E_UNAVAILABLE;
    const char *rs = aj_str(aj_get(j, "session"), "id", aj_str(j, "session_id", ""));
    if (!*rs) { aa_buf_printf(err, "the host refused: %.200s", aj_str(aj_get(j, "error"), "message", "no session")); aj_free(j); return E_UNAVAILABLE; }
    aj_set_str(rec, "host", host_id); aj_set_str(rec, "remote_session", rs); aj_set_str(rec, "state", "running");
    /* the remote lease started after `sent`: it lapses no later than sent + lease, by this host's clock */
    aj_set_num(rec, "lease_deadline", (double)(sent + (int64_t)aj_num(rec, "lease_s", 300) * 1000));
    aj_set_num(rec, "last_seen", (double)aa_host_now(h));
    aj_free(j);
    return 0;
}
static void out_rec(aa_host *h, aa_jw *w, const char *id, const aj *rec) {
    jw_key(w, "worker"); jw_obj(w); jw_kstr(w, "id", id);
    static const char *const F[] = { "host", "cwd", "remote_session", "state", "remote_state", "why", NULL };
    for (int i = 0; F[i]; i++) if (sarg(rec, F[i])) jw_kstr(w, F[i], aj_str(rec, F[i], ""));
    jw_kint(w, "epoch", (long long)aj_num(rec, "epoch", 1));
    int64_t left = (int64_t)aj_num(rec, "lease_deadline", 0) + MARGIN_MS(aj_num(rec, "lease_s", 300)) - aa_host_now(h);
    if (!strcmp(aj_str(rec, "state", ""), "unreachable")) jw_kint(w, "fenced_in_s", left > 0 ? (left + 999) / 1000 : 0);
    jw_end_obj(w);
}

CMD(c_workers_place) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer places workers on other hosts");
    if (!sarg(a, "host_id") || (!sarg(a, "cwd") && !sarg(a, "project")) || !sarg(a, "prompt")) FAIL(E_INVALID, "host_id, cwd (or a mapped project) and prompt are required (placement is explicit)");
    const char *mapped = NULL;
    if (sarg(a, "project")) { /* a local project runs only in its confirmed remote copy */
        char real[PATH_MAX]; const aj *x = obj_get(h, AC_COLL_HOSTS, sarg(a, "host_id"));
        if (!x || !realpath(sarg(a, "project"), real) || !(mapped = sarg(aj_get(x, "path_map"), real))) FAIL(E_CONFLICT, "this project has no confirmed folder on that host; confirm one with hosts.map_path");
    }
    int ls = AJ_INT(int, a, "lease_s", 300); if (ls < 30 || ls > 3600) FAIL(E_INVALID, "lease_s is 30-3600");
    char wid[48]; aa_host_new_id(h, "wrk", wid);
    aj *rec = aj_new(AJ_OBJ); aj_set_num(rec, "epoch", 1); aj_set_num(rec, "lease_s", ls); aj_set_str(rec, "org", c && c->org ? c->org : "");
    static const char *const KEEP[] = { "cwd", "prompt", "agent", "model_id", "mode", "fixture_scenario", NULL };
    for (int i = 0; KEEP[i]; i++) if (sarg(a, KEEP[i])) aj_set_str(rec, KEEP[i], sarg(a, KEEP[i]));
    if (mapped) aj_set_str(rec, "cwd", mapped);
    int r = place(h, wid, rec, sarg(a, "host_id"), err); if (r) { aj_free(rec); return r; }
    char k[64]; snprintf(k, sizeof k, "worker:%s", wid); aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec));
    out_rec(h, w, wid, rec); aj_free(rec);
    return 0;
}
static aj *load(aa_host *h, const aa_caller *c, const char *wid, char k[64]) {
    snprintf(k, 64, "worker:%s", wid ? wid : "");
    const aj *r = obj_get(h, AC_COLL_SETTINGS, k);
    return r && !strcmp(aj_str(r, "org", ""), c && c->org ? c->org : "") ? aj_clone(r) : NULL;
}
/* reconciles with the host (renewing the lease while the run goes on) */
CMD(c_workers_status) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer manages workers");
    char k[64]; aj *rec = load(h, c, sarg(a, "worker_id"), k); if (!rec) FAIL(E_NOT_FOUND, "no such worker");
    const char *st = aj_str(rec, "state", "");
    bool stopping = !strcmp(st, "stopping");
    if (!strcmp(st, "running") || !strcmp(st, "unreachable") || stopping) {
        aj *q = aj_new(AJ_OBJ); aj_set_str(q, "session_id", aj_str(rec, "remote_session", "")); aj_set_num(q, "last_n", 1);
        aa_buf e2 = {0}; int rc = 0; int64_t sent = aa_host_now(h);
        aj *j = remote_call(h, aj_str(rec, "host", ""), "session.read", q, &e2, &rc);
        const char *rst = j ? aj_str(aj_get(j, "session"), "state", aj_str(j, "state", "")) : "";
        if (!j || !*rst) { aj_set_str(rec, "state", "unreachable"); aj_set_str(rec, "why", aa_buf_cstr(&e2)); }
        else {
            aj_set_str(rec, "remote_state", rst); aj_set_num(rec, "last_seen", (double)aa_host_now(h)); aj_del(rec, "why");
            if (settled(rst)) aj_set_str(rec, "state", "done");
            else if (stopping) { /* asked to stop: wait for it, and let the lease run out meanwhile */ }
            else {
                aj_set_str(rec, "state", "running");
                aj *rq = aj_new(AJ_OBJ); aj_set_str(rq, "session_id", aj_str(rec, "remote_session", "")); aj_set_num(rq, "lease_s", aj_num(rec, "lease_s", 300));
                aa_buf e3 = {0}; aj *rj = remote_call(h, aj_str(rec, "host", ""), "session.renew_lease", rq, &e3, &rc); aj_free(rq);
                if (rj && !aj_get(rj, "error")) aj_set_num(rec, "lease_deadline", (double)(sent + (int64_t)aj_num(rec, "lease_s", 300) * 1000));
                aj_free(rj); aa_buf_free(&e3);
            }
        }
        aj_free(j); aj_free(q); aa_buf_free(&e2);
        aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec));
    }
    out_rec(h, w, sarg(a, "worker_id"), rec); aj_free(rec);
    return 0;
}
CMD(c_workers_stop) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer manages workers");
    char k[64]; aj *rec = load(h, c, sarg(a, "worker_id"), k); if (!rec) FAIL(E_NOT_FOUND, "no such worker");
    aj *q = aj_new(AJ_OBJ); aj_set_str(q, "session_id", aj_str(rec, "remote_session", ""));
    int rc = 0; aj *j = remote_call(h, aj_str(rec, "host", ""), "session.stop", q, err, &rc); aj_free(q);
    if (!j) { aj_free(rec); return rc ? rc : E_UNAVAILABLE; }
    aj_free(j); aj_set_str(rec, "state", "stopping"); aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec));
    out_rec(h, w, sarg(a, "worker_id"), rec); aj_free(rec);
    return 0;
}
/* starts the same work on another (or the same) host, never while the old run may still be going */
CMD(c_workers_replace) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer manages workers");
    char k[64]; aj *rec = load(h, c, sarg(a, "worker_id"), k); if (!rec) FAIL(E_NOT_FOUND, "no such worker");
    const char *st = aj_str(rec, "state", ""), *rst = aj_str(rec, "remote_state", "");
    int64_t fenced_at = (int64_t)aj_num(rec, "lease_deadline", 0) + MARGIN_MS(aj_num(rec, "lease_s", 300));
    bool reconciled = !strcmp(st, "done") && strcmp(rst, "succeeded");
    bool fenced = !strcmp(st, "unreachable") && aa_host_now(h) >= fenced_at;
    if (!strcmp(st, "done") && !strcmp(rst, "succeeded")) { aj_free(rec); FAIL(E_CONFLICT, "the worker finished successfully; nothing to replace"); }
    if (!strcmp(st, "running") || !strcmp(st, "stopping")) { aj_free(rec); FAIL(E_CONFLICT, "the worker is still running on its host; stop it first (workers.stop) and check workers.status"); }
    if (!reconciled && !fenced) {
        long long left = (fenced_at - aa_host_now(h) + 999) / 1000;
        aj_free(rec); FAIL(E_CONFLICT, "the old run may still be working on its unreachable host; it stops itself when its lease lapses in %lld s (or reconnect and check workers.status)", left);
    }
    const char *to = sarg(a, "host_id") ? sarg(a, "host_id") : aj_str(rec, "host", "");
    char toh[128]; snprintf(toh, sizeof toh, "%s", to);
    aj_set_num(rec, "epoch", aj_num(rec, "epoch", 1) + 1);
    aj_set_str(rec, "previous", aj_str(rec, "remote_session", "")); aj_del(rec, "remote_state"); aj_del(rec, "why");
    char wid[48]; snprintf(wid, sizeof wid, "%s", sarg(a, "worker_id"));
    int r = place(h, wid, rec, toh, err); if (r) { aj_free(rec); return r; }
    aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec));
    jw_kstr(w, "because", reconciled ? "reconciled" : "fenced");
    out_rec(h, w, wid, rec); aj_free(rec);
    return 0;
}
