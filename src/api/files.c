/* F072 files of a session's folder: list, read in parts, write, create, rename/move, trash and
 * restore, search and quick open. Every path is resolved and the opened file checked to be inside
 * the folder. Reads come in line-aligned parts so large files open incrementally; text that is
 * not valid UTF-8 is returned as hex and edited by exact byte replacement, so bytes are never
 * re-encoded. Writes are atomic and carry the version they were based on: if the file changed
 * outside, nothing is written and a three-way merge (git merge-file) is offered instead. */
#define _XOPEN_SOURCE 700
#include "cmd_int.h"
#include "platform/digest.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdio.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define READ_MAX (1u << 20)
#define WRITE_MAX (16u << 20)
#define SEARCH_FILE_MAX (8u << 20)

typedef struct { char root[PATH_MAX]; } froot;
static int get_root(aa_host *h, const aa_caller *c, const aj *a, bool write, froot *fr, aa_buf *err) {
    const char *sid = sarg(a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) { aa_buf_puts(err, "session not found"); return E_NOT_FOUND; }
    if (c && c->session_id && strcmp(c->session_id, sid)) { aa_buf_printf(err, "an agent %s files only in its own session's folder", write ? "changes" : "reads"); return E_DENIED; }
    if (!realpath(aj_str(s, "worktree", aj_str(s, "cwd", ".")), fr->root)) { aa_buf_puts(err, "the session's folder is not available"); return E_UNAVAILABLE; }
    return 0;
}
static bool inside(const char *p, const char *root) { size_t L = strlen(root); return !strncmp(p, root, L) && (p[L] == '/' || !p[L]); }
/* any ".git" component (any case): the repository's own data is never a file here */
static bool has_git(const char *p) {
    for (; *p; ) { while (*p == '/') p++; const char *e = strchr(p, '/'); size_t n = e ? (size_t)(e - p) : strlen(p); if (n == 4 && !strncasecmp(p, ".git", 4)) return true; p += n; }
    return false;
}
/* moves without ever replacing what is at `to` */
static int rename_noreplace(const char *from, const char *to) {
#if defined(__APPLE__)
    return renamex_np(from, to, RENAME_EXCL);
#else
    return renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE);
#endif
}
static bool rel_ok(const char *rel) {
    if (!rel || rel[0] == '/' || strlen(rel) > 1024) return false;
    for (const char *p = rel; *p; ) { const char *e = strchr(p, '/'); size_t n = e ? (size_t)(e - p) : strlen(p); if ((n == 2 && !strncmp(p, "..", 2)) || (n == 4 && !strncasecmp(p, ".git", 4))) return false; p += n + (e ? 1 : 0); }
    return true;
}
/* existing path inside root (symlinks resolved); "" rel is the root */
static int resolve(const froot *fr, const char *rel, char out[PATH_MAX]) {
    if (!rel) rel = "";
    if (*rel && !rel_ok(rel)) return -1;
    char want[PATH_MAX]; snprintf(want, sizeof want, "%s%s%s", fr->root, *rel ? "/" : "", rel);
    if (!realpath(want, out) || !inside(out, fr->root)) return -1;
    return has_git(out + strlen(fr->root)) ? -1 : 0; /* links into .git are refused as well */
}
/* a new path: its parent must exist inside root; the name itself must not exist */
static int resolve_new(const froot *fr, const char *rel, char out[PATH_MAX]) {
    if (!rel_ok(rel) || !*rel) return -1;
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s", rel); char *sl = strrchr(tmp, '/'); const char *name = sl ? sl + 1 : tmp; if (sl) *sl = 0;
    if (!*name || !strcmp(name, ".") ) return -1;
    char par[PATH_MAX]; if (resolve(fr, sl ? tmp : "", par)) return -1;
    snprintf(out, PATH_MAX, "%s/%s", par, name);
    struct stat st; return lstat(out, &st) == 0 ? -2 : 0;
}
static void version_of(const struct stat *st, char out[96]) {
#if defined(__APPLE__)
    long long ns = (long long)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#else
    long long ns = (long long)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#endif
    snprintf(out, 96, "%lld-%lld-%llu", (long long)st->st_size, ns, (unsigned long long)st->st_ino);
}
static bool utf8_ok(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n; ) {
        unsigned char c0 = s[i]; size_t k = c0 < 0x80 ? 1 : (c0 >> 5) == 6 ? 2 : (c0 >> 4) == 14 ? 3 : (c0 >> 3) == 30 ? 4 : 0;
        if (!k || i + k > n || (k > 1 && c0 < 0xc2 && k == 2)) return false;
        for (size_t j = 1; j < k; j++) if ((s[i + j] & 0xc0) != 0x80) return false;
        if (k == 3 && ((c0 == 0xe0 && s[i + 1] < 0xa0) || (c0 == 0xed && s[i + 1] >= 0xa0))) return false; /* overlong, or a UTF-16 surrogate */
        if (k == 4 && ((c0 == 0xf0 && s[i + 1] < 0x90) || c0 > 0xf4 || (c0 == 0xf4 && s[i + 1] >= 0x90))) return false; /* overlong, or past U+10FFFF */
        i += k;
    }
    return true;
}
/* reads the whole file (bounded) from an fd checked to be a regular file inside root */
static int open_in(const froot *fr, const char *rel, int flags, char real[PATH_MAX], struct stat *st) {
    if (resolve(fr, rel, real)) return -1;
    int fd = open(real, flags | O_NOFOLLOW | O_CLOEXEC); if (fd < 0) return -1;
    if (fstat(fd, st) || !S_ISREG(st->st_mode)) { close(fd); return -1; }
    return fd;
}
static int slurp(int fd, size_t cap, aa_buf *b) { char buf[65536]; ssize_t k; while ((k = read(fd, buf, sizeof buf)) > 0) { if (b->n + (size_t)k > cap) return -1; aa_buf_put(b, buf, (size_t)k); } return k < 0 ? -1 : 0; }

