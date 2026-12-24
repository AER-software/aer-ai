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
    return !strcmp(n, "host.lock") || !strncmp(n, "host.log", 8) || strstr(n, ".sock") || strstr(n, ".tmp") || strstr(n, ".corrupt") || !strcmp(n, "MANIFEST");
}
static int list_files(const char *dir, fent *f, int max) {
    int n = 0; DIR *d = opendir(dir); struct dirent *e; char p[PATH_MAX * 2]; struct stat st;
    while (d && (e = readdir(d)) && n < max) {
        if (e->d_name[0] == '.' || skip_name(e->d_name)) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st)) continue;
        if (S_ISREG(st.st_mode)) snprintf(f[n++].rel, PATH_MAX, "%s", e->d_name);
        else if (S_ISDIR(st.st_mode) && !strcmp(e->d_name, "repos")) {
            DIR *d2 = opendir(p); struct dirent *e2;
            while (d2 && (e2 = readdir(d2)) && n < max) {
                if (e2->d_name[0] == '.') continue;
                char q[PATH_MAX * 3]; snprintf(q, sizeof q, "%s/%s/settings.local.conf", p, e2->d_name);
                if (!lstat(q, &st) && S_ISREG(st.st_mode)) snprintf(f[n++].rel, PATH_MAX, "repos/%.64s/settings.local.conf", e2->d_name);
            }
            if (d2) closedir(d2);
        }
    }
    if (d) closedir(d);
    return n;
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
    if (bad) { fprintf(stderr, "aer-ai: the backup did not check out; nothing was changed\n"); return -1; }
    return 0;
}
static int rm_cb(const char *p, const struct stat *st, int type, struct FTW *fw) { (void)st; (void)type; (void)fw; return remove(p) && errno != ENOENT ? -1 : 0; }
static int rm_tree(const char *p) { /* nftw refuses a plain file on Darwin */
    struct stat st; if (lstat(p, &st)) return errno == ENOENT ? 0 : -1;
    return S_ISDIR(st.st_mode) ? nftw(p, rm_cb, 16, FTW_DEPTH | FTW_PHYS) : unlink(p);
}

