/* F015 data commands, run while the host is stopped (they hold its lock, so it cannot start meanwhile):
 *   backup DIR            copy the state (journal, checkpoint, settings) into a new folder with a hash manifest
 *   restore DIR [--yes]   check the backup, preview what it holds against what is here now, then (with --yes)
 *                         set the current files aside next to the state folder and put the backup in place
 *   remove [--yes]        preview, then delete aer ai's own data; project folders and agent sign-ins live
 *                         elsewhere and are never touched; a managed copy (worktree) with uncommitted work is kept
 * shortcut: the backup leaves out managed copies (worktrees) and screenshots; they are rebuilt from the projects. */
#include "data.h"
#include "core/json.h"
#include "host/host.h"
#include "platform/digest.h"
#include "git/git.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAXF 256
typedef struct { char rel[PATH_MAX]; } fent;

/* the state's own files: top-level regular files and the per-repository settings under repos/ */
static bool skip_name(const char *n) {
    return !strcmp(n, "host.lock") || !strncmp(n, "host.log", 8) || strstr(n, ".sock") || strstr(n, ".tmp") || strstr(n, ".corrupt") || !strcmp(n, "MANIFEST") || !strcmp(n, "RESTORING");
}
/* -1 when there are more than max (never a silent partial list) */
static int list_files(const char *dir, fent *f, int max) {
    int n = 0; DIR *d = opendir(dir); struct dirent *e; char p[PATH_MAX * 2]; struct stat st; bool over = false;
    while (d && (e = readdir(d)) && !over) {
        if (e->d_name[0] == '.' || skip_name(e->d_name)) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st)) continue;
        if (n >= max && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) { over = true; break; }
        if (S_ISREG(st.st_mode)) snprintf(f[n++].rel, PATH_MAX, "%s", e->d_name);
        else if (S_ISDIR(st.st_mode) && !strcmp(e->d_name, "repos")) {
            DIR *d2 = opendir(p); struct dirent *e2;
            while (d2 && (e2 = readdir(d2)) && !over) {
                if (e2->d_name[0] == '.') continue;
                char q[PATH_MAX * 3]; snprintf(q, sizeof q, "%s/%s/settings.local.conf", p, e2->d_name);
                if (lstat(q, &st) || !S_ISREG(st.st_mode)) continue;
                if (n >= max || strlen(e2->d_name) > 64) { over = true; break; }
                snprintf(f[n++].rel, PATH_MAX, "repos/%s/settings.local.conf", e2->d_name);
            }
            if (d2) closedir(d2);
        }
    }
    if (d) closedir(d);
    if (over) fprintf(stderr, "aer-ai: %s holds more files than a backup takes (%d); nothing was done\n", dir, max);
    return over ? -1 : n;
}
static int read_all(const char *path, char **buf, size_t *n) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > (1LL << 31)) { if (fd >= 0) close(fd); return -1; }
    *n = (size_t)st.st_size; *buf = malloc(*n ? *n : 1);
    size_t got = 0; ssize_t k;
    while (*buf && got < *n && (k = read(fd, *buf + got, *n - got)) > 0) got += (size_t)k;
    close(fd);
    if (!*buf || got != *n) { free(*buf); *buf = NULL; return -1; }
    return 0;
}
static int write_all(const char *path, const char *b, size_t n) {
    char tmp[PATH_MAX + 8]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    bool ok = n == 0 || write(fd, b, n) == (ssize_t)n;
    ok = !fsync(fd) && ok; close(fd);
    if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}