CMD(c_files_list) {
    froot fr; int r = get_root(h, c, a, false, &fr, err); if (r) return r;
    char p[PATH_MAX]; if (resolve(&fr, sarg(a, "path"), p)) FAIL(E_NOT_FOUND, "no folder %s here", sarg(a, "path") ? sarg(a, "path") : "");
    DIR *d = opendir(p); if (!d) FAIL(E_INVALID, "not a folder");
    jw_key(w, "entries"); jw_arr(w); struct dirent *e; int n = 0;
    while ((e = readdir(d)) && n < 5000) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, ".git")) continue;
        char f[PATH_MAX]; snprintf(f, sizeof f, "%s/%s", p, e->d_name); struct stat st; if (lstat(f, &st)) continue;
        jw_obj(w); jw_kstr(w, "name", e->d_name); jw_kstr(w, "type", S_ISDIR(st.st_mode) ? "folder" : S_ISLNK(st.st_mode) ? "link" : S_ISREG(st.st_mode) ? "file" : "other");
        if (S_ISREG(st.st_mode)) jw_kint(w, "size", (long long)st.st_size);
        jw_end_obj(w); n++;
    }
    closedir(d); jw_end_arr(w);
    return 0;
}
CMD(c_files_read) {
    froot fr; int r = get_root(h, c, a, false, &fr, err); if (r) return r;
    char real[PATH_MAX]; struct stat st; int fd = open_in(&fr, sarg(a, "path"), O_RDONLY, real, &st);
    if (fd < 0) FAIL(E_NOT_FOUND, "no file %s here", sarg(a, "path") ? sarg(a, "path") : "");
    long long off = AJ_INT(long long, a, "offset", 0), lim = AJ_INT(long long, a, "limit", 256 * 1024);
    if (off < 0 || off > (long long)st.st_size) off = (long long)st.st_size;
    if (lim < 1) lim = 1;
    if (lim > READ_MAX) lim = READ_MAX;
    size_t want = (size_t)lim; char *buf = malloc(want + 1); ssize_t got = buf ? pread(fd, buf, want, (off_t)off) : -1; close(fd);
    if (got < 0) { free(buf); FAIL(E_INTERNAL, "read failed"); }
    size_t n = (size_t)got; bool eof = (long long)n + off >= (long long)st.st_size;
    if (!eof) { size_t k = n; while (k && buf[k - 1] != '\n') k--; if (k) n = k; } /* whole lines, unless one line is longer than the part */
    char ver[96]; version_of(&st, ver);
    jw_kstr(w, "version", ver); jw_kint(w, "size", (long long)st.st_size); jw_kint(w, "offset", off); jw_kint(w, "next_offset", off + (long long)n); jw_kbool(w, "eof", off + (long long)n >= (long long)st.st_size);
    if (memchr(buf, 0, n) || !utf8_ok((const unsigned char *)buf, n)) { /* exact bytes, never re-encoded */
        jw_kstr(w, "encoding", memchr(buf, 0, n) ? "binary" : "not-utf8");
        aa_buf hx = {0}; for (size_t i = 0; i < n; i++) aa_buf_printf(&hx, "%02x", (unsigned char)buf[i]); jw_kstr(w, "hex", aa_buf_cstr(&hx)); aa_buf_free(&hx);
    } else { jw_kstr(w, "encoding", "utf-8"); jw_key(w, "text"); jw_strn(w, buf, n); }
    free(buf);
    return 0;
}
/* replaces the file at `real` through its folder's descriptor, checked to be inside root; the
 * target must still be a regular file at version `ver` right before the swap */
