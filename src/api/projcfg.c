/* F052/F053: project setup imported from predecessors' files, trusted by a person, run as jobs.
 * Sources (read only, never rewritten): .paradev/config.json or .toml, .superset/config.json or .toml (legacy
 * Superset: setup/teardown/run/cwd, or <key>.sh beside it), conductor.json (scripts.setup/run/
 * archive), orca.yaml (scripts.setup/archive, defaultTabs commands). The imported config is stored
 * untrusted; project.trust with its hash is person-only; project.script runs one script as a job in
 * its own process group with its own environment, a log file, retry and cancel. */
#include "cmd_int.h"
#include "core/yaml_min.h"
#include "core/toml_min.h"
#include "agents/agents.h"
#include "platform/digest.h"
#include "platform/proc.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#define CFG_MAX (256 * 1024)
static bool person(const aa_caller *c) { return !c || !c->session_id; }
static bool person_local(const aa_caller *c) { return c && !c->session_id && c->kind && (!strcmp(c->kind, "cli") || !strcmp(c->kind, "ui") || !strcmp(c->kind, "sdk")); }

static char *slurp(const char *root, const char *rel, size_t *n) {
    char p[PATH_MAX], rp[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", root, rel);
    size_t L = strlen(root); /* a symlinked config folder must not point outside the project */
    if (!realpath(p, rp) || strncmp(rp, root, L) || rp[L] != '/') return NULL;
    int fd = open(rp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); if (fd < 0) return NULL;
    struct stat st; if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > CFG_MAX) { close(fd); return NULL; }
    char *b = malloc((size_t)st.st_size + 1); size_t k = 0; ssize_t r;
    while (b && k < (size_t)st.st_size && (r = read(fd, b + k, (size_t)st.st_size - k)) > 0) k += (size_t)r;
    close(fd); if (!b) return NULL;
    b[k] = 0; *n = k; return b;
}
static bool exists(const char *root, const char *rel) { char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", root, rel); struct stat st; return !lstat(p, &st) && S_ISREG(st.st_mode); }

/* a string, or an array of strings joined one per line (the shell runs them with set -e) */
static bool script_of(const aj *v, aa_buf *out) {
    if (!v) return false;
    if (v->t == AJ_STR) { if (!*v->s) return false; aa_buf_puts(out, v->s); return true; }
    if (v->t != AJ_ARR) return false;
    bool any = false;
    for (const aj *x = v->child; x; x = x->next) if (x->t == AJ_STR && *x->s) { if (any) aa_buf_putc(out, '\n'); aa_buf_puts(out, x->s); any = true; }
    return any;
}
static void put_script(aj *cfg, const char *name, const aj *v, const char *from, aj *map) {
    aa_buf b = {0};
    if (script_of(v, &b)) {
        size_t n = b.n; while (n && (b.p[n - 1] == '\n' || b.p[n - 1] == ' ')) n--; b.p[n] = 0; b.n = n;
        aj_set_str(cfg, name, aa_buf_cstr(&b));
        aj *m = aj_new(AJ_OBJ); aj_set_str(m, "from", from); aj_set_str(m, "to", name); aj_push(map, m);
    }
    aa_buf_free(&b);
}
static void unsupported(aj *un, const char *prefix, const aj *obj, const char *const *known) {
    for (const aj *x = obj && obj->t == AJ_OBJ ? obj->child : NULL; x; x = x->next) {
        bool k = false; for (int i = 0; known[i]; i++) if (!strcmp(known[i], x->key)) k = true;
        if (!k) { char s[200]; snprintf(s, sizeof s, "%s%s", prefix, x->key); aj_push(un, aj_new_str(s)); }
    }
}
/* parse one source into cfg {setup, run, archive, cwd, terminals[], wait_for_setup} */
static int import_one(const char *root, const char *file, aj *cfg, aj *un, aj *map, aa_buf *err) {
    size_t n; char *t = slurp(root, file, &n);
    if (!t) { aa_buf_printf(err, "%s: unreadable, not a regular file, or over 256 KiB", file); return -1; }
    char perr[200] = "";
    bool yaml = strstr(file, ".yaml") != NULL, toml = strstr(file, ".toml") != NULL;
    aj *v = yaml ? aa_yaml_parse(t, n, perr, sizeof perr) : toml ? aa_toml_parse(t, n, perr, sizeof perr) : aj_parse(t, n, NULL);
    free(t);
    if (!v || v->t != AJ_OBJ) { aa_buf_printf(err, "%s: %s", file, *perr ? perr : toml ? "not a TOML table" : "not a JSON object"); aj_free(v); return -1; }
    if (!strcmp(file, "conductor.json")) {
        const aj *s = aj_get(v, "scripts");
        put_script(cfg, "setup", aj_get(s, "setup"), "scripts.setup", map);
        put_script(cfg, "run", aj_get(s, "run"), "scripts.run", map);
        put_script(cfg, "archive", aj_get(s, "archive"), "scripts.archive", map);
        static const char *const ks[] = { "setup", "run", "archive", NULL }, *const kt[] = { "scripts", NULL };
        unsupported(un, "scripts.", s, ks); unsupported(un, "", v, kt);
    } else if (yaml) {
        const aj *s = aj_get(v, "scripts");
        put_script(cfg, "setup", aj_get(s, "setup"), "scripts.setup", map);
        put_script(cfg, "archive", aj_get(s, "archive"), "scripts.archive", map);
        const char *pol = aj_str(v, "setupAgentStartupPolicy", "");
        if (!strcmp(pol, "wait-for-setup")) aj_set_bool(cfg, "wait_for_setup", true);
        aj *terms = aj_new(AJ_ARR);
        const aj *tabs = aj_get(v, "defaultTabs");
        for (const aj *x = tabs && tabs->t == AJ_ARR ? tabs->child : NULL; x; x = x->next) {
            const char *cm = aj_str(x, "command", "");
            if (!*cm) continue;
            aj *o = aj_new(AJ_OBJ); aj_set_str(o, "name", aj_str(x, "title", "tab")); aj_set_str(o, "command", cm); aj_push(terms, o);
        }
        if (terms->len) { aj_set(cfg, "terminals", terms); aj *m = aj_new(AJ_OBJ); aj_set_str(m, "from", "defaultTabs[].command"); aj_set_str(m, "to", "terminals"); aj_push(map, m); }
        else aj_free(terms);
        static const char *const ks[] = { "setup", "archive", NULL }, *const kt[] = { "scripts", "setupAgentStartupPolicy", "defaultTabs", NULL };
        unsupported(un, "scripts.", s, ks); unsupported(un, "", v, kt);
    } else { /* .paradev/config.json|toml or legacy .superset/config.json|toml: the same keys */
        char dir[64]; snprintf(dir, sizeof dir, "%.*s", (int)(strchr(file, '/') - file), file);
        static const char *const keys[] = { "setup", "run", "teardown", NULL };
        for (int i = 0; keys[i]; i++) {
            const char *to = !strcmp(keys[i], "teardown") ? "archive" : keys[i];
            const aj *x = aj_get(v, keys[i]);
            if (x) { put_script(cfg, to, x, keys[i], map); continue; }
            char sh[96]; snprintf(sh, sizeof sh, "%s/%s.sh", dir, keys[i]); /* "<key>.sh in the config folder, found by name" */
            size_t shn; char *body = exists(root, sh) ? slurp(root, sh, &shn) : NULL;
            /* the file's text is stored, so the hash a person trusts covers what runs; a later edit needs a new import */
            if (body) { aj *q = aj_new_str(body); put_script(cfg, to, q, sh, map); aj_free(q); free(body); }
        }
        if (sarg(v, "cwd")) aj_set_str(cfg, "cwd", sarg(v, "cwd"));
        if (aj_bool(v, "wait_for_setup", false)) aj_set_bool(cfg, "wait_for_setup", true); /* hold the first prompt until setup succeeds */
        const aj *tl = aj_get(v, "terminals"); /* aer's own key: named scripts started in order by start_all; "after" waits for one to succeed */
        if (tl && tl->t == AJ_ARR) {
            aj *terms = aj_new(AJ_ARR);
            for (const aj *x = tl->child; x; x = x->next) {
                const char *nm = aj_str(x, "name", ""), *cm = aj_str(x, "command", "");
                if (!*nm || !*cm || strlen(nm) > 14) continue; /* the name fits the job's script field as terminal:<name> */
                aj *o = aj_new(AJ_OBJ); aj_set_str(o, "name", nm); aj_set_str(o, "command", cm);
                if (sarg(x, "after")) aj_set_str(o, "after", sarg(x, "after"));
                aj_push(terms, o);
            }
            if (terms->len) { aj_set(cfg, "terminals", terms); aj *m = aj_new(AJ_OBJ); aj_set_str(m, "from", "terminals"); aj_set_str(m, "to", "terminals"); aj_push(map, m); }
            else aj_free(terms);
        }
        static const char *const kt[] = { "setup", "run", "teardown", "cwd", "wait_for_setup", "terminals", NULL };
        unsupported(un, "", v, kt);
    }
    aj_free(v);
    return 0;
}

static const char *const SOURCES[] = { ".paradev/config.json", ".paradev/config.toml", ".superset/config.json", ".superset/config.toml", "conductor.json", "orca.yaml", NULL };
static void cfg_hash(const aj *cfg, char out[65]) {
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b); jw_value(&w, cfg);
    aa_sha256_hex(b.p ? b.p : "", b.n, out); aa_buf_free(&b);
}
static aj *project_of(aa_host *h, const char *pid, char *id, size_t idn) {
    aj *p = obj_get(h, AC_COLL_PROJECTS, pid);
    if (p) snprintf(id, idn, "%s", pid);
    return p;
}

