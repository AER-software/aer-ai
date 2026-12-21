#include "git/wtcopy.h"
#include "git/git.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_FILE (50LL << 20)
#define MAX_TOTAL (500LL << 20)
#define MAX_ITEMS 20000

static const char *const DEPS[] = { "node_modules", ".venv", "venv", "target", ".gradle", "Pods", ".build", "DerivedData",
    "__pycache__", ".tox", ".next", ".nuxt", "vendor", "bower_components", ".terraform", ".cache", NULL };
static bool is_dep_dir(const char *name) { for (int i = 0; DEPS[i]; i++) if (!strcmp(name, DEPS[i])) return true; return false; }
static bool is_secret(const char *path) {
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    static const char *const pats[] = { ".env", ".env.*", "*.env", "*.pem", "*.key", "*.p12", "*.pfx", "*.keystore", "*.jks", "id_rsa*", "id_ed25519*",
        "id_ecdsa*", "credentials*", ".netrc", ".npmrc", ".pypirc", "*.tfstate*", "secrets.*", "*secret*", "*.kdbx", ".git-credentials", NULL };
    for (int i = 0; pats[i]; i++) if (!fnmatch(pats[i], b, 0)) return true;
    return false;
}

/* gitignore-style: "/x" anchored, "x/" a directory (and everything below), "x" without '/' any
 * component, otherwise the full path; '*' does not cross '/', "**" does. */
static bool glob_path(const char *pat, const char *path) {
    if (!strncmp(pat, "**/", 3)) { /* any depth */
        if (glob_path(pat + 3, path)) return true;
        for (const char *p = path; (p = strchr(p, '/')); p++) if (glob_path(pat + 3, p + 1)) return true;
        return false;
    }
    const char *dd = strstr(pat, "/**");
    if (dd && (dd[3] == 0 || dd[3] == '/')) {
        char pre[PATH_MAX]; size_t L = (size_t)(dd - pat); if (L >= sizeof pre) return false;
        memcpy(pre, pat, L); pre[L] = 0;
        size_t pl = strlen(path);
        for (size_t i = 0; i <= pl; i++) if ((path[i] == '/' || path[i] == 0)) {
            char head[PATH_MAX]; if (i >= sizeof head) return false; memcpy(head, path, i); head[i] = 0;
            if (!fnmatch(pre, head, FNM_PATHNAME)) { if (dd[3] == 0) return path[i] == '/'; if (path[i] == '/' && glob_path(dd + 4, path + i + 1)) return true; }
        }
        return false;
    }
    return !fnmatch(pat, path, FNM_PATHNAME);
}
bool aa_wt_match(const char *pat0, const char *path) {
    /* patterns come from repository content: bound the backtracking (collapse repeated "**" + "/",
     * at most two "**" and eight '*' per pattern; others never match) */
    char pat[PATH_MAX]; size_t w = 0;
    for (const char *q = pat0; *q && w + 1 < sizeof pat; q++) {
        if (!strncmp(q, "**/", 3) && w >= 3 && !strncmp(pat + w - 3, "**/", 3)) { q += 2; continue; }
        pat[w++] = *q;
    }
    pat[w] = 0;
    int stars = 0, dstars = 0;
    for (const char *q = pat; *q; q++) if (*q == '*') { stars++; if (q[1] == '*') { dstars++; q++; stars++; } }
    if (stars > 8 || dstars > 2) return false;
    size_t L = strlen(pat); bool dir = L && pat[L - 1] == '/'; if (dir) pat[--L] = 0;
    if (!L) return false;
    bool anchored = pat[0] == '/' || strchr(pat, '/') != NULL;
    const char *p = pat[0] == '/' ? pat + 1 : pat;
    /* try the path and each of its directory prefixes (a matching directory covers its contents) */
    char buf[PATH_MAX]; snprintf(buf, sizeof buf, "%s", path);
    for (;;) {
        bool whole = !strcmp(buf, path);
        if (!(dir && whole)) {
            if (anchored) { if (glob_path(p, buf)) return true; }
            else { const char *b = strrchr(buf, '/'); if (!fnmatch(p, b ? b + 1 : buf, 0)) return true; }
        }
        char *s = strrchr(buf, '/'); if (!s) break; *s = 0;
    }
    return false;
}
static bool included(const char *path, char **pats, size_t n) {
    bool in = false;
    for (size_t i = 0; i < n; i++) {
        if (pats[i][0] == '!') { if (aa_wt_match(pats[i] + 1, path)) in = false; }
        else if (aa_wt_match(pats[i], path)) in = true;
    }
    return in;
}