static int write_atomic(const froot *fr, const char *real, const char *ver, const void *p, size_t n, mode_t mode) {
    char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", real); char *sl = strrchr(dir, '/'); if (!sl) return -1; *sl = 0; const char *base = sl + 1;
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); if (dfd < 0) return -1;
    char at[PATH_MAX]; if (!cmd_fd_path(dfd, at) || !inside(at, fr->root) || has_git(at + strlen(fr->root))) { close(dfd); return -1; }
    char tmp[64]; int fd = -1;
    for (int i = 0; i < 16 && fd < 0; i++) { unsigned char rb[6]; aa_random(rb, sizeof rb); snprintf(tmp, sizeof tmp, ".aer-%02x%02x%02x%02x%02x%02x", rb[0], rb[1], rb[2], rb[3], rb[4], rb[5]);
        fd = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600); }
    if (fd < 0) { close(dfd); return -1; }
    bool ok = (n == 0 || write(fd, p, n) == (ssize_t)n) && fsync(fd) == 0; fchmod(fd, mode & 07777); close(fd);
    struct stat st; char now[96] = "";
    if (ok && (fstatat(dfd, base, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode))) ok = false;
    if (ok && ver) { version_of(&st, now); if (strcmp(now, ver)) ok = false; }
    if (!ok || renameat(dfd, tmp, dfd, base)) { unlinkat(dfd, tmp, 0); close(dfd); return -1; }
    close(dfd); return 0;
}
/* the file changed since base_version: offer git merge-file of (current, base, mine) */
static void offer_merge(const froot *fr, const char *cur_real, const char *base, const char *mine, aa_jw *w) {
    char b[PATH_MAX], m[PATH_MAX], cpy[PATH_MAX]; snprintf(b, sizeof b, "%s/.aer-merge-base-XXXXXX", fr->root); snprintf(m, sizeof m, "%s/.aer-merge-mine-XXXXXX", fr->root); snprintf(cpy, sizeof cpy, "%s/.aer-merge-cur-XXXXXX", fr->root);
    int fb = mkstemp(b), fm = mkstemp(m), fc = mkstemp(cpy);
    aa_buf cur = {0}; int fd = open(cur_real, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); if (fd >= 0) { slurp(fd, WRITE_MAX, &cur); close(fd); }
    bool ok = fb >= 0 && fm >= 0 && fc >= 0 && write(fb, base, strlen(base)) >= 0 && write(fm, mine, strlen(mine)) >= 0 && write(fc, cur.p ? cur.p : "", cur.n) >= 0;
    if (fb >= 0) close(fb);
    if (fm >= 0) close(fm);
    if (fc >= 0) close(fc);
    if (ok) {
        aa_buf o = {0}; const char *args[] = { "merge-file", "-p", "-L", "theirs (on disk)", "-L", "base", "-L", "yours", cpy, b, m, NULL };
        int rc = aa_git(fr->root, args, &o, 10000);
        jw_kbool(w, "merge_clean", rc == 0); jw_key(w, "merged"); jw_strn(w, o.p ? o.p : "", o.n); aa_buf_free(&o);
    }
    unlink(b); unlink(m); unlink(cpy); aa_buf_free(&cur);
}
CMD(c_files_write) {
    froot fr; int r = get_root(h, c, a, true, &fr, err); if (r) return r;
    const char *rel = sarg(a, "path"), *text = sarg(a, "text"), *base = sarg(a, "base_version");
    if (!text) FAIL(E_INVALID, "text is required");
    if (strlen(text) > WRITE_MAX) FAIL(E_INVALID, "over %u bytes", WRITE_MAX);
    char real[PATH_MAX]; struct stat st; int fd = open_in(&fr, rel, O_RDONLY, real, &st);
    if (fd < 0) FAIL(E_NOT_FOUND, "no file %s here (files.create makes new ones)", rel ? rel : "");
    close(fd);
    char ver[96]; version_of(&st, ver);
    if (!base) FAIL(E_INVALID, "base_version is required (from files.read)");
    if (strcmp(base, ver)) {
        jw_kbool(w, "written", false); jw_kstr(w, "conflict", "the file changed outside since you opened it"); jw_kstr(w, "version", ver);
        if (sarg(a, "base_text")) offer_merge(&fr, real, sarg(a, "base_text"), text, w);
        return 0;
    }
    if (write_atomic(&fr, real, ver, text, strlen(text), st.st_mode)) FAIL(E_CONFLICT, "could not write %s (it changed or moved while saving); read it again", rel);
    struct stat st2; stat(real, &st2); version_of(&st2, ver);
    jw_kbool(w, "written", true); jw_kstr(w, "version", ver);
    return 0;
}
/* exact byte replacement: for any file, including ones that are not UTF-8 */
CMD(c_files_replace) {
    froot fr; int r = get_root(h, c, a, true, &fr, err); if (r) return r;
    const char *rel = sarg(a, "path"), *find = sarg(a, "find"), *with = sarg(a, "replace"), *base = sarg(a, "base_version");
    if (!find || !*find || !with || !base) FAIL(E_INVALID, "find, replace and base_version are required");
    char real[PATH_MAX]; struct stat st; int fd = open_in(&fr, rel, O_RDONLY, real, &st);
    if (fd < 0) FAIL(E_NOT_FOUND, "no file %s here", rel ? rel : "");
    char ver[96]; version_of(&st, ver);
    if (strcmp(base, ver)) { close(fd); jw_kbool(w, "written", false); jw_kstr(w, "conflict", "the file changed outside since you opened it"); jw_kstr(w, "version", ver); return 0; }
    aa_buf b = {0}; if (slurp(fd, WRITE_MAX, &b)) { close(fd); aa_buf_free(&b); FAIL(E_INVALID, "over %u bytes", WRITE_MAX); } close(fd);
    size_t fl = strlen(find), wl = strlen(with); aa_buf o = {0}; int n = 0; size_t i = 0, last = 0;
    while (i + fl <= b.n) { if (!memcmp(b.p + i, find, fl)) { aa_buf_put(&o, b.p + last, i - last); aa_buf_put(&o, with, wl); i += fl; last = i; n++; } else i++; }
    aa_buf_put(&o, b.p ? b.p + last : "", b.n - last);
    int wr = n ? write_atomic(&fr, real, ver, o.p ? o.p : "", o.n, st.st_mode) : 0; aa_buf_free(&b); aa_buf_free(&o);
    if (wr) FAIL(E_INTERNAL, "could not write %s", rel);
    struct stat st2; stat(real, &st2); version_of(&st2, ver);
    jw_kint(w, "replaced", n); jw_kbool(w, "written", n > 0); jw_kstr(w, "version", ver);
    return 0;
}
CMD(c_files_create) {
    froot fr; int r = get_root(h, c, a, true, &fr, err); if (r) return r;
    char p[PATH_MAX]; int rr = resolve_new(&fr, sarg(a, "path"), p);
    if (rr == -2) FAIL(E_CONFLICT, "%s already exists", sarg(a, "path"));
    if (rr) FAIL(E_INVALID, "path must be a new name inside an existing folder of the session");
    if (aj_bool(a, "folder", false)) { if (mkdir(p, 0755)) FAIL(E_INTERNAL, "could not create the folder"); }
    else { int fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644); if (fd < 0) FAIL(E_INTERNAL, "could not create the file");
           const char *t = sarg(a, "text"); bool ok = !t || write(fd, t, strlen(t)) == (ssize_t)strlen(t); close(fd); if (!ok) FAIL(E_INTERNAL, "could not write"); }
    jw_kbool(w, "created", true);
    return 0;
}
CMD(c_files_rename) {
    froot fr; int r = get_root(h, c, a, true, &fr, err); if (r) return r;
    char from[PATH_MAX], to[PATH_MAX];
    if (!sarg(a, "path") || !*sarg(a, "path") || resolve(&fr, sarg(a, "path"), from) || !strcmp(from, fr.root)) FAIL(E_NOT_FOUND, "no %s here", sarg(a, "path") ? sarg(a, "path") : "");
    { /* the entry itself, not where a link points */
        char par[PATH_MAX]; snprintf(par, sizeof par, "%s", sarg(a, "path")); char *sl = strrchr(par, '/'); const char *nm = sl ? sl + 1 : par; if (sl) *sl = 0;
        char rp[PATH_MAX]; if (resolve(&fr, sl ? par : "", rp)) FAIL(E_NOT_FOUND, "no %s here", sarg(a, "path")); snprintf(from, sizeof from, "%s/%s", rp, nm);
    }
    int rr = resolve_new(&fr, sarg(a, "to"), to);
    if (rr == -2) FAIL(E_CONFLICT, "%s already exists; nothing was overwritten", sarg(a, "to"));
    if (rr) FAIL(E_INVALID, "to must be a new name inside an existing folder of the session");
    if (inside(to, from)) FAIL(E_INVALID, "a folder cannot move into itself");
    if (has_git(from + strlen(fr.root))) FAIL(E_DENIED, "the repository's .git is not moved here");
    if (rename_noreplace(from, to)) FAIL(errno == EEXIST ? E_CONFLICT : E_INTERNAL, "could not move: %s", strerror(errno));
    jw_kbool(w, "moved", true);
    return 0;
}
CMD(c_files_trash) {
    froot fr; int r = get_root(h, c, a, true, &fr, err); if (r) return r;
    const char *rel = sarg(a, "path"); char from[PATH_MAX];
    if (!rel || !*rel || !rel_ok(rel)) FAIL(E_INVALID, "path is required");
    { char par[PATH_MAX]; snprintf(par, sizeof par, "%s", rel); char *sl = strrchr(par, '/'); const char *nm = sl ? sl + 1 : par; if (sl) *sl = 0;
      char rp[PATH_MAX]; if (resolve(&fr, sl ? par : "", rp)) FAIL(E_NOT_FOUND, "no %s here", rel); snprintf(from, sizeof from, "%s/%s", rp, nm);
      struct stat st; if (lstat(from, &st) || has_git(from + strlen(fr.root))) FAIL(E_NOT_FOUND, "no %s here", rel); }
    char id[48]; aa_host_new_id(h, "tr", id);
    char t[PATH_MAX]; snprintf(t, sizeof t, "%s/trash", aa_host_dir(h)); mkdir(t, 0700); snprintf(t, sizeof t, "%s/trash/%s", aa_host_dir(h), id); mkdir(t, 0700);
    const char *base = strrchr(from, '/') + 1; char dest[PATH_MAX]; snprintf(dest, sizeof dest, "%s/%s", t, base);
    if (rename(from, dest)) { rmdir(t); FAIL(E_UNAVAILABLE, "could not move it to the trash (%s); nothing was deleted", strerror(errno)); }
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "from", from); aj_set_str(x, "at", dest); aj_set_str(x, "session", sarg(a, "session_id")); aj_set_num(x, "when", (double)aa_now_ms());
    char k[80]; snprintf(k, sizeof k, "trash:%s", id); aa_host_put(h, AC_COLL_SETTINGS, k, x);
    jw_kstr(w, "trash_id", id);
    return 0;
}
CMD(c_files_restore) {
    froot fr; int r = get_root(h, c, a, true, &fr, err); if (r) return r;
    char k[80]; snprintf(k, sizeof k, "trash:%s", sarg(a, "trash_id") ? sarg(a, "trash_id") : ""); const aj *x = obj_get(h, AC_COLL_SETTINGS, k);
    if (!x || strcmp(aj_str(x, "session", ""), sarg(a, "session_id"))) FAIL(E_NOT_FOUND, "nothing in the trash with that id");
    char from[PATH_MAX], at[PATH_MAX]; snprintf(from, sizeof from, "%s", aj_str(x, "from", "")); snprintf(at, sizeof at, "%s", aj_str(x, "at", ""));
    { /* the folder it goes back into must still be a real folder inside this session's folder */
        char par[PATH_MAX], rp[PATH_MAX]; snprintf(par, sizeof par, "%s", from); char *ps = strrchr(par, '/'); if (!ps) FAIL(E_DENIED, "bad trash entry"); *ps = 0;
        if (!realpath(par, rp) || strcmp(rp, par) || !inside(rp, fr.root) || has_git(rp + strlen(fr.root))) FAIL(E_DENIED, "the folder it came from is gone or now points elsewhere; nothing was restored");
    }
    if (rename_noreplace(at, from)) FAIL(errno == EEXIST ? E_CONFLICT : E_INTERNAL, "could not restore: %s", errno == EEXIST ? "something new is there; move it first" : strerror(errno));
    char *sl = strrchr(at, '/'); if (sl) { *sl = 0; rmdir(at); }
    aa_host_del(h, AC_COLL_SETTINGS, k); jw_kbool(w, "restored", true);
    return 0;
}

