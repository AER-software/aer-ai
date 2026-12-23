#include "git.h"
#include "platform/proc.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;

static char git_path[PATH_MAX];
static const char *gitexe(void) {
    if (!git_path[0] && aa_which("git", NULL, git_path, sizeof git_path)) snprintf(git_path, sizeof git_path, "/usr/bin/git");
    return git_path;
}
void aa_git_prepare(void) { (void)gitexe(); }

/* env: inherited plus extra entries (e.g. GIT_INDEX_FILE). Hooks and pagers are disabled so a
 * repository cannot run code through our read operations. */
static int run_raw(const char *cwd, const char *const *args, const char *const *extra_env, aa_buf *out, int timeout_ms, bool harden);
static int run(const char *cwd, const char *const *args, const char *const *extra_env, aa_buf *out, int timeout_ms) {
    return run_raw(cwd, args, extra_env, out, timeout_ms, true);
}
/* Repository content and config are untrusted (an agent can write both). Every git we run:
 * no hooks, no fsmonitor, no pager, no external diff or textconv, attributes only from an empty
 * tree and /dev/null, and every configured filter driver replaced by a passthrough. */
#define EMPTY_TREE "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
/* Filter-driver neutralisation. The override set is computed from `git config` and may be reused
 * for the rest of one Git operation sequence on the same worktree (thread-local; see seq_begin):
 * the query→exec window exists either way, so per-sequence reuse does not widen the hazard class. */
typedef struct { char ov[32][200]; size_t nov; bool ok; char cwd[PATH_MAX]; } hardening;
static _Thread_local hardening *tl_seq;
static int compute_hardening(const char *cwd, hardening *hd) {
    hd->nov = 0; hd->ok = false;
    aa_buf drv = {0};
    const char *q[] = { "config", "--null", "--name-only", "--get-regexp", "^filter\\.", NULL };
    int qr = run_raw(cwd, q, NULL, &drv, 10000, false);
    bool overflow = qr != 0 && qr != 1; /* 1 = no filters configured; anything else is unknown, so refuse */
    char drvname[8][160]; size_t drvlen[8], ndrv = 0;
    for (size_t off = 0; !overflow && off < drv.n; ) {
        const char *name = drv.p + off; size_t len = strlen(name); off += len + 1;
        const char *last = strrchr(name, '.');
        if (!last) continue;
        int base = (int)(last - name);
        if (memchr(name, '=', (size_t)base)) { overflow = true; break; } /* not expressible as a -c key: refuse */
        bool seen = false; /* one driver has several keys; override each driver once (exact name match) */
        for (size_t k = 0; k < ndrv; k++) if (drvlen[k] == (size_t)base && !memcmp(drvname[k], name, (size_t)base)) seen = true;
        if (seen) continue;
        if (ndrv == 8 || base >= 160) { overflow = true; break; }
        memcpy(drvname[ndrv], name, (size_t)base); drvlen[ndrv++] = (size_t)base;
        if (len > 150 || hd->nov + 4 > 32) { overflow = true; break; } /* fail closed: never run with an unneutralized filter */
        snprintf(hd->ov[hd->nov++], 200, "%.*s.clean=cat", base, name);
        snprintf(hd->ov[hd->nov++], 200, "%.*s.smudge=cat", base, name);
        snprintf(hd->ov[hd->nov++], 200, "%.*s.process=", base, name);
        snprintf(hd->ov[hd->nov++], 200, "%.*s.required=false", base, name);
    }
    aa_buf_free(&drv);
    hd->ok = !overflow;
    snprintf(hd->cwd, sizeof hd->cwd, "%s", cwd);
    return hd->ok ? 0 : -1;
}
static void seq_begin(hardening *hd, const char *cwd) { compute_hardening(cwd, hd); tl_seq = hd; }
static void seq_end(void) { tl_seq = NULL; }

