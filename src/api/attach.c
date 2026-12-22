/* F025 attachments for session.send: up to 16 files (whole or a line range), images by path, and
 * quoted selections. Sizes are checked with stat before anything is read; nothing is cut silently
 * (over a limit is an error, not a truncation); paths must stay inside the session's folder;
 * uploads of raw data are refused (paste and drop arrive as files on the host). */
#include "cmd_int.h"
#include <limits.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_ATT 16
#define TEXT_MAX (256u << 10)    /* one text file, inlined */
#define TOTAL_MAX (1u << 20)     /* all inlined text together */
#define SCAN_MAX (16u << 20)     /* a file read for a line range */
#define IMAGE_MAX (20u << 20)
#define QUOTE_MAX (16u << 10)
#define TICKS "````````````````"

static bool is_image(const char *p) {
    const char *e = strrchr(p, '.'); if (!e) return false;
    static const char *const x[] = { ".png", ".jpg", ".jpeg", ".gif", ".webp", NULL };
    for (int i = 0; x[i]; i++) { size_t L = strlen(x[i]); if (strlen(e) == L) { bool eq = true; for (size_t k = 0; k < L; k++) if ((e[k] | 32) != x[i][k]) eq = false; if (eq) return true; } }
    return false;
}
static bool inside(const char *p, const char *root) { size_t L = strlen(root); return !strncmp(p, root, L) && (p[L] == '/' || !p[L]); }
/* where an open descriptor really points (after any race on the path) */
bool cmd_fd_path(int fd, char out[PATH_MAX]) {
#ifdef F_GETPATH
    return fcntl(fd, F_GETPATH, out) == 0;
#else
    char l[64]; snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    ssize_t k = readlink(l, out, PATH_MAX - 1); if (k <= 0) return false; out[k] = 0; return true;
#endif
}
/* open a regular file and prove the opened file is inside root; -1 on any doubt (same answer for
 * "missing" and "outside", so it tells nothing about files elsewhere) */
