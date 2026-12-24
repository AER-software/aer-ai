/* F009: opt-in discovery of Claude Code and Codex sessions kept by those tools on this computer.
 * Off by default (setting discovery.external): when off, nothing is scanned. Source transcripts
 * are only read, never written. An import copies the text into an aer session that can resume the
 * native session; a session written to in the last 15 s (in use elsewhere) is imported read-only.
 * Claude: <config>/projects/<folder>/<id>.jsonl (format checked against local files).
 * Codex: <home>/sessions/YYYY/MM/DD/rollout-*.jsonl (format from Codex docs; inferred). */
#include "cmd_int.h"
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_FILES 2000
#define BUSY_MS 15000
typedef struct { char path[PATH_MAX]; char agent[8]; char id[96]; char cwd[PATH_MAX]; char title[160]; int64_t mtime_ms; bool busy; } ext_t;

/* the id must look like an id and match the file it came from (Claude: <id>.jsonl; Codex: rollout-...-<id>.jsonl) */
static bool id_ok(const ext_t *e) {
    const char *r = e->id; if (!*r || *r == '-' || strlen(r) > 96) return false;
    for (; *r; r++) if (!(((*r | 32) >= 'a' && (*r | 32) <= 'z') || (*r >= '0' && *r <= '9') || *r == '-' || *r == '_')) return false;
    const char *b = strrchr(e->path, '/'); b = b ? b + 1 : e->path;
    size_t L = strlen(b), I = strlen(e->id); if (L < 6 + I) return false;
    return !strncmp(b + L - 6 - I, e->id, I) && (L == 6 + I || b[L - 7 - I] == '-');
}
static bool enabled(aa_host *h) { char v[8]; cmd_setting(h, NULL, "discovery.external", v, sizeof v); return !strcmp(v, "true"); }
static void base_dir(const char *env, const char *dflt, char *out, size_t n) {
    const char *e = getenv(env), *home = getenv("HOME");
    if (e && *e == '/') snprintf(out, n, "%s", e); else if (home && *home == '/') snprintf(out, n, "%s/%s", home, dflt); else out[0] = 0;
}
/* text of a message content: a string, or the text parts of a list */
static void content_text(const aj *c, aa_buf *out) {
    if (!c) return;
    if (c->t == AJ_STR) { aa_buf_puts(out, c->s); return; }
    for (const aj *x = c->t == AJ_ARR ? c->child : NULL; x; x = x->next) {
        const char *ty = aj_str(x, "type", "");
        if (!strcmp(ty, "text") || !strcmp(ty, "input_text") || !strcmp(ty, "output_text")) { if (out->n) aa_buf_putc(out, '\n'); aa_buf_puts(out, aj_str(x, "text", "")); }
    }
}
/* one line -> role ("user"/"agent") and text; also cwd/id/title when present */
static const char *line_msg(const char *agent, const aj *v, aa_buf *txt, char *cwd, size_t cn, char *id, size_t in, char *title, size_t tn) {
    if (!strcmp(agent, "claude")) {
        const char *ty = aj_str(v, "type", "");
        if (cwd && !*cwd && sarg(v, "cwd")) snprintf(cwd, cn, "%s", aj_str(v, "cwd", ""));
        if (id && !*id && sarg(v, "sessionId")) snprintf(id, in, "%s", aj_str(v, "sessionId", ""));
        if (title && !strcmp(ty, "ai-title") && sarg(v, "aiTitle")) snprintf(title, tn, "%s", aj_str(v, "aiTitle", ""));
        if (aj_bool(v, "isMeta", false) || aj_bool(v, "isSidechain", false)) return NULL;
        if (strcmp(ty, "user") && strcmp(ty, "assistant")) return NULL;
        const aj *m = aj_get(v, "message"); const aj *c = aj_get(m, "content");
        if (!strcmp(ty, "user") && c && c->t != AJ_STR) { /* tool results come back as user lines: skip them */
            bool text = false; for (const aj *x = c->child; x; x = x->next) if (!strcmp(aj_str(x, "type", ""), "text")) text = true;
            if (!text) return NULL;
        }
        content_text(c, txt);
        return txt->n ? (!strcmp(ty, "user") ? "user" : "agent") : NULL;
    }
    const char *ty = aj_str(v, "type", ""); const aj *p = aj_get(v, "payload");
    if (!strcmp(ty, "session_meta")) { if (cwd && !*cwd) snprintf(cwd, cn, "%s", aj_str(p, "cwd", "")); if (id && !*id) snprintf(id, in, "%s", aj_str(p, "id", "")); return NULL; }
    if (strcmp(ty, "response_item") || strcmp(aj_str(p, "type", ""), "message")) return NULL;
    const char *role = aj_str(p, "role", "");
    if (strcmp(role, "user") && strcmp(role, "assistant")) return NULL;
    content_text(aj_get(p, "content"), txt);
    if (!strcmp(role, "user") && txt->n && txt->p[0] == '<') { txt->n = 0; return NULL; } /* environment/context blocks, not the person's words */
    return txt->n ? (!strcmp(role, "user") ? "user" : "agent") : NULL;
}
/* metadata from the first lines */
static void probe(ext_t *e) {
    FILE *f = fopen(e->path, "r"); if (!f) return;
    char *line = NULL; size_t cap = 0; ssize_t k; int lines = 0; char first[160] = "";
    while (lines++ < 400 && (k = getline(&line, &cap, f)) > 0) {
        if (k > 1 << 20) continue;
        const char *pe; aj *v = aj_parse(line, (size_t)k, &pe); if (!v) continue;
        aa_buf t = {0}; const char *role = line_msg(e->agent, v, &t, e->cwd, sizeof e->cwd, e->id, sizeof e->id, e->title, sizeof e->title);
        if (role && !strcmp(role, "user") && !*first) snprintf(first, sizeof first, "%.150s", aa_buf_cstr(&t));
        aa_buf_free(&t); aj_free(v);
        if (*e->cwd && *e->id && *first && *e->title) break;
    }
    free(line); fclose(f);
    if (!*e->title) snprintf(e->title, sizeof e->title, "%s", *first ? first : "(no messages)");
    for (char *p = e->title; *p; p++) if ((unsigned char)*p < 0x20) *p = ' ';
}
static void add_file(ext_t **v, size_t *n, size_t *cap, const char *path, const char *agent) {
    if (*n >= MAX_FILES) return;
    struct stat st; if (lstat(path, &st) || !S_ISREG(st.st_mode)) return;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; ext_t *nv = realloc(*v, *cap * sizeof **v); if (!nv) return; *v = nv; }
    ext_t *e = &(*v)[(*n)++]; memset(e, 0, sizeof *e);
    snprintf(e->path, sizeof e->path, "%s", path); snprintf(e->agent, sizeof e->agent, "%s", agent);
    e->mtime_ms = (int64_t)st.st_mtime * 1000;
    e->busy = (int64_t)time(NULL) * 1000 - e->mtime_ms < BUSY_MS;
}
static void walk_jsonl(const char *dir, int depth, const char *agent, const char *prefix, ext_t **v, size_t *n, size_t *cap) {
    if (depth < 0 || *n >= MAX_FILES) return;
    DIR *d = opendir(dir); if (!d) return; struct dirent *de;
    while ((de = readdir(d)) && *n < MAX_FILES) {
        if (de->d_name[0] == '.') continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
        size_t L = strlen(de->d_name);
        struct stat st; if (lstat(p, &st)) continue;
        if (S_ISDIR(st.st_mode)) walk_jsonl(p, depth - 1, agent, prefix, v, n, cap);
        else if (S_ISREG(st.st_mode) && L > 6 && !strcmp(de->d_name + L - 6, ".jsonl") && (!prefix || !strncmp(de->d_name, prefix, strlen(prefix)))) add_file(v, n, cap, p, agent);
    }
    closedir(d);
}
static size_t scan(ext_t **v) {
    size_t n = 0, cap = 0; char b[PATH_MAX], d[PATH_MAX];
    base_dir("CLAUDE_CONFIG_DIR", ".claude", b, sizeof b);
    if (*b) { snprintf(d, sizeof d, "%s/projects", b); walk_jsonl(d, 1, "claude", NULL, v, &n, &cap); }
    base_dir("CODEX_HOME", ".codex", b, sizeof b);
    if (*b) { snprintf(d, sizeof d, "%s/sessions", b); walk_jsonl(d, 3, "codex", "rollout-", v, &n, &cap); }
    for (size_t i = 0; i < n; i++) { probe(&(*v)[i]); if (!id_ok(&(*v)[i])) (*v)[i].id[0] = 0; } /* no usable id: not listed */
    return n;
}
static const char *imported_as(aa_host *h, const char *agent, const char *id) {
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    for (size_t i = 0; i < ss->n; i++) if (!strcmp(aj_str(ss->o[i].v, "imported_from", ""), agent) && !strcmp(aj_str(ss->o[i].v, "native_id", ""), id)) return ss->o[i].id;
    return NULL;
}

