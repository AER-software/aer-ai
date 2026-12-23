/* Git actions on a session's checkout (F060, F063): status, per-file and per-hunk stage, unstage
 * and discard (with a recovery patch), exact commit preview, commit, branch switch, fetch,
 * fast-forward pull, and push with an explicit, previewed target (never forced).
 * Reads: anyone who can see the session. Changes: people only (agents change files through
 * their own approved commands). All git runs go through aa_git (repo config hardening). */
#include "cmd_int.h"
#include "git/git.h"
#include "git/wtcopy.h"
#include "platform/digest.h"
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* An agent can write its checkout's .git/config. A person-side change refuses while the repository's
 * own config (local/worktree scope, includes counted) sets any key outside this allowlist, and the
 * keys that run programs are also pinned per run (pinned_env) so a rewrite after the check is ignored.
 * The user's global and system settings are not affected. */
static bool safe_key(const char *k) {
    static const char *const exact[] = { "core.repositoryformatversion", "core.filemode", "core.bare", "core.logallrefupdates",
        "core.ignorecase", "core.precomposeunicode", "core.symlinks", "core.autocrlf", "core.eol", "core.safecrlf", "core.quotepath",
        "core.untrackedcache", "core.splitindex", "core.checkstat", "core.trustctime", "core.longpaths", "core.commentchar",
        "user.name", "user.email", "user.signingkey", "init.defaultbranch", "pull.rebase", "pull.ff", "push.default", "push.autosetupremote",
        "extensions.worktreeconfig", "extensions.objectformat", "extensions.refstorage", "extensions.preciousobjects", "extensions.partialclone",
        "lfs.repositoryformatversion", "filter.lfs.clean", "filter.lfs.smudge", "filter.lfs.process", "filter.lfs.required",
        "include.path", "index.version", "feature.manyfiles", "fetch.prune", "gc.auto", "rerere.enabled", "commit.gpgsign", NULL };
    for (int i = 0; exact[i]; i++) if (!strcmp(k, exact[i])) return true;
    const char *d = strrchr(k, '.');
    if (!d) return false;
    if (!strncmp(k, "remote.", 7)) return !strcmp(d, ".url") || !strcmp(d, ".pushurl") || !strcmp(d, ".fetch") || !strcmp(d, ".tagopt") || !strcmp(d, ".prune") || !strcmp(d, ".promisor") || !strcmp(d, ".partialclonefilter");
    if (!strncmp(k, "branch.", 7)) return !strcmp(d, ".remote") || !strcmp(d, ".merge") || !strcmp(d, ".rebase") || !strcmp(d, ".pushremote") || !strcmp(d, ".description");
    if (!strncmp(k, "submodule.", 10)) return !strcmp(d, ".url") || !strcmp(d, ".active"); /* never recursed into here */
    return false;
}
static int repo_config_risk(const char *cwd, char *bad, size_t bn) {
    aa_buf o = {0}; const char *args[] = { "config", "--list", "--show-scope", "--name-only", "-z", NULL };
    if (aa_git(cwd, args, &o, 10000)) { aa_buf_free(&o); snprintf(bad, bn, "(config unreadable)"); return 1; }
    int r = 0;
    for (size_t i = 0; i < o.n && !r; ) { /* -z: "scope\0key\0" pairs */
        const char *scope = o.p + i; i += strlen(scope) + 1; if (i >= o.n) break;
        const char *key = o.p + i; i += strlen(key) + 1;
        if ((!strcmp(scope, "local") || !strcmp(scope, "worktree")) && !safe_key(key)) { snprintf(bad, bn, "%s", key); r = 1; }
    }
    aa_buf_free(&o);
    return r;
}
/* GIT_CONFIG_COUNT pins (command scope, above local): program-running keys take the user's global or
 * system value, else a safe default. Built fresh per run; strings live in *store. */
typedef struct { char *e[64]; int n; } envset;
static void env_add(envset *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void env_add(envset *v, const char *fmt, ...) {
    if (v->n >= 63) return;
    char b[1200]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    v->e[v->n] = strdup(b); if (v->e[v->n]) v->n++;
}
static void env_free(envset *v) { for (int i = 0; i < v->n; i++) free(v->e[i]); v->n = 0; }
static void global_get(const char *key, bool all, aa_buf *o) { /* run outside any repository: global + system only */
    const char *a1[] = { "config", all ? "--get-all" : "--get", key, NULL };
    o->n = 0; if (aa_git("/", a1, o, 5000)) o->n = 0;
}
static const char *const *pinned_env(envset *v) {
    static const struct { const char *k, *dflt; } one[] = { { "core.sshCommand", "ssh" }, { "core.askPass", "" }, { "gpg.program", "gpg" },
        { "gpg.ssh.program", "ssh-keygen" }, { "gpg.x509.program", "gpgsm" }, { "core.alternateRefsCommand", "" }, { "protocol.ext.allow", "never" }, { "core.gitProxy", "" } };
    int n = 0; aa_buf o = {0};
    for (size_t i = 0; i < sizeof one / sizeof *one; i++) {
        global_get(one[i].k, false, &o); while (o.n && o.p[o.n - 1] == '\n') o.n--;
        env_add(v, "GIT_CONFIG_KEY_%d=%s", n, one[i].k);
        if (o.n) env_add(v, "GIT_CONFIG_VALUE_%d=%.*s", n, (int)o.n, o.p); else env_add(v, "GIT_CONFIG_VALUE_%d=%s", n, one[i].dflt);
        n++;
    }
    env_add(v, "GIT_CONFIG_KEY_%d=credential.helper", n); env_add(v, "GIT_CONFIG_VALUE_%d=", n); n++; /* reset the list... */
    global_get("credential.helper", true, &o);
    for (size_t i = 0; i < o.n && n < 24; ) { /* ...then the user's own helpers */
        const char *nl = memchr(o.p + i, '\n', o.n - i); size_t e = nl ? (size_t)(nl - o.p) : o.n;
        if (e > i) { env_add(v, "GIT_CONFIG_KEY_%d=credential.helper", n); env_add(v, "GIT_CONFIG_VALUE_%d=%.*s", n, (int)(e - i), o.p + i); n++; }
        i = e + 1;
    }
    aa_buf_free(&o);
    env_add(v, "GIT_CONFIG_COUNT=%d", n);
    v->e[v->n] = NULL;
    return (const char *const *)v->e;
}
/* a change: pinned program keys */
static int gitc(const char *cwd, const char *const *args, aa_buf *out, int timeout_ms) {
    envset v = { .n = 0 }; const char *const *env = pinned_env(&v);
    if (out) out->n = 0;
    int r = aa_git_env(cwd, args, env, out, timeout_ms);
    env_free(&v);
    return r;
}
static bool g_root_op; /* set while root.lease/root.release run their own guarded steps */
static aj *gsess(aa_host *h, const aa_caller *c, const aj *a, bool change, aa_buf *err, int *rc) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) { aa_buf_puts(err, "session not found"); *rc = E_NOT_FOUND; return NULL; }
    if (change && c && c->session_id) { aa_buf_puts(err, "git changes from here are made by people; agents use their own approved commands"); *rc = E_DENIED; return NULL; }
    if (change) { /* no agent may be running in this repository: it could rewrite .git/config between our check and the run */
        const char *root = aj_str(s, "repo_root", aj_str(s, "cwd", ""));
        aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
        for (size_t i = 0; i < ss->n; i++) {
            const aj *o = ss->o[i].v;
            if (strcmp(aj_str(o, "repo_root", aj_str(o, "cwd", "")), root)) continue;
            if (!strcmp(aj_str(o, "kind", ""), "terminal") && !strcmp(aj_str(o, "agent", ""), "shell")) continue; /* the person's own shell */
            int stt = aa_state_parse(aj_str(o, "state", ""));
            if (stt >= 0 && !aa_state_terminal((aa_state)stt)) { aa_buf_printf(err, "an agent is working in this repository (%s); wait for it or stop it first", ss->o[i].id); *rc = E_CONFLICT; return NULL; }
        }
    }
    if (change && !g_root_op) { /* F054: the leased root is not changed behind the lease */
        char hx[65], key[48]; const char *rt = aj_str(s, "repo_root", aj_str(s, "cwd", "")); aa_sha256_hex(rt, strlen(rt), hx); snprintf(key, sizeof key, "root_lease:%.16s", hx);
        if (obj_get(h, AC_COLL_SETTINGS, key)) { aa_buf_puts(err, "this repository's root is leased for a test run; release it first (root.release)"); *rc = E_CONFLICT; return NULL; }
    }
    char bad[200];
    if (change && repo_config_risk(aj_str(s, "cwd", "."), bad, sizeof bad)) {
        aa_buf_printf(err, "the repository's own config sets %s, which can run programs or redirect pushes; review .git/config and use a terminal", bad);
        *rc = E_DENIED; return NULL;
    }
    return s;
}
/* repository-relative path, no traversal, not an option */
static bool path_ok(const char *p) {
    if (!p || !*p || p[0] == '/' || p[0] == '-' || strlen(p) > 1024) return false;
    for (const char *q = p; *q; q++) if ((unsigned char)*q < 0x20) return false;
    for (const char *q = p; (q = strstr(q, "..")); q += 2)
        if ((q == p || q[-1] == '/') && (q[2] == 0 || q[2] == '/')) return false;
    return true;
}
static int git(const char *cwd, const char *const *args, aa_buf *out) { if (out) out->n = 0; return aa_git(cwd, args, out, 30000); }
/* hunk id = hash of the hunk body (context, -, + lines). The @@ line is left out: its line numbers
 * shift when other hunks are staged, and git appends a function-context label that can change. */
