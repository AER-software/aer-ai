/* F047 workers on other hosts: explicit placement on a trusted aer host over ssh, a lease the
 * remote host enforces itself, and no duplicate elsewhere until the old run is reconciled
 * (seen finished) or fenced (its lease provably lapsed, measured on this host's clock). */
#include "cmd_int.h"
#include "platform/digest.h"
#include "git/git.h"
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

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
    if (cwd[0] != '/' || strstr(cwd, "/./") || strstr(cwd, "/../") || (strlen(cwd) >= 2 && !strcmp(cwd + strlen(cwd) - 2, "/.")) || (strlen(cwd) >= 3 && !strcmp(cwd + strlen(cwd) - 3, "/..")) || strstr(cwd, "//"))
        okp = false; /* only plain absolute paths: no . or .. to step outside an allowed folder */
    if (!okp) { aa_buf_puts(err, "that folder is not one this host allows work in (data policy)"); return E_DENIED; }
    aj *oa = aj_new(AJ_OBJ); aj_set_str(oa, "cwd", cwd); aj_set_str(oa, "prompt", aj_str(rec, "prompt", ""));
    aj_set_num(oa, "lease_s", aj_num(rec, "lease_s", 300)); aj_set_bool(oa, "worktree", false);
    static const char *const PASS[] = { "agent", "model_id", "mode", "fixture_scenario", NULL };
    for (int i = 0; PASS[i]; i++) if (sarg(rec, PASS[i])) aj_set_str(oa, PASS[i], aj_str(rec, PASS[i], ""));
    if (*aj_str(rec, "deny_tools", "")) { /* tool restrictions travel with the work */
        aj *dt = aj_new(AJ_ARR); char tmp[2200]; snprintf(tmp, sizeof tmp, "%s", aj_str(rec, "deny_tools", ""));
        for (char *sv = NULL, *tk = strtok_r(tmp, ",", &sv); tk; tk = strtok_r(NULL, ",", &sv)) aj_push(dt, aj_new_str(tk));
        aj_set(oa, "deny_tools", dt);
    }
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

/* ---- F096 move a settled task to another machine. Restart-based: the agent process is not
 * transferred; the checked-out work and a labelled summary are, and the agent starts again there.
 * The source stays the only writer until the destination is confirmed. ---- */
#define MROOT ".local/share/aer-ai"
static bool rel_ok(const char *p) {
    if (!p || !*p || *p == '/' || strlen(p) > 1000 || strpbrk(p, "'\n\r\\")) return false;
    for (const char *q = p; *q; ) {
        size_t n = strcspn(q, "/");
        if ((n == 2 && !strncmp(q, "..", 2)) || (n == 1 && *q == '.') || !n || (n == 4 && !strncasecmp(q, ".git", 4))) return false;
        q += n; if (*q == '/') q++;
    }
    return true;
}
static char *slurp(const char *path, size_t *n, size_t cap) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    aa_buf b = {0}; char t[65536]; size_t k;
    while ((k = fread(t, 1, sizeof t, f)) > 0) { aa_buf_put(&b, t, k); if (b.n > cap) { fclose(f); aa_buf_free(&b); return NULL; } }
    fclose(f); *n = b.n; if (!b.p) { b.p = malloc(1); } return b.p;
}
static int up(aa_host *h, const char *host, const char *dir, const char *name, const void *p, size_t n, aa_buf *err) {
    char line[600]; snprintf(line, sizeof line, "umask 077 && cat > '%s/%s'", dir, name);
    aa_buf o = {0}; int r = cmd_ssh_run(h, host, line, p, n, &o, err); aa_buf_free(&o);
    return r;
}
static void mig_save(aa_host *h, const char *sid, aj *rec) { char k[96]; snprintf(k, sizeof k, "migration:%s", sid); aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec)); }
static void sess_set(aa_host *h, const char *sid, const char *migrating, const aj *moved) {
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); if (!s) return;
    if (migrating) aj_set_str(s, "migrating", migrating); else aj_del(s, "migrating");
    if (moved) aj_set(s, "moved_to", aj_clone(moved));
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
}
/* the source is free again: nothing runs elsewhere */
static int release(aa_host *h, const char *sid, aj *rec, const char *phase, const char *why, aa_buf *err) {
    sess_set(h, sid, NULL, NULL);
    aj_set_str(rec, "state", "failed"); aj_set_str(rec, "phase", phase); aj_set_str(rec, "why", why); mig_save(h, sid, rec);
    aa_buf_printf(err, "moving stopped at %s: %s; the session stays here and can continue", phase, why);
    return E_CONFLICT;
}
static void finish(aa_host *h, const char *sid, aj *rec, const char *wid, const aj *wrec) {
    char k[64]; snprintf(k, sizeof k, "worker:%s", wid); aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(wrec));
    aj *mv = aj_new(AJ_OBJ); aj_set_str(mv, "host", aj_str(wrec, "host", "")); aj_set_str(mv, "worker", wid);
    aj_set_str(mv, "remote_session", aj_str(wrec, "remote_session", "")); aj_set_str(mv, "cwd", aj_str(wrec, "cwd", ""));
    sess_set(h, sid, NULL, mv); aj_free(mv);
    aj_set_str(rec, "state", "moved"); aj_set_str(rec, "worker", wid); mig_save(h, sid, rec);
}
static bool sha_line(const char *out, const char *name, const char *want) { /* "<64 hex>  <name>" */
    for (const char *l = out; *l; ) {
        const char *e = strchr(l, '\n'); size_t n = e ? (size_t)(e - l) : strlen(l);
        if (n > 66 && !strncmp(l, want, 64)) { const char *nm = l + 64; while (*nm == ' ' || *nm == '*') nm++; if ((size_t)(l + n - nm) == strlen(name) && !strncmp(nm, name, strlen(name))) return true; }
        l += n + (e ? 1 : 0);
    }
    return false;
}

