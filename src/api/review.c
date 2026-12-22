/* F061 review comments on a session's files: inline or range comments kept as local drafts, with
 * optional suggestions. Each draft remembers the revision, the anchored lines and two lines of
 * context, so after a rebase or edit it is re-anchored only when that is unambiguous; otherwise it
 * is flagged outdated. Sending goes to the session's agent only (file, revision, lines, quoted
 * code); nothing here talks to a forge, so a draft can never post anywhere by accident. */
#include "cmd_int.h"
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#define FILE_MAX (4u << 20)
#define CTX 2

typedef struct { char *buf; const char **ln; size_t *len; size_t n; } lines_t;
static void lines_free(lines_t *L) { free(L->buf); free(L->ln); free(L->len); *L = (lines_t){0}; }
/* the file inside the session's folder, as lines; -1 when missing, outside or too large */
static int lines_load(const char *root, const char *rel, lines_t *L) {
    *L = (lines_t){0};
    char want[PATH_MAX], real[PATH_MAX], rr[PATH_MAX];
    if (!realpath(root, rr) || rel[0] == '/' || strstr(rel, "..")) return -1;
    snprintf(want, sizeof want, "%s/%s", rr, rel);
    if (!realpath(want, real) || strncmp(real, rr, strlen(rr)) || real[strlen(rr)] != '/') return -1;
    int fd = open(real, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); if (fd < 0) return -1;
    struct stat st; if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > FILE_MAX) { close(fd); return -1; }
    L->buf = malloc((size_t)st.st_size + 1); size_t got = 0; ssize_t k;
    while (L->buf && got < (size_t)st.st_size && (k = read(fd, L->buf + got, (size_t)st.st_size - got)) > 0) got += (size_t)k;
    close(fd); if (!L->buf) return -1;
    L->buf[got] = 0;
    size_t cap = 64; L->ln = malloc(cap * sizeof *L->ln); L->len = malloc(cap * sizeof *L->len);
    for (size_t i = 0, s0 = 0; i <= got; i++) if (i == got || L->buf[i] == '\n') {
        if (i == got && s0 == got) break;
        if (L->n == cap) { cap *= 2; L->ln = realloc(L->ln, cap * sizeof *L->ln); L->len = realloc(L->len, cap * sizeof *L->len); }
        L->ln[L->n] = L->buf + s0; L->len[L->n++] = i - s0; s0 = i + 1;
    }
    return 0;
}
static void join(const lines_t *L, size_t a, size_t b, aa_buf *o) { for (size_t i = a; i < b && i < L->n; i++) { aa_buf_put(o, L->ln[i], L->len[i]); aa_buf_putc(o, '\n'); } }
/* do lines [at, at+n) of L equal the block text (n lines, each ending in \n)? */
static bool block_at(const lines_t *L, size_t at, const char *blk, size_t n) {
    if (at + n > L->n) return false;
    for (size_t i = 0; i < n; i++) { const char *e = strchr(blk, '\n'); size_t bl = e ? (size_t)(e - blk) : strlen(blk);
        if (bl != L->len[at + i] || memcmp(blk, L->ln[at + i], bl)) return false;
        blk = e ? e + 1 : blk + bl;
    }
    return true;
}
static size_t count_lines(const char *s) { size_t n = 0; for (; *s; s++) if (*s == '\n') n++; return n; }
static bool ctx_ok(const lines_t *L, size_t at, size_t n, const char *before, const char *after) {
    size_t nb = count_lines(before), na = count_lines(after);
    return at >= nb && block_at(L, at - nb, before, nb) && block_at(L, at + n, after, na);
}
static bool word_ok(const char *s) { if (!s || !*s || strlen(s) > 64) return false; for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '_' || *s == '-')) return false; return true; }
static void head_of(const char *dir, char out[64]) {
    aa_buf o = {0}; const char *args[] = { "rev-parse", "HEAD", NULL };
    if (!aa_git(dir, args, &o, 10000) && o.n >= 40) snprintf(out, 64, "%.40s", o.p); else snprintf(out, 64, "worktree");
    aa_buf_free(&o);
}
static const char *sroot(const aj *s) { return aj_str(s, "worktree", aj_str(s, "cwd", ".")); }

/* where a draft points now: 1-based start line, or 0 with *why when outdated */
static long reanchor(const aj *d, const lines_t *L, const char **why) {
    const char *blk = aj_str(d, "anchor", ""), *before = aj_str(d, "before", ""), *after = aj_str(d, "after", "");
    size_t n = count_lines(blk); long orig = (long)aj_num(d, "line", 1);
    if (!n) { *why = "empty anchor"; return 0; }
    if (block_at(L, (size_t)(orig - 1), blk, n) && ctx_ok(L, (size_t)(orig - 1), n, before, after)) return orig;
    size_t hits = 0, hit = 0, chits = 0, chit = 0;
    for (size_t i = 0; i + n <= L->n; i++) if (block_at(L, i, blk, n)) { hits++; hit = i; if (ctx_ok(L, i, n, before, after)) { chits++; chit = i; } }
    if (hits == 1) return (long)hit + 1;
    if (chits == 1) return (long)chit + 1;
    *why = hits ? "the commented code now appears in several places" : "the commented code changed or was removed";
    return 0;
}

