/* F009: opt-in discovery of Claude Code and Codex sessions kept by those tools on this computer.
 * Off by default (setting discovery.external): when off, nothing is scanned. Source transcripts
 * are only read, never written. An import copies the text into an aer session that can resume the
 * native session; a session written to in the last 15 s (in use elsewhere) is imported read-only.
 * Claude: <config>/projects/<folder>/<id>.jsonl (format checked against local files).
 * Codex: <home>/sessions/YYYY/MM/DD/rollout-*.jsonl (format from Codex docs; inferred). */
#include "cmd_int.h"
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_FILES 2000
#define BUSY_MS 15000
typedef struct { char path[PATH_MAX]; char agent[8]; char id[96]; char cwd[PATH_MAX]; char title[160]; int64_t mtime_ms; bool busy; } ext_t;

static bool local_person(const aa_caller *c) { return c && !c->session_id && c->kind && (!strcmp(c->kind, "cli") || !strcmp(c->kind, "ui") || !strcmp(c->kind, "sdk")); }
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
    FILE *f = fopen(e->path, "r"); int msgs = 0; size_t bytes = 0; bool cut = false;
    char *line = NULL; size_t cap = 0; ssize_t k;
    while (f && (k = getline(&line, &cap, f)) > 0) {
        if (msgs >= 2000 || bytes > (4u << 20)) { cut = true; break; }
        if (k > 1 << 20) continue;
        const char *pe; aj *lv = aj_parse(line, (size_t)k, &pe); if (!lv) continue;
        aa_buf t = {0}; const char *role = line_msg(agent, lv, &t, NULL, 0, NULL, 0, NULL, 0);
        if (role) {
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", !strcmp(role, "user") ? "user" : "text"); aj_set_str(ev, "t", aa_buf_cstr(&t)); aj_set_bool(ev, "imported", true);
            aa_host_event(h, sid, ev); msgs++; bytes += t.n;
        }
        aa_buf_free(&t); aj_free(lv);
    }
    free(line); if (f) fclose(f);
    { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status"); char t[200]; snprintf(t, sizeof t, "Imported %d message%s from %s%s%s", msgs, msgs == 1 ? "" : "s", agent, cut ? " (older part only: the rest was not copied)" : "", e->busy ? "; in use elsewhere, so read-only" : ""); aj_set_str(ev, "t", t); aa_host_event(h, sid, ev); }
    jw_kint(w, "messages", msgs); jw_kbool(w, "read_only", e->busy); if (cut) jw_kbool(w, "truncated", true);
    jw_key(w, "session"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
    free(v);
    return 0;
}