static int mkdirs_for(const char *root, const char *rel) { /* repos/<x>/ under root */
    char p[PATH_MAX * 2]; snprintf(p, sizeof p, "%s/%s", root, rel);
    for (char *s = p + strlen(root) + 1; (s = strchr(s, '/')); s++) { *s = 0; if (mkdir(p, 0700) && errno != EEXIST) return -1; *s = '/'; }
    return 0;
}
/* copy the listed files from src to dst (which exists); writes MANIFEST with each file's hash when manifest */
static int copy_set(const char *src, const char *dst, const fent *f, int n, bool manifest) {
    aa_buf m = {0}; if (manifest) aa_buf_printf(&m, "aer-ai backup 1\nversion %s\n", AA_VERSION);
    for (int i = 0; i < n; i++) {
        char a[PATH_MAX * 2], b[PATH_MAX * 2]; snprintf(a, sizeof a, "%s/%s", src, f[i].rel); snprintf(b, sizeof b, "%s/%s", dst, f[i].rel);
        char *buf = NULL; size_t len = 0;
        if (read_all(a, &buf, &len) || mkdirs_for(dst, f[i].rel) || write_all(b, buf, len)) { fprintf(stderr, "aer-ai: could not copy %s\n", f[i].rel); free(buf); aa_buf_free(&m); return -1; }
        if (manifest) { char hx[65]; aa_sha256_hex(buf, len, hx); aa_buf_printf(&m, "%s %s\n", hx, f[i].rel); }
        free(buf);
    }
    if (manifest) { char mp[PATH_MAX * 2]; snprintf(mp, sizeof mp, "%s/MANIFEST", dst); int r = write_all(mp, m.p ? m.p : "", m.n); aa_buf_free(&m); return r; }
    return 0;
}
/* a backup is used only if every file it lists is there with the same hash, and nothing escapes the folder */
static int check_backup(const char *dir, fent *f, int *n, char *ver, size_t vn) {
    char mp[PATH_MAX * 2]; snprintf(mp, sizeof mp, "%s/MANIFEST", dir);
    char *buf = NULL; size_t len = 0; if (read_all(mp, &buf, &len)) { fprintf(stderr, "aer-ai: %s is not an aer ai backup (no MANIFEST)\n", dir); return -1; }
    char *save = NULL; char *ln = strtok_r(buf, "\n", &save); *n = 0; int bad = 0;
    if (!ln || strcmp(ln, "aer-ai backup 1")) bad = 1;
    for (ln = strtok_r(NULL, "\n", &save); ln && !bad; ln = strtok_r(NULL, "\n", &save)) {
        if (!strncmp(ln, "version ", 8)) { snprintf(ver, vn, "%s", ln + 8); continue; }
        char hx[65], rel[PATH_MAX];
        if (strlen(ln) < 67 || ln[64] != ' ' || *n >= MAXF) { bad = 1; break; }
        memcpy(hx, ln, 64); hx[64] = 0; snprintf(rel, sizeof rel, "%s", ln + 65);
        if (rel[0] == '/' || strstr(rel, "..") || (strchr(rel, '/') && strncmp(rel, "repos/", 6))) { bad = 1; break; }
        char p[PATH_MAX * 2], *fb = NULL; size_t fl = 0; snprintf(p, sizeof p, "%s/%s", dir, rel);
        char got[65] = ""; if (!read_all(p, &fb, &fl)) aa_sha256_hex(fb, fl, got); free(fb);
        if (strcmp(got, hx)) { fprintf(stderr, "aer-ai: %s in the backup is missing or changed\n", rel); bad = 1; break; }
        snprintf(f[(*n)++].rel, PATH_MAX, "%s", rel);
    }
    free(buf);
    bool core = false; for (int i = 0; i < *n; i++) core |= !strcmp(f[i].rel, "journal.aaj") || !strcmp(f[i].rel, "checkpoint.aas");
    if (!bad && !core) { fprintf(stderr, "aer-ai: the backup holds no journal or checkpoint\n"); bad = 1; }
    if (bad) { fprintf(stderr, "aer-ai: the backup did not check out; nothing was changed\n"); return -1; }
    return 0;
}
static int rm_cb(const char *p, const struct stat *st, int type, struct FTW *fw) { (void)st; (void)type; (void)fw; return remove(p) && errno != ENOENT ? -1 : 0; }
static int rm_tree(const char *p) { /* nftw refuses a plain file on Darwin */
    struct stat st; if (lstat(p, &st)) return errno == ENOENT ? 0 : -1;
    return S_ISDIR(st.st_mode) ? nftw(p, rm_cb, 16, FTW_DEPTH | FTW_PHYS) : unlink(p);
}

/* authority is never brought back by a restore: whatever grants trust or access stays exactly as it is now,
 * so something revoked after the backup stays revoked. The one list of it (new kinds of authority go here):
 * whole collections, trust fields of projects, settings entries by id prefix, and a page's link digest. */