CMD(c_project_import) {
    char pid[48]; aj *p = project_of(h, sarg(a, "project_id"), pid, sizeof pid);
    if (!p) FAIL(E_NOT_FOUND, "project not found (open it with project.open first)");
    bool dry = aj_bool(a, "dry_run", true);
    if (!dry && !person(c)) FAIL(E_DENIED, "only a person can import a project's scripts");
    const char *root = aj_str(p, "path", "");
    const char *want = sarg(a, "source");
    jw_key(w, "found"); jw_arr(w);
    const char *pick = NULL;
    for (int i = 0; SOURCES[i]; i++) {
        bool ex = exists(root, SOURCES[i]);
        if (ex) { jw_obj(w); jw_kstr(w, "file", SOURCES[i]); jw_end_obj(w); }
        if (ex && !pick && (!want || !strcmp(want, SOURCES[i]))) pick = SOURCES[i];
    }
    jw_end_arr(w);
    if (!pick) FAIL(E_NOT_FOUND, want ? "%s not found in the project" : "no supported setup file found (.paradev/config.json or .toml, .superset/config.json or .toml, conductor.json, orca.yaml)", want);
    aj *cfg = aj_new(AJ_OBJ), *un = aj_new(AJ_ARR), *map = aj_new(AJ_ARR);
    if (import_one(root, pick, cfg, un, map, err)) { aj_free(cfg); aj_free(un); aj_free(map); return E_INVALID; }
    aj_set_str(cfg, "source", pick);
    char hash[65]; cfg_hash(cfg, hash);
    jw_kstr(w, "source", pick); jw_key(w, "config"); jw_value(w, cfg); jw_key(w, "unsupported"); jw_value(w, un); jw_key(w, "mapped"); jw_value(w, map);
    jw_key(w, "environment"); jw_arr(w); /* the variables each script gets; predecessor names stay set as aliases */
    static const char *const envmap[][2] = { { "CONDUCTOR_ROOT_PATH", "AER_ROOT_PATH" }, { "CONDUCTOR_WORKSPACE_PATH", "AER_WORKSPACE_PATH" }, { "CONDUCTOR_WORKSPACE_NAME", "AER_WORKSPACE_NAME" },
        { "ORCA_ROOT_PATH", "AER_ROOT_PATH" }, { "ORCA_WORKTREE_PATH", "AER_WORKSPACE_PATH" }, { "ORCA_WORKSPACE_NAME", "AER_WORKSPACE_NAME" },
        { "SUPERSET_ROOT_PATH", "AER_ROOT_PATH" }, { "SUPERSET_WORKSPACE_NAME", "AER_WORKSPACE_NAME" }, { "CONDUCTOR_PORT", "AER_PORT" } };
    for (size_t i = 0; i < sizeof envmap / sizeof *envmap; i++) { jw_obj(w); jw_kstr(w, "from", envmap[i][0]); if (*envmap[i][1]) jw_kstr(w, "to", envmap[i][1]); else jw_kstr(w, "note", "not set: aer ai does not reserve ports"); jw_end_obj(w); }
    jw_end_arr(w);
    jw_kstr(w, "config_hash", hash); jw_kbool(w, "dry_run", dry); jw_kbool(w, "trusted", false);
    if (!dry) {
        aj *np = aj_clone(p);
        aj_set(np, "config", cfg); cfg = NULL;
        aj_set_str(np, "config_hash", hash);
        if (aj_get(np, "trusted_hash")) aj_set_str(np, "trusted_hash", ""); /* a new import is untrusted until a person says so */
        aa_host_put(h, AC_COLL_PROJECTS, pid, np);
    }
    aj_free(cfg); aj_free(un); aj_free(map);
    return 0;
}