static int run_raw(const char *cwd, const char *const *args, const char *const *extra_env, aa_buf *out, int timeout_ms, bool harden) {
    const char *argv[160]; size_t n = 0;
    hardening local;
    argv[n++] = gitexe();
    argv[n++] = "-c"; argv[n++] = "core.hooksPath=/dev/null";
    argv[n++] = "-c"; argv[n++] = "core.fsmonitor=false";
    argv[n++] = "-c"; argv[n++] = "core.attributesFile=/dev/null";
    argv[n++] = "-c"; argv[n++] = "diff.external=";
    argv[n++] = "-c"; argv[n++] = "core.pager=cat";
    argv[n++] = "--no-pager";
    /* git 2.5x segfaults in `apply` when --attr-source names the (virtual) empty tree; apply then
     * relies on the filter-driver overrides below plus core.attributesFile=/dev/null */
    if (!(args[0] && !strcmp(args[0], "apply"))) argv[n++] = "--attr-source=" EMPTY_TREE;
    if (harden) {
        hardening *hd = tl_seq && !strcmp(tl_seq->cwd, cwd) ? tl_seq : (compute_hardening(cwd, &local), &local);
        if (!hd->ok) { if (out) aa_buf_puts(out, "refusing to run git: filter drivers could not be neutralised"); return -1; }
        for (size_t k = 0; k < hd->nov; k++) { argv[n++] = "-c"; argv[n++] = hd->ov[k]; }
    }
    for (size_t i = 0; args[i]; i++) { if (n >= 158) return -1; argv[n++] = args[i]; }
    argv[n] = NULL;
    const char *env[256]; size_t e = 0;
    for (char **x = environ; *x && e < 240; x++) if (strncmp(*x, "GIT_", 4)) env[e++] = *x; /* drop ambient GIT_DIR etc. */
    env[e++] = "GIT_TERMINAL_PROMPT=0"; env[e++] = "GIT_OPTIONAL_LOCKS=0"; env[e++] = "LC_ALL=C";
    for (size_t i = 0; extra_env && extra_env[i] && e < 254; i++) env[e++] = extra_env[i];
    env[e] = NULL;
    aa_proc p;
    aa_spawn_opts o = { .argv = argv, .env = env, .cwd = cwd, .merge_stderr = out == NULL };
    int r = aa_proc_spawn(&p, &o);
    if (r) return r;
    close(p.in); p.in = -1;
    int64_t end = aa_mono_ms() + timeout_ms;
    struct pollfd pf[2] = { { p.out, POLLIN, 0 }, { p.err, POLLIN, 0 } };
    int open_ = p.err >= 0 ? 2 : 1;
    while (open_) {
        int64_t left = end - aa_mono_ms();
        if (left <= 0) { aa_proc_stop(&p, 100, 100); aa_proc_close_fds(&p); return -ETIMEDOUT; }
        if (poll(pf, p.err >= 0 ? 2 : 1, (int)left) < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < 2; i++) {
            if (pf[i].fd < 0 || !(pf[i].revents & (POLLIN | POLLHUP))) continue;
            char b[8192]; ssize_t k = read(pf[i].fd, b, sizeof b);
            if (k <= 0) { pf[i].fd = -1; open_--; continue; }
            if (i == 0 && out) aa_buf_put(out, b, (size_t)k);
            /* stderr is discarded unless merged; callers get exit codes */
        }
    }
    int64_t left = end - aa_mono_ms();
    if (aa_proc_wait(&p, (int)(left > 0 ? left : 1))) { aa_proc_stop(&p, 100, 100); aa_proc_close_fds(&p); return -ETIMEDOUT; }
    aa_proc_close_fds(&p);
    return aa_proc_exit_code(&p);
}
int aa_git(const char *cwd, const char *const *args, aa_buf *out, int timeout_ms) { return run(cwd, args, NULL, out, timeout_ms); }
int aa_git_env(const char *cwd, const char *const *args, const char *const *env, aa_buf *out, int timeout_ms) { return run(cwd, args, env, out, timeout_ms); }

static void chomp(aa_buf *b) { while (b->n && (b->p[b->n - 1] == '\n' || b->p[b->n - 1] == '\r')) b->p[--b->n] = 0; }

int aa_git_inspect(const char *path, aa_repo *o) {
    memset(o, 0, sizeof *o);
    aa_buf b = {0};
    const char *a1[] = { "rev-parse", "--show-toplevel", NULL };
    if (run_raw(path, a1, NULL, &b, 10000, false) != 0) { aa_buf_free(&b); return 0; } /* not a repo: fine (F001); rev-parse runs no filters */
    chomp(&b); o->is_git = true; snprintf(o->root, sizeof o->root, "%s", aa_buf_cstr(&b)); b.n = 0;
    snprintf(o->branch, sizeof o->branch, "(detached)");
    /* one status call gives branch, HEAD and dirtiness */
    const char *a2[] = { "status", "--porcelain=v2", "--branch", "--untracked-files=normal", NULL };
    if (run(path, a2, NULL, &b, 30000) == 0) {
        const char *p = aa_buf_cstr(&b);
        while (*p) {
            const char *e = strchr(p, '\n'); size_t ln = e ? (size_t)(e - p) : strlen(p);
            if (ln > 14 && !strncmp(p, "# branch.oid ", 13)) { if (strncmp(p + 13, "(initial)", 9)) snprintf(o->head, sizeof o->head, "%.*s", (int)(ln - 13), p + 13); }
            else if (ln > 15 && !strncmp(p, "# branch.head ", 14)) { if (strncmp(p + 14, "(detached)", 10)) snprintf(o->branch, sizeof o->branch, "%.*s", (int)(ln - 14), p + 14); }
            else if (ln && p[0] != '#') o->dirty = true;
            if (!e) break;
            p = e + 1;
        }
    }
    aa_buf_free(&b);
    return 0;
}