CMD(c_sessions_discover) {
    if (!local_person(c)) FAIL(E_DENIED, "discovery is for a person at this computer");
    if (!enabled(h)) { jw_kbool(w, "enabled", false); jw_key(w, "sessions"); jw_arr(w); jw_end_arr(w); jw_kstr(w, "note", "Discovery is off (setting discovery.external); nothing was scanned."); return 0; }
    ext_t *v = NULL; size_t n = scan(&v);
    int limit = AJ_INT(int, a, "limit", 200); if (limit < 1) limit = 1; if (limit > MAX_FILES) limit = MAX_FILES;
    jw_kbool(w, "enabled", true); jw_key(w, "sessions"); jw_arr(w);
    int shown = 0;
    for (size_t i = 0; i < n && shown < limit; i++) { /* newest first */
        size_t best = i; for (size_t j = i + 1; j < n; j++) if (v[j].mtime_ms > v[best].mtime_ms) best = j;
        if (best != i) { ext_t t = v[i]; v[i] = v[best]; v[best] = t; }
        ext_t *e = &v[i]; if (!*e->id) continue;
        jw_obj(w); jw_kstr(w, "agent", e->agent); jw_kstr(w, "native_id", e->id); jw_kstr(w, "title", e->title); jw_kstr(w, "cwd", e->cwd);
        jw_kint(w, "updated", e->mtime_ms); jw_kbool(w, "busy", e->busy);
        const char *im = imported_as(h, e->agent, e->id); if (im) jw_kstr(w, "imported_as", im);
        jw_end_obj(w); shown++;
    }
    jw_end_arr(w); jw_kint(w, "files_scanned", (long long)n); if (n >= MAX_FILES) jw_kbool(w, "truncated", true);
    free(v);
    return 0;
}