static bool dir_included(const char *d, char **pats, size_t n) { char x[PATH_MAX]; snprintf(x, sizeof x, "%s/.", d); return included(x, pats, n); }
static void add(aa_wt_plan *p, const char *path, long long bytes, const char *skip, bool link) {
    if (p->n >= MAX_ITEMS) { p->truncated = true; return; }
    if (p->n == p->cap) { size_t nc = p->cap ? p->cap * 2 : 64; aa_wt_item *v = realloc(p->v, nc * sizeof *v); if (!v) { p->truncated = true; return; } p->v = v; p->cap = nc; }
    if (!skip && p->bytes + bytes > MAX_TOTAL) skip = "over the 500 MB total";
    p->v[p->n++] = (aa_wt_item){ strdup(path), bytes, skip, link };
    if (!skip) { p->bytes += bytes; p->ncopy++; }
}
/* decide one regular file or symlink */
static void consider(aa_wt_plan *p, const char *root, const char *rel, unsigned flags) {
    char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", root, rel);
    struct stat st; if (lstat(full, &st)) return;
    if (S_ISLNK(st.st_mode)) {
        char rr[PATH_MAX], rt[PATH_MAX];
        if (!realpath(full, rr) || !realpath(root, rt) || strncmp(rr, rt, strlen(rt)) || (rr[strlen(rt)] != '/' && rr[strlen(rt)] != 0)) { add(p, rel, 0, "symlink leaves the repository", true); return; }
        add(p, rel, 0, (!(flags & AA_WT_SECRETS) && is_secret(rel)) ? "looks like a secret" : NULL, true);
        return;
    }
    if (!S_ISREG(st.st_mode)) return;
    if (!(flags & AA_WT_SECRETS) && is_secret(rel)) { add(p, rel, st.st_size, "looks like a secret", false); return; }
    if (st.st_size > MAX_FILE) { add(p, rel, st.st_size, "over 50 MB", false); return; }
    add(p, rel, st.st_size, NULL, false);
}
/* walk an ignored directory git reported collapsed ("dir/") */
static void walk(aa_wt_plan *p, const char *root, const char *rel, char **pats, size_t np, unsigned flags, int depth) {
    if (depth > 32 || p->n >= MAX_ITEMS) return;
    char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", root, rel);
    DIR *d = opendir(full); if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, ".git")) continue;
        char r2[PATH_MAX]; snprintf(r2, sizeof r2, "%s/%s", rel, e->d_name);
        char f2[PATH_MAX]; snprintf(f2, sizeof f2, "%s/%s", root, r2);
        struct stat st; if (lstat(f2, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            if (is_dep_dir(e->d_name) && !(flags & AA_WT_DEPS)) { if (dir_included(r2, pats, np)) add(p, r2, 0, "dependency tree", false); continue; }
            walk(p, root, r2, pats, np, flags, depth + 1);
        } else if (included(r2, pats, np)) consider(p, root, r2, flags);
    }
    closedir(d);
}