CMD(c_project_trust) {
    if (!person_local(c)) FAIL(E_DENIED, "only a person at the host computer can trust a project's scripts");
    char pid[48]; aj *p = project_of(h, sarg(a, "project_id"), pid, sizeof pid);
    if (!p) FAIL(E_NOT_FOUND, "project not found");
    const char *hs = aj_str(p, "config_hash", "");
    if (!*hs) FAIL(E_NOT_FOUND, "nothing imported to trust");
    if (!sarg(a, "config_hash") || strcmp(sarg(a, "config_hash"), hs)) FAIL(E_CONFLICT, "the scripts changed since you reviewed them; review again (config_hash %s)", hs);
    bool off = aj_bool(a, "revoke", false);
    aj *np = aj_clone(p); aj_set_str(np, "trusted_hash", off ? "" : hs); aa_host_put(h, AC_COLL_PROJECTS, pid, np);
    jw_kbool(w, "trusted", !off); jw_kstr(w, "config_hash", hs);
    return 0;
}

/* ---------------- jobs ---------------- */
#define MAX_JOBS 32
typedef struct { char id[24], pid_proj[48], sid[48], script[24]; aa_proc proc; bool used, running, cancelled; int fd; int64_t start, end; int code, port; size_t logged;
    bool waiting; char after[24], ck[16], cc[64], cs[48], cp[128], co[64]; /* start_all: started when job `after` succeeds, as the caller that asked */ } job_t;
static int g_slot = -1; /* a waiting job's slot, which the deferred start fills (its id kept) */
static job_t g_j[MAX_JOBS];
static aa_host *g_jh;
static unsigned g_seq;
#define LOG_MAX (1 << 20)