static uint64_t fnv(const char *s, size_t n);
static uint64_t hunk_hash(const char *h, size_t n) { const char *nl = memchr(h, '\n', n); size_t k = nl ? (size_t)(nl - h) + 1 : n; return fnv(h + k, n - k); }
static uint64_t fnv(const char *s, size_t n) { uint64_t h = 1469598103934665603ULL; for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; } return h; }

static const char *op_in_progress(const char *cwd);
static bool top_of(const char *cwd, char *out, size_t n);
static bool git_line(const char *cwd, const char *const *args, char *out, size_t n);
static int dirty_count(const char *root);
/* ---- status ---- */
CMD(c_git_status) {
    int rc = 0; aj *s = gsess(h, c, a, false, err, &rc); if (!s) return rc;
    const char *cwd = aj_str(s, "cwd", ".");
    aa_buf o = {0};
    const char *args[] = { "status", "--porcelain=v2", "--branch", "-z", "--untracked-files=all", NULL };
    if (git(cwd, args, &o)) { aa_buf_free(&o); FAIL(E_UNAVAILABLE, "not a git checkout"); }
    jw_key(w, "files"); jw_arr(w);
    const char *branch = "", *up = ""; char ab[64] = "";
    for (size_t i = 0; i < o.n; ) {
        const char *rec = o.p + i; size_t L = strlen(rec); i += L + 1;
        if (!strncmp(rec, "# branch.head ", 14)) branch = rec + 14;
        else if (!strncmp(rec, "# branch.upstream ", 18)) up = rec + 18;
        else if (!strncmp(rec, "# branch.ab ", 12)) snprintf(ab, sizeof ab, "%s", rec + 12);
        else if (rec[0] == '1' || rec[0] == '2' || rec[0] == 'u') {
            /* fields are space separated; the path is the last field (for '2', the next NUL record is the source) */
            int nf = rec[0] == '1' ? 8 : rec[0] == '2' ? 9 : 10;
            const char *p = rec; for (int f = 0; f < nf && p; f++) { p = strchr(p, ' '); if (p) p++; }
            if (!p) continue;
            jw_obj(w); jw_kstr(w, "path", p);
            jw_key(w, "staged"); jw_bool(w, rec[2] != '.'); jw_key(w, "unstaged"); jw_bool(w, rec[3] != '.');
            jw_kbool(w, "conflict", rec[0] == 'u');
            if (rec[0] == '2' && i < o.n) { jw_kstr(w, "from", o.p + i); i += strlen(o.p + i) + 1; }
            jw_end_obj(w);
        } else if (rec[0] == '?') { jw_obj(w); jw_kstr(w, "path", rec + 2); jw_kbool(w, "untracked", true); jw_end_obj(w); }
    }
    jw_end_arr(w);
    jw_kstr(w, "branch", branch); jw_kstr(w, "upstream", up); jw_kstr(w, "ahead_behind", ab);
    jw_kbool(w, "detached", !strcmp(branch, "(detached)"));
    { const char *op = op_in_progress(cwd); if (op) jw_kstr(w, "in_progress", op); }
    aa_buf_free(&o);
    return 0;
}

/* ---- hunks: header + @@ blocks of `git diff [--cached] -- path` ---- */
typedef struct { size_t hdr_end; size_t at[256], len[256]; int n; } hunks_t;
static void split_hunks(const aa_buf *d, hunks_t *hk) {
    hk->n = 0; hk->hdr_end = d->n;
    const char *p = d->p ? d->p : "";
    for (size_t i = 0; i < d->n; ) {
        const char *nl = memchr(p + i, '\n', d->n - i); size_t e = nl ? (size_t)(nl - p) + 1 : d->n;
        if (!strncmp(p + i, "@@", 2)) {
            if (hk->n == 0) hk->hdr_end = i;
            if (hk->n < 256) { hk->at[hk->n] = i; hk->len[hk->n] = 0; hk->n++; }
        }
        if (hk->n && hk->n <= 256) hk->len[hk->n - 1] = e - hk->at[hk->n - 1];
        i = e;
    }
}
static int file_diff(const char *cwd, const char *path, bool cached, aa_buf *o) {
    char ps[1100]; snprintf(ps, sizeof ps, ":(literal)%s", path);
    const char *args[] = { "diff", "--no-color", "--no-ext-diff", "--no-textconv", "-U3", cached ? "--cached" : "--no-renames", "--", ps, NULL };
    return git(cwd, args, o);
}
CMD(c_git_hunks) {
    int rc = 0; aj *s = gsess(h, c, a, false, err, &rc); if (!s) return rc;
    const char *path = sarg(a, "path"); if (!path_ok(path)) FAIL(E_INVALID, "path must be relative to the checkout");
    aa_buf d = {0}; bool cached = aj_bool(a, "staged", false);
char top[PATH_MAX]; if (!top_of(aj_str(s, "cwd", "."), top, sizeof top)) FAIL(E_UNAVAILABLE, "not a git checkout"); /* status paths count from the top of the checkout */
    if (file_diff(top, path, cached, &d)) { aa_buf_free(&d); FAIL(E_UNAVAILABLE, "git diff failed"); }
    hunks_t hk; split_hunks(&d, &hk);
    jw_key(w, "hunks"); jw_arr(w);
    for (int i = 0; i < hk.n && i < 256; i++) {
        char id[24]; snprintf(id, sizeof id, "%016llx", (unsigned long long)hunk_hash(d.p + hk.at[i], hk.len[i]));
        jw_obj(w); jw_kstr(w, "hunk_id", id); jw_key(w, "text"); jw_strn(w, d.p + hk.at[i], hk.len[i]); jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kbool(w, "truncated", hk.n > 256);
    aa_buf_free(&d);
    return 0;
}
/* writes header + one hunk (identified by its content hash = preimage check) to a temp file */
static int one_hunk_patch(const char *cwd, const char *path, bool cached, const char *hunk_id, char file[64], aa_buf *patch) {
    aa_buf d = {0};
    if (file_diff(cwd, path, cached, &d)) { aa_buf_free(&d); return -1; }
    hunks_t hk; split_hunks(&d, &hk);
    int found = -1;
    for (int i = 0; i < hk.n && i < 256; i++) {
        char id[24]; snprintf(id, sizeof id, "%016llx", (unsigned long long)hunk_hash(d.p + hk.at[i], hk.len[i]));
        if (!strcmp(id, hunk_id) && found < 0) found = i; /* identical bodies: the first one */
    }
    if (found < 0) { aa_buf_free(&d); return -2; } /* the hunk changed since it was shown */
    patch->n = 0; aa_buf_put(patch, d.p, hk.hdr_end); aa_buf_put(patch, d.p + hk.at[found], hk.len[found]);
    aa_buf_free(&d);
    snprintf(file, 64, "/tmp/aa-hunk.XXXXXX");
    int fd = mkstemp(file); if (fd < 0) return -1;
    ssize_t k = write(fd, patch->p, patch->n); close(fd);
    return k == (ssize_t)patch->n ? 0 : -1;
}
static int apply_hunk(const char *cwd, const char *path, bool cached_src, const char *hunk_id, const char *const *apply_flags, aa_buf *patch, aa_buf *err) {
    char f[64]; int r = one_hunk_patch(cwd, path, cached_src, hunk_id, f, patch);
    if (r == -2) { aa_buf_puts(err, "that hunk changed since it was shown; reload the hunks"); return E_CONFLICT; }
    if (r) { aa_buf_puts(err, "could not prepare the hunk"); return E_INTERNAL; }
    const char *args[8]; int n = 0; args[n++] = "apply";
    for (int i = 0; apply_flags[i] && n < 6; i++) args[n++] = apply_flags[i];
    args[n++] = f; args[n] = NULL;
    aa_buf o = {0}; int g = git(cwd, args, &o); unlink(f); aa_buf_free(&o);
    if (g) { aa_buf_puts(err, "git could not apply the hunk"); return E_CONFLICT; }
    return 0;
}

CMD(c_git_stage) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *path = sarg(a, "path"), *hunk = sarg(a, "hunk_id");
    if (!path_ok(path)) FAIL(E_INVALID, "path must be relative to the checkout");
    char top[PATH_MAX]; if (!top_of(aj_str(s, "cwd", "."), top, sizeof top)) FAIL(E_UNAVAILABLE, "not a git checkout"); /* status paths count from the top of the checkout */
    const char *cwd = top;
    aa_buf p = {0};
    if (hunk) { static const char *const fl[] = { "--cached", NULL }; rc = apply_hunk(cwd, path, false, hunk, fl, &p, err); aa_buf_free(&p); if (rc) return rc; }
    else { char ps[1100]; snprintf(ps, sizeof ps, ":(literal)%s", path); const char *args[] = { "add", "--", ps, NULL }; if (git(cwd, args, NULL)) FAIL(E_CONFLICT, "git add failed"); }
    jw_kbool(w, "staged", true);
    return 0;
}
CMD(c_git_unstage) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *path = sarg(a, "path"), *hunk = sarg(a, "hunk_id");
    if (!path_ok(path)) FAIL(E_INVALID, "path must be relative to the checkout");
    char top[PATH_MAX]; if (!top_of(aj_str(s, "cwd", "."), top, sizeof top)) FAIL(E_UNAVAILABLE, "not a git checkout"); /* status paths count from the top of the checkout */
    const char *cwd = top;
    aa_buf p = {0};
    if (hunk) { static const char *const fl[] = { "--cached", "-R", NULL }; rc = apply_hunk(cwd, path, true, hunk, fl, &p, err); aa_buf_free(&p); if (rc) return rc; }
    else { char ps[1100]; snprintf(ps, sizeof ps, ":(literal)%s", path); const char *args[] = { "restore", "--staged", "--", ps, NULL }; if (git(cwd, args, NULL)) FAIL(E_CONFLICT, "git restore --staged failed"); }
    jw_kbool(w, "unstaged", true);
    return 0;
}
/* discard: the reverse of what is thrown away is first saved under <state>/recovery, so
 * git.restore_discard can put it back */