static int item_cmp(const void *a, const void *b) { return strcmp(((const aa_wt_item *)a)->path, ((const aa_wt_item *)b)->path); }
int aa_wt_plan_build(const char *root, const char *const *xp, size_t nx, unsigned flags, aa_wt_plan *p) {
    memset(p, 0, sizeof *p);
    char *pats[256]; size_t np = 0;
    char inc[PATH_MAX]; snprintf(inc, sizeof inc, "%s/.worktreeinclude", root);
    FILE *f = fopen(inc, "r");
    if (f) {
        char line[1024];
        while (np < 200 && fgets(line, sizeof line, f)) {
            size_t L = strcspn(line, "\r\n"); line[L] = 0;
            while (L && (line[L - 1] == ' ' || line[L - 1] == '\t')) line[--L] = 0;
            if (!L || line[0] == '#') continue;
            pats[np++] = strdup(line);
        }
        fclose(f);
    }
    for (size_t i = 0; i < nx && np < 256; i++) if (xp[i] && *xp[i]) pats[np++] = strdup(xp[i]);
    aa_buf o = {0};
    /* ignored files (collapsed directories end with '/') */
    const char *a1[] = { "ls-files", "-z", "--others", "--ignored", "--exclude-standard", "--directory", NULL };
    if (np && aa_git(root, a1, &o, 30000) == 0) {
        for (size_t i = 0; i < o.n; ) {
            const char *r = o.p + i; size_t L = strlen(r); i += L + 1;
            if (!L) continue;
            if (r[L - 1] == '/') {
                char d[PATH_MAX]; snprintf(d, sizeof d, "%.*s", (int)(L - 1), r);
                const char *b = strrchr(d, '/'); b = b ? b + 1 : d;
                if (is_dep_dir(b) && !(flags & AA_WT_DEPS)) { if (dir_included(d, pats, np)) add(p, d, 0, "dependency tree", false); continue; }
                walk(p, root, d, pats, np, flags, 0);
            } else if (included(r, pats, np)) consider(p, root, r, flags);
        }
    }
    if (flags & AA_WT_UNTRACKED) { /* untracked, not ignored: the person's in-progress files */
        const char *a2[] = { "ls-files", "-z", "--others", "--exclude-standard", NULL };
        o.n = 0;
        if (aa_git(root, a2, &o, 30000) == 0)
            for (size_t i = 0; i < o.n; ) { const char *r = o.p + i; size_t L = strlen(r); i += L + 1; if (L) consider(p, root, r, flags); }
    }
    aa_buf_free(&o);
    for (size_t i = 0; i < np; i++) free(pats[i]);
    /* git can report a file both inside a collapsed directory and on its own: keep one */
    if (p->n > 1) qsort(p->v, p->n, sizeof *p->v, item_cmp);
    size_t k = 0;
    for (size_t i = 0; i < p->n; i++) {
        if (k && !strcmp(p->v[k - 1].path, p->v[i].path)) { if (!p->v[i].skip) { p->bytes -= p->v[i].bytes; p->ncopy--; } free(p->v[i].path); continue; }
        p->v[k++] = p->v[i];
    }
    p->n = k;
    return 0;
}

static int mkdirs(char *path) { /* parents of path */
    for (char *s = path + 1; (s = strchr(s, '/')); s++) { *s = 0; if (mkdir(path, 0755) && errno != EEXIST) { *s = '/'; return -1; } *s = '/'; }
    return 0;
}
static int copy_file(const char *from, const char *to, mode_t mode) {
    int in = open(from, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode & 0777);
    if (out < 0) { close(in); return -1; }
    char b[65536]; ssize_t k; int r = 0;
    while ((k = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)k) != k) { r = -1; break; }
    if (k < 0) r = -1;
    close(in); if (close(out)) r = -1;
    return r;
}
int aa_wt_plan_apply(const char *root, const char *dest, const aa_wt_plan *p, aa_buf *err) {
    int fails = 0;
    for (size_t i = 0; i < p->n; i++) {
        const aa_wt_item *it = &p->v[i];
        if (it->skip) continue;
        char from[PATH_MAX], to[PATH_MAX];
        snprintf(from, sizeof from, "%s/%s", root, it->path); snprintf(to, sizeof to, "%s/%s", dest, it->path);
        if (mkdirs(to)) { fails++; continue; }
        if (it->link) {
            char t[PATH_MAX]; ssize_t L = readlink(from, t, sizeof t - 1);
            if (L < 0 || symlink((t[L] = 0, t), to)) fails++;
            continue;
        }
        struct stat st; if (lstat(from, &st) || !S_ISREG(st.st_mode) || copy_file(from, to, st.st_mode)) fails++;
    }
    if (fails && err) aa_buf_printf(err, "%d file(s) could not be copied", fails);
    return fails ? -1 : 0;
}
void aa_wt_plan_free(aa_wt_plan *p) { for (size_t i = 0; i < p->n; i++) free(p->v[i].path); free(p->v); memset(p, 0, sizeof *p); }