static job_t *job_find(const char *id) { for (int i = 0; i < MAX_JOBS; i++) if (g_j[i].used && id && !strcmp(g_j[i].id, id)) return &g_j[i]; return NULL; }
static void job_log_path(aa_host *h, const char *id, char *out, size_t n) { snprintf(out, n, "%s/jobs/%s.log", aa_host_dir(h), id); }
static void job_drain(job_t *j) {
    char b[8192]; ssize_t k;
    while (j->proc.out >= 0 && (k = read(j->proc.out, b, sizeof b)) > 0)
        if (j->fd >= 0 && j->logged < LOG_MAX) { size_t m = (size_t)k; if (j->logged + m > LOG_MAX) m = LOG_MAX - j->logged; if (write(j->fd, b, m) > 0) j->logged += m; }
}
static void setup_done(job_t *j);
static void job_reap(job_t *j) {
    job_drain(j);
    if (!aa_proc_poll_exit(&j->proc)) return;
    job_drain(j); aa_proc_close_fds(&j->proc);
    if (j->fd >= 0) { close(j->fd); j->fd = -1; }
    j->running = false; j->code = aa_proc_exit_code(&j->proc); j->end = aa_mono_ms();
    char ow[40]; snprintf(ow, sizeof ow, "job:%s", j->id); cmd_port_release(ow); j->port = 0;
    setup_done(j);
}
/* F052 wait_for_setup: the held first prompt goes when setup succeeds; on failure nothing is sent and the session says why */
static void setup_done(job_t *j) {
    aa_host *h = g_jh; aj *s = h && *j->sid ? obj_get(h, AC_COLL_SESSIONS, j->sid) : NULL;
    if (!s || strcmp(aj_str(s, "setup_job", ""), j->id)) return;
    bool closed = aj_bool(s, "closed", false) || aj_bool(s, "archived", false);
    aj *s2 = aj_clone(s); bool wait = aj_bool(s2, "setup_wait", false);
    bool ok = j->code == 0 && !j->cancelled;
    aj_set_str(s2, "setup_state", ok ? "succeeded" : j->cancelled ? "cancelled" : "failed");
    aj_del(s2, "setup_wait");
    char prompt[16384]; snprintf(prompt, sizeof prompt, "%s", aj_str(s2, "setup_prompt", "")); aj_del(s2, "setup_prompt");
    aj *q = aj_get(s2, "queue");
    if (ok && wait) aj_set_bool(s2, "queue_paused", false); /* what waited for setup may go now */
    if (ok && wait && !*prompt && q && q->len) { aj *first = aj_detach_at(q, 0); snprintf(prompt, sizeof prompt, "%s", first->s ? first->s : ""); aj_free(first); }
    if (!ok && wait) { if (*prompt) { aj *nq = aj_clone(q); if (!nq) nq = aj_new(AJ_ARR); aj *one = aj_new_str(prompt); aj *rest = nq; aj *all = aj_new(AJ_ARR); aj_push(all, one); while (rest->len) aj_push(all, aj_detach_at(rest, 0)); aj_free(rest); aj_set(s2, "queue", all); }
                       aj_set_bool(s2, "queue_paused", true); prompt[0] = 0; } /* kept, not sent: retry setup or resume the queue */
    char sid[48]; snprintf(sid, sizeof sid, "%s", j->sid);
    aa_host_put(h, AC_COLL_SESSIONS, sid, s2);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", ok ? "status" : "error");
    char t[200]; snprintf(t, sizeof t, ok ? "Project setup finished." : "Project setup %s (exit %d); the task was kept, not sent. See the job log, then retry setup or resume the queue.", j->cancelled ? "was cancelled" : "failed", j->code);
    aj_set_str(ev, "t", t); aj_set_str(ev, "job", j->id); aa_host_event(h, sid, ev);
    if (ok && wait && *prompt && !closed) { aa_buf e = {0}; if (aa_host_start_run(h, sid, prompt, &e)) { aj *ev2 = aj_new(AJ_OBJ); aj_set_str(ev2, "k", "error"); aj_set_str(ev2, "t", aa_buf_cstr(&e)); aa_host_event(h, sid, ev2); } aa_buf_free(&e); }
}
bool cmd_setup_cancel(aa_host *h, const char *sid) {
    for (int i = 0; sid && i < MAX_JOBS; i++) if (g_j[i].used && g_j[i].waiting && !strcmp(g_j[i].sid, sid)) { g_j[i].waiting = false; g_j[i].cancelled = true; g_j[i].code = -1; g_j[i].end = aa_mono_ms(); } /* F053: stop/close drops what start_all left waiting */
    aj *s = obj_get(h, AC_COLL_SESSIONS, sid); job_t *j = s ? job_find(aj_str(s, "setup_job", "")) : NULL;
    if (!j || !j->running) return false;
    g_jh = h; j->cancelled = true; aa_proc_stop(&j->proc, 300, 300); job_reap(j); /* setup_done: cancelled, nothing sent */
    return true;
}
bool cmd_auto_setup(aa_host *h, const aa_caller *c, const char *sid, const char *prompt) {
    aj *s = obj_get(h, AC_COLL_SESSIONS, sid); if (!s) return false;
    /* the same gate as project.script: an agent below auto mode cannot make scripts run, and a plan-mode session runs none */
    bool agent_low = c && c->session_id && *c->session_id && cmd_caller_mode_cap(h, c) < AM_AUTO;
    /* a schedule, route or other automatic opener carries no person's authority: the session itself must be in auto or full mode */
    bool indirect = c && c->kind && (!strcmp(c->kind, "schedule") || !strcmp(c->kind, "route") || !strcmp(c->kind, "setup"));
    int smode = aa_mode_parse(aj_str(s, "mode", "ask"));
    if (agent_low || smode <= AM_PLAN || (indirect && smode < AM_AUTO)) {
        aa_coll *ps0 = aa_host_coll(h, AC_COLL_PROJECTS); const char *rr0 = aj_str(s, "repo_root", ""); bool has = false;
        for (size_t i = 0; i < ps0->n && *rr0; i++) if (!strcmp(aj_str(ps0->o[i].v, "path", ""), rr0) && *aj_str(aj_get(ps0->o[i].v, "config"), "setup", "")) has = true;
        if (has) { aj *s3 = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_str(s3, "setup_state", "needs_person"); aa_host_put(h, AC_COLL_SESSIONS, sid, s3); }
        return false;
    }
    aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS); const char *rr = aj_str(s, "repo_root", ""); const aj *p = NULL; char pid[48] = "";
    for (size_t i = 0; i < ps->n && *rr; i++) if (!strcmp(aj_str(ps->o[i].v, "path", ""), rr)) { p = ps->o[i].v; snprintf(pid, sizeof pid, "%s", ps->o[i].id); }
    const char *hs = aj_str(p, "config_hash", "");
    if (!p || !*hs || strcmp(aj_str(p, "trusted_hash", ""), hs) || !*aj_str(aj_get(p, "config"), "setup", "")) return false; /* only reviewed, trusted scripts run on their own */
    bool wait = aj_bool(aj_get(p, "config"), "wait_for_setup", false);
    aj *a = aj_new(AJ_OBJ); aj_set_str(a, "action", "start"); aj_set_str(a, "script", "setup"); aj_set_str(a, "session_id", sid); aj_set_str(a, "project_id", pid);
    aa_buf o = {0}, e = {0}; aa_jw w; jw_init(&w, &o); jw_obj(&w);
    aa_caller sys = { .kind = "setup", .client_id = "auto-setup", .principal = "host", .org = aj_str(s, "org", "") };
    int r = c_project_script(h, &sys, a, &w, &e); aj_free(a);
    aj *s2 = obj_copy(h, AC_COLL_SESSIONS, sid);
    if (r) { aj_set_str(s2, "setup_state", "failed"); aj_set_str(s2, "setup_warning", aa_buf_cstr(&e)); wait = false; }
    else {
        jw_end_obj(&w); aj *jo = aj_parse(aa_buf_cstr(&o), o.n, NULL);
        aj_set_str(s2, "setup_job", aj_str(aj_get(jo, "job"), "job_id", "")); aj_set_str(s2, "setup_state", "running"); aj_free(jo);
        if (wait) { aj_set_bool(s2, "setup_wait", true); if (prompt) aj_set_str(s2, "setup_prompt", prompt); }
    }
    aa_host_put(h, AC_COLL_SESSIONS, sid, s2); aa_buf_free(&o); aa_buf_free(&e);
    return wait;
}
void cmd_jobs_tick(aa_host *h) {
    if (g_jh != h) { for (int i = 0; i < MAX_JOBS; i++) if (g_j[i].used && g_j[i].running) { aa_proc_stop(&g_j[i].proc, 100, 100); aa_proc_close_fds(&g_j[i].proc); if (g_j[i].fd >= 0) close(g_j[i].fd); } memset(g_j, 0, sizeof g_j); g_jh = h; }
    for (int i = 0; i < MAX_JOBS; i++) if (g_j[i].used && g_j[i].running) job_reap(&g_j[i]);
    static bool in_tick; if (in_tick) return; /* the deferred start below runs project.script, which ticks */
    in_tick = true;
    for (int i = 0; i < MAX_JOBS; i++) {
        job_t *j = &g_j[i]; if (!j->used || !j->waiting) continue;
        job_t *d = NULL; for (int k = 0; k < MAX_JOBS; k++) if (g_j[k].used && !strcmp(g_j[k].id, j->after)) d = &g_j[k];
        if (d && (d->running || d->waiting)) continue;
        j->waiting = false; j->end = aa_mono_ms();
        if (!d || d->cancelled || d->code != 0) { j->cancelled = true; j->code = -1; continue; } /* what it waited for did not succeed: not started */
        if (*j->sid) { const aj *s = obj_get(h, AC_COLL_SESSIONS, j->sid); /* the session must still be open when its turn comes */
            if (!s || aj_bool(s, "closed", false) || aj_bool(s, "archived", false)) { j->cancelled = true; j->code = -1; continue; } }
        aa_caller dc = { .kind = j->ck, .client_id = j->cc, .session_id = *j->cs ? j->cs : NULL, .principal = j->cp, .org = j->co };
        aj *a = aj_new(AJ_OBJ); aj_set_str(a, "action", "start"); aj_set_str(a, "script", j->script); aj_set_str(a, "project_id", j->pid_proj);
        if (*j->sid) aj_set_str(a, "session_id", j->sid);
        aa_buf b = {0}, e = {0}; aa_jw w; jw_init(&w, &b); jw_obj(&w);
        job_t was = *j; g_slot = i; int r = c_project_script(h, &dc, a, &w, &e); g_slot = -1; /* the same gates as when it was asked for */
        if (r) { *j = was; j->used = true; j->cancelled = false; j->code = -1; j->running = false; j->fd = -1; } /* refused: shown as failed under its id */
        aj_free(a); aa_buf_free(&b); aa_buf_free(&e);
    }
    in_tick = false;
}
bool cmd_jobs_active(void) { for (int i = 0; i < MAX_JOBS; i++) if (g_j[i].used && (g_j[i].running || g_j[i].waiting)) return true; return false; }