CMD(c_git_discard) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *path = sarg(a, "path"), *hunk = sarg(a, "hunk_id");
    if (!path_ok(path)) FAIL(E_INVALID, "path must be relative to the checkout");
    char top[PATH_MAX]; if (!top_of(aj_str(s, "cwd", "."), top, sizeof top)) FAIL(E_UNAVAILABLE, "not a git checkout"); /* status paths count from the top of the checkout */
    const char *cwd = top;
    aa_buf p = {0};
    if (!hunk) { if (file_diff(cwd, path, false, &p) || !p.n) { aa_buf_free(&p); FAIL(E_CONFLICT, "no unstaged changes in that file"); } }
    char dir[600], rec[700]; snprintf(dir, sizeof dir, "%s/recovery", aa_host_dir(h)); mkdir(dir, 0700);
    char id[48]; aa_host_new_id(h, "rec", id);
    snprintf(rec, sizeof rec, "%s/%s.patch", dir, id);
    if (hunk) {
        static const char *const fl[] = { "-R", NULL };
        char f[64]; int r = one_hunk_patch(cwd, path, false, hunk, f, &p);
        if (r == -2) { aa_buf_free(&p); FAIL(E_CONFLICT, "that hunk changed since it was shown; reload the hunks"); }
        if (r) { aa_buf_free(&p); FAIL(E_INTERNAL, "could not prepare the hunk"); }
        unlink(f);
        FILE *fp = fopen(rec, "wb"); if (!fp || fwrite(p.p, 1, p.n, fp) != p.n || fclose(fp)) { aa_buf_free(&p); FAIL(E_INTERNAL, "could not save the recovery patch; nothing discarded"); }
        aa_buf q = {0}; rc = apply_hunk(cwd, path, false, hunk, fl, &q, err); aa_buf_free(&q);
        if (rc) { unlink(rec); aa_buf_free(&p); return rc; }
    } else {
        FILE *fp = fopen(rec, "wb"); if (!fp || fwrite(p.p, 1, p.n, fp) != p.n || fclose(fp)) { aa_buf_free(&p); FAIL(E_INTERNAL, "could not save the recovery patch; nothing discarded"); }
        char ps[1100]; snprintf(ps, sizeof ps, ":(literal)%s", path); const char *args[] = { "restore", "--worktree", "--", ps, NULL };
        if (git(cwd, args, NULL)) { aa_buf_free(&p); FAIL(E_CONFLICT, "git restore failed"); }
    }
    aa_buf_free(&p);
    jw_kbool(w, "discarded", true); jw_kstr(w, "recovery_id", id);
    return 0;
}
CMD(c_git_restore_discard) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *id = sarg(a, "recovery_id");
    if (!id || strncmp(id, "rec_", 4) || strspn(id + 4, "0123456789abcdef") != strlen(id + 4)) FAIL(E_INVALID, "unknown recovery id");
    char rec[700]; snprintf(rec, sizeof rec, "%s/recovery/%s.patch", aa_host_dir(h), id);
    if (access(rec, R_OK)) FAIL(E_NOT_FOUND, "no such recovery patch");
    const char *args[] = { "apply", rec, NULL };
char top[PATH_MAX]; if (!top_of(aj_str(s, "cwd", "."), top, sizeof top)) FAIL(E_UNAVAILABLE, "not a git checkout"); /* status paths count from the top of the checkout */
    if (git(top, args, NULL)) FAIL(E_CONFLICT, "the patch no longer applies cleanly (the file changed since); it is kept at %s", rec);
    jw_kbool(w, "restored", true);
    return 0;
}

/* ---- commit ---- */
CMD(c_git_commit_preview) {
    int rc = 0; aj *s = gsess(h, c, a, false, err, &rc); if (!s) return rc;
    aa_buf o = {0}; const char *args[] = { "diff", "--cached", "--no-color", "--no-ext-diff", "--no-textconv", "--stat", "--patch", NULL };
    if (git(aj_str(s, "cwd", "."), args, &o)) { aa_buf_free(&o); FAIL(E_UNAVAILABLE, "git diff --cached failed"); }
    jw_key(w, "diff"); jw_strn(w, o.p ? o.p : "", o.n); jw_kbool(w, "empty", o.n == 0);
    char dg[24]; snprintf(dg, sizeof dg, "%016llx", (unsigned long long)fnv(o.p ? o.p : "", o.n));
    jw_kstr(w, "preview_id", dg);
    aa_buf_free(&o);
    return 0;
}
CMD(c_git_commit) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *msg = sarg(a, "message"), *pv = sarg(a, "preview_id"), *cwd = aj_str(s, "cwd", ".");
    if (!msg) FAIL(E_INVALID, "message is required");
    if (!pv) FAIL(E_INVALID, "preview_id from git.commit_preview is required: a commit contains exactly what was shown");
    aa_buf o = {0}; const char *args[] = { "diff", "--cached", "--no-color", "--no-ext-diff", "--no-textconv", "--stat", "--patch", NULL };
    git(cwd, args, &o);
    char dg[24]; snprintf(dg, sizeof dg, "%016llx", (unsigned long long)fnv(o.p ? o.p : "", o.n));
    bool empty = o.n == 0; aa_buf_free(&o);
    if (strcmp(dg, pv)) FAIL(E_CONFLICT, "the staged changes differ from the preview; preview again");
    if (empty) FAIL(E_INVALID, "nothing is staged");
    const char *cargs[] = { "commit", "--no-verify", "-q", "-m", msg, NULL };
    aa_buf e = {0}; if (gitc(cwd, cargs, &e, 30000)) { aa_buf_free(&e); FAIL(E_CONFLICT, "git commit failed (is user.name/email set?)"); }
    const char *rargs[] = { "rev-parse", "HEAD", NULL };
    git(cwd, rargs, &e); while (e.n && (e.p[e.n - 1] == '\n')) e.n--;
    jw_key(w, "commit"); jw_strn(w, e.p ? e.p : "", e.n);
    aa_buf_free(&e);
    return 0;
}