/* what a state holds, read with the host's own loader from a throwaway copy (the original is never opened) */
static int counts(const char *src, const fent *f, int n, long out[AC_COLL__COUNT]) {
    char tmpl[PATH_MAX]; const char *td = getenv("TMPDIR"); snprintf(tmpl, sizeof tmpl, "%s/aer-ai-preview-XXXXXX", td && *td ? td : "/tmp");
    char *t = mkdtemp(tmpl); if (!t) return -1;
    int r = copy_set(src, t, f, n, false);
    if (!r) {
        const char *err = NULL; aa_host_opts o = { .durable = false }; aa_host *h = aa_host_open(t, &o, &err);
        if (!h) { fprintf(stderr, "aer-ai: could not read %s: %s\n", src, err ? err : "?"); r = -1; }
        else { for (int c = 0; c < AC_COLL__COUNT; c++) out[c] = (long)aa_host_coll(h, (aa_coll_id)c)->n; aa_host_close(h); }
    }
    rm_tree(t);
    return r;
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
    fent *f = calloc(MAXF, sizeof *f), *g = calloc(MAXF, sizeof *g); int rc = 1;
    if (!f || !g) goto out;
    if (!strcmp(sub, "backup")) {
        if (ac < 2 || av[1][0] != '/') { fputs("usage: aer-ai data backup /absolute/new/folder\n", stderr); rc = 2; goto out; }
        if (mkdir(av[1], 0700)) { fprintf(stderr, "aer-ai: %s: %s (choose a new folder)\n", av[1], strerror(errno)); goto out; }
        int n = list_files(state, f, MAXF);
        if (copy_set(state, av[1], f, n, true)) goto out;
        printf("Backed up %d files to %s (managed copies and screenshots are not included)\n", n, av[1]); rc = 0;
    } else if (!strcmp(sub, "restore")) {
        if (ac < 2 || av[1][0] != '/') { fputs("usage: aer-ai data restore /absolute/backup/folder [--yes]\n", stderr); rc = 2; goto out; }
        int nb = 0; char ver[32] = "?"; if (check_backup(av[1], f, &nb, ver, sizeof ver)) goto out;
        int nc = list_files(state, g, MAXF);
        long cb[AC_COLL__COUNT] = {0}, cc[AC_COLL__COUNT] = {0};
        if (counts(av[1], f, nb, cb) || counts(state, g, nc, cc)) goto out;
        printf("Backup from aer-ai %s (this is %s). What changes:\n", ver, AA_VERSION);
        for (int c = 0; c < AC_COLL__COUNT; c++) if (cb[c] || cc[c]) printf("  %-10s now %ld, after restore %ld\n", aa_coll_name((aa_coll_id)c), cc[c], cb[c]);
        if (!yes) { puts("Nothing changed. Run again with --yes to restore; the current files are kept beside the state folder."); rc = 0; goto out; }
        char aside[PATH_MAX + 64]; snprintf(aside, sizeof aside, "%s.before-restore-%lld", state, (long long)time(NULL));
        if (mkdir(aside, 0700) || copy_set(state, aside, g, nc, true)) { fprintf(stderr, "aer-ai: could not keep the current files in %s; nothing was changed\n", aside); goto out; }
        for (int i = 0; i < nc; i++) { char p[PATH_MAX * 2]; snprintf(p, sizeof p, "%s/%s", state, g[i].rel); unlink(p); }
        if (copy_set(av[1], state, f, nb, false)) { fprintf(stderr, "aer-ai: restore failed part way; the previous files are in %s (aer-ai data restore %s --yes puts them back)\n", aside, aside); goto out; }
        printf("Restored. The previous files are in %s; restoring that folder undoes this.\n", aside); rc = 0;
    } else {
        char wt[PATH_MAX + 16]; snprintf(wt, sizeof wt, "%s/worktrees", state);
        char keep[64][PATH_MAX]; int nk = 0; long nwt = 0;
        DIR *d = opendir(wt); struct dirent *e;
        while (d && (e = readdir(d))) { /* a managed copy with uncommitted work is kept */
            if (e->d_name[0] == '.') continue;
            nwt++;
            char p[PATH_MAX * 2]; snprintf(p, sizeof p, "%s/%s", wt, e->d_name);
            const char *args[] = { "status", "--porcelain", NULL }; aa_buf o = {0};
            if ((aa_git(p, args, &o, 20000) || o.n) && nk < 64) snprintf(keep[nk++], PATH_MAX, "%s", p);
            aa_buf_free(&o);
        }
        if (d) closedir(d);
        printf("Removes aer ai's data in %s: sessions, transcripts, settings, schedules, paired devices, logs, screenshots, and %ld managed cop%s.\n", state, nwt - nk, nwt - nk == 1 ? "y" : "ies");
        for (int i = 0; i < nk; i++) printf("  kept (uncommitted work or unreadable): %s\n", keep[i]);
        puts("Kept: your project folders and their branches, and agent sign-ins (Claude, Codex and others keep theirs outside this folder).");
        if (!yes) { puts("Nothing changed. Run again with --yes to remove."); rc = 0; goto out; }
        d = opendir(state); rc = d ? 0 : 1;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, "host.lock")) continue;
            char p[PATH_MAX * 2]; snprintf(p, sizeof p, "%s/%s", state, e->d_name);
            if (!strcmp(e->d_name, "worktrees") && nk) { /* only the clean copies go */
                DIR *w = opendir(p); struct dirent *x;
                while (w && (x = readdir(w))) { if (x->d_name[0] == '.') continue; char q[PATH_MAX * 3]; snprintf(q, sizeof q, "%s/%s", p, x->d_name); bool k = false; for (int i = 0; i < nk; i++) k |= !strcmp(keep[i], q); if (!k) rm_tree(q); }
                if (w) closedir(w);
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
    free(f); free(g); close(lk);
    return rc;
}