int aa_git_worktree_add(const char *repo, const char *dest, const char *branch, const char *base, aa_buf *err) {
    const char *a[] = { "worktree", "add", "-b", branch, dest, base && *base ? base : "HEAD", NULL };
    aa_buf o = {0};
    int r = run(repo, a, NULL, &o, 120000);
    if (r) { aa_buf_printf(err, "git worktree add failed (%d): %s", r, aa_buf_cstr(&o)); }
    aa_buf_free(&o);
    return r ? -1 : 0;
}

int aa_git_worktree_remove(const char *repo, const char *wt, bool force, aa_buf *err) {
    aa_repo r;
    aa_git_inspect(wt, &r);
    if (!r.is_git) { aa_buf_puts(err, "not a git worktree"); return 1; }
    if (!force && r.dirty) { aa_buf_puts(err, "worktree has uncommitted changes; kept"); return 1; }
    if (!force && strcmp(r.branch, "(detached)")) {
        /* unmerged: commits on this branch not reachable from any other branch or remote */
        aa_buf o = {0};
        char refx[300]; snprintf(refx, sizeof refx, "--exclude=%s", r.branch);
        const char *a[] = { "log", "--oneline", r.branch, "--not", refx, "--branches", "--remotes", NULL };
        int x = run(wt, a, NULL, &o, 30000);
        bool unmerged = x != 0 || o.n > 0;
        aa_buf_free(&o);
        if (unmerged) { aa_buf_puts(err, "branch has commits that exist nowhere else; kept"); return 1; }
    }
    const char *a[] = { "worktree", "remove", force ? "--force" : wt, force ? wt : NULL, NULL };
    aa_buf o = {0};
    int x = run(repo, a, NULL, &o, 60000);
    if (x) aa_buf_printf(err, "git worktree remove failed: %s", aa_buf_cstr(&o));
    aa_buf_free(&o);
    return x ? -1 : 0;
}