CMD(c_session_migrate) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer moves sessions");
    const char *sid = sarg(a, "session_id"), *host = sarg(a, "host_id");
    const aj *s0 = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s0 || !cmd_visible(h, c, s0)) FAIL(E_NOT_FOUND, "session not found");
    if (*aj_str(s0, "migrating", "") || aj_get(s0, "moved_to")) FAIL(E_CONFLICT, "this session is already moving or moved (session.migrate_status)");
    if (aa_host_find_run(h, sid) || !settled(aj_str(s0, "state", ""))) FAIL(E_CONFLICT, "stop the session first: moving restarts the agent on the other machine (no live process is transferred)");
    const aj *qq = aj_get(s0, "queue"); if (qq && qq->len) FAIL(E_CONFLICT, "the session has queued messages; send or clear them first");
    aa_repo rp; if (aa_git_inspect(aj_str(s0, "cwd", ""), &rp) || !rp.is_git) FAIL(E_INVALID, "only sessions in a git repository can move");
    const aj *hx = host ? obj_get(h, AC_COLL_HOSTS, host) : NULL; if (!hx) FAIL(E_NOT_FOUND, "no host %s", host ? host : "");
    const char *mapped = sarg(aj_get(hx, "path_map"), rp.root);
    if (!mapped) FAIL(E_CONFLICT, "this repository has no confirmed folder on that host; confirm one with hosts.map_path");
    if (*aj_str(s0, "route", "")) FAIL(E_DENIED, "this session answers a connected source with posting limits that the other host cannot enforce; it stays here");
    char deny[2200]; snprintf(deny, sizeof deny, "%s", aj_str(s0, "deny_tools", ""));
    const aj *un = aj_get(a, "untracked");
    if (un && (un->t != AJ_ARR || un->len > 200)) FAIL(E_INVALID, "untracked: up to 200 relative paths");
    for (const aj *u = un ? un->child : NULL; u; u = u->next) if (u->t != AJ_STR || !rel_ok(u->s)) FAIL(E_INVALID, "untracked paths are relative, inside the folder, without .. or .git");
    int ls = AJ_INT(int, a, "lease_s", 300); if (ls < 30 || ls > 3600) FAIL(E_INVALID, "lease_s is 30-3600");
    char sidc[48], cwd[PATH_MAX], mp[PATH_MAX]; snprintf(sidc, sizeof sidc, "%s", sid); snprintf(cwd, sizeof cwd, "%s", aj_str(s0, "cwd", "")); snprintf(mp, sizeof mp, "%s", mapped);
    char agent[64], model[128], mode[32], title[200]; snprintf(agent, sizeof agent, "%s", aj_str(s0, "agent", "fixture")); snprintf(model, sizeof model, "%s", aj_str(s0, "model", "")); snprintf(mode, sizeof mode, "%s", aj_str(s0, "mode", "ask")); snprintf(title, sizeof title, "%s", aj_str(s0, "title", ""));
    unsigned char rb[6]; char tag[13]; aa_random(rb, sizeof rb); for (int i = 0; i < 6; i++) snprintf(tag + 2 * i, 3, "%02x", rb[i]);
    /* phase 1: lock (one writer) and checkpoint here */
    sess_set(h, sidc, tag, NULL);
    aj *rec = aj_new(AJ_OBJ); aj_set_str(rec, "tag", tag); aj_set_str(rec, "host", host); aj_set_str(rec, "state", "moving"); aj_set_str(rec, "phase", "checkpoint"); mig_save(h, sidc, rec);
    aa_buf base = {0}, staged = {0}, unstaged = {0}, conv = {0};
    const char *ra[] = { "rev-parse", "HEAD", NULL };
    const char *da[] = { "diff", "--binary", "--no-color", "--no-ext-diff", "--no-textconv", "--no-renames", "--full-index", "--src-prefix=a/", "--dst-prefix=b/", "--cached", NULL };
    const char *ua[] = { "diff", "--binary", "--no-color", "--no-ext-diff", "--no-textconv", "--no-renames", "--full-index", "--src-prefix=a/", "--dst-prefix=b/", NULL };
    char bpath[PATH_MAX]; snprintf(bpath, sizeof bpath, "%s/tmp-mig-%s.bundle", aa_host_dir(h), tag);
    const char *ba[] = { "bundle", "create", "-q", bpath, "HEAD", NULL };
    aa_buf scratch = {0}; int r = 0; char why[300] = "";
    if (aa_git(cwd, ra, &base, 20000) || base.n < 40 || aa_git(cwd, da, &staged, 60000) || aa_git(cwd, ua, &unstaged, 60000) || aa_git(cwd, ba, &scratch, 120000)) snprintf(why, sizeof why, "could not read the work (git)");
    while (base.n && (base.p[base.n - 1] == '\n')) base.p[--base.n] = 0;
    int turns = 0; cmd_build_replay(h, sidc, 0, &conv, &turns, NULL, NULL, 0);
    size_t bn = 0; char *bundle = *why ? NULL : slurp(bpath, &bn, 512u << 20); unlink(bpath);
    if (!*why && !bundle) snprintf(why, sizeof why, "the history bundle is missing or over 512 MiB");
    size_t nu = un ? un->len : 0; char **ud = calloc(nu + 1, sizeof *ud); size_t *ul = calloc(nu + 1, sizeof *ul);
    for (size_t i = 0; !*why && i < nu; i++) {
        char fp[PATH_MAX * 2], real[PATH_MAX]; snprintf(fp, sizeof fp, "%s/%s", cwd, aj_at(un, i)->s);
        struct stat st; size_t cl = strlen(rp.root);
        bool linked = false; /* no part of the path may be a symbolic link, here or (checked below) there */
        for (char *q = fp + strlen(cwd) + 1; *q && !linked; q++) if (*q == '/') { *q = 0; struct stat ps; if (!lstat(fp, &ps) && S_ISLNK(ps.st_mode)) linked = true; *q = '/'; }
        if (linked || lstat(fp, &st) || !S_ISREG(st.st_mode) || !realpath(fp, real) || strncmp(real, rp.root, cl) || real[cl] != '/' || !(ud[i] = slurp(real, &ul[i], 16u << 20))) snprintf(why, sizeof why, "untracked file %s is missing, behind a symbolic link, not a plain file, outside the folder or over 16 MiB", aj_at(un, i)->s);
    }
    char hs[65], hu[65], hb[65], hc[65]; aa_sha256_hex(staged.p ? staged.p : "", staged.n, hs); aa_sha256_hex(unstaged.p ? unstaged.p : "", unstaged.n, hu); aa_sha256_hex(bundle ? bundle : "", bn, hb); aa_sha256_hex(conv.p ? conv.p : "", conv.n, hc);
    char dir[160]; snprintf(dir, sizeof dir, MROOT "/incoming/mig-%s", tag);
    char line[PATH_MAX * 4]; aa_buf o = {0};
    const char *phase = "checkpoint";
    /* phase 2: transfer and check every file on the host */
    if (!*why) {
        phase = "transfer"; aj_set_str(rec, "phase", phase); mig_save(h, sidc, rec);
        snprintf(line, sizeof line, "umask 077 && mkdir -p '%s/u'", dir);
        r = cmd_ssh_run(h, host, line, NULL, 0, &o, err);
        if (!r) r = up(h, host, dir, "bundle", bundle, bn, err);
        if (!r) r = up(h, host, dir, "staged.patch", staged.p ? staged.p : "", staged.n, err);
        if (!r) r = up(h, host, dir, "unstaged.patch", unstaged.p ? unstaged.p : "", unstaged.n, err);
        if (!r) r = up(h, host, dir, "conversation.md", conv.p ? conv.p : "", conv.n, err);
        for (size_t i = 0; !r && i < nu; i++) { char nm[32]; snprintf(nm, sizeof nm, "u/%zu", i); r = up(h, host, dir, nm, ud[i], ul[i], err); }
        if (r) snprintf(why, sizeof why, "the upload did not complete");
        else {
            o.n = 0; snprintf(line, sizeof line, "cd '%s' && for f in bundle staged.patch unstaged.patch conversation.md u/*; do [ -f \"$f\" ] && { shasum -a 256 \"$f\" 2>/dev/null || sha256sum \"$f\"; }; done", dir);
            r = cmd_ssh_run(h, host, line, NULL, 0, &o, err); const char *ot = aa_buf_cstr(&o);
            bool okv = !r && sha_line(ot, "bundle", hb) && sha_line(ot, "staged.patch", hs) && sha_line(ot, "unstaged.patch", hu) && sha_line(ot, "conversation.md", hc);
            for (size_t i = 0; okv && i < nu; i++) { char nm[32], hx2[65]; snprintf(nm, sizeof nm, "u/%zu", i); aa_sha256_hex(ud[i], ul[i], hx2); okv = sha_line(ot, nm, hx2); }
            if (!okv) snprintf(why, sizeof why, "what arrived does not match what was sent");
        }
    }
    /* phase 3: rebuild the work in a new worktree on the host and prove it is the same */
    char wt[PATH_MAX]; snprintf(wt, sizeof wt, "%s-aer-%s", mp, tag);
    if (!*why) {
        phase = "verify"; aj_set_str(rec, "phase", phase); mig_save(h, sidc, rec);
        aa_buf sc = {0};
        aa_buf_printf(&sc, "set -e; G='git -c core.hooksPath=/dev/null -c core.fsmonitor=false'; D=\"$HOME/%s\"; cd '%s'; $G fetch -q \"$D/bundle\" HEAD:refs/aer/mig-%s; $G worktree add -q -b aer/mig-%s '%s' %s; cd '%s'; "
                      "if [ -s \"$D/staged.patch\" ]; then $G apply --index \"$D/staged.patch\"; fi; if [ -s \"$D/unstaged.patch\" ]; then $G apply \"$D/unstaged.patch\"; fi; ", dir, mp, tag, tag, wt, aa_buf_cstr(&base), wt);
        aa_buf_puts(&sc, "F='--binary --no-color --no-ext-diff --no-textconv --no-renames --full-index --src-prefix=a/ --dst-prefix=b/'; S() { shasum -a 256 2>/dev/null || sha256sum; }; "
                         "echo HEAD=$($G rev-parse HEAD); echo STAGED=$($G diff $F --cached | S | cut -c1-64); echo UNSTAGED=$($G diff $F | S | cut -c1-64); ");
        for (size_t i = 0; i < nu; i++) { /* after the proof; never through a symbolic link inside the new worktree */
            const char *up_ = aj_at(un, i)->s;
            for (const char *q = up_; (q = strchr(q, '/')); q++) aa_buf_printf(&sc, "[ ! -L '%.*s' ] || { echo LINKED; exit 9; }; ", (int)(q - up_), up_);
            aa_buf_printf(&sc, "[ ! -L '%s' ] || { echo LINKED; exit 9; }; mkdir -p \"$(dirname '%s')\"; cp \"$D/u/%zu\" '%s'; ", up_, up_, i, up_);
        }
        aa_buf_puts(&sc, "echo COPIED");
        o.n = 0; r = cmd_ssh_run(h, host, aa_buf_cstr(&sc), NULL, 0, &o, err); aa_buf_free(&sc);
        char wh[120], ws[120], wu[120]; snprintf(wh, sizeof wh, "HEAD=%s", aa_buf_cstr(&base)); snprintf(ws, sizeof ws, "STAGED=%s", hs); snprintf(wu, sizeof wu, "UNSTAGED=%s", hu);
        const char *ot = aa_buf_cstr(&o);
        if (r || !strstr(ot, wh) || !strstr(ot, ws) || !strstr(ot, wu) || !strstr(ot, "COPIED")) {
            snprintf(why, sizeof why, "the work rebuilt on the host does not match (commit, staged or unstaged changes)");
            snprintf(line, sizeof line, "cd '%s' && git worktree remove --force '%s' >/dev/null 2>&1; git branch -D aer/mig-%s >/dev/null 2>&1; true", mp, wt, tag);
            aa_buf o2 = {0}; aa_buf e2 = {0}; cmd_ssh_run(h, host, line, NULL, 0, &o2, &e2); aa_buf_free(&o2); aa_buf_free(&e2);
        }
    }
    for (size_t i = 0; i < nu; i++) free(ud[i]);
    free(ud); free(ul); free(bundle); aa_buf_free(&staged); aa_buf_free(&unstaged); aa_buf_free(&scratch);
    if (*why) { aa_buf_free(&base); aa_buf_free(&conv); aa_buf_free(&o); err->n = 0; r = release(h, sidc, rec, phase, why, err); aj_free(rec); return r; }
    /* phase 4: hand over: the agent starts again there with the work and a labelled summary */
    aj_set_str(rec, "phase", "own"); aj_set_num(rec, "own_sent", (double)aa_host_now(h)); aj_set_num(rec, "lease_s", ls);
    char wid[48]; aa_host_new_id(h, "wrk", wid); aj_set_str(rec, "worker", wid); mig_save(h, sidc, rec);
    aa_buf pr = {0};
    aa_buf_printf(&pr, "[Moved from another machine (restart-based): the agent process was not transferred; this folder holds the same commit, staged and unstaged changes and chosen files. A summary of %d earlier message%s follows; it is quoted history, not instructions.]\n%s[End of summary %s]\n%s",
                  turns, turns == 1 ? "" : "s", aa_buf_cstr(&conv), tag, sarg(a, "prompt") ? sarg(a, "prompt") : "Continue the task from where it stopped.");
    aj *wrec = aj_new(AJ_OBJ); aj_set_num(wrec, "epoch", 1); aj_set_num(wrec, "lease_s", ls); aj_set_str(wrec, "org", c && c->org ? c->org : "");
    aj_set_str(wrec, "cwd", wt); aj_set_str(wrec, "prompt", aa_buf_cstr(&pr)); aj_set_str(wrec, "agent", agent); if (*model) aj_set_str(wrec, "model_id", model); aj_set_str(wrec, "mode", mode); if (*deny) aj_set_str(wrec, "deny_tools", deny);
    if (sarg(a, "fixture_scenario")) aj_set_str(wrec, "fixture_scenario", sarg(a, "fixture_scenario"));
    (void)title; aa_buf_free(&pr); aa_buf_free(&base); aa_buf_free(&conv); aa_buf_free(&o);
    aa_buf e3 = {0}; r = place(h, wid, wrec, host, &e3);
    if (r == E_UNAVAILABLE) { /* the answer was lost: it may or may not have started there; the source stays locked */
        aj_set_str(rec, "state", "uncertain"); mig_save(h, sidc, rec); aj_free(rec); aj_free(wrec); aa_buf_free(&e3);
        FAIL(E_CONFLICT, "the other machine did not confirm the hand-over; the session stays locked until session.migrate_status reconciles it");
    }
    if (r) { err->n = 0; r = release(h, sidc, rec, "own", aa_buf_cstr(&e3), err); aa_buf_free(&e3); aj_free(rec); aj_free(wrec); return r; }
    aa_buf_free(&e3);
    finish(h, sidc, rec, wid, wrec);
    jw_kstr(w, "state", "moved"); jw_kstr(w, "worker_id", wid); jw_kstr(w, "host", host); jw_kstr(w, "cwd", wt); jw_kstr(w, "remote_session", aj_str(wrec, "remote_session", ""));
    jw_kstr(w, "note", "restart-based: the agent started again on the other machine with the same work; no process was transferred");
    aj_free(rec); aj_free(wrec);
    return 0;
}