/* walking the folder for search and quick open: skips .git and the person's excludes */
typedef struct { const froot *fr; const aj *ex; int files; } walk;
static bool excluded(const walk *wk, const char *rel, const char *name) {
    for (const aj *x = wk->ex ? wk->ex->child : NULL; x; x = x->next) if (x->s && (!fnmatch(x->s, rel, 0) || !fnmatch(x->s, name, 0))) return true;
    return false;
}
typedef void (*visit_fn)(void *ctx, const char *rel, const char *full, const struct stat *st);
static void walk_dir(walk *wk, const char *rel, visit_fn fn, void *ctx, int depth) {
    if (depth > 32 || wk->files > 200000) return;
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s%s%s", wk->fr->root, *rel ? "/" : "", rel);
    DIR *d = opendir(p); if (!d) return; struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, ".git")) continue;
        char r2[PATH_MAX], f[PATH_MAX]; snprintf(r2, sizeof r2, "%s%s%s", rel, *rel ? "/" : "", e->d_name); snprintf(f, sizeof f, "%s/%s", p, e->d_name);
        if (excluded(wk, r2, e->d_name)) continue;
        struct stat st; if (lstat(f, &st)) continue; /* links are not followed */
        if (S_ISDIR(st.st_mode)) walk_dir(wk, r2, fn, ctx, depth + 1);
        else if (S_ISREG(st.st_mode)) { wk->files++; fn(ctx, r2, f, &st); }
    }
    closedir(d);
}
typedef struct { const char *q; aa_jw *w; int hits, max; } sctx;
static void search_one(void *cx, const char *rel, const char *full, const struct stat *st) {
    sctx *s = cx; if (s->hits >= s->max || st->st_size > SEARCH_FILE_MAX) return;
    int fd = open(full, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); if (fd < 0) return;
    aa_buf b = {0}; bool ok = !slurp(fd, SEARCH_FILE_MAX, &b); close(fd);
    if (!ok || !b.n || memchr(b.p, 0, b.n < 8192 ? b.n : 8192)) { aa_buf_free(&b); return; }
    long ln = 1; size_t ql = strlen(s->q);
    for (size_t i = 0, ls = 0; i <= b.n && s->hits < s->max; i++) if (i == b.n || b.p[i] == '\n') {
        size_t L = i - ls; const char *line = b.p + ls;
        for (size_t j = 0; j + ql <= L; j++) if (!memcmp(line + j, s->q, ql)) {
            jw_obj(s->w); jw_kstr(s->w, "path", rel); jw_kint(s->w, "line", ln); jw_kint(s->w, "column", (long long)j + 1); jw_key(s->w, "text"); jw_strn(s->w, line, L > 300 ? 300 : L); jw_end_obj(s->w); s->hits++; break;
        }
        ln++; ls = i + 1;
    }
    aa_buf_free(&b);
}
CMD(c_files_search) {
    froot fr; int r = get_root(h, c, a, false, &fr, err); if (r) return r;
    const char *q = sarg(a, "query"); if (!q || !*q) FAIL(E_INVALID, "query is required");
    walk wk = { &fr, aj_get(a, "exclude"), 0 }; sctx s = { q, w, 0, AJ_INT(int, a, "max", 200) }; if (s.max < 1 || s.max > 2000) s.max = 200;
    jw_key(w, "matches"); jw_arr(w); walk_dir(&wk, "", search_one, &s, 0); jw_end_arr(w);
    jw_kint(w, "files_searched", wk.files); jw_kbool(w, "truncated", s.hits >= s.max);
    return 0;
}
typedef struct { const char *q; char (*best)[PATH_MAX]; int *score; int n, cap; } qctx;
static int fuzzy(const char *q, const char *p) { /* subsequence; higher for consecutive and basename hits; -1 no match */
    int sc = 0, run = 0; const char *base = strrchr(p, '/'); base = base ? base + 1 : p;
    for (; *q; q++) { const char *f = p; while (*f && (*f | 32) != (*q | 32)) { f++; run = 0; } if (!*f) return -1; sc += 1 + run * 2 + (f >= base ? 1 : 0); run++; p = f + 1; }
    return sc * 100 - (int)strlen(base);
}
static void qo_one(void *cx, const char *rel, const char *full, const struct stat *st) {
    (void)full; (void)st; qctx *q = cx; int sc = fuzzy(q->q, rel); if (sc < 0) return;
    int i;
    if (q->n == q->cap) { if (sc <= q->score[q->cap - 1]) return; i = q->cap - 1; } else i = q->n++;
    while (i > 0 && q->score[i - 1] < sc) { q->score[i] = q->score[i - 1]; memcpy(q->best[i], q->best[i - 1], PATH_MAX); i--; }
    q->score[i] = sc; snprintf(q->best[i], PATH_MAX, "%s", rel);
}
CMD(c_files_quick_open) {
    froot fr; int r = get_root(h, c, a, false, &fr, err); if (r) return r;
    const char *q = sarg(a, "query"); if (!q || !*q) FAIL(E_INVALID, "query is required");
    enum { CAP = 50 }; static char best[CAP][PATH_MAX]; static int score[CAP];
    walk wk = { &fr, aj_get(a, "exclude"), 0 }; qctx qc = { q, best, score, 0, CAP };
    walk_dir(&wk, "", qo_one, &qc, 0);
    jw_key(w, "files"); jw_arr(w); for (int i = 0; i < qc.n; i++) jw_str(w, best[i]); jw_end_arr(w);
    return 0;
}