static const aa_coll_id AUTH[] = { AC_COLL_DEVICES, AC_COLL_GRANTS, AC_COLL_SOURCES, AC_COLL_ROUTES, AC_COLL_HOSTS, AC_COLL_ORG };
static const char *const PROJ_TRUST[] = { "trusted_hash", "agent_config_trusted", "agent_config_hash", "project_config_trusted", "overrides" }; /* overrides: script bodies a person set here; a backup cannot bring its own */
static const char *const SET_AUTH[] = { "abrowser:allow:", "desktop", "org_policy" };
static bool set_auth(const char *id) { for (size_t k = 0; k < sizeof SET_AUTH / sizeof *SET_AUTH; k++) if (!strncmp(id, SET_AUTH[k], strlen(SET_AUTH[k]))) return true; return false; }
static aj *auth_take(aa_host *h) {
    aj *o = aj_new(AJ_OBJ);
    for (size_t k = 0; k < sizeof AUTH / sizeof *AUTH; k++) {
        aj *m = aj_new(AJ_OBJ); aa_coll *cl = aa_host_coll(h, AUTH[k]);
        for (size_t i = 0; i < cl->n; i++) aj_set(m, cl->o[i].id, aj_clone(cl->o[i].v));
        aj_set(o, aa_coll_name(AUTH[k]), m);
    }
    aj *pt = aj_new(AJ_OBJ); aa_coll *pc = aa_host_coll(h, AC_COLL_PROJECTS);
    for (size_t i = 0; i < pc->n; i++) {
        aj *t = aj_new(AJ_OBJ);
        for (size_t k = 0; k < sizeof PROJ_TRUST / sizeof *PROJ_TRUST; k++) { const aj *v = aj_get(pc->o[i].v, PROJ_TRUST[k]); if (v) aj_set(t, PROJ_TRUST[k], aj_clone(v)); }
        aj_set(pt, pc->o[i].id, t);
    }
    aj_set(o, "project_trust", pt);
    aj *se = aj_new(AJ_OBJ), *ln = aj_new(AJ_OBJ); aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    for (size_t i = 0; i < st->n; i++) {
        if (set_auth(st->o[i].id)) aj_set(se, st->o[i].id, aj_clone(st->o[i].v));
        if (aj_get(st->o[i].v, "link_digest")) aj_set_str(ln, st->o[i].id, aj_str(st->o[i].v, "link_digest", ""));
    }
    aj_set(o, "settings", se); aj_set(o, "links", ln);
    return o;
}
static int auth_put(aa_host *h, const aj *now) {
    for (size_t k = 0; k < sizeof AUTH / sizeof *AUTH; k++) {
        aa_coll *cl = aa_host_coll(h, AUTH[k]);
        while (cl->n) { char id[48]; snprintf(id, sizeof id, "%s", cl->o[cl->n - 1].id); if (aa_host_del(h, AUTH[k], id)) return -1; }
        const aj *m = aj_get(now, aa_coll_name(AUTH[k]));
        for (const aj *x = m ? m->child : NULL; x; x = x->next) if (aa_host_put(h, AUTH[k], x->key, aj_clone(x))) return -1;
    }
    const aj *pt = aj_get(now, "project_trust"); aa_coll *pc = aa_host_coll(h, AC_COLL_PROJECTS);
    for (size_t i = 0; i < pc->n; i++) { /* trust as it is now; a project not here now is trusted by nothing */
        const aj *t = aj_get(pt, pc->o[i].id); aj *v = aj_clone(pc->o[i].v); bool ch = false;
        for (size_t k = 0; k < sizeof PROJ_TRUST / sizeof *PROJ_TRUST; k++) {
            const aj *want = t ? aj_get(t, PROJ_TRUST[k]) : NULL;
            while (aj_get(v, PROJ_TRUST[k])) { aj_del(v, PROJ_TRUST[k]); ch = true; } /* every copy: a backup may repeat a key */
            if (want) { aj_set(v, PROJ_TRUST[k], aj_clone(want)); ch = true; }
        }
        { /* the restored scripts must be the ones trusted: their hash is recomputed, never taken from the backup */
            aa_buf cb = {0}; aa_jw cw; jw_init(&cw, &cb); jw_value(&cw, aj_get(v, "config")); char hx[65]; aa_sha256_hex(cb.p ? cb.p : "", cb.n, hx); aa_buf_free(&cb);
            int nc = 0; for (const aj *x = v->child; x; x = x->next) if (!strcmp(x->key, "config")) nc++;
            const char *th = aj_str(v, "trusted_hash", "");
            if (*th && (nc != 1 || strcmp(th, hx))) { while (aj_get(v, "trusted_hash")) aj_del(v, "trusted_hash"); ch = true; }
            if (nc == 1) { while (aj_get(v, "config_hash")) aj_del(v, "config_hash"); aj_set_str(v, "config_hash", hx); ch = true; }
        }
        char id[48]; snprintf(id, sizeof id, "%s", pc->o[i].id);
        if (!ch) aj_free(v); else if (aa_host_put(h, AC_COLL_PROJECTS, id, v)) return -1;
    }
    const aj *se = aj_get(now, "settings"), *ln = aj_get(now, "links"); aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    for (size_t i = st->n; i-- > 0;) { /* backward: deleting moves later entries */
        char id[48]; snprintf(id, sizeof id, "%s", st->o[i].id);
        if (set_auth(id)) { if (!aj_get(se, id) && aa_host_del(h, AC_COLL_SETTINGS, id)) return -1; continue; }
        const char *was = aj_str(ln, id, NULL), *is = aj_str(st->o[i].v, "link_digest", NULL);
        if ((!was && !is) || (was && is && !strcmp(was, is))) continue;
        aj *v = aj_clone(st->o[i].v); if (was) aj_set_str(v, "link_digest", was); else aj_del(v, "link_digest");
        if (aa_host_put(h, AC_COLL_SETTINGS, id, v)) return -1;
    }
    for (const aj *x = se ? se->child : NULL; x; x = x->next) if (aa_host_put(h, AC_COLL_SETTINGS, x->key, aj_clone(x))) return -1;
    return 0;
}