static bool env_name_ok(const char *k) {
    if (!*k || !((*k >= 'A' && *k <= 'Z') || *k == '_')) return false;
    for (const char *p = k; *p; p++) if (!((*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) return false;
    /* names that make a shell or an interpreter load or run other code */
    static const char *const deny[] = { "PATH", "HOME", "SHELL", "USER", "IFS", "ENV", "BASH_ENV", "ZDOTDIR", "SHELLOPTS", "BASHOPTS", "PS4", "PROMPT_COMMAND", "CDPATH",
        "NODE_OPTIONS", "NODE_PATH", "RUBYOPT", "RUBYLIB", "JAVA_TOOL_OPTIONS", "_JAVA_OPTIONS", "JDK_JAVA_OPTIONS", "PERLLIB", "LUA_INIT", "LUA_PATH", "LUA_CPATH", NULL };
    for (int i = 0; deny[i]; i++) if (!strcmp(k, deny[i])) return false;
    static const char *const pre[] = { "AER_", "LD_", "DYLD_", "GIT_", "PYTHON", "PERL5", "NPM_CONFIG_", "CONDUCTOR_", "ORCA_", "SUPERSET_", NULL };
    for (int i = 0; pre[i]; i++) if (!strncmp(k, pre[i], strlen(pre[i]))) return false;
    return true;
}
static void write_job(aa_jw *w, const job_t *j) {
    jw_obj(w); jw_kstr(w, "job_id", j->id); jw_kstr(w, "script", j->script); jw_kstr(w, "project_id", j->pid_proj);
    if (*j->sid) jw_kstr(w, "session_id", j->sid);
    if (j->running && j->port > 0) { jw_kint(w, "port", j->port); jw_kint(w, "port_count", 10); }
    if (j->waiting) { jw_kstr(w, "state", "waiting"); jw_kstr(w, "after", j->after); jw_end_obj(w); return; }
    jw_kstr(w, "state", j->running ? "running" : j->cancelled ? "cancelled" : j->code == 0 ? "succeeded" : "failed");
    if (!j->running) { jw_kint(w, "exit_code", j->code); jw_kint(w, "duration_ms", j->end - j->start); }
    if (!j->running && j->code != 0) { jw_key(w, "offer"); jw_arr(w); jw_str(w, "log"); jw_str(w, "retry"); if (strcmp(j->script, "archive")) jw_str(w, "rollback"); jw_end_arr(w); }
    jw_end_obj(w);
}

CMD(c_project_script) {
    cmd_jobs_tick(h);
    const char *action = aj_str(a, "action", "start");
    if (!strcmp(action, "session_setup")) { /* F052: (re)run a session's setup; held messages go when it succeeds */
        const char *sid = cmd_caller_session(c, a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
        if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
        if (aa_host_find_run(h, sid)) FAIL(E_CONFLICT, "the session is working; setup runs before a turn, not during one");
        job_t *old = job_find(aj_str(s, "setup_job", "")); if (old && old->running) FAIL(E_CONFLICT, "setup is already running");
        char sidb[48]; snprintf(sidb, sizeof sidb, "%s", sid);
        aj *sa = aj_new(AJ_OBJ); aj_set_str(sa, "action", "start"); aj_set_str(sa, "script", "setup"); aj_set_str(sa, "session_id", sidb);
        int r = c_project_script(h, c, sa, w, err); aj_free(sa); /* the same gates as any script run */
        if (r) return r;
        job_t *nj = NULL; for (int i = 0; i < MAX_JOBS; i++) if (g_j[i].used && g_j[i].running && !strcmp(g_j[i].sid, sidb) && !strcmp(g_j[i].script, "setup") && (!nj || g_j[i].start >= nj->start)) nj = &g_j[i];
        aj *s2 = obj_copy(h, AC_COLL_SESSIONS, sidb); const aj *q = aj_get(s2, "queue");
        aj_set_str(s2, "setup_job", nj ? nj->id : ""); aj_set_str(s2, "setup_state", "running"); aj_del(s2, "setup_warning");
        if (q && q->len) aj_set_bool(s2, "setup_wait", true); /* the kept task goes when this setup succeeds */
        aa_host_put(h, AC_COLL_SESSIONS, sidb, s2);
        return 0;
    }
    if (!strcmp(action, "override")) { /* F053 per-user: a person's own version of one script, used for their runs and their sessions' */
        if (!person_local(c) || !c->principal) FAIL(E_DENIED, "only a person at the host computer sets their own script overrides");
        const char *script = sarg(a, "script"), *body = aj_str(a, "body", "");
        if (!script || (strcmp(script, "setup") && strcmp(script, "run") && strcmp(script, "archive") && strncmp(script, "terminal:", 9)) || strlen(script) > 23) FAIL(E_INVALID, "script is setup, run, archive or terminal:<name>");
        if (strlen(body) > 16384) FAIL(E_INVALID, "an override is at most 16 KiB");
        char pid[48]; aj *p = project_of(h, sarg(a, "project_id"), pid, sizeof pid);
        if (!p) FAIL(E_NOT_FOUND, "project not found");
        aj *np = aj_clone(p); aj *ov = aj_get(np, "overrides"); if (!ov) { aj_set(np, "overrides", aj_new(AJ_OBJ)); ov = aj_get(np, "overrides"); }
        aj *mine = aj_get(ov, c->principal); if (!mine) { aj_set(ov, c->principal, aj_new(AJ_OBJ)); mine = aj_get(ov, c->principal); }
        if (*body) aj_set_str(mine, script, body); else aj_del(mine, script);
        aa_host_put(h, AC_COLL_PROJECTS, pid, np);
        jw_kstr(w, "script", script); jw_kbool(w, "overridden", *body != 0);
        return 0;
    }
    if (!strcmp(action, "env")) { /* F053 scoped variables: set by a person for one session's workspace; its jobs alone get them */
        const char *sid = sarg(a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
        if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
        if (!person(c)) FAIL(E_DENIED, "workspace variables are set by people");
        const char *role = cmd_role(h, c, s); if (role && !strcmp(role, "observer")) FAIL(E_DENIED, "observers cannot change workspace variables");
        const aj *vars = aj_get(a, "vars");
        if (vars && !person_local(c)) FAIL(E_DENIED, "workspace variables are changed by a person at the host computer (they change what trusted scripts run)");
        if (vars) {
            if (vars->t != AJ_OBJ || vars->len > 32) FAIL(E_INVALID, "vars is an object of at most 32 names");
            for (const aj *e = vars->child; e; e = e->next) {
                if (!env_name_ok(e->key)) FAIL(E_INVALID, "%s is not a variable a workspace may set (A-Z, 0-9, _; not PATH, HOME, LD_*, DYLD_*, GIT_*, AER_* and the like)", e->key);
                if (e->t != AJ_STR || strlen(e->s) > 1024) FAIL(E_INVALID, "the value of %s is text of at most 1024 bytes", e->key);
            }
            char sidb[48]; snprintf(sidb, sizeof sidb, "%s", sid);
            aj *s2 = obj_copy(h, AC_COLL_SESSIONS, sidb); while (aj_get(s2, "script_env")) aj_del(s2, "script_env");
            if (vars->len) aj_set(s2, "script_env", aj_clone(vars));
            aa_host_put(h, AC_COLL_SESSIONS, sidb, s2); s = obj_get(h, AC_COLL_SESSIONS, sidb);
        }
        jw_key(w, "vars"); { const aj *v = aj_get(s, "script_env"); if (v) jw_value(w, v); else { jw_obj(w); jw_end_obj(w); } }
        return 0;
    }
    if (!strcmp(action, "start_all")) { /* F053: every named terminal in its listed order; one with "after" waits for that one to succeed */
        const char *sid = cmd_caller_session(c, a, "session_id"); aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
        if (sid && (!s || !cmd_visible(h, c, s))) FAIL(E_NOT_FOUND, "session not found");
        const char *pq = person(c) && sarg(a, "project_id") ? sarg(a, "project_id") : s ? aj_str(s, "project", NULL) : NULL;
        aj *p = pq ? obj_get(h, AC_COLL_PROJECTS, pq) : NULL;
        if (!p && s) { aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS); const char *sc = aj_str(s, "repo_root", aj_str(s, "cwd", "")); /* as start does: the project at the session's folder */
            for (size_t i = 0; i < ps->n && !p; i++) if (!strcmp(aj_str(ps->o[i].v, "path", ""), sc)) { p = ps->o[i].v; pq = ps->o[i].id; } }
        if (!p) FAIL(E_NOT_FOUND, "project not found");
        const aj *ts = aj_get(aj_get(p, "config"), "terminals");
        if (!ts || !ts->len) FAIL(E_NOT_FOUND, "the project names no terminals to start");
        if (ts->len > 16) FAIL(E_INVALID, "at most 16 terminals start together");
        for (const aj *x = ts->child; x; x = x->next) if (sarg(x, "after")) { /* "after" names one listed before it, so the order is a chain with no loop */
            bool seen = false; for (const aj *y = ts->child; y != x; y = y->next) if (!strcmp(aj_str(y, "name", ""), sarg(x, "after"))) seen = true;
            if (!seen) FAIL(E_INVALID, "terminal %s waits for %s, which is not listed before it", aj_str(x, "name", ""), sarg(x, "after"));
        }
        char pidb[48], sidb[48]; snprintf(pidb, sizeof pidb, "%s", pq); snprintf(sidb, sizeof sidb, "%s", sid ? sid : "");
        char names[16][16], ids[16][24]; int n = 0;
        jw_key(w, "jobs"); jw_arr(w);
        for (const aj *x = ts->child; x; x = x->next, n++) {
            snprintf(names[n], sizeof names[n], "%s", aj_str(x, "name", "")); ids[n][0] = 0;
            char sc[24]; snprintf(sc, sizeof sc, "terminal:%s", names[n]);
            const char *af = sarg(x, "after"); const char *dep = NULL;
            for (int k = 0; af && k < n; k++) if (!strcmp(names[k], af)) dep = ids[k];
            if (af && (!dep || !*dep)) continue; /* what it waits for did not start */
            if (!dep) {
                aj *sa = aj_new(AJ_OBJ); aj_set_str(sa, "action", "start"); aj_set_str(sa, "script", sc); aj_set_str(sa, "project_id", pidb);
                if (*sidb) aj_set_str(sa, "session_id", sidb);
                aa_buf b = {0}; aa_jw w2; jw_init(&w2, &b); jw_obj(&w2);
                int r = c_project_script(h, c, sa, &w2, err); aj_free(sa); jw_end_obj(&w2);
                if (r) { aa_buf_free(&b); jw_end_arr(w); return r; } /* the first refusal is the answer; jobs already started keep running */
                aj *o = aj_parse(b.p, b.n, NULL); const aj *jj = aj_get(o, "job"); snprintf(ids[n], sizeof ids[n], "%s", aj_str(jj, "job_id", ""));
                if (jj) jw_value(w, jj);
                aj_free(o); aa_buf_free(&b);
                continue;
            }
            int slot = -1; for (int i = 0; i < MAX_JOBS && slot < 0; i++) if (!g_j[i].used) slot = i;
            for (int i = 0; i < MAX_JOBS && slot < 0; i++) if (!g_j[i].running && !g_j[i].waiting) slot = i;
            if (slot < 0) { jw_end_arr(w); FAIL(E_UNAVAILABLE, "%d jobs are running; cancel one first", MAX_JOBS); }
            job_t *j = &g_j[slot]; memset(j, 0, sizeof *j); j->fd = -1; j->used = j->waiting = true; j->start = aa_mono_ms();
            snprintf(j->id, sizeof j->id, "j%u%04x", ++g_seq, (unsigned)(aa_now_ms() & 0xffff));
            snprintf(j->pid_proj, sizeof j->pid_proj, "%s", pidb); snprintf(j->sid, sizeof j->sid, "%s", sidb); snprintf(j->script, sizeof j->script, "%s", sc);
            snprintf(j->after, sizeof j->after, "%s", dep);
            snprintf(j->ck, sizeof j->ck, "%s", c && c->kind ? c->kind : ""); snprintf(j->cc, sizeof j->cc, "%s", c && c->client_id ? c->client_id : "");
            snprintf(j->cs, sizeof j->cs, "%s", c && c->session_id ? c->session_id : ""); snprintf(j->cp, sizeof j->cp, "%s", c && c->principal ? c->principal : "");
            snprintf(j->co, sizeof j->co, "%s", c && c->org ? c->org : "");
            snprintf(ids[n], sizeof ids[n], "%s", j->id); write_job(w, j);
        }
        jw_end_arr(w);
        return 0;
    }
    if (strcmp(action, "start") && strcmp(action, "retry") && strcmp(action, "rollback")) {
        if (!strcmp(action, "list")) { jw_key(w, "jobs"); jw_arr(w); for (int i = 0; i < MAX_JOBS; i++) if (g_j[i].used && (person(c) || !strcmp(g_j[i].sid, c->session_id))) write_job(w, &g_j[i]); jw_end_arr(w); return 0; }
        job_t *j = job_find(sarg(a, "job_id"));
        if (!j || !(person(c) || !strcmp(j->sid, c->session_id))) FAIL(E_NOT_FOUND, "job not found");
        if (!strcmp(action, "status")) { jw_key(w, "job"); write_job(w, j); return 0; }
        if (!strcmp(action, "cancel") && j->waiting) { j->waiting = false; j->cancelled = true; j->code = -1; j->end = aa_mono_ms(); jw_key(w, "job"); write_job(w, j); return 0; }
        if (!strcmp(action, "cancel")) { if (j->running) { j->cancelled = true; aa_proc_stop(&j->proc, 300, 300); job_reap(j); } jw_key(w, "job"); write_job(w, j); return 0; }
        if (!strcmp(action, "log")) {
            char lp[PATH_MAX]; job_log_path(h, j->id, lp, sizeof lp);
            size_t n = 0; char *t = NULL; { int fd = open(lp, O_RDONLY | O_CLOEXEC); if (fd >= 0) { t = malloc(65537); ssize_t k = t ? read(fd, t, 65536) : -1; n = k > 0 ? (size_t)k : 0; if (t) t[n] = 0; close(fd); } }
            jw_kstr(w, "log", t ? t : ""); jw_kstr(w, "path", lp); free(t); return 0;
        }
        FAIL(E_INVALID, "action is start, start_all, override, retry, rollback, status, log, cancel or list");
    }
    const char *script = aj_str(a, "script", "setup");
    const char *jid = sarg(a, "job_id");
    char pidb[48] = "", sidb[48] = "";
    if (!strcmp(action, "retry") || !strcmp(action, "rollback")) { /* from a finished job */
        job_t *j = job_find(jid);
        if (!j || !(person(c) || !strcmp(j->sid, c->session_id))) FAIL(E_NOT_FOUND, "job not found");
        if (j->running) FAIL(E_CONFLICT, "the job is still running");
        snprintf(pidb, sizeof pidb, "%s", j->pid_proj); snprintf(sidb, sizeof sidb, "%s", j->sid);
        script = !strcmp(action, "rollback") ? "archive" : j->script;
    }
    const char *sid = *sidb ? sidb : cmd_caller_session(c, a, "session_id");
    aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (sid && (!s || !cmd_visible(h, c, s))) FAIL(E_NOT_FOUND, "session not found");
    if (!person(c) && (!sid || !cmd_agent_controls(h, c, sid))) FAIL(E_DENIED, "an agent may run project scripts only in its own session");
    if (!person(c) && cmd_caller_mode_cap(h, c) < AM_AUTO) FAIL(E_DENIED, "running project scripts needs auto or full mode");
    /* an agent gets its own session's project only (never a project_id it names) */
    const char *pq = *pidb ? pidb : person(c) && sarg(a, "project_id") ? sarg(a, "project_id") : s ? aj_str(s, "project", NULL) : NULL;
    aj *p = pq ? obj_get(h, AC_COLL_PROJECTS, pq) : NULL;
    if (!p && s) { aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS); const char *sc = aj_str(s, "repo_root", aj_str(s, "cwd", "")); for (size_t i = 0; i < ps->n; i++) if (!strcmp(aj_str(ps->o[i].v, "path", ""), sc)) { p = ps->o[i].v; pq = ps->o[i].id; } }
    if (!p) FAIL(E_NOT_FOUND, "project not found");
    const char *hs = aj_str(p, "config_hash", "");
    if (!*hs) FAIL(E_NOT_FOUND, "this project has no imported scripts (project.import)");
    if (strcmp(aj_str(p, "trusted_hash", ""), hs)) FAIL(E_DENIED, "review and trust this project's scripts first (project.trust with config_hash %s)", hs);
    const aj *cfg = aj_get(p, "config");
    const char *body = NULL;
    if (!strcmp(script, "setup") || !strcmp(script, "run") || !strcmp(script, "archive")) body = aj_str(cfg, script, NULL);
    else if (!strncmp(script, "terminal:", 9)) { const aj *ts = aj_get(cfg, "terminals"); for (const aj *x = ts ? ts->child : NULL; x; x = x->next) if (!strcmp(aj_str(x, "name", ""), script + 9)) body = aj_str(x, "command", NULL); }
    { /* F053: the person's own override, for their own runs and for runs in sessions they own */
        const char *who = person(c) ? (c ? c->principal : NULL) : s ? aj_str(s, "owner", NULL) : NULL;
        const aj *mine = who ? aj_get(aj_get(p, "overrides"), who) : NULL;
        if (mine && sarg(mine, script) && *sarg(mine, script)) body = sarg(mine, script);
    }
    if (!body || !*body) FAIL(E_NOT_FOUND, "the project defines no %s script", script);
    /* where: the session's folder (a worktree) or the project; cwd from the config must stay inside */
    const char *root = aj_str(p, "path", ""), *ws = s ? aj_str(s, "cwd", root) : root;
    char wsr[PATH_MAX], cwd[PATH_MAX];
    if (!realpath(ws, wsr)) FAIL(E_NOT_FOUND, "workspace folder missing: %s", ws);
    snprintf(cwd, sizeof cwd, "%s", wsr);
    if (sarg(cfg, "cwd")) {
        char want[PATH_MAX]; snprintf(want, sizeof want, "%s/%s", wsr, sarg(cfg, "cwd"));
        size_t L = strlen(wsr);
        if (!realpath(want, cwd) || strncmp(cwd, wsr, L) || (cwd[L] && cwd[L] != '/')) FAIL(E_INVALID, "the config's cwd '%s' is not a folder inside the workspace", sarg(cfg, "cwd"));
    }
    int slot = g_slot;
    for (int i = 0; i < MAX_JOBS && slot < 0; i++) if (!g_j[i].used) slot = i;
    for (int i = 0; i < MAX_JOBS && slot < 0; i++) if (!g_j[i].running && !g_j[i].waiting) slot = i; /* reuse the oldest finished */
    if (slot < 0) FAIL(E_UNAVAILABLE, "%d jobs are running; cancel one first", MAX_JOBS);
    /* F053 shell: from the person's settings (never the repository file), at a fixed path */
    char shv[16], shp[32]; cmd_setting(h, aj_str(p, "path", ""), "scripts.shell", shv, sizeof shv);
    snprintf(shp, sizeof shp, "/bin/%s", !strcmp(shv, "bash") || !strcmp(shv, "zsh") ? shv : "sh");
    if (access(shp, X_OK)) FAIL(E_UNAVAILABLE, "the chosen shell %s is not on this computer (setting scripts.shell)", shp);
    job_t *j = &g_j[slot]; char keep[24]; snprintf(keep, sizeof keep, "%s", g_slot >= 0 ? j->id : "");
    memset(j, 0, sizeof *j); j->fd = -1;
    if (*keep) snprintf(j->id, sizeof j->id, "%s", keep); /* the id start_all already gave out */
    else snprintf(j->id, sizeof j->id, "j%u%04x", ++g_seq, (unsigned)(aa_now_ms() & 0xffff));
    snprintf(j->pid_proj, sizeof j->pid_proj, "%s", pq); snprintf(j->sid, sizeof j->sid, "%s", sid ? sid : ""); snprintf(j->script, sizeof j->script, "%s", script);
    /* environment: inherited minus aer's own, plus the workspace variables and the config's env */
    const char *base = strrchr(wsr, '/'); base = base ? base + 1 : wsr;
    extern char **environ;
    size_t ne = 0; for (char **x = environ; *x; x++) ne++;
    aj *menv = aj_new(AJ_OBJ); /* the config's variables, then this session's own (F053), which win */
    { const aj *ce = aj_get(cfg, "env"); for (const aj *e = ce && ce->t == AJ_OBJ ? ce->child : NULL; e; e = e->next) if (e->t == AJ_STR) aj_set_str(menv, e->key, e->s);
      const aj *se = s ? aj_get(s, "script_env") : NULL; for (const aj *e = se && se->t == AJ_OBJ ? se->child : NULL; e; e = e->next) if (e->t == AJ_STR) aj_set_str(menv, e->key, e->s); }
    const aj *cenv = menv;
    size_t nce = cenv->len;
    const char **env = calloc(ne + nce + 16, sizeof *env);
    char (*kv)[PATH_MAX + 40] = calloc(16 + nce, sizeof *kv);
    if (!env || !kv) { free(env); free(kv); aj_free(menv); FAIL(E_INTERNAL, "out of memory"); }
    { char ow[40]; snprintf(ow, sizeof ow, "job:%s", j->id); /* 10 consecutive ports, as Conductor gives CONDUCTOR_PORT */
      j->port = cmd_port_claim(h, ow, script, sid, 0, 10, false, err);
      if (j->port < 0) { free(env); free(kv); aj_free(menv); memset(j, 0, sizeof *j); return E_UNAVAILABLE; } }
    size_t k = 0, nk = 0;
    for (char **x = environ; *x; x++) {
        if (!strncmp(*x, "PORT=", 5) || !strncmp(*x, "AER_", 4) || !strncmp(*x, "CONDUCTOR_", 10) || !strncmp(*x, "ORCA_", 5) || !strncmp(*x, "SUPERSET_", 9)) continue;
        bool over = false;
        for (const aj *e = nce ? cenv->child : NULL; e; e = e->next) { size_t L = strlen(e->key); if (!strncmp(*x, e->key, L) && (*x)[L] == '=') over = true; }
        if (!over) env[k++] = *x;
    }
    static const char *const rootv[] = { "AER_ROOT_PATH", "CONDUCTOR_ROOT_PATH", "ORCA_ROOT_PATH", "SUPERSET_ROOT_PATH", NULL };
    static const char *const wsv[] = { "AER_WORKSPACE_PATH", "CONDUCTOR_WORKSPACE_PATH", "ORCA_WORKTREE_PATH", NULL };
    static const char *const namev[] = { "AER_WORKSPACE_NAME", "CONDUCTOR_WORKSPACE_NAME", "ORCA_WORKSPACE_NAME", "SUPERSET_WORKSPACE_NAME", NULL };
    for (int i = 0; rootv[i]; i++) { snprintf(kv[nk], sizeof kv[nk], "%s=%s", rootv[i], root); env[k++] = kv[nk++]; }
    for (int i = 0; wsv[i]; i++) { snprintf(kv[nk], sizeof kv[nk], "%s=%s", wsv[i], wsr); env[k++] = kv[nk++]; }
    for (int i = 0; namev[i]; i++) { snprintf(kv[nk], sizeof kv[nk], "%s=%s", namev[i], base); env[k++] = kv[nk++]; }
    for (const aj *e = nce ? cenv->child : NULL; e; e = e->next) if (e->t == AJ_STR && env_name_ok(e->key)) { snprintf(kv[nk], sizeof kv[nk], "%s=%s", e->key, e->s); env[k++] = kv[nk++]; }
    static const char *const portv[] = { "AER_PORT", "CONDUCTOR_PORT", "PORT", NULL }; /* the config's own PORT wins */
    for (int i = 0; portv[i]; i++) if (i < 2 || !(nce && aj_get(cenv, "PORT"))) { snprintf(kv[nk], sizeof kv[nk], "%s=%d", portv[i], j->port); env[k++] = kv[nk++]; }
    env[k] = NULL;
    char logdir[PATH_MAX]; snprintf(logdir, sizeof logdir, "%s/jobs", aa_host_dir(h)); mkdir(logdir, 0700);
    char lp[PATH_MAX]; job_log_path(h, j->id, lp, sizeof lp);
    j->fd = open(lp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    aa_buf sc = {0}; aa_buf_printf(&sc, "set -e\n%s\n", body);
    const char *argv[] = { shp, "-c", aa_buf_cstr(&sc), NULL };
    aa_spawn_opts o = { .argv = argv, .env = env, .cwd = cwd, .merge_stderr = true };
    int rr = aa_proc_spawn(&j->proc, &o);
    aa_buf_free(&sc); free(env); free(kv); aj_free(menv);
    if (rr) { if (j->fd >= 0) close(j->fd); { char ow[40]; snprintf(ow, sizeof ow, "job:%s", j->id); cmd_port_release(ow); } memset(j, 0, sizeof *j); FAIL(E_UNAVAILABLE, "could not start the script: %s", strerror(-rr)); }
    if (j->proc.in >= 0) { close(j->proc.in); j->proc.in = -1; }
    aa_set_nonblock(j->proc.out);
    j->used = j->running = true; j->start = aa_mono_ms();
    jw_key(w, "job"); write_job(w, j);
    return 0;
}