/* append the complete lines of path from byte `from` as transcript events; *end is where the next read
 * starts (before an unfinished last line). Opened without following links; regular files only. */
static void read_lines(aa_host *h, const char *sid, const char *agent, const char *path, long long from, long long *end, int *msgs, size_t *bytes, bool *cut, size_t max_bytes) {
    *end = from;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); struct stat st;
    if (fd < 0) return;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || lseek(fd, (off_t)from, SEEK_SET) < 0) { close(fd); return; }
    FILE *f = fdopen(fd, "r"); if (!f) { close(fd); return; }
    char *line = NULL; size_t cap = 0; ssize_t k; size_t got = 0;
    while ((k = getline(&line, &cap, f)) > 0) {
        if (line[k - 1] != '\n') break; /* still being written: read it next time */
        if (*msgs >= 2000 || *bytes > (4u << 20) || got > max_bytes) { *cut = true; break; }
        *end += k; got += (size_t)k;
        if (k > 1 << 20) continue;
        const char *pe; aj *lv = aj_parse(line, (size_t)k, &pe); if (!lv) continue;
        aa_buf t = {0}; const char *role = line_msg(agent, lv, &t, NULL, 0, NULL, 0, NULL, 0);
        if (role) {
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", !strcmp(role, "user") ? "user" : "text"); aj_set_str(ev, "t", aa_buf_cstr(&t)); aj_set_bool(ev, "imported", true);
            aa_host_event(h, sid, ev); (*msgs)++; *bytes += t.n;
        }
        aa_buf_free(&t); aj_free(lv);
    }
    free(line); fclose(f);
}
CMD(c_sessions_import) {
    if (!local_person(c)) FAIL(E_DENIED, "importing is for a person at this computer");
    if (!enabled(h)) FAIL(E_DENIED, "discovery is off (setting discovery.external)");
    const char *agent = sarg(a, "agent"), *id = sarg(a, "native_id");
    if (!agent || !id || (strcmp(agent, "claude") && strcmp(agent, "codex"))) FAIL(E_INVALID, "agent (claude or codex) and native_id are required");
    ext_t *v = NULL; size_t n = scan(&v); ext_t *e = NULL; /* found by our own scan: never a caller-given path */
    for (size_t i = 0; i < n; i++) if (!strcmp(v[i].agent, agent) && !strcmp(v[i].id, id)) e = &v[i];
    if (!e) { free(v); FAIL(E_NOT_FOUND, "no %s session %s on this computer", agent, id); }
    char sid[48];
    const char *have = imported_as(h, agent, id);
    if (have) { /* already here: refresh whether it is in use elsewhere */
        snprintf(sid, sizeof sid, "%s", have);
        aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_bool(s, "read_only", e->busy); aa_host_put(h, AC_COLL_SESSIONS, sid, s);
        free(v);
        jw_kbool(w, "already_imported", true); jw_key(w, "session"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
        return 0;
    }
    char real[PATH_MAX]; if (!*e->cwd || !realpath(e->cwd, real)) { free(v); FAIL(E_NOT_FOUND, "its folder (%s) is not on this computer", *e->cwd ? e->cwd : "unknown"); }
    aj *oa = aj_new(AJ_OBJ); aj_set_str(oa, "cwd", real); aj_set_str(oa, "agent", agent); aj_set_str(oa, "title", e->title); aj_set_bool(oa, "worktree", false);
    int r = cmd_open_session(h, c, oa, sid, err); aj_free(oa);
    if (r) { free(v); return r; }
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sid);
    aj_set_str(s, "native_id", id); aj_set_str(s, "imported_from", agent); aj_set_bool(s, "read_only", e->busy); aj_set_str(s, "state", "succeeded");
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    int msgs = 0; size_t bytes = 0; bool cut = false; long long end = 0;
    read_lines(h, sid, agent, e->path, 0, &end, &msgs, &bytes, &cut, SIZE_MAX);
    if (e->busy && !cut) { /* F009 live follow: the host keeps reading what the other app appends (path from our own scan) */
        aj *s3 = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_str(s3, "follow_path", e->path); aj_set_num(s3, "follow_off", (double)end); aa_host_put(h, AC_COLL_SESSIONS, sid, s3);
    }
    { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status"); char t[200]; snprintf(t, sizeof t, "Imported %d message%s from %s%s%s", msgs, msgs == 1 ? "" : "s", agent, cut ? " (older part only: the rest was not copied)" : "", e->busy ? "; in use elsewhere, so read-only" : ""); aj_set_str(ev, "t", t); aa_host_event(h, sid, ev); }
    jw_kint(w, "messages", msgs); jw_kbool(w, "read_only", e->busy); if (cut) jw_kbool(w, "truncated", true);
    jw_key(w, "session"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
    free(v);
    return 0;
}

/* F009 live follow, every 2 s: a read-only imported session gets the other app's new messages as they are
 * written; once the file has been quiet for the busy window it is no longer in use and becomes writable here. */
void cmd_discover_tick(aa_host *h, int64_t now) {
    static int64_t next; static aa_host *th;
    if (th != h) { th = h; next = 0; }
    if (now < next) return;
    next = now + 2000;
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    char ids[64][48]; int n = 0;
    for (size_t i = 0; i < ss->n && n < 64; i++) if (*aj_str(ss->o[i].v, "follow_path", "")) snprintf(ids[n++], 48, "%s", ss->o[i].id);
    for (int i = 0; i < n; i++) {
        const aj *s0 = obj_get(h, AC_COLL_SESSIONS, ids[i]); if (!s0) continue;
        char path[PATH_MAX], agent[8]; snprintf(path, sizeof path, "%s", aj_str(s0, "follow_path", "")); snprintf(agent, sizeof agent, "%s", aj_str(s0, "imported_from", ""));
        long long off = AJ_INT(long long, s0, "follow_off", 0), end = off; int msgs = 0; size_t bytes = 0; bool cut = false; /* msgs/bytes per pass: only the 1 MB pass limit cuts */
        struct stat st; bool ok = enabled(h) && (!strcmp(agent, "claude") || !strcmp(agent, "codex")) && !lstat(path, &st) && S_ISREG(st.st_mode);
        if (ok && (long long)st.st_size > off) read_lines(h, ids[i], agent, path, off, &end, &msgs, &bytes, &cut, 1u << 20);
        bool idle = ok && !cut && (int64_t)time(NULL) * 1000 - (int64_t)st.st_mtime * 1000 > BUSY_MS; /* unlock only on a fresh, successful look */
        aj *s = obj_copy(h, AC_COLL_SESSIONS, ids[i]);
        aj_set_num(s, "follow_off", (double)end); /* a large burst continues from here next pass */
        if (idle || !ok) {
            aj_del(s, "follow_path"); aj_del(s, "follow_off");
            if (idle) aj_set_bool(s, "read_only", false); /* otherwise it stays read-only: an explicit import re-checks */
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status");
            aj_set_str(ev, "t", idle ? "No longer in use in the other app: you can continue here" : "Stopped following (the other app's session file is unreadable or discovery is off); it stays read-only until you import it again while it is idle");
            aa_host_event(h, ids[i], ev);
        }
        aa_host_put(h, AC_COLL_SESSIONS, ids[i], s);
    }
}