int aa_git_checkpoint(const char *wt, char sha[64]) {
    char idx[PATH_MAX]; snprintf(idx, sizeof idx, "%s/aa-ckpt-index-%ld-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (long)getpid());
    int fd = mkstemp(idx); if (fd < 0) return -1; close(fd); unlink(idx); /* git creates it fresh */
    char envidx[PATH_MAX + 32]; snprintf(envidx, sizeof envidx, "GIT_INDEX_FILE=%s", idx);
    const char *env[] = { envidx, "GIT_AUTHOR_NAME=aer ai", "GIT_AUTHOR_EMAIL=checkpoint@aer.invalid",
                          "GIT_COMMITTER_NAME=aer ai", "GIT_COMMITTER_EMAIL=checkpoint@aer.invalid", NULL };
    aa_buf o = {0}; int r = -1;
    hardening hd; seq_begin(&hd, wt); /* one filter query for the whole checkpoint */
    const char *add[] = { "add", "-A", "--", ".", NULL };
    const char *wtree[] = { "write-tree", NULL };
    if (run(wt, add, env, NULL, 120000) != 0) goto out;
    if (run(wt, wtree, env, &o, 60000) != 0) goto out;
    chomp(&o);
    char tree[64]; snprintf(tree, sizeof tree, "%s", aa_buf_cstr(&o)); o.n = 0;
    const char *ct[] = { "commit-tree", tree, "-m", "aer ai checkpoint", NULL };
    if (run(wt, ct, env, &o, 60000) != 0) goto out;
    chomp(&o);
    snprintf(sha, 64, "%s", aa_buf_cstr(&o));
    /* keep the object reachable from a private ref so gc cannot collect it */
    char ref[128]; snprintf(ref, sizeof ref, "refs/aer/checkpoints/%s", sha);
    const char *ur[] = { "update-ref", ref, sha, NULL };
    r = run(wt, ur, NULL, NULL, 30000) == 0 ? 0 : -1;
out:
    seq_end();
    unlink(idx);
    aa_buf_free(&o);
    return r;
}

int aa_git_diff(const char *wt, const char *a, const char *b, bool stat_only, aa_buf *out) {
    const char *args[] = { "diff", "--no-color", "--no-ext-diff", "--no-textconv", "-M", stat_only ? "--stat" : "--patch", a, b, NULL };
    return run(wt, args, NULL, out, 120000) == 0 ? 0 : -1;
}
int aa_git_changed_paths(const char *wt, const char *a, const char *b, aa_buf *out) {
    const char *args[] = { "diff", "--name-only", "--no-renames", a, b, NULL };
    return run(wt, args, NULL, out, 120000) == 0 ? 0 : -1;
}

int aa_git_restore(const char *wt, const char *to, const char *expected, bool force, char recovery[64], aa_buf *err) {
    if (aa_git_checkpoint(wt, recovery)) { aa_buf_puts(err, "could not snapshot current state; nothing changed"); return -1; }
    if (expected && *expected && !force) {
        aa_buf ch = {0};
        aa_git_changed_paths(wt, expected, recovery, &ch);
        if (ch.n) {
            aa_buf_printf(err, "files changed after this turn and would be overwritten:\n%s", aa_buf_cstr(&ch));
            aa_buf_free(&ch); return 1;
        }
        aa_buf_free(&ch);
    }
    /* paths to delete: present now but absent in target */
    aa_buf gone = {0};
    const char *dn[] = { "diff", "--name-only", "--no-renames", "--diff-filter=A", to, recovery, NULL };
    if (run(wt, dn, NULL, &gone, 60000) != 0) { aa_buf_free(&gone); aa_buf_puts(err, "diff failed"); return -1; }
    /* restore content of `to` into the working tree without touching index or HEAD */
    const char *rs[] = { "restore", "--source", to, "--worktree", "--", ".", NULL };
    if (run(wt, rs, NULL, NULL, 120000) != 0) { aa_buf_free(&gone); aa_buf_puts(err, "git restore failed; recovery checkpoint kept"); return -1; }
    char *save = NULL;
    for (char *l = strtok_r(gone.p, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        if (strstr(l, "..") || l[0] == '/') continue; /* git paths are relative; refuse anything odd */
        char p[PATH_MAX], par[PATH_MAX], rp[PATH_MAX], rw[PATH_MAX];
        if ((size_t)snprintf(p, sizeof p, "%s/%s", wt, l) >= sizeof p) continue; /* never act on a truncated path */
        snprintf(par, sizeof par, "%s", p); char *sl = strrchr(par, '/'); if (sl) *sl = 0;
        /* the parent must resolve inside the worktree: a symlinked directory cannot redirect us */
        if (!realpath(par, rp) || !realpath(wt, rw)) continue;
        size_t wl = strlen(rw);
        if (strncmp(rp, rw, wl) || (rp[wl] != 0 && rp[wl] != '/')) continue;
        char fin[PATH_MAX]; if ((size_t)snprintf(fin, sizeof fin, "%s/%s", rp, sl ? sl + 1 : l) >= sizeof fin) continue;
        unlink(fin); /* removes a symlink itself, never its target */
    }
    aa_buf_free(&gone);
    return 0;
}

bool aa_git_top(const char *cwd, char *out, size_t n) {
    char rc[PATH_MAX], d[PATH_MAX + 8], rt[PATH_MAX]; struct stat st;
    if (!realpath(cwd, rc)) return false;
    snprintf(d, sizeof d, "%s", rc);
    for (;;) { /* nearest folder upward holding .git (folder, or file for a linked worktree) */
        char g[PATH_MAX + 16]; snprintf(g, sizeof g, "%s/.git", strcmp(d, "/") ? d : "");
        if (!lstat(g, &st)) break;
        char *sl = strrchr(d, '/'); if (!sl || !strcmp(d, "/")) return false;
        if (sl == d) d[1] = 0; else *sl = 0;
    }
    aa_buf o = {0}; const char *a[] = { "rev-parse", "--show-toplevel", NULL };
    int r = aa_git(rc, a, &o, 20000);
    while (o.n && (o.p[o.n - 1] == '\n' || o.p[o.n - 1] == '\r')) o.n--;
    char t[PATH_MAX]; snprintf(t, sizeof t, "%.*s", (int)o.n, o.p ? o.p : ""); aa_buf_free(&o);
    if (r || !t[0] || !realpath(t, rt) || strcmp(rt, d)) return false; /* git's top is that folder, nothing wider */
    snprintf(out, n, "%s", rt); return true;
}