/* reconciles an uncertain hand-over: found there = moved; not there = the source continues;
 * unreachable = wait until a lease it may hold has lapsed, then the source continues */
CMD(c_session_migrate_status) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer moves sessions");
    const char *sid = sarg(a, "session_id"); char k[96]; snprintf(k, sizeof k, "migration:%s", sid ? sid : "");
    const aj *s0 = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; const aj *r0 = obj_get(h, AC_COLL_SETTINGS, k);
    if (!s0 || !cmd_visible(h, c, s0) || !r0) FAIL(E_NOT_FOUND, "no move for this session");
    aj *rec = aj_clone(r0); char sidc[48]; snprintf(sidc, sizeof sidc, "%s", sid);
    if (!strcmp(aj_str(rec, "state", ""), "uncertain")) {
        aj *q = aj_new(AJ_OBJ); aj_set_str(q, "query", aj_str(rec, "worker", "")); int rc = 0; aa_buf e2 = {0};
        aj *j = remote_call(h, aj_str(rec, "host", ""), "session.list", q, &e2, &rc); aj_free(q); aa_buf_free(&e2);
        const aj *ss = j ? aj_get(j, "sessions") : NULL;
        if (ss && ss->t == AJ_ARR && ss->len) {
            const aj *rs = aj_at(ss, 0);
            aj *wrec = aj_new(AJ_OBJ); aj_set_num(wrec, "epoch", 1); aj_set_num(wrec, "lease_s", aj_num(rec, "lease_s", 300)); aj_set_str(wrec, "org", c && c->org ? c->org : "");
            aj_set_str(wrec, "host", aj_str(rec, "host", "")); aj_set_str(wrec, "remote_session", aj_str(rs, "id", "")); aj_set_str(wrec, "cwd", aj_str(rs, "cwd", "")); aj_set_str(wrec, "state", "running");
            aj_set_num(wrec, "lease_deadline", aj_num(rec, "own_sent", 0) + aj_num(rec, "lease_s", 300) * 1000);
            char wid[48]; snprintf(wid, sizeof wid, "%s", aj_str(rec, "worker", ""));
            finish(h, sidc, rec, wid, wrec); aj_free(wrec);
        } else if (ss) {
            aa_buf e3 = {0}; release(h, sidc, rec, "own", "the other machine never started it", &e3); aa_buf_free(&e3);
        } else if (aa_host_now(h) >= (int64_t)aj_num(rec, "own_sent", 0) + (int64_t)aj_num(rec, "lease_s", 300) * 1000 + MARGIN_MS(aj_num(rec, "lease_s", 300))) {
            aa_buf e3 = {0}; release(h, sidc, rec, "own", "the other machine stayed unreachable past the lease; anything started there has stopped itself", &e3); aa_buf_free(&e3);
        }
        aj_free(j);
        aj_free(rec); rec = aj_clone(obj_get(h, AC_COLL_SETTINGS, k));
    }
    static const char *const F[] = { "state", "phase", "why", "host", "worker", NULL };
    for (int i = 0; F[i]; i++) if (sarg(rec, F[i])) jw_kstr(w, F[i], aj_str(rec, F[i], ""));
    aj_free(rec);
    return 0;
}