/* ---- branches and remotes ---- */
static bool ref_ok(const char *r) { return r && *r && r[0] != '-' && strlen(r) < 200 && !strpbrk(r, " ~^:?*[\\") && !strstr(r, ".."); }
CMD(c_git_switch) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *br = sarg(a, "branch"); if (!ref_ok(br)) FAIL(E_INVALID, "not a branch name");
    const char *args[] = { "switch", "--no-recurse-submodules", aj_bool(a, "create", false) ? "-c" : "--no-guess", br, NULL };
    aa_buf o = {0}; int g = git(aj_str(s, "cwd", "."), args, &o); aa_buf_free(&o);
    if (g) FAIL(E_CONFLICT, "could not switch (local changes would be overwritten, or no such branch)");
    jw_kstr(w, "branch", br);
    return 0;
}
CMD(c_git_fetch) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *rm = sarg(a, "remote"); if (rm && !ref_ok(rm)) FAIL(E_INVALID, "not a remote name");
    if (cmd_remote_safe(aj_str(s, "cwd", "."), err)) return E_DENIED;
    const char *args[] = { "fetch", "--prune", "--no-recurse-submodules", rm ? rm : "--all", NULL };
    aa_buf o = {0}; int g = gitc(aj_str(s, "cwd", "."), args, &o, 120000); aa_buf_free(&o);
    if (g) FAIL(E_UNAVAILABLE, "fetch failed (network or credentials)");
    jw_kbool(w, "fetched", true);
    return 0;
}
CMD(c_git_pull) { /* fast-forward only: anything else is an explicit merge or rebase by a person */
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    if (cmd_remote_safe(aj_str(s, "cwd", "."), err)) return E_DENIED;
    const char *args[] = { "pull", "--ff-only", "--no-rebase", "--no-recurse-submodules", NULL };
    aa_buf o = {0}; int g = gitc(aj_str(s, "cwd", "."), args, &o, 120000); aa_buf_free(&o);
    if (g) FAIL(E_CONFLICT, "not a fast-forward (or no upstream): merge or rebase explicitly");
    jw_kbool(w, "pulled", true);
    return 0;
}
/* ---- F063 merge and rebase: started by a person, stopped on conflicts, resolved file by file ---- */
static const char *op_in_progress(const char *cwd) { /* "merge", "rebase" or NULL */
    static const struct { const char *p, *op; } k[] = { { "MERGE_HEAD", "merge" }, { "rebase-merge", "rebase" }, { "rebase-apply", "rebase" } };
    for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
        char gp[PATH_MAX]; const char *args[] = { "rev-parse", "--path-format=absolute", "--git-path", k[i].p, NULL };
        struct stat st; if (git_line(cwd, args, gp, sizeof gp) && !stat(gp, &st)) return k[i].op;
    }
    return NULL;
}
static void write_conflicts(aa_jw *w, const char *cwd) {
    aa_buf o = {0}; const char *args[] = { "diff", "--name-only", "--diff-filter=U", "-z", NULL };
    jw_key(w, "conflicts"); jw_arr(w);
    if (!git(cwd, args, &o)) for (size_t i = 0; i < o.n; ) { const char *p = o.p + i; i += strlen(p) + 1; if (*p) jw_str(w, p); }
    jw_end_arr(w); aa_buf_free(&o);
}
/* paths that `target` has and HEAD lacks, present on disk (ignored files, e.g. .env): checking target out would overwrite them silently */
/* git prints paths from the top of the checkout; the session folder can be below it */
static bool top_of(const char *cwd, char *out, size_t n) { return aa_git_top(cwd, out, n); }
/* replay: a rebase also writes, one by one, the paths its replayed commits (target..HEAD) add, even ones deleted again later */
static int ignored_clash(const char *cwd, const char *target, bool replay, aa_buf *hit) {
    char root[PATH_MAX]; if (!top_of(cwd, root, sizeof root)) return -1;
    aa_buf o = {0}; const char *df[] = { "diff", "--name-only", "--no-renames", "-z", "--diff-filter=AT", "HEAD", target, "--", NULL };
    if (aa_git(root, df, &o, 60000)) { aa_buf_free(&o); return -1; }
    size_t first = o.n;
    if (replay) {
        char range[300]; snprintf(range, sizeof range, "%s..HEAD", target);
        aa_buf l = {0}; const char *lg[] = { "log", "--no-renames", "--diff-filter=AMT", "--name-only", "-z", "--format=", "--end-of-options", range, "--", NULL };
        if (aa_git(root, lg, &l, 60000)) { aa_buf_free(&o); aa_buf_free(&l); return -1; }
        aa_buf_put(&o, l.p ? l.p : "", l.n); aa_buf_free(&l);
    }
    int nh = 0;
    for (size_t i = 0; i < o.n; ) {
        const char *p = o.p + i; size_t L = strnlen(p, o.n - i); bool from_log = i >= first; i += L + 1;
        if (!L) continue;
        if (from_log) { /* a path HEAD tracks is git's own file, not an ignored one */
            char ps[PATH_MAX + 16]; snprintf(ps, sizeof ps, ":(literal)%.*s", (int)L, p);
            const char *lf[] = { "ls-files", "-z", "--", ps, NULL }; aa_buf t = {0}; bool tracked = false;
            if (!aa_git(root, lf, &t, 20000)) for (size_t j = 0; j < t.n; ) { const char *e = t.p + j; size_t el = strlen(e); j += el + 1; if (el == L && !memcmp(e, p, L)) tracked = true; } /* exactly this file, not a folder prefix */
            aa_buf_free(&t);
            if (tracked) continue;
        }
        char full[PATH_MAX]; struct stat st; bool clash = false;
        for (size_t k = 1; k <= L && !clash; k++) if (k == L || p[k] == '/') { /* the path itself, or a parent that is not a folder */
            snprintf(full, sizeof full, "%s/%.*s", root, (int)k, p);
            if (!lstat(full, &st) && (k == L || !S_ISDIR(st.st_mode))) clash = true;
        }
        if (clash && nh++ < 5) aa_buf_printf(hit, "%s%.*s", hit->n ? ", " : "", (int)L, p);
    }
    aa_buf_free(&o);
    return nh;
}
/* git apply of a whole patch held in memory (via a private temp file) */
static int apply_patch_buf(const char *cwd, const char *patch, size_t n, bool reverse) {
    char f[64]; snprintf(f, sizeof f, "/tmp/aa-carry.XXXXXX");
    int fd = mkstemp(f); if (fd < 0) return -1;
    size_t off = 0; while (off < n) { ssize_t k = write(fd, patch + off, n - off); if (k <= 0) { close(fd); unlink(f); return -1; } off += (size_t)k; }
    close(fd);
    const char *args[] = { "apply", "--binary", "--index", reverse ? "-R" : "--whitespace=nowarn", f, NULL }; /* --index: new files arrive tracked, so the diff against HEAD reads the same */
    aa_buf o = {0}; int g = git(cwd, args, &o); aa_buf_free(&o); unlink(f);
    return g;
}
static int carry_diff(const char *cwd, aa_buf *o) { /* tracked and staged changes against HEAD, exactly */
    const char *args[] = { "diff", "--binary", "--no-color", "--no-ext-diff", "--no-textconv", "--no-renames", "HEAD", "--", NULL };
    return git(cwd, args, o);
}
static int conflict_count(const char *cwd) {
    aa_buf o = {0}; const char *args[] = { "diff", "--name-only", "--diff-filter=U", NULL };
    int n = 0; if (!git(cwd, args, &o)) for (size_t i = 0; i < o.n; i++) if (o.p[i] == '\n') n++;
    aa_buf_free(&o); return n;
}
static int gitc_noedit(const char *cwd, const char *const *args, aa_buf *out) { /* a continued rebase keeps each message as it is */
    envset v = { .n = 0 }; pinned_env(&v); env_add(&v, "GIT_EDITOR=true"); env_add(&v, "GIT_SEQUENCE_EDITOR=true"); v.e[v.n] = NULL;
    if (out) out->n = 0;
    int r = aa_git_env(cwd, args, (const char *const *)v.e, out, 120000);
    env_free(&v); return r;
}
CMD(c_git_merge) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *from = sarg(a, "from"), *cwd = aj_str(s, "cwd", "."); bool rebase = aj_bool(a, "rebase", false);
    if (!ref_ok(from)) FAIL(E_INVALID, "from must be a branch or ref name");
    if (op_in_progress(cwd)) FAIL(E_CONFLICT, "a merge or rebase is already in progress: resolve and continue, or abort");
    { char hb[256]; const char *ha[] = { "symbolic-ref", "--short", "-q", "HEAD", NULL }; if (!git_line(cwd, ha, hb, sizeof hb)) FAIL(E_CONFLICT, "detached HEAD: switch to a branch first"); }
    { char oid[80]; char spec[260]; snprintf(spec, sizeof spec, "%s^{commit}", from); const char *va[] = { "rev-parse", "--verify", "-q", "--end-of-options", spec, NULL };
      if (!git_line(cwd, va, oid, sizeof oid)) FAIL(E_NOT_FOUND, "no such branch or ref"); }
    if (dirty_count(cwd) > 0) FAIL(E_CONFLICT, "the checkout has uncommitted changes: commit or stash them first");
    { aa_buf hit = {0}; int nh = ignored_clash(cwd, from, rebase, &hit);
      if (nh) { char m[600]; snprintf(m, sizeof m, "%s", nh < 0 ? "" : aa_buf_cstr(&hit)); aa_buf_free(&hit);
          if (nh < 0) FAIL(E_UNAVAILABLE, "git diff failed; nothing was merged");
          FAIL(E_CONFLICT, "%s adds %d path%s that exist here as ignored files (%s); merging would overwrite them. Move them aside first", from, nh, nh == 1 ? "" : "s", m); }
      aa_buf_free(&hit); }
    const char *margs[] = { "merge", "--no-edit", "--no-verify", "--no-ff", "--no-autostash", "--end-of-options", from, NULL };
    const char *rargs[] = { "rebase", "--no-verify", "--no-autosquash", "--no-autostash", "--end-of-options", from, NULL };
    aa_buf o = {0}; int g = gitc_noedit(cwd, rebase ? rargs : margs, &o); aa_buf_free(&o);
    const char *now = op_in_progress(cwd);
    if (g && !now) FAIL(E_CONFLICT, rebase ? "git rebase failed" : "git merge failed (unrelated histories, or is user.name/email set?)");
    jw_kstr(w, "op", rebase ? "rebase" : "merge");
    jw_kstr(w, "state", now ? "conflict" : "done");
    if (now) write_conflicts(w, cwd);
    return 0;
}
CMD(c_git_resolve) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *path = sarg(a, "path"), *take = sarg(a, "take");
    if (!path_ok(path)) FAIL(E_INVALID, "bad path");
    char top[PATH_MAX]; if (!top_of(aj_str(s, "cwd", "."), top, sizeof top)) FAIL(E_UNAVAILABLE, "not a git checkout");
    const char *cwd = top; /* conflict paths are relative to the top of the checkout */
    if (!op_in_progress(cwd)) FAIL(E_CONFLICT, "no merge or rebase is in progress");
    char ps[1100]; snprintf(ps, sizeof ps, ":(literal)%s", path);
    aa_buf o = {0}; const char *ua[] = { "diff", "--name-only", "--diff-filter=U", "-z", NULL };
    bool listed = false; if (!git(cwd, ua, &o)) for (size_t i = 0; i < o.n; ) { const char *p = o.p + i; i += strlen(p) + 1; if (!strcmp(p, path)) listed = true; } /* that exact file, not a folder prefix */
    aa_buf_free(&o);
    if (!listed) FAIL(E_NOT_FOUND, "that file has no conflict");
    if (!strcmp(take, "ours") || !strcmp(take, "theirs")) {
        const char *ca[] = { "checkout", !strcmp(take, "ours") ? "--ours" : "--theirs", "--", ps, NULL };
        if (gitc(cwd, ca, &o, 30000)) { aa_buf_free(&o); FAIL(E_CONFLICT, "that side has no version of the file (it was deleted there)"); }
    } else { /* edited: the person's own result, with no markers left */
        char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", cwd, path);
        for (char *sl = strchr(full + strlen(cwd) + 1, '/'); sl; sl = strchr(sl + 1, '/')) { /* no symlinked folder on the way */
            struct stat ps2; *sl = 0; bool bad = lstat(full, &ps2) || !S_ISDIR(ps2.st_mode); *sl = '/';
            if (bad) FAIL(E_DENIED, "the file's folder is a link or missing");
        }
        int fd = open(full, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC); struct stat fs;
        if (fd < 0) FAIL(E_DENIED, "not a readable file (links are resolved with Take mine or Take theirs)");
        if (fstat(fd, &fs) || !S_ISREG(fs.st_mode) || fs.st_size > 64 * 1024 * 1024) { close(fd); FAIL(E_DENIED, "not a regular file of at most 64 MB"); }
        FILE *f = fdopen(fd, "rb"); if (!f) { close(fd); FAIL(E_UNAVAILABLE, "file not readable"); }
        char line[4096]; bool marks = false, bol = true;
        while (fgets(line, sizeof line, f)) { /* markers only at the start of a line */
            if (bol && (!strncmp(line, "<<<<<<< ", 8) || !strncmp(line, ">>>>>>> ", 8) || !strcmp(line, "=======\n") || !strcmp(line, "=======\r\n"))) { marks = true; break; }
            bol = strchr(line, '\n') != NULL;
        }
        fclose(f);
        if (marks) FAIL(E_CONFLICT, "conflict markers are still in the file");
    }
    const char *aa[] = { "add", "--", ps, NULL };
    if (gitc(cwd, aa, &o, 30000)) { aa_buf_free(&o); FAIL(E_UNAVAILABLE, "git add failed"); }
    aa_buf_free(&o);
    jw_kstr(w, "path", path); jw_kint(w, "remaining", conflict_count(cwd));
    return 0;
}
CMD(c_git_merge_continue) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *cwd = aj_str(s, "cwd", "."), *op = op_in_progress(cwd);
    bool abort_ = aj_bool(a, "abort", false);
    if (!op) FAIL(E_CONFLICT, "no merge or rebase is in progress");
    if (!abort_ && conflict_count(cwd) > 0) FAIL(E_CONFLICT, "files still have conflicts: resolve each first");
    aa_buf o = {0}; int g;
    if (abort_) { const char *x[] = { op, "--abort", NULL }; g = gitc(cwd, x, &o, 60000); }
    else if (!strcmp(op, "merge")) { const char *x[] = { "commit", "--no-edit", "--no-verify", "-q", NULL }; g = gitc_noedit(cwd, x, &o); }
    else { const char *x[] = { "rebase", "--continue", NULL }; g = gitc_noedit(cwd, x, &o); }
    aa_buf_free(&o);
    const char *now = op_in_progress(cwd);
    if (g && !(now && !abort_)) FAIL(E_CONFLICT, abort_ ? "could not abort" : "could not continue");
    jw_kstr(w, "op", op); jw_kstr(w, "state", abort_ ? "aborted" : now ? "conflict" : "done"); /* a rebase can stop again at the next commit */
    if (now && !abort_) write_conflicts(w, cwd);
    return 0;
}
/* the exact target: remote name, its push URL, local and remote branch, ahead/behind */
/* the exact target, as git itself resolves it (pushurl, url, insteadOf/pushInsteadOf applied);
 * more than one push URL is refused so the preview names the only place code goes */