/* what a state holds, read with the host's own loader from a throwaway copy (the original is never opened) */
static int counts(const char *src, const fent *f, int n, long out[AC_COLL__COUNT], aj **auth) {
    char tmpl[PATH_MAX]; const char *td = getenv("TMPDIR"); snprintf(tmpl, sizeof tmpl, "%s/aer-ai-preview-XXXXXX", td && *td ? td : "/tmp");
    char *t = mkdtemp(tmpl); if (!t) return -1;
    int r = copy_set(src, t, f, n, false);
    if (!r) {
        const char *err = NULL; aa_host_opts o = { .durable = false }; aa_host *h = aa_host_open(t, &o, &err);
        if (!h) { fprintf(stderr, "aer-ai: could not read %s: %s\n", src, err ? err : "?"); r = -1; }
        else { for (int c = 0; c < AC_COLL__COUNT; c++) out[c] = (long)aa_host_coll(h, (aa_coll_id)c)->n; if (auth) *auth = auth_take(h); aa_host_close(h); }
    }
    rm_tree(t);
    return r;
}
static bool wt_keep(const char *p) { /* true unless git says, now, that the copy has nothing uncommitted */
    struct stat st; if (lstat(p, &st) || !S_ISDIR(st.st_mode)) return false; /* a stray file or link: nothing of the person's in it */
    const char *args[] = { "status", "--porcelain", "--untracked-files=all", NULL }; aa_buf o = {0};
    bool keep = aa_git(p, args, &o, 20000) != 0 || o.n; aa_buf_free(&o);
    return keep;
}
static bool is_state_dir(const char *d) {
    char p[PATH_MAX * 2]; struct stat st; const char *home = getenv("HOME");
    if (d[0] != '/' || !strcmp(d, "/") || (home && !strcmp(d, home))) return false;
    snprintf(p, sizeof p, "%s/journal.aaj", d); if (!stat(p, &st)) return true;
    snprintf(p, sizeof p, "%s/checkpoint.aas", d); return !stat(p, &st);
}