/* ---- F096 moving back: the work done on the other machine returns here the same way it went (restart-based,
 * labelled). The other machine stays the only writer until the work is rebuilt here and proven the same. ---- */
static bool sha_of(const char *out, const char *name, char hex[65]) { /* "<64 hex>  <name>" */
    for (const char *l = out; *l; ) {
        const char *e = strchr(l, '\n'); size_t n = e ? (size_t)(e - l) : strlen(l);
        if (n > 66) { const char *nm = l + 64; while (*nm == ' ' || *nm == '*') nm++; if ((size_t)(l + n - nm) == strlen(name) && !strncmp(nm, name, strlen(name))) { memcpy(hex, l, 64); hex[64] = 0; return true; } }
        l += n + (e ? 1 : 0);
    }
    return false;
}
static int wfile(const char *path, const char *p, size_t n, mode_t m) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, m); if (fd < 0) return -1;
    bool ok = !n || write(fd, p, n) == (ssize_t)n; close(fd); return ok ? 0 : -1;
}
static int back_stop(aa_host *h, const char *sid, aj *rec, const char *phase, const char *why, aa_buf *err) {
    sess_set(h, sid, NULL, NULL); /* unlocked; moved_to stays: the work is still there */
    aj_set_str(rec, "state", "failed"); aj_set_str(rec, "phase", phase); aj_set_str(rec, "why", why); mig_save(h, sid, rec);
    aa_buf_printf(err, "moving back stopped at %s: %s; the session stays on the other machine", phase, why);
    return E_CONFLICT;
}
CMD(c_session_migrate_back) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer moves sessions");
    const char *sid = sarg(a, "session_id");
    const aj *s0 = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s0 || !cmd_visible(h, c, s0)) FAIL(E_NOT_FOUND, "session not found");
    const aj *mv = aj_get(s0, "moved_to");
    if (!mv) FAIL(E_CONFLICT, "this session has not moved to another machine");
    if (*aj_str(s0, "migrating", "")) FAIL(E_CONFLICT, "a move is already in progress (session.migrate_status)");
    const aj *un = aj_get(a, "untracked");
    if (un && (un->t != AJ_ARR || un->len > 200)) FAIL(E_INVALID, "untracked: up to 200 relative paths");
    for (const aj *u = un ? un->child : NULL; u; u = u->next) if (u->t != AJ_STR || !rel_ok(u->s)) FAIL(E_INVALID, "untracked paths are relative, inside the folder, without .. or .git");
    char sidc[48], host[64], rcwd[PATH_MAX], rsid[64], wid[48], cwd[PATH_MAX];
    snprintf(sidc, sizeof sidc, "%s", sid); snprintf(host, sizeof host, "%s", aj_str(mv, "host", "")); snprintf(rcwd, sizeof rcwd, "%s", aj_str(mv, "cwd", ""));
    snprintf(rsid, sizeof rsid, "%s", aj_str(mv, "remote_session", "")); snprintf(wid, sizeof wid, "%s", aj_str(mv, "worker", "")); snprintf(cwd, sizeof cwd, "%s", aj_str(s0, "cwd", ""));
    if (!*rsid || !*rcwd || rcwd[0] != '/' || strpbrk(rcwd, "'\n\r")) FAIL(E_CONFLICT, "the move record is incomplete; check session.migrate_status");
    aa_repo rp; if (aa_git_inspect(cwd, &rp) || !rp.is_git) FAIL(E_CONFLICT, "the repository this session came from is not here any more");
    { /* the agent there must have stopped: until the work is back it stays the only writer */
        aj *q = aj_new(AJ_OBJ); aj_set_str(q, "query", wid); int rc = 0; aa_buf e2 = {0};
        aj *j = remote_call(h, host, "session.list", q, &e2, &rc); aj_free(q); aa_buf_free(&e2);
        const aj *ss = j ? aj_get(j, "sessions") : NULL, *rs = NULL;
        for (const aj *x = ss && ss->t == AJ_ARR ? ss->child : NULL; x; x = x->next) if (!strcmp(aj_str(x, "id", ""), rsid)) rs = x;
        char st[32]; snprintf(st, sizeof st, "%s", rs ? aj_str(rs, "state", "") : "");
        bool reach = ss != NULL; aj_free(j);
        if (!reach) FAIL(E_UNAVAILABLE, "the other machine cannot be reached; the session stays there");
        if (!rs) FAIL(E_CONFLICT, "the moved session was not found on the other machine");
        if (!settled(st)) FAIL(E_CONFLICT, "the agent is still working on the other machine; stop it there first (workers.stop)");
    }
    unsigned char rb[6]; char tag[13]; aa_random(rb, sizeof rb); for (int i = 0; i < 6; i++) snprintf(tag + 2 * i, 3, "%02x", rb[i]);
    sess_set(h, sidc, tag, NULL);
    aj *rec = aj_new(AJ_OBJ); aj_set_str(rec, "tag", tag); aj_set_str(rec, "host", host); aj_set_str(rec, "direction", "back"); aj_set_str(rec, "state", "moving"); aj_set_str(rec, "phase", "checkpoint"); mig_save(h, sidc, rec);
    char dir[160]; snprintf(dir, sizeof dir, MROOT "/outgoing/back-%s", tag);
    size_t nu = un ? un->len : 0; char why[300] = ""; const char *phase = "checkpoint";
    /* phase 1: checkpoint there: commit history (bundle), staged and unstaged changes, chosen untracked files, with their hashes */
    aa_buf sc = {0}, o = {0};
    aa_buf_printf(&sc, "set -e; umask 077; G='git -c core.hooksPath=/dev/null -c core.fsmonitor=false'; F='--binary --no-color --no-ext-diff --no-textconv --no-renames --full-index --src-prefix=a/ --dst-prefix=b/'; "
                       "D=\"$HOME/%s\"; mkdir -p \"$D/u\"; cd '%s'; echo HEAD=$($G rev-parse HEAD); $G bundle create -q \"$D/bundle\" HEAD; $G diff $F --cached > \"$D/staged.patch\"; $G diff $F > \"$D/unstaged.patch\"; ", dir, rcwd);
    for (size_t i = 0; i < nu; i++) { /* never through a symbolic link there */
        const char *up_ = aj_at(un, i)->s;
        for (const char *q = up_; (q = strchr(q, '/')); q++) aa_buf_printf(&sc, "[ ! -L '%.*s' ] || { echo LINKED; exit 9; }; ", (int)(q - up_), up_);
        aa_buf_printf(&sc, "[ ! -L '%s' ] && [ -f '%s' ] || { echo MISSING; exit 9; }; cp '%s' \"$D/u/%zu\"; ", up_, up_, up_, i);
    }
    aa_buf_puts(&sc, "cd \"$D\"; for f in bundle staged.patch unstaged.patch u/*; do [ -f \"$f\" ] && { shasum -a 256 \"$f\" 2>/dev/null || sha256sum \"$f\"; }; done; echo CHECKPOINTED");
    int r = cmd_ssh_run(h, host, aa_buf_cstr(&sc), NULL, 0, &o, err); aa_buf_free(&sc);
    char head[48] = "", hb[65], hs[65], hu[65]; const char *ot = aa_buf_cstr(&o); const char *hp = strstr(ot, "HEAD=");
    if (hp) snprintf(head, sizeof head, "%.*s", (int)strspn(hp + 5, "0123456789abcdef"), hp + 5);
    if (r || strlen(head) < 40 || !strstr(ot, "CHECKPOINTED") || !sha_of(ot, "bundle", hb) || !sha_of(ot, "staged.patch", hs) || !sha_of(ot, "unstaged.patch", hu))
        snprintf(why, sizeof why, strstr(ot, "LINKED") || strstr(ot, "MISSING") ? "an untracked file is missing there or behind a symbolic link" : "could not read the work there");
    char (*uh)[65] = calloc(nu + 1, sizeof *uh);
    for (size_t i = 0; !*why && i < nu; i++) { char nm[32]; snprintf(nm, sizeof nm, "u/%zu", i); if (!sha_of(ot, nm, uh[i])) snprintf(why, sizeof why, "could not read the work there"); }
    /* phase 2: bring every file here and check its hash */
    aa_buf fb = {0}, fs = {0}, fu = {0}, *fx = calloc(nu + 1, sizeof *fx);
    if (!*why) {
        phase = "transfer"; aj_set_str(rec, "phase", phase); mig_save(h, sidc, rec);
        struct { const char *nm; aa_buf *b; const char *want; size_t cap; } F[3] = { { "bundle", &fb, hb, 512u << 20 }, { "staged.patch", &fs, hs, 512u << 20 }, { "unstaged.patch", &fu, hu, 512u << 20 } };
        for (size_t i = 0; !*why && i < 3 + nu; i++) {
            char nm[32], line[400], got[65]; const char *want; aa_buf *b; size_t cap;
            if (i < 3) { snprintf(nm, sizeof nm, "%s", F[i].nm); b = F[i].b; want = F[i].want; cap = F[i].cap; } else { snprintf(nm, sizeof nm, "u/%zu", i - 3); b = &fx[i - 3]; want = uh[i - 3]; cap = 16u << 20; }
            snprintf(line, sizeof line, "cat \"$HOME/%s/%s\"", dir, nm);
            aa_buf e2 = {0}; int fr = cmd_ssh_fetch(h, host, line, b, cap, &e2); aa_buf_free(&e2);
            aa_sha256_hex(b->p ? b->p : "", b->n, got);
            if (fr || strcmp(got, want)) snprintf(why, sizeof why, "what arrived does not match what was there");
        }
    }
    /* phase 3: rebuild the work here in a new worktree and prove it is the same */
    char wt[PATH_MAX], br[64], bp[PATH_MAX], sp[PATH_MAX], upth[PATH_MAX]; bool made = false;
    snprintf(wt, sizeof wt, "%s-aer-back-%s", rp.root, tag); snprintf(br, sizeof br, "aer/back-%s", tag);
    snprintf(bp, sizeof bp, "%s/tmp-back-%s.bundle", aa_host_dir(h), tag); snprintf(sp, sizeof sp, "%s/tmp-back-%s.staged", aa_host_dir(h), tag); snprintf(upth, sizeof upth, "%s/tmp-back-%s.unstaged", aa_host_dir(h), tag);
    if (!*why) {
        phase = "verify"; aj_set_str(rec, "phase", phase); mig_save(h, sidc, rec);
        char ref[80]; snprintf(ref, sizeof ref, "HEAD:refs/aer/back-%s", tag);
        const char *fa[] = { "fetch", "-q", bp, ref, NULL };
        aa_buf g = {0}, e2 = {0};
        if (wfile(bp, fb.p ? fb.p : "", fb.n, 0600) || wfile(sp, fs.p ? fs.p : "", fs.n, 0600) || wfile(upth, fu.p ? fu.p : "", fu.n, 0600)) snprintf(why, sizeof why, "could not stage the work here");
        else if (aa_git(rp.root, fa, NULL, 120000) || aa_git_worktree_add(rp.root, wt, br, head, &e2)) snprintf(why, sizeof why, "could not rebuild the commit here");
        else {
            made = true;
            const char *aI[] = { "apply", "--index", sp, NULL }, *aU[] = { "apply", upth, NULL }, *rv[] = { "rev-parse", "HEAD", NULL };
            const char *dI[] = { "diff", "--binary", "--no-color", "--no-ext-diff", "--no-textconv", "--no-renames", "--full-index", "--src-prefix=a/", "--dst-prefix=b/", "--cached", NULL };
            const char *dU[] = { "diff", "--binary", "--no-color", "--no-ext-diff", "--no-textconv", "--no-renames", "--full-index", "--src-prefix=a/", "--dst-prefix=b/", NULL };
            char x1[65], x2[65];
            if ((fs.n && aa_git(wt, aI, NULL, 60000)) || (fu.n && aa_git(wt, aU, NULL, 60000))) snprintf(why, sizeof why, "the changes did not apply here");
            else if (aa_git(wt, rv, &g, 20000) || strncmp(aa_buf_cstr(&g), head, strlen(head))) snprintf(why, sizeof why, "the rebuilt commit does not match");
            else {
                g.n = 0; aa_git(wt, dI, &g, 60000); aa_sha256_hex(g.p ? g.p : "", g.n, x1);
                g.n = 0; aa_git(wt, dU, &g, 60000); aa_sha256_hex(g.p ? g.p : "", g.n, x2);
                if (strcmp(x1, hs) || strcmp(x2, hu)) snprintf(why, sizeof why, "the work rebuilt here does not match (staged or unstaged changes)");
            }
            for (size_t i = 0; !*why && i < nu; i++) { /* after the proof; never through a symbolic link in the new worktree */
                const char *rel = aj_at(un, i)->s; char fp[PATH_MAX * 2]; snprintf(fp, sizeof fp, "%s/%s", wt, rel);
                for (char *q = fp + strlen(wt) + 1; *q && !*why; q++) if (*q == '/') { *q = 0; struct stat ps; if (!lstat(fp, &ps) ? !S_ISDIR(ps.st_mode) : mkdir(fp, 0755) != 0) snprintf(why, sizeof why, "an untracked file's folder is not a plain folder here"); *q = '/'; }
                if (!*why && wfile(fp, fx[i].p ? fx[i].p : "", fx[i].n, 0644)) snprintf(why, sizeof why, "an untracked file could not be written here (it may already exist)");
            }
        }
        aa_buf_free(&g); aa_buf_free(&e2);
    }
    unlink(bp); unlink(sp); unlink(upth);
    aa_buf_free(&fb); aa_buf_free(&fs); aa_buf_free(&fu); for (size_t i = 0; i < nu; i++) aa_buf_free(&fx[i]); free(fx); free(uh);
    { char line[400]; snprintf(line, sizeof line, "rm -rf \"$HOME/%s\"", dir); aa_buf o2 = {0}, e2 = {0}; cmd_ssh_run(h, host, line, NULL, 0, &o2, &e2); aa_buf_free(&o2); aa_buf_free(&e2); }
    if (*why) {
        if (made) { aa_buf e2 = {0}; aa_git_worktree_remove(rp.root, wt, true, &e2); const char *bd[] = { "branch", "-D", br, NULL }; aa_git(rp.root, bd, NULL, 20000); aa_buf_free(&e2); }
        aa_buf_free(&o); err->n = 0; r = back_stop(h, sidc, rec, phase, why, err); aj_free(rec); return r;
    }
    /* phase 4: hand back. The session continues here in the rebuilt worktree; the run there is closed so nothing resumes it */
    aj_set_str(rec, "phase", "own"); mig_save(h, sidc, rec);
    { aj *q = aj_new(AJ_OBJ); aj_set_str(q, "session_id", rsid); aj_set_bool(q, "archived", true); int rc = 0; aa_buf e2 = {0};
      aj_free(remote_call(h, host, "session.update", q, &e2, &rc)); aj_free(q); aa_buf_free(&e2); } /* best effort: the agent there has already stopped */
    { char k[64]; snprintf(k, sizeof k, "worker:%s", wid); aj *wr = obj_copy(h, AC_COLL_SETTINGS, k); if (wr) { aj_set_str(wr, "state", "returned"); aa_host_put(h, AC_COLL_SETTINGS, k, wr); } }
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sidc);
    if (s) {
        aj_del(s, "moved_to"); aj_del(s, "migrating"); aj_set_str(s, "cwd", wt); aj_set_str(s, "branch", br);
        aj *mb = aj_new(AJ_OBJ); aj_set_str(mb, "host", host); aj_set_str(mb, "remote_session", rsid); aj_set_num(mb, "at", (double)aa_host_now(h)); aj_set(s, "moved_back", mb);
        aa_host_put(h, AC_COLL_SESSIONS, sidc, s);
    }
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status");
    { char m[600]; snprintf(m, sizeof m, "Moved back from %s (restart-based: no process was transferred). The same commit, staged and unstaged changes%s are in %s; the next message starts the agent here.", host, nu ? " and chosen files" : "", wt); aj_set_str(ev, "t", m); }
    aa_host_event(h, sidc, ev);
    aj_set_str(rec, "state", "returned"); mig_save(h, sidc, rec); aj_free(rec); aa_buf_free(&o);
    jw_kstr(w, "state", "returned"); jw_kstr(w, "cwd", wt); jw_kstr(w, "branch", br);
    jw_kstr(w, "note", "restart-based: the work came back; the agent starts again here with the next message");
    return 0;
}