static int push_target(const char *cwd, const char *remote, const char *branch, char *url, size_t un, char *target, size_t tn) {
    aa_buf o = {0}; const char *args[] = { "remote", "get-url", "--push", "--all", remote, NULL };
    if (git(cwd, args, &o) || !o.n) { aa_buf_free(&o); return -1; }
    while (o.n && o.p[o.n - 1] == '\n') o.n--;
    if (memchr(o.p, '\n', o.n)) { aa_buf_free(&o); return -2; }
    snprintf(url, un, "%.*s", (int)o.n, o.p); aa_buf_free(&o);
    snprintf(target, tn, "%s %s HEAD:refs/heads/%s", remote, url, branch);
    return 0;
}
CMD(c_git_push_preview) {
    int rc = 0; aj *s = gsess(h, c, a, false, err, &rc); if (!s) return rc;
    const char *rm = sarg(a, "remote") ? sarg(a, "remote") : "origin", *cwd = aj_str(s, "cwd", ".");
    aa_buf o = {0}; const char *hb[] = { "symbolic-ref", "--short", "-q", "HEAD", NULL };
    if (git(cwd, hb, &o) || !o.n) { aa_buf_free(&o); FAIL(E_CONFLICT, "detached HEAD: switch to a branch (or create one) before pushing"); }
    while (o.n && o.p[o.n - 1] == '\n') o.n--;
    char br[256]; snprintf(br, sizeof br, "%.*s", (int)o.n, o.p); aa_buf_free(&o);
    const char *branch = sarg(a, "branch") ? sarg(a, "branch") : br;
    if (!ref_ok(rm) || !ref_ok(branch)) FAIL(E_INVALID, "bad remote or branch");
    char url[600], target[1200];
    int pt = push_target(cwd, rm, branch, url, sizeof url, target, sizeof target);
    if (pt == -2) FAIL(E_CONFLICT, "remote %s has several push URLs; push from a terminal", rm);
    if (pt) FAIL(E_NOT_FOUND, "no remote named %s", rm);
    jw_kstr(w, "remote", rm); jw_kstr(w, "url", url); jw_kstr(w, "local_branch", br); jw_kstr(w, "remote_branch", branch);
    jw_kstr(w, "target", target); jw_kbool(w, "force", false);
    return 0;
}
CMD(c_git_push) {
    int rc = 0; aj *s = gsess(h, c, a, true, err, &rc); if (!s) return rc;
    const char *rm = sarg(a, "remote") ? sarg(a, "remote") : "origin", *cwd = aj_str(s, "cwd", "."), *confirm = sarg(a, "confirm_target");
    aa_buf o = {0}; const char *hb[] = { "symbolic-ref", "--short", "-q", "HEAD", NULL };
    if (git(cwd, hb, &o) || !o.n) { aa_buf_free(&o); FAIL(E_CONFLICT, "detached HEAD: switch to a branch before pushing"); }
    while (o.n && o.p[o.n - 1] == '\n') o.n--;
    char br[256]; snprintf(br, sizeof br, "%.*s", (int)o.n, o.p); aa_buf_free(&o);
    const char *branch = sarg(a, "branch") ? sarg(a, "branch") : br;
    if (!ref_ok(rm) || !ref_ok(branch)) FAIL(E_INVALID, "bad remote or branch");
    char url[600], target[1200], spec[300];
    int pt = push_target(cwd, rm, branch, url, sizeof url, target, sizeof target);
    if (pt == -2) FAIL(E_CONFLICT, "remote %s has several push URLs; push from a terminal", rm);
    if (pt) FAIL(E_NOT_FOUND, "no remote named %s", rm);
    if (!confirm || strcmp(confirm, target)) FAIL(E_CONFLICT, "confirm_target must equal the target shown by git.push_preview: %s", target);
    snprintf(spec, sizeof spec, "HEAD:refs/heads/%s", branch);
    if (url[0] == '-') FAIL(E_INVALID, "refusing a push URL that starts with '-'");
    if (cmd_remote_safe(cwd, err)) return E_DENIED;
    /* to the confirmed URL itself, not the remote name: remote.<name>.* cannot change between preview and push */
    const char *args[] = { "push", "--no-verify", "--porcelain", "--recurse-submodules=no", url, spec, NULL }; /* never --force */
    int g = gitc(cwd, args, &o, 120000);
    bool rejected = o.p && (strstr(o.p, "[rejected]") || strstr(o.p, "non-fast-forward") || strstr(o.p, "fetch first"));
    aa_buf_free(&o);
    if (g && rejected) FAIL(E_CONFLICT, "the remote has commits you do not have (non-fast-forward). Pull or rebase, then push again. No force push is done.");
    if (g) FAIL(E_UNAVAILABLE, "push failed (network, credentials or permissions)");
    char tr[400]; snprintf(tr, sizeof tr, "refs/remotes/%s/%s", rm, branch); /* a URL push does not move the tracking ref */
    const char *ur[] = { "update-ref", tr, "HEAD", NULL }; git(cwd, ur, NULL);
    jw_kbool(w, "pushed", true); jw_kstr(w, "target", target);
    return 0;
}