static int open_inside(const char *root, const char *want, struct stat *st, char real[PATH_MAX]) {
    if (!realpath(want, real) || !inside(real, root)) return -1;
    int fd = open(real, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    char at[PATH_MAX];
    if (fstat(fd, st) || !S_ISREG(st->st_mode) || !cmd_fd_path(fd, at) || !inside(at, root)) { close(fd); return -1; }
    return fd;
}

/* builds the text to append to the prompt; with pv set, writes a preview array instead of failing late */
int cmd_attachments(aa_host *h, const aa_caller *c, const aj *sess, const aj *list, aa_buf *out, aa_jw *pv, aa_buf *err) {
    (void)h; (void)c;
    if (!list) return 0;
    if (list->t != AJ_ARR || list->len > MAX_ATT) { aa_buf_printf(err, "attachments: up to %d entries", MAX_ATT); return E_INVALID; }
    char root[PATH_MAX]; if (!realpath(aj_str(sess, "cwd", "."), root)) { aa_buf_puts(err, "the session's folder is not available"); return E_UNAVAILABLE; }
    size_t total = 0; int i = 0;
    if (pv) { jw_key(pv, "attachments"); jw_arr(pv); }
    for (const aj *x = list->child; x; x = x->next, i++) {
        if (x->t != AJ_OBJ) { aa_buf_printf(err, "attachments[%d]: an object {path, lines} or {quote}", i); return E_INVALID; }
        if (aj_get(x, "data") || aj_get(x, "content")) { aa_buf_printf(err, "attachments[%d]: uploading raw data is not supported; attach a file on the host by path", i); return E_INVALID; }
        if (sarg(x, "quote")) {
            const char *q = sarg(x, "quote"); size_t L = strlen(q);
            if (L > QUOTE_MAX) { aa_buf_printf(err, "attachments[%d]: quote is %zu bytes, over %u; shorten it (nothing is cut for you)", i, L, QUOTE_MAX); return E_INVALID; }
            total += L; if (total > TOTAL_MAX) { aa_buf_printf(err, "attachments: over %u bytes together", TOTAL_MAX); return E_INVALID; }
            aa_buf_printf(out, "\n\nQuoted%s%s:\n", sarg(x, "source") ? " from " : "", sarg(x, "source") ? sarg(x, "source") : "");
            for (const char *p = q; *p; ) { const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p); aa_buf_printf(out, "> %.*s\n", (int)n, p); p += n + (e ? 1 : 0); }
            if (pv) { jw_obj(pv); jw_kstr(pv, "kind", "quote"); jw_kint(pv, "bytes", (long long)L); jw_kstr(pv, "destination", "inline in the message"); jw_end_obj(pv); }
            continue;
        }
        const char *rel = sarg(x, "path");
        if (!rel || !*rel) { aa_buf_printf(err, "attachments[%d]: path or quote is required", i); return E_INVALID; }
        char want[PATH_MAX], real[PATH_MAX];
        if (rel[0] == '/') snprintf(want, sizeof want, "%s", rel); else snprintf(want, sizeof want, "%s/%s", root, rel);
        struct stat st; int fd = open_inside(root, want, &st, real);
        if (fd < 0) { aa_buf_printf(err, "attachments[%d]: %s is not a file inside the session's folder", i, rel); return E_DENIED; }
        const char *shown = real + strlen(root) + (real[strlen(root)] == '/');
        if (is_image(real)) {
            close(fd);
            if ((uint64_t)st.st_size > IMAGE_MAX) { aa_buf_printf(err, "attachments[%d]: %s is %lld bytes, over the %u-byte image limit", i, rel, (long long)st.st_size, IMAGE_MAX); return E_INVALID; }
            aa_buf_printf(out, "\n\nAttached image (read it from this path): %s\n", real);
            if (pv) { jw_obj(pv); jw_kstr(pv, "kind", "image"); jw_kstr(pv, "path", shown); jw_kint(pv, "bytes", (long long)st.st_size); jw_kstr(pv, "destination", "path given to the agent, which reads it on this computer"); jw_end_obj(pv); }
            continue;
        }
        long a1 = 0, a2 = 0; const char *lines = sarg(x, "lines");
        if (lines) { char *e; a1 = strtol(lines, &e, 10); a2 = *e == '-' ? strtol(e + 1, NULL, 10) : a1; if (a1 < 1 || a2 < a1) { aa_buf_printf(err, "attachments[%d]: lines is N or N-M", i); return E_INVALID; } }
        uint64_t cap = lines ? SCAN_MAX : TEXT_MAX;
        if ((uint64_t)st.st_size > cap) { close(fd); aa_buf_printf(err, "attachments[%d]: %s is %lld bytes, over %llu%s; nothing was loaded", i, rel, (long long)st.st_size, (unsigned long long)cap, lines ? "" : " (attach a line range instead)"); return E_INVALID; }
        FILE *f = fdopen(fd, "rb"); if (!f) { close(fd); aa_buf_printf(err, "attachments[%d]: cannot read %s", i, rel); return E_DENIED; }
        aa_buf body = {0}; char buf[8192]; size_t k; long ln = 1; bool binary = false;
        size_t got = 0; bool grew = false;
        while ((k = fread(buf, 1, sizeof buf, f)) > 0) {
            got += k; if (got > cap) { grew = true; break; } /* the file grew after it was checked */
            if (memchr(buf, 0, k)) { binary = true; break; }
            if (!lines) { aa_buf_put(&body, buf, k); continue; }
            for (size_t j = 0; j < k; j++) { if (ln >= a1 && ln <= a2) aa_buf_putc(&body, buf[j]); if (buf[j] == '\n') ln++; }
            if (ln > a2) break;
        }
        fclose(f);
        if (grew) { aa_buf_free(&body); aa_buf_printf(err, "attachments[%d]: %s grew past the limit while being read; nothing was attached", i, rel); return E_INVALID; }
        if (binary) { aa_buf_free(&body); aa_buf_printf(err, "attachments[%d]: %s is a binary file; only text and images can be attached", i, rel); return E_INVALID; }
        if (lines && ln < a1) { aa_buf_free(&body); aa_buf_printf(err, "attachments[%d]: %s has fewer than %ld lines", i, rel, a1); return E_INVALID; }
        if (body.n > TEXT_MAX) { aa_buf_free(&body); aa_buf_printf(err, "attachments[%d]: the selected lines are over %u bytes; choose fewer", i, TEXT_MAX); return E_INVALID; }
        total += body.n; if (total > TOTAL_MAX) { aa_buf_free(&body); aa_buf_printf(err, "attachments: over %u bytes together", TOTAL_MAX); return E_INVALID; }
        int fence = 3, run = 0; /* longer than any backtick run in the file, so its own fences stay inside */
        for (size_t j = 0; j < body.n; j++) { run = body.p[j] == '`' ? run + 1 : 0; if (run + 1 > fence) fence = run + 1; }
        if (fence > 16) { aa_buf_free(&body); aa_buf_printf(err, "attachments[%d]: %s has a run of over 15 backticks", i, rel); return E_INVALID; }
        if (lines) aa_buf_printf(out, "\n\nFile %s, lines %ld-%ld:\n%.*s\n", shown, a1, a2 < ln ? a2 : ln - 1, fence, TICKS);
        else aa_buf_printf(out, "\n\nFile %s:\n%.*s\n", shown, fence, TICKS);
        aa_buf_put(out, body.p ? body.p : "", body.n); if (body.n && body.p[body.n - 1] != '\n') aa_buf_putc(out, '\n');
        aa_buf_printf(out, "%.*s\n", fence, TICKS);
        if (pv) { jw_obj(pv); jw_kstr(pv, "kind", lines ? "lines" : "file"); jw_kstr(pv, "path", shown); if (lines) jw_kstr(pv, "lines", lines); jw_kint(pv, "bytes", (long long)body.n); jw_kstr(pv, "destination", "inline in the message"); jw_end_obj(pv); }
        aa_buf_free(&body);
    }
    if (pv) { jw_end_arr(pv); jw_kint(pv, "total_inline_bytes", (long long)total); }
    return 0;
}