int aa_data_cmd(const char *state, int ac, char **av) {
    const char *sub = ac ? av[0] : ""; bool yes = false;
    for (int i = 1; i < ac; i++) if (!strcmp(av[i], "--yes")) yes = true;
    if (strcmp(sub, "backup") && strcmp(sub, "restore") && strcmp(sub, "remove")) { fputs("usage: aer-ai data backup DIR | restore DIR [--yes] | remove [--yes]\n", stderr); return 2; }
    if (!is_state_dir(state)) { fprintf(stderr, "aer-ai: %s does not look like an aer ai state folder; nothing was done\n", state); return 1; }
    char lp[PATH_MAX + 16]; snprintf(lp, sizeof lp, "%s/host.lock", state);
    int lk = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lk < 0 || flock(lk, LOCK_EX | LOCK_NB)) { if (lk >= 0) close(lk); fputs("aer-ai: the host is running; stop it first (aer-ai host stop)\n", stderr); return 1; }
    fent *f = calloc(MAXF, sizeof *f), *g = calloc(MAXF, sizeof *g); int rc = 1; aj *auth = NULL;
    if (!f || !g) goto out;
    if (!strcmp(sub, "backup")) {
        if (ac < 2 || av[1][0] != '/') { fputs("usage: aer-ai data backup /absolute/new/folder\n", stderr); rc = 2; goto out; }
        { char mk[PATH_MAX + 16]; struct stat ms; snprintf(mk, sizeof mk, "%s/RESTORING", state);
          if (!lstat(mk, &ms)) { fputs("aer-ai: a restore did not finish here, so these files are mixed; finish it first (aer-ai data restore)\n", stderr); goto out; } }
        if (mkdir(av[1], 0700)) { fprintf(stderr, "aer-ai: %s: %s (choose a new folder)\n", av[1], strerror(errno)); goto out; }
        int n = list_files(state, f, MAXF);
        if (n < 0 || copy_set(state, av[1], f, n, true)) goto out;
        printf("Backed up %d files to %s (managed copies and screenshots are not included)\n", n, av[1]); rc = 0;
    } else if (!strcmp(sub, "restore")) {
        if (ac < 2 || av[1][0] != '/') { fputs("usage: aer-ai data restore /absolute/backup/folder [--yes]\n", stderr); rc = 2; goto out; }
        int nb = 0; char ver[32] = "?"; if (check_backup(av[1], f, &nb, ver, sizeof ver)) goto out;
        char mk[PATH_MAX + 16], prev[PATH_MAX + 64] = ""; snprintf(mk, sizeof mk, "%s/RESTORING", state);
        { char *mb = NULL; size_t ml = 0; if (!read_all(mk, &mb, &ml)) { snprintf(prev, sizeof prev, "%.*s", (int)strcspn(mb, "\n"), mb); free(mb); } }
        if (*prev && (prev[0] != '/' || !is_state_dir(prev))) { fprintf(stderr, "aer-ai: an unfinished restore left %s, which does not name a usable copy; nothing was done\n", mk); goto out; }
        if (*prev) printf("An earlier restore did not finish; the state before it (in %s) counts as now.\n", prev);
        const char *cur = *prev ? prev : state; /* never a half-swapped state: its authority could be the backup's */
        int nc = list_files(cur, g, MAXF); if (nc < 0) goto out;
        long cb[AC_COLL__COUNT] = {0}, cc[AC_COLL__COUNT] = {0};
        if (counts(av[1], f, nb, cb, NULL) || counts(cur, g, nc, cc, &auth)) goto out;
        for (size_t k = 0; k < sizeof AUTH / sizeof *AUTH; k++) cb[AUTH[k]] = cc[AUTH[k]];
        printf("Backup from aer-ai %s (this is %s). What changes:\n", ver, AA_VERSION);
        for (int c = 0; c < AC_COLL__COUNT; c++) if (cb[c] || cc[c]) printf("  %-10s now %ld, after restore %ld\n", aa_coll_name((aa_coll_id)c), cc[c], cb[c]);
        puts("Trust and access stay as they are now: paired devices, app grants, webhook sources, chat routes, added hosts, organization, project trust, app approvals and shared page links.");
        if (!yes) { puts("Nothing changed. Run again with --yes to restore; the current files are kept beside the state folder."); rc = 0; goto out; }
        /* built complete in a staging folder beside the state (same file system); the live state changes only once it opened and took the current authority */
        long long now = (long long)time(NULL);
        char stg[PATH_MAX + 64]; snprintf(stg, sizeof stg, "%s.restoring-%lld", state, now);
        if (mkdir(stg, 0700) || copy_set(av[1], stg, f, nb, false)) { fprintf(stderr, "aer-ai: could not stage the backup in %s; nothing was changed\n", stg); rm_tree(stg); goto out; }
        const char *err = NULL; aa_host_opts o = { .durable = true }; aa_host *h = aa_host_open(stg, &o, &err);
        int ar = h ? auth_put(h, auth) : -1; aa_host_close(h);
        int ns = ar ? -1 : list_files(stg, f, MAXF);
        if (ns < 0) { fprintf(stderr, "aer-ai: the backup did not open with the current trust carried over (%s); nothing was changed\n", err ? err : "could not write it"); rm_tree(stg); goto out; }
        char aside[PATH_MAX + 64]; snprintf(aside, sizeof aside, "%s.before-restore-%lld", state, now);
        if (*prev) snprintf(aside, sizeof aside, "%s", prev); /* the earlier copy is still the state to go back to */
        else if (mkdir(aside, 0700) || copy_set(state, aside, g, nc, true)) { fprintf(stderr, "aer-ai: could not keep the current files in %s; nothing was changed\n", aside); rm_tree(stg); goto out; }
        { char ml[PATH_MAX + 80]; int mn = snprintf(ml, sizeof ml, "%s\n", aside); if (!*prev && write_all(mk, ml, (size_t)mn)) { fprintf(stderr, "aer-ai: could not mark the restore as started; nothing was changed\n"); rm_tree(stg); goto out; } }
        int sfd = open(state, O_RDONLY | O_CLOEXEC); if (sfd >= 0) { fsync(sfd); close(sfd); } /* the marker is durable before any file moves */
        int nl = list_files(state, g, MAXF); for (int i = 0; i < nl; i++) { char p[PATH_MAX * 2]; snprintf(p, sizeof p, "%s/%s", state, g[i].rel); unlink(p); }
        for (int i = 0; i < ns; i++) {
            char a1[PATH_MAX * 2], b1[PATH_MAX * 2]; snprintf(a1, sizeof a1, "%s/%s", stg, f[i].rel); snprintf(b1, sizeof b1, "%s/%s", state, f[i].rel);
            if (mkdirs_for(state, f[i].rel) || rename(a1, b1)) { fprintf(stderr, "aer-ai: restore failed part way; the previous files are in %s (aer-ai data restore %s --yes puts them back)\n", aside, aside); goto out; }
        }
        rm_tree(stg);
        if (unlink(mk) && errno != ENOENT) { fprintf(stderr, "aer-ai: restored, but %s could not be removed; remove it to let the host start\n", mk); goto out; }
        { int dfd = open(state, O_RDONLY | O_CLOEXEC); if (dfd >= 0) { fsync(dfd); close(dfd); } }
        printf("Restored. The previous files are in %s; restoring that folder undoes this.\n", aside); rc = 0;
    } else {
        char wt[PATH_MAX + 16]; snprintf(wt, sizeof wt, "%s/worktrees", state);
        long nk = 0, nwt = 0;
        DIR *d = opendir(wt); struct dirent *e;
        while (d && (e = readdir(d))) { /* a managed copy with uncommitted work is kept */
            if (e->d_name[0] == '.') continue;
            nwt++;
            char p[PATH_MAX * 2]; snprintf(p, sizeof p, "%s/%s", wt, e->d_name);
            if (wt_keep(p)) { nk++; printf("  kept (uncommitted work or unreadable): %s\n", p); }
        }
        if (d) closedir(d);
        printf("Removes aer ai's data in %s: sessions, transcripts, settings, schedules, paired devices, logs, screenshots, and %ld managed cop%s.\n", state, nwt - nk, nwt - nk == 1 ? "y" : "ies");
        puts("Kept: your project folders and their branches, and agent sign-ins (Claude, Codex and others keep theirs outside this folder).");
        if (!yes) { puts("Nothing changed. Run again with --yes to remove."); rc = 0; goto out; }
        d = opendir(state); rc = d ? 0 : 1;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, "host.lock")) continue;
            char p[PATH_MAX * 2]; snprintf(p, sizeof p, "%s/%s", state, e->d_name);
            if (!strcmp(e->d_name, "worktrees")) { /* each copy is checked again right before it goes; a kept one keeps the folder */
                DIR *w = opendir(p); struct dirent *x; long kept = 0;
                while (w && (x = readdir(w))) {
                    if (!strcmp(x->d_name, ".") || !strcmp(x->d_name, "..")) continue;
                    char q[PATH_MAX * 3]; snprintf(q, sizeof q, "%s/%s", p, x->d_name);
                    if (wt_keep(q)) kept++; else if (rm_tree(q)) { fprintf(stderr, "aer-ai: could not remove %s\n", q); rc = 1; }
                }
                if (w) closedir(w);
                nk = kept; if (!kept) rmdir(p);
                continue;
            }
            if (rm_tree(p)) { fprintf(stderr, "aer-ai: could not remove %s: %s\n", p, strerror(errno)); rc = 1; }
        }
        if (d) closedir(d);
        char lpath[PATH_MAX + 16]; snprintf(lpath, sizeof lpath, "%s/host.lock", state); unlink(lpath);
        if (rc) { fputs("aer-ai: some files could not be removed (listed above)\n", stderr); goto out; }
        if (!nk) rmdir(state);
        puts(nk ? "Removed; the kept copies are still in the worktrees folder." : "Removed.");
    }
out:
    free(f); free(g); aj_free(auth); close(lk);
    return rc;
}