/* ---- F051 worktree copy rules ---- */
int cmd_wt_plan(const aa_caller *c, const aj *a, const char *root, aa_wt_plan *p, aa_buf *err) {
    const aj *cp = aj_get(a, "copy");
    const char *pats[64]; size_t np = 0;
    if (cp && cp->t == AJ_ARR) {
        if (cp->len > 64) { aa_buf_puts(err, "copy: at most 64 patterns"); return E_INVALID; }
        for (size_t i = 0; i < cp->len; i++) { const aj *e = aj_at(cp, i); if (e && e->t == AJ_STR && strlen(e->s) < 512) pats[np++] = e->s; }
    }
    unsigned fl = 0;
    if (aj_bool(a, "include_untracked", false)) fl |= AA_WT_UNTRACKED;
    if (aj_bool(a, "include_deps", false)) fl |= AA_WT_DEPS;
    if (aj_bool(a, "include_secrets", false)) {
        if (c && c->session_id) { aa_buf_puts(err, "only a person can choose to copy secret-looking files"); return E_DENIED; }
        fl |= AA_WT_SECRETS;
    }
    aa_wt_plan_build(root, pats, np, fl, p);
    return 0;
}
static void cmd_wt_plan_write(aa_jw *w, const aa_wt_plan *p) {
    jw_key(w, "copy"); jw_arr(w);
    for (size_t i = 0; i < p->n; i++) if (!p->v[i].skip) { jw_obj(w); jw_kstr(w, "path", p->v[i].path); jw_kint(w, "bytes", p->v[i].bytes); if (p->v[i].link) jw_kbool(w, "symlink", true); jw_end_obj(w); }
    jw_end_arr(w);
    jw_key(w, "excluded"); jw_arr(w);
    for (size_t i = 0; i < p->n; i++) if (p->v[i].skip) { jw_obj(w); jw_kstr(w, "path", p->v[i].path); jw_kint(w, "bytes", p->v[i].bytes); jw_kstr(w, "reason", p->v[i].skip); jw_end_obj(w); }
    jw_end_arr(w);
    jw_kint(w, "files", (long long)p->ncopy); jw_kint(w, "bytes", p->bytes); jw_kbool(w, "truncated", p->truncated);
}
CMD(c_wt_copy_preview) {
    (void)h;
    char real[PATH_MAX]; const char *cwd = sarg(a, "cwd");
    if (!cwd || !realpath(cwd, real)) FAIL(E_INVALID, "folder not found");
    aa_repo repo; aa_git_inspect(real, &repo);
    if (!repo.is_git) FAIL(E_UNAVAILABLE, "not a Git repository");
    aa_wt_plan p; int rc = cmd_wt_plan(c, a, repo.root, &p, err); if (rc) return rc;
    cmd_wt_plan_write(w, &p);
    aa_wt_plan_free(&p);
    return 0;
}
/* uncommitted tracked changes of root, applied in dest */
int cmd_wt_carry(const char *root, const char *dest, aa_buf *err) {
    aa_buf d = {0}; const char *a1[] = { "diff", "HEAD", "--binary", "--no-color", "--no-ext-diff", "--no-textconv", NULL };
    if (aa_git(root, a1, &d, 30000)) { aa_buf_free(&d); aa_buf_puts(err, "could not read uncommitted changes"); return -1; }
    if (!d.n) { aa_buf_free(&d); return 0; }
    char f[64]; snprintf(f, sizeof f, "/tmp/aa-carry.XXXXXX");
    int fd = mkstemp(f); if (fd < 0) { aa_buf_free(&d); return -1; }
    bool wrote = write(fd, d.p, d.n) == (ssize_t)d.n; close(fd); aa_buf_free(&d);
    const char *a2[] = { "apply", "--binary", "--index", f, NULL };
    int r = wrote ? aa_git(dest, a2, NULL, 30000) : -1;
    unlink(f);
    if (r) aa_buf_puts(err, "uncommitted changes did not apply to the new worktree");
    return r ? -1 : 0;
}