CMD(c_review_comment) {
    const char *sid = sarg(a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    if (c && c->session_id) FAIL(E_DENIED, "review comments are written by people");
    const char *path = sarg(a, "path"), *body = sarg(a, "body");
    if (!path || !body || !*body) FAIL(E_INVALID, "path and body are required");
    if (strlen(body) > 16384 || (sarg(a, "suggestion") && strlen(sarg(a, "suggestion")) > 65536)) FAIL(E_INVALID, "comment or suggestion too long");
    long l1 = AJ_INT(long, a, "line", 0), l2 = aj_get(a, "end_line") ? AJ_INT(long, a, "end_line", 0) : l1;
    if (l1 < 1 || l2 < l1 || l2 - l1 > 500) FAIL(E_INVALID, "line is 1 or more; end_line at or after it, within 500 lines");
    char root[PATH_MAX]; snprintf(root, sizeof root, "%s", sroot(s));
    lines_t L; if (lines_load(root, path, &L)) FAIL(E_NOT_FOUND, "%s is not a file in this session's folder", path);
    if ((size_t)l2 > L.n) { size_t n = L.n; lines_free(&L); FAIL(E_INVALID, "%s has %zu lines", path, n); }
    aa_buf anc = {0}, be = {0}, af = {0};
    join(&L, (size_t)l1 - 1, (size_t)l2, &anc); join(&L, l1 - 1 > CTX ? (size_t)(l1 - 1 - CTX) : 0, (size_t)l1 - 1, &be); join(&L, (size_t)l2, (size_t)l2 + CTX, &af);
    lines_free(&L);
    char rev[64]; head_of(root, rev);
    char id[48]; aa_host_new_id(h, "rc", id);
    aj *d = aj_new(AJ_OBJ);
    aj_set_str(d, "session", sid); aj_set_str(d, "path", path); aj_set_num(d, "line", (double)l1); aj_set_num(d, "end_line", (double)l2);
    aj_set_str(d, "body", body); if (sarg(a, "suggestion")) aj_set_str(d, "suggestion", sarg(a, "suggestion"));
    aj_set_str(d, "anchor", aa_buf_cstr(&anc)); aj_set_str(d, "before", aa_buf_cstr(&be)); aj_set_str(d, "after", aa_buf_cstr(&af));
    aj_set_str(d, "revision", rev); aj_set_str(d, "state", "draft"); aj_set_str(d, "org", aj_str(s, "org", ""));
    aa_buf_free(&anc); aa_buf_free(&be); aa_buf_free(&af);
    char k[96]; snprintf(k, sizeof k, "review:%s", id); aa_host_put(h, AC_COLL_SETTINGS, k, d);
    jw_kstr(w, "comment_id", id); jw_kstr(w, "state", "draft"); jw_kstr(w, "revision", rev);
    jw_kstr(w, "destination", "local draft; sent only to this session's agent when you send it");
    return 0;
}

/* each draft of a session with where it points now */
static void write_drafts(aa_host *h, const char *sid, const char *root, aa_jw *w, const aj *only, bool sent_too) {
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    jw_key(w, "comments"); jw_arr(w);
    for (size_t i = 0; i < st->n; i++) {
        const aj *d = st->o[i].v;
        if (strncmp(st->o[i].id, "review:", 7) || strcmp(aj_str(d, "session", ""), sid)) continue;
        if (!sent_too && strcmp(aj_str(d, "state", ""), "draft")) continue;
        if (only) { bool in = false; for (const aj *x = only->child; x; x = x->next) if (x->s && !strcmp(x->s, st->o[i].id + 7)) in = true; if (!in) continue; }
        lines_t L; const char *why = NULL; long now = 0;
        if (lines_load(root, aj_str(d, "path", ""), &L)) why = "the file is gone"; else { now = reanchor(d, &L, &why); lines_free(&L); }
        jw_obj(w); jw_kstr(w, "comment_id", st->o[i].id + 7); jw_kstr(w, "path", aj_str(d, "path", "")); jw_kstr(w, "state", aj_str(d, "state", ""));
        jw_kint(w, "line", (long long)aj_num(d, "line", 0)); jw_kint(w, "end_line", (long long)aj_num(d, "end_line", 0));
        jw_kstr(w, "revision", aj_str(d, "revision", "")); jw_kstr(w, "body", aj_str(d, "body", ""));
        if (sarg(d, "suggestion")) jw_kstr(w, "suggestion", aj_str(d, "suggestion", ""));
        if (now) { jw_kstr(w, "anchor", now == (long)aj_num(d, "line", 0) ? "current" : "moved"); jw_kint(w, "current_line", now); jw_kint(w, "current_end_line", now + (long)(aj_num(d, "end_line", 0) - aj_num(d, "line", 0))); }
        else { jw_kstr(w, "anchor", "outdated"); jw_kstr(w, "outdated_reason", why); }
        jw_end_obj(w);
    }
    jw_end_arr(w);
}
CMD(c_review_list) {
    const char *sid = sarg(a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    char root[PATH_MAX]; snprintf(root, sizeof root, "%s", sroot(s));
    write_drafts(h, sid, root, w, NULL, aj_bool(a, "include_sent", false));
    return 0;
}
CMD(c_review_discard) {
    const char *id = sarg(a, "comment_id"); char k[96]; if (!word_ok(id)) FAIL(E_INVALID, "comment_id is required");
    snprintf(k, sizeof k, "review:%s", id); const aj *d = obj_get(h, AC_COLL_SETTINGS, k);
    aj *s = d ? obj_get(h, AC_COLL_SESSIONS, aj_str(d, "session", "")) : NULL;
    if (!s || !cmd_visible(h, c, s) || (c && c->session_id)) FAIL(E_NOT_FOUND, "no comment %s", id);
    aa_host_del(h, AC_COLL_SETTINGS, k); jw_kbool(w, "discarded", true);
    return 0;
}
/* send drafts (all, or the chosen ones) to the session's agent; outdated drafts are refused unless
 * the person keeps them as they were written (send_outdated) */
CMD(c_review_send) {
    const char *sid = sarg(a, "session_id"); aj *s0 = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s0 || !cmd_visible(h, c, s0)) FAIL(E_NOT_FOUND, "session not found");
    if (c && c->session_id) FAIL(E_DENIED, "people send review feedback");
    char root[PATH_MAX]; snprintf(root, sizeof root, "%s", sroot(s0));
    char sidc[64]; snprintf(sidc, sizeof sidc, "%s", sid);
    const aj *only = aj_get(a, "comment_ids"); bool keep_old = aj_bool(a, "send_outdated", false);
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    aa_buf msg = {0}; aa_buf_puts(&msg, sarg(a, "prompt") ? sarg(a, "prompt") : "Review feedback on your changes:");
    char ids[64][48]; size_t nid = 0;
    for (size_t i = 0; i < st->n && nid < 64; i++) {
        const aj *d = st->o[i].v;
        if (strncmp(st->o[i].id, "review:", 7) || strcmp(aj_str(d, "session", ""), sidc) || strcmp(aj_str(d, "state", ""), "draft")) continue;
        if (only) { bool in = false; for (const aj *x = only->child; x; x = x->next) if (x->s && !strcmp(x->s, st->o[i].id + 7)) in = true; if (!in) continue; }
        lines_t L; const char *why = NULL; long now = 0;
        if (lines_load(root, aj_str(d, "path", ""), &L)) why = "the file is gone"; else { now = reanchor(d, &L, &why); lines_free(&L); }
        if (!now && !keep_old) { aa_buf_free(&msg); FAIL(E_CONFLICT, "comment %s is outdated (%s); discard it, or send with send_outdated to send it as written at %.12s", st->o[i].id + 7, why, aj_str(d, "revision", "")); }
        long span = (long)(aj_num(d, "end_line", 0) - aj_num(d, "line", 0));
        long at = now ? now : (long)aj_num(d, "line", 0);
        if (span) aa_buf_printf(&msg, "\n\n%s, lines %ld-%ld", aj_str(d, "path", ""), at, at + span); else aa_buf_printf(&msg, "\n\n%s, line %ld", aj_str(d, "path", ""), at);
        aa_buf_printf(&msg, " (revision %.12s%s):\n", aj_str(d, "revision", ""), now ? "" : "; outdated, the code has changed since");
        for (const char *p = aj_str(d, "anchor", ""); *p; ) { const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p); aa_buf_printf(&msg, "> %.*s\n", (int)n, p); p += n + (e ? 1 : 0); }
        aa_buf_printf(&msg, "%s\n", aj_str(d, "body", ""));
        if (sarg(d, "suggestion")) aa_buf_printf(&msg, "Suggested replacement:\n````\n%s\n````\n", aj_str(d, "suggestion", ""));
        snprintf(ids[nid++], sizeof ids[0], "%s", st->o[i].id);
    }
    if (!nid) { aa_buf_free(&msg); FAIL(E_INVALID, "no draft comments to send"); }
    aj *sa = aj_new(AJ_OBJ); aj_set_str(sa, "session_id", sidc); aj_set_str(sa, "prompt", aa_buf_cstr(&msg)); aa_buf_free(&msg);
    aa_buf sub = {0}; aa_jw sw; jw_init(&sw, &sub); jw_obj(&sw);
    int r = c_session_send(h, c, sa, &sw, err); aj_free(sa); aa_buf_free(&sub);
    if (r) return r;
    for (size_t i = 0; i < nid; i++) { const aj *d = obj_get(h, AC_COLL_SETTINGS, ids[i]); if (!d) continue; aj *nd = aj_clone(d); aj_set_str(nd, "state", "sent"); aa_host_put(h, AC_COLL_SETTINGS, ids[i], nd); }
    jw_kint(w, "sent", (long long)nid); jw_kstr(w, "destination", "this session's agent only (no forge)");
    return 0;
}