/* F073 previews. Nothing here runs document code or fetches anything: active content is removed
 * (HTML), refused (SVG, PDF actions), and every remote reference is listed, not loaded. */
static bool has_ci(const char *s, size_t n, const char *needle) {
    size_t k = strlen(needle);
    for (size_t i = 0; i + k <= n; i++) if (!strncasecmp(s + i, needle, k)) return true;
    return false;
}
static void remote_refs(aa_jw *w, const char *s, size_t n) { /* src=/href=/url( pointing off the machine */
    jw_key(w, "remote_blocked"); jw_arr(w); int seen = 0;
    for (size_t i = 0; i + 8 < n && seen < 50; i++) {
        if (strncasecmp(s + i, "http://", 7) && strncasecmp(s + i, "https://", 8) && strncmp(s + i, "//", 2)) continue;
        if (!strncmp(s + i, "//", 2) && i && s[i - 1] != '"' && s[i - 1] != '\'' && s[i - 1] != '(') continue;
        size_t e = i; while (e < n && !strchr("\"'() <>\n\t", s[e])) e++;
        jw_strn(w, s + i, e - i < 300 ? e - i : 300); seen++; i = e;
    }
    jw_end_arr(w);
}
static void html_text(aa_jw *w, const char *s, size_t n) {
    static const char *const drop[] = { "script", "style", "iframe", "object", "embed", "template", NULL };
    aa_buf t = {0}; int dropped = 0, handlers = 0, jsurl = 0, forms = 0;
    for (size_t i = 0; i < n;) {
        if (s[i] != '<') { if (t.n < 256 * 1024) aa_buf_putc(&t, s[i]); i++; continue; }
        size_t e = i; bool q1 = false, q2 = false;
        while (e < n && (s[e] != '>' || q1 || q2)) { if (s[e] == '\'' && !q2) q1 = !q1; else if (s[e] == '"' && !q1) q2 = !q2; e++; }
        const char *tag = s + i + 1; size_t tl = e - i - 1;
        for (size_t k = 0; k + 3 < tl; k++) if ((tag[k] == ' ' || tag[k] == '\t' || tag[k] == '\n' || tag[k] == '/') && (tag[k + 1] | 32) == 'o' && (tag[k + 2] | 32) == 'n' && isalpha((unsigned char)tag[k + 3])) handlers++;
        if (has_ci(tag, tl, "javascript:")) jsurl++;
        if (tl >= 4 && !strncasecmp(tag, "form", 4)) forms++;
        bool done = false;
        for (int d = 0; drop[d] && !done; d++) {
            size_t dl = strlen(drop[d]);
            if (tl >= dl && !strncasecmp(tag, drop[d], dl) && !isalnum((unsigned char)tag[dl])) { /* skip to its closing tag */
                dropped++; char close[24]; snprintf(close, sizeof close, "</%s", drop[d]);
                size_t j = e; while (j + strlen(close) <= n && strncasecmp(s + j, close, strlen(close))) j++;
                while (j < n && s[j] != '>') j++;
                i = j < n ? j + 1 : n; done = true;
            }
        }
        if (done) continue;
        if (tl && (!strncasecmp(tag, "p", 1) || !strncasecmp(tag, "br", 2) || !strncasecmp(tag, "/p", 2) || !strncasecmp(tag, "li", 2) || (tag[0] == 'h' && isdigit((unsigned char)tag[1])) || !strncasecmp(tag, "div", 3))) aa_buf_putc(&t, '\n');
        i = e < n ? e + 1 : n;
    }
    jw_key(w, "text"); jw_strn(w, t.p ? t.p : "", t.n);
    jw_key(w, "removed"); jw_obj(w); jw_kint(w, "active_elements", dropped); jw_kint(w, "event_handlers", handlers); jw_kint(w, "javascript_urls", jsurl); jw_kint(w, "forms", forms); jw_end_obj(w);
    aa_buf_free(&t);
}
static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
CMD(c_files_preview) {
    froot fr; int r = get_root(h, c, a, false, &fr, err); if (r) return r;
    char real[PATH_MAX]; struct stat st; int fd = open_in(&fr, sarg(a, "path"), O_RDONLY, real, &st);
    if (fd < 0) FAIL(E_NOT_FOUND, "no file %s here", sarg(a, "path") ? sarg(a, "path") : "");
    if (st.st_size > (8 << 20)) { close(fd); FAIL(E_INVALID, "previews stop at 8 MiB"); }
    size_t n = (size_t)st.st_size; unsigned char *b = malloc(n + 1); ssize_t got = b ? pread(fd, b, n, 0) : -1; close(fd);
    if (got != (ssize_t)n) { free(b); FAIL(E_INTERNAL, "read failed"); }
    b[n] = 0; const char *s = (const char *)b; const char *ext = strrchr(real, '.'); ext = ext ? ext + 1 : "";
    jw_kint(w, "size", (long long)n);
    if (n >= 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8)) {
        jw_kstr(w, "kind", "image"); jw_kstr(w, "format", "png");
        if (n >= 24) { jw_kint(w, "width", be32(b + 16)); jw_kint(w, "height", be32(b + 20)); }
    } else if (n >= 6 && (!memcmp(b, "GIF87a", 6) || !memcmp(b, "GIF89a", 6))) {
        jw_kstr(w, "kind", "image"); jw_kstr(w, "format", "gif");
        if (n >= 10) { jw_kint(w, "width", b[6] | b[7] << 8); jw_kint(w, "height", b[8] | b[9] << 8); }
    } else if (n >= 3 && b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff) {
        jw_kstr(w, "kind", "image"); jw_kstr(w, "format", "jpeg");
        for (size_t i = 2; i + 9 < n;) { /* walk markers to the first start-of-frame */
            if (b[i] != 0xff) break;
            unsigned m = b[i + 1]; size_t len = (size_t)(b[i + 2] << 8 | b[i + 3]);
            if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) { jw_kint(w, "height", b[i + 5] << 8 | b[i + 6]); jw_kint(w, "width", b[i + 7] << 8 | b[i + 8]); break; }
            if (len < 2) break;
            i += 2 + len;
        }
    } else if (n >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4)) {
        jw_kstr(w, "kind", "image"); jw_kstr(w, "format", "webp");
    } else if (n >= 5 && !memcmp(b, "%PDF-", 5)) {
        jw_kstr(w, "kind", "pdf"); jw_key(w, "version"); jw_strn(w, s + 5, n >= 8 ? 3 : n - 5);
        int pages = 0; for (size_t i = 0; i + 10 < n; i++) if (!memcmp(b + i, "/Type", 5)) { size_t j = i + 5; while (j < n && (b[j] == ' ' || b[j] == '/')) j++; if (j + 4 <= n && !memcmp(b + j, "Page", 4) && (j + 4 == n || b[j + 4] != 's')) pages++; }
        jw_kint(w, "pages", pages);
        bool act = has_ci(s, n, "/JavaScript") || has_ci(s, n, "/JS") || has_ci(s, n, "/Launch") || has_ci(s, n, "/OpenAction") || has_ci(s, n, "/SubmitForm") || has_ci(s, n, "/EmbeddedFile");
        jw_kbool(w, "active_content", act);
        jw_kstr(w, "renderer", "native"); jw_kstr(w, "needs", "pages are drawn by the platform's own PDF viewer (PDFKit on Apple systems) with scripts, actions, forms and links off; this host does not rasterise PDFs");
    } else if (!strcasecmp(ext, "svg") || (has_ci(s, n < 512 ? n : 512, "<svg") && !has_ci(s, n < 512 ? n : 512, "<html"))) {
        jw_kstr(w, "kind", "image"); jw_kstr(w, "format", "svg");
        /* refuse anything that could carry or smuggle code: no XML parser here, so err on the side of refusing */
        static const char *const bad[] = { "script", "javascript", "foreignobject", "<!doctype", "<!entity", "&#", "<iframe", "<embed", "<object", "<animate", "<set", "<handler", "<listener", "data:text", "xml-stylesheet", NULL };
        bool act = !utf8_ok(b, n) || memchr(b, 0, n);
        for (int k = 0; bad[k] && !act; k++) if (has_ci(s, n, bad[k])) act = true;
        for (size_t i = 0; i + 3 < n && !act; i++) if (strchr(" \t\n\r\f/\"'", s[i]) && (s[i + 1] | 32) == 'o' && (s[i + 2] | 32) == 'n' && isalpha((unsigned char)s[i + 3])) act = true;
        jw_kstr(w, "draw_as", "an image only (scripts and network off), never as a document");
        jw_kbool(w, "active_content", act);
        if (act) jw_kstr(w, "refused", "this SVG carries scripts, event handlers or embedded HTML; it is not drawn");
        remote_refs(w, s, n);
    } else if (memchr(b, 0, n) || !utf8_ok(b, n)) {
        jw_kstr(w, "kind", "unsupported"); jw_kstr(w, "needs", "a viewer for this binary format; open it in its own application");
    } else if (!strcasecmp(ext, "html") || !strcasecmp(ext, "htm") || has_ci(s, n < 512 ? n : 512, "<!doctype html") || has_ci(s, n < 512 ? n : 512, "<html")) {
        jw_kstr(w, "kind", "html"); jw_kstr(w, "render", "text with scripts, frames, styles, handlers and forms removed; nothing remote is loaded");
        html_text(w, s, n); remote_refs(w, s, n);
    } else if (!strcasecmp(ext, "mmd") || !strcasecmp(ext, "mermaid")) {
        jw_kstr(w, "kind", "mermaid"); jw_kstr(w, "source", s);
        jw_kstr(w, "needs", "a Mermaid layout engine, which aer does not bundle (it is JavaScript); the diagram is shown as its source");
    } else if (!strcasecmp(ext, "md") || !strcasecmp(ext, "markdown")) {
        jw_kstr(w, "kind", "markdown");
        aj *bl = cmd_md_to_blocks(h, s); int diagrams = 0;
        for (size_t i = 0; i < bl->len; i++) { aj *x = aj_at(bl, i); if (!strcmp(aj_str(x, "lang", ""), "mermaid")) { aj_set_str(x, "renderer", "source"); diagrams++; } }
        jw_key(w, "blocks"); jw_value(w, bl); aj_free(bl);
        if (diagrams) jw_kstr(w, "needs", "Mermaid diagrams need a Mermaid layout engine, which aer does not bundle (it is JavaScript); they are shown as source");
        jw_kbool(w, "html_inline_removed", has_ci(s, n, "<script") || has_ci(s, n, "<iframe"));
        remote_refs(w, s, n);
    } else { jw_kstr(w, "kind", "text"); jw_key(w, "text"); jw_strn(w, s, n < 256 * 1024 ? n : 256 * 1024); }
    free(b);
    return 0;
}