/* ---------------- F054 root test mode ----------------
 * Some tools only work in the canonical checkout. root.lease puts the repository's main folder on
 * the session's commit (detached) under an exclusive, persisted lease; root.release puts the
 * previous branch and files back. Refused when the root is dirty (unless stash: its changes go to a
 * recorded stash) or busy (any agent working in the repository). The lease is written before the
 * switch, so release also recovers after an interruption or host restart. */
static void lease_key(const char *root, char out[48]) { char hx[65]; aa_sha256_hex(root, strlen(root), hx); snprintf(out, 48, "root_lease:%.16s", hx); }
static bool git_line(const char *cwd, const char *const *args, char *out, size_t n) {
    aa_buf o = {0}; int r = aa_git(cwd, args, &o, 20000);
    size_t L = o.n; while (L && (o.p[L - 1] == '\n' || o.p[L - 1] == '\r')) L--;
    snprintf(out, n, "%.*s", (int)L, o.p ? o.p : ""); aa_buf_free(&o);
    return r == 0 && *out;
}
static int dirty_count(const char *root) {
    aa_buf o = {0}; const char *st[] = { "status", "--porcelain=v1", "-z", "--untracked-files=all", NULL };
    if (aa_git(root, st, &o, 30000)) { aa_buf_free(&o); return -1; }
    int n = 0; for (size_t i = 0; i < o.n; i++) if (!o.p[i]) n++;
    aa_buf_free(&o); return n;
}
/* a root lease of this session still holding its carried patch (text redaction or purge would miss it) */
bool cmd_root_carry_held(aa_host *h, const char *sid) {
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    for (size_t i = 0; i < st->n; i++)
        if (!strncmp(st->o[i].id, "root_lease:", 11) && !strcmp(aj_str(st->o[i].v, "session", ""), sid) && *aj_str(st->o[i].v, "carry_hex", "")) return true;
    return false;
}
static void write_lease(aa_jw *w, const aj *l) { /* named fields only: the carried patch stays in the host */
    jw_key(w, "lease"); jw_obj(w);
    static const char *const k[] = { "root", "session", "prev_ref", "prev_sha", "target", "stash", "state", NULL };
    for (int i = 0; k[i]; i++) jw_kstr(w, k[i], aj_str(l, k[i], ""));
    jw_kint(w, "created", (long long)aj_num(l, "created", 0)); jw_kbool(w, "carried", *aj_str(l, "carry_hex", "") != 0);
    jw_end_obj(w);
}
CMD(c_root_lease) {
    int rc = 0; g_root_op = true; aj *s = gsess(h, c, a, true, err, &rc); g_root_op = false; if (!s) return rc;
    const char *wt = aj_str(s, "worktree", NULL), *root = aj_str(s, "repo_root", NULL);
    if (!wt || !*wt || !root) FAIL(E_INVALID, "the session has no separate worktree; it already runs in the root");
    char key[48]; lease_key(root, key);
    const aj *old = obj_get(h, AC_COLL_SETTINGS, key);
    if (old) FAIL(E_CONFLICT, "the root is leased by session %s; release it first", aj_str(old, "session", "?"));
    char prev_ref[256] = "", prev_sha[64] = "", target[64] = "";
    const char *sr[] = { "symbolic-ref", "-q", "HEAD", NULL }, *hd[] = { "rev-parse", "--verify", "HEAD", NULL };
    git_line(root, sr, prev_ref, sizeof prev_ref);
    if (!git_line(root, hd, prev_sha, sizeof prev_sha)) FAIL(E_UNAVAILABLE, "cannot read the root's HEAD");
    if (!git_line(aj_str(s, "cwd", wt), hd, target, sizeof target)) FAIL(E_UNAVAILABLE, "cannot read the session's commit");
    aa_buf carry = {0}; /* F054: the session's uncommitted changes, carried into the root when asked */
    if (aj_bool(a, "carry", false)) {
        char wtop[PATH_MAX]; if (!top_of(aj_str(s, "cwd", wt), wtop, sizeof wtop)) FAIL(E_UNAVAILABLE, "cannot read the session's checkout");
        if (carry_diff(wtop, &carry)) { aa_buf_free(&carry); FAIL(E_UNAVAILABLE, "git diff failed in the session's checkout"); }
        if (carry.n > 8 * 1024 * 1024) { aa_buf_free(&carry); FAIL(E_INVALID, "the uncommitted changes are over 8 MB; commit them instead"); }
    }
    int dc = dirty_count(root);
    if (dc < 0) { aa_buf_free(&carry); FAIL(E_UNAVAILABLE, "git status failed in the root"); }
    char stash[64] = "";
    if (dc > 0) {
        if (!aj_bool(a, "stash", false)) { aa_buf_free(&carry); FAIL(E_CONFLICT, "the root has %d uncommitted change%s; commit them, or pass stash:true to keep them in a recorded stash", dc, dc == 1 ? "" : "s"); }
        char msg[96]; snprintf(msg, sizeof msg, "aer root lease %s", aj_str(s, "id", sarg(a, "session_id")));
        const char *sp[] = { "stash", "push", "--include-untracked", "-m", msg, NULL };
        aa_buf o = {0}; int r = aa_git(root, sp, &o, 60000); aa_buf_free(&o);
        const char *sv[] = { "rev-parse", "-q", "--verify", "refs/stash", NULL };
        if (r || !git_line(root, sv, stash, sizeof stash) || dirty_count(root) != 0) { aa_buf_free(&carry); FAIL(E_UNAVAILABLE, "could not stash the root's changes safely; nothing was switched"); }
    }
    { /* the root is clean now, so a file at a path the target adds is ignored (e.g. .env): git would overwrite it silently */
        aa_buf hit = {0}; int nh = ignored_clash(root, target, false, &hit);
        if (nh < 0) { aa_buf_free(&hit); aa_buf_free(&carry); if (*stash) { const char *ap[] = { "stash", "pop", "--index", NULL }; aa_buf o2 = {0}; aa_git(root, ap, &o2, 60000); aa_buf_free(&o2); } FAIL(E_UNAVAILABLE, "git diff failed; nothing was switched"); }
        if (nh) {
            if (*stash) { const char *ap[] = { "stash", "pop", "--index", NULL }; aa_buf o2 = {0}; aa_git(root, ap, &o2, 60000); aa_buf_free(&o2); }
            char m[600]; snprintf(m, sizeof m, "%s", aa_buf_cstr(&hit)); aa_buf_free(&hit); aa_buf_free(&carry);
            FAIL(E_CONFLICT, "the session's commit adds %d path%s that exist in the root as ignored files (%s); switching would overwrite them. Move them aside first", nh, nh == 1 ? "" : "s", m);
        }
        aa_buf_free(&hit);
    }
    aj *l = aj_new(AJ_OBJ);
    aj_set_str(l, "root", root); aj_set_str(l, "session", sarg(a, "session_id")); aj_set_str(l, "prev_ref", prev_ref); aj_set_str(l, "prev_sha", prev_sha);
    aj_set_str(l, "target", target); aj_set_str(l, "stash", stash); aj_set_str(l, "state", "switching"); aj_set_num(l, "created", (double)aa_host_now(h));
    aa_host_put(h, AC_COLL_SETTINGS, key, aj_clone(l)); /* first, so an interruption is recoverable */
    const char *sw[] = { "switch", "--detach", "--no-recurse-submodules", target, NULL };
    aa_buf o = {0}; int r = aa_git(root, sw, &o, 60000);
    if (r) {
        aa_buf_free(&o);
        if (*stash) { const char *ap[] = { "stash", "pop", "--index", NULL }; aa_buf o2 = {0}; aa_git(root, ap, &o2, 60000); aa_buf_free(&o2); }
        aa_host_del(h, AC_COLL_SETTINGS, key); aj_free(l); aa_buf_free(&carry);
        FAIL(E_UNAVAILABLE, "could not switch the root to %.12s; nothing changed", target);
    }
    aa_buf_free(&o);
    if (carry.n) { /* on the session's commit, its uncommitted diff applies cleanly; anything else is undone */
        if (apply_patch_buf(root, carry.p, carry.n, false)) {
            const char *back[] = { "switch", "--no-recurse-submodules", "--force", !strncmp(prev_ref, "refs/heads/", 11) ? prev_ref + 11 : prev_sha, NULL };
            const char *backd[] = { "switch", "--detach", "--force", "--no-recurse-submodules", prev_sha, NULL };
            aa_buf o2 = {0}; aa_git(root, !strncmp(prev_ref, "refs/heads/", 11) ? back : backd, &o2, 60000); aa_buf_free(&o2);
            if (*stash) { const char *ap[] = { "stash", "pop", "--index", NULL }; aa_buf o3 = {0}; aa_git(root, ap, &o3, 60000); aa_buf_free(&o3); }
            aa_host_del(h, AC_COLL_SETTINGS, key); aj_free(l); aa_buf_free(&carry);
            FAIL(E_CONFLICT, "the session's uncommitted changes did not apply in the root; nothing changed");
        }
        { /* hex: byte for byte, whatever the patch holds */
            static const char hx[] = "0123456789abcdef"; char *e = malloc(carry.n * 2 + 1);
            if (!e) { aj_free(l); aa_buf_free(&carry); FAIL(E_INTERNAL, "out of memory"); }
            for (size_t i = 0; i < carry.n; i++) { e[2 * i] = hx[(unsigned char)carry.p[i] >> 4]; e[2 * i + 1] = hx[(unsigned char)carry.p[i] & 15]; }
            e[carry.n * 2] = 0; aj_set_str(l, "carry_hex", e); free(e);
        } /* release takes exactly this back out */
    }
    aa_buf_free(&carry);
    aj_set_str(l, "state", "active"); aa_host_put(h, AC_COLL_SETTINGS, key, aj_clone(l));
    write_lease(w, l); aj_free(l);
    return 0;
}
static const aj *lease_for(aa_host *h, const aj *s, char key[48]) {
    const char *root = aj_str(s, "repo_root", aj_str(s, "cwd", ""));
    lease_key(root, key); return obj_get(h, AC_COLL_SETTINGS, key);
}
CMD(c_root_status) {
    int rc = 0; aj *s = gsess(h, c, a, false, err, &rc); if (!s) return rc;
    char key[48]; const aj *l = lease_for(h, s, key);
    jw_kbool(w, "leased", l != NULL);
    if (l) { const aj *own = obj_get(h, AC_COLL_SESSIONS, aj_str(l, "session", ""));
        if (own && cmd_visible(h, c, own)) write_lease(w, l); else jw_kbool(w, "held_by_other", true); } /* only what the caller may see */
    return 0;
}
CMD(c_root_release) {
    int rc = 0; g_root_op = true; aj *s = gsess(h, c, a, true, err, &rc); g_root_op = false; if (!s) return rc;
    char key[48]; const aj *l0 = lease_for(h, s, key);
    if (!l0) FAIL(E_NOT_FOUND, "no lease on this repository's root");
    aj *l = aj_clone(l0);
    const char *root = aj_str(l, "root", ""), *ref = aj_str(l, "prev_ref", ""), *sha = aj_str(l, "prev_sha", ""), *stash = aj_str(l, "stash", "");
    const char *ch = aj_str(l, "carry_hex", "");
    bool had_carry = *ch != 0 || aj_bool(l, "carried", false);
    if (*ch) { /* carried changes come back out only when the root shows exactly them, and nothing else */
        size_t hl = strlen(ch), cn = hl / 2; char *cp = malloc(cn + 1);
        if (!cp || hl % 2) { free(cp); aj_free(l); FAIL(E_INTERNAL, "the recorded carry is damaged (the lease is kept)"); }
        for (size_t i = 0; i < cn; i++) { int hi = ch[2 * i] <= '9' ? ch[2 * i] - '0' : ch[2 * i] - 'a' + 10, lo = ch[2 * i + 1] <= '9' ? ch[2 * i + 1] - '0' : ch[2 * i + 1] - 'a' + 10; cp[i] = (char)(hi << 4 | lo); }
        { const char *rf[] = { "update-index", "-q", "--refresh", NULL }; aa_buf o0 = {0}; git(root, rf, &o0); aa_buf_free(&o0); } /* stat data a quick edit-and-undo left behind */
        aa_buf now = {0}; int g = carry_diff(root, &now);
        bool out = !g && now.n == 0; /* already taken out by an earlier, interrupted release */
        bool same = !g && now.n == cn && !memcmp(now.p, cp, cn); aa_buf_free(&now);
        aa_buf un = {0}; const char *ua[] = { "ls-files", "--others", "--exclude-standard", "-z", NULL }; bool extra = git(root, ua, &un) || un.n > 0; aa_buf_free(&un);
        if (extra) { free(cp); aj_free(l); FAIL(E_CONFLICT, "the root has new files made during the test; remove them, then release (the lease is kept)"); }
        if (!out && !same) { free(cp); aj_free(l); FAIL(E_CONFLICT, "the carried changes were changed during the test; commit or undo those edits, then release (the lease is kept)"); }
        if (!out && apply_patch_buf(root, cp, cn, true)) { free(cp); aj_free(l); FAIL(E_UNAVAILABLE, "could not take the carried changes back out (the lease is kept)"); }
        free(cp);
        aj_del(l, "carry_hex"); aj_set_bool(l, "carried", true); aa_host_put(h, AC_COLL_SETTINGS, key, aj_clone(l)); /* a retry resumes from the switch back */
    }
    int dc = dirty_count(root);
    if (dc != 0) { aj_free(l); FAIL(E_CONFLICT, "the root has %d change%s made during the lease; commit or remove them, then release (the lease is kept)", dc < 0 ? 0 : dc, dc == 1 ? "" : "s"); }
    char br[256]; snprintf(br, sizeof br, "%s", !strncmp(ref, "refs/heads/", 11) ? ref + 11 : "");
    const char *swb[] = { "switch", "--no-recurse-submodules", br, NULL }, *swd[] = { "switch", "--detach", "--no-recurse-submodules", sha, NULL };
    aa_buf o = {0}; int r = aa_git(root, *br ? swb : swd, &o, 60000); aa_buf_free(&o);
    if (r) { aj_free(l); FAIL(E_UNAVAILABLE, "could not switch the root back to %s (the lease is kept)", *br ? br : sha); }
    bool restored = true;
    if (*stash) { /* apply exactly the recorded stash, then drop that entry */
        aa_buf ls = {0}; const char *sl[] = { "stash", "list", "--format=%H", NULL };
        int idx = -1, k = 0;
        if (!aa_git(root, sl, &ls, 20000)) for (char *p = ls.p, *e; p && p < ls.p + ls.n; p = e + 1, k++) { e = memchr(p, '\n', (size_t)(ls.p + ls.n - p)); if (!e) e = ls.p + ls.n; if ((size_t)(e - p) == strlen(stash) && !strncmp(p, stash, (size_t)(e - p))) { idx = k; break; } }
        aa_buf_free(&ls);
        const char *ap[] = { "stash", "apply", "--index", stash, NULL };
        aa_buf o2 = {0}; restored = idx >= 0 && !aa_git(root, ap, &o2, 60000); aa_buf_free(&o2);
        if (restored) { char ent[32]; snprintf(ent, sizeof ent, "stash@{%d}", idx); const char *dr[] = { "stash", "drop", ent, NULL }; aa_buf o3 = {0}; aa_git(root, dr, &o3, 20000); aa_buf_free(&o3); }
    }
    aa_host_del(h, AC_COLL_SETTINGS, key);
    if (had_carry && aa_host_checkpoint(h)) jw_kstr(w, "note", "released, but the store could not be rewritten yet: the carried patch stays in the journal until the next rewrite"); /* the patch leaves the journal too */
    jw_kbool(w, "released", true); jw_kstr(w, "branch", *br ? br : sha);
    if (*stash) { jw_kbool(w, "files_restored", restored); if (!restored) jw_kstr(w, "kept_in_stash", stash); }
    aj_free(l);
    return 0;
}
