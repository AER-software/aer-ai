/* F085 local triggers: folder changes, git HEAD/branch changes and a periodic command's failure.
 * Polling, bounded per tick; a burst (a build writing 500 files) becomes one event after
 * debounce_ms of quiet; cooldown_ms spaces events; changes made while an aer run works in the
 * folder are absorbed into the baseline (self-generated loopback). Events go through
 * events.ingest, so routes, filters and the event log apply. Runtime state is not journaled:
 * after a restart the first scan is the new baseline. */
#include "cmd_int.h"
#include "git/git.h"
#include "git/wtcopy.h"
#include "platform/proc.h"
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_TRIG 64
#define SCAN_MAX 20000
typedef struct {
    char id[48];
    bool init; uint64_t fp; char head[160];
    int64_t pending_since, last_change, last_fire, next_poll;
    aa_proc proc; bool running; int64_t run_started; aa_buf tail;
} trig;
static trig g_t[MAX_TRIG];
static int g_budget;
static double g_root_ino, g_root_dev; static bool g_root_bad; /* identity of the folder being scanned */ /* entries all folder scans may visit in one tick */
static aa_host *g_for;

static trig *slot(const char *id) {
    trig *fr = NULL;
    for (int i = 0; i < MAX_TRIG; i++) { if (!strcmp(g_t[i].id, id)) return &g_t[i]; if (!fr && !g_t[i].id[0]) fr = &g_t[i]; }
    if (fr) { memset(fr, 0, sizeof *fr); snprintf(fr->id, sizeof fr->id, "%s", id); }
    return fr;
}
static uint64_t mix(uint64_t h, const void *p, size_t n) { const unsigned char *s = p; for (size_t i = 0; i < n; i++) { h ^= s[i]; h *= 1099511628211ULL; } return h; }
static bool ignored(const char *rel, const aj *ign) {
    for (size_t i = 0; ign && ign->t == AJ_ARR && i < ign->len && i < 64; i++) { const aj *e = aj_at(ign, i); if (e && e->t == AJ_STR && aa_wt_match(e->s, rel)) return true; }
    return false;
}
/* fingerprint of names, sizes and mtimes; .git and the host's own state folder are skipped */
static void scan(const char *root, const char *rel, const aj *ign, const char *skip, uint64_t *h, int *n, int depth) {
    if (depth > 24 || *n >= SCAN_MAX || g_budget <= 0) return;
    char full[PATH_MAX]; snprintf(full, sizeof full, "%s%s%s", root, *rel ? "/" : "", rel);
    if (skip && !strcmp(full, skip)) return;
    DIR *d = opendir(full); if (!d) return;
    if (depth == 0 && g_root_ino > 0) { /* the folder actually opened must be the one connected (no swap race) */
        struct stat rs;
        if (fstat(dirfd(d), &rs) || (double)rs.st_ino != g_root_ino || (double)rs.st_dev != g_root_dev) { closedir(d); g_root_bad = true; return; }
    }
    struct dirent *e;
    while ((e = readdir(d)) && *n < SCAN_MAX && g_budget > 0) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, ".git")) continue;
        char r2[PATH_MAX]; snprintf(r2, sizeof r2, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        if (ignored(r2, ign)) continue;
        char f2[PATH_MAX]; snprintf(f2, sizeof f2, "%s/%s", root, r2);
        struct stat st; if (lstat(f2, &st)) continue;
        (*n)++; g_budget--;
        *h = mix(*h, r2, strlen(r2));
        long long v[2] = { (long long)st.st_size, (long long)st.st_mtime };
#if defined(__APPLE__)
        long long ns = st.st_mtimespec.tv_nsec;
#else
        long long ns = st.st_mtim.tv_nsec;
#endif
        *h = mix(*h, v, sizeof v); *h = mix(*h, &ns, sizeof ns);
        if (S_ISDIR(st.st_mode)) scan(root, r2, ign, skip, h, n, depth + 1);
    }
    closedir(d);
}
/* an aer run is active in (or over) this folder: its writes are ours, not a trigger */
static bool own_run_inside(aa_host *h, const char *path) {
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    size_t pl = strlen(path);
    for (size_t i = 0; i < ss->n; i++) {
        if (!aa_host_find_run(h, ss->o[i].id)) continue;
        const char *cwd = aj_str(ss->o[i].v, "cwd", ""); size_t cl = strlen(cwd);
        if ((!strncmp(cwd, path, pl) && (cwd[pl] == '/' || !cwd[pl])) || (!strncmp(path, cwd, cl) && (path[cl] == '/' || !path[cl]))) return true;
    }
    return false;
}
/* the stored path was resolved at connect time; a folder swapped for a symlink since then is not followed */
static bool path_same(const char *path) { char r[PATH_MAX]; return *path && realpath(path, r) && !strcmp(r, path); }
static void fire(aa_host *h, const char *src_id, const char *event, aj *payload) {
    aj *a = aj_new(AJ_OBJ);
    aj_set_str(a, "source", src_id); aj_set_str(a, "event", event); aj_set(a, "payload", payload);
    aa_buf o = {0}, e = {0}; aa_jw w; jw_init(&w, &o); jw_obj(&w);
    aa_caller sys = { .kind = "trigger", .client_id = src_id, .principal = "router" };
    c_events_ingest(h, &sys, a, &w, &e);
    aj_free(a); aa_buf_free(&o); aa_buf_free(&e);
}

static void tick_folder(aa_host *h, const char *id, const aj *s, trig *t, int64_t now) {
    if (now < t->next_poll || g_budget <= 0) return;
    t->next_poll = now + 1000;
    const char *path = aj_str(s, "path", "");
    if (!path_same(path)) return;
    char skip[PATH_MAX]; if (!realpath(aa_host_dir(h), skip)) skip[0] = 0;
    uint64_t fp = 1469598103934665603ULL; int n = 0;
    g_root_ino = aj_num(s, "ino", 0); g_root_dev = aj_num(s, "dev", 0); g_root_bad = false;
    scan(path, "", aj_get(s, "ignore"), skip[0] ? skip : NULL, &fp, &n, 0);
    if (g_root_bad) return;
    if (g_budget <= 0) return; /* incomplete scan: not a valid fingerprint; next tick resumes the rotation */
    if (!t->init) { t->init = true; t->fp = fp; return; }
    if (own_run_inside(h, path)) { t->fp = fp; t->pending_since = 0; return; }
    if (fp != t->fp) { t->fp = fp; t->last_change = now; if (!t->pending_since) t->pending_since = now; }
    int64_t deb = AJ_INT(int64_t, s, "debounce_ms", 2000), cool = AJ_INT(int64_t, s, "cooldown_ms", 0);
    if (t->pending_since && now - t->last_change >= deb && now - t->last_fire >= cool) {
        aj *p = aj_new(AJ_OBJ); char title[200]; snprintf(title, sizeof title, "files changed in %s", aj_str(s, "name", path));
        aj_set_str(p, "title", title); aj_set_str(p, "path", path); aj_set_num(p, "entries", n); aj_set_bool(p, "truncated", n >= SCAN_MAX);
        aj_set_num(p, "burst_ms", (double)(t->last_change - t->pending_since));
        t->pending_since = 0; t->last_fire = now;
        fire(h, id, "changed", p);
    }
}
static void tick_git(aa_host *h, const char *id, const aj *s, trig *t, int64_t now) {
    if (now < t->next_poll) return;
    t->next_poll = now + 2000;
    const char *path = aj_str(s, "path", "");
    if (!path_same(path)) return;
    aa_buf o = {0}; const char *args[] = { "rev-parse", "HEAD", "--symbolic-full-name", "HEAD", NULL };
    if (aa_git(path, args, &o, 5000)) { aa_buf_free(&o); return; }
    char cur[160]; snprintf(cur, sizeof cur, "%.*s", (int)(o.n > 159 ? 159 : o.n), o.p ? o.p : "");
    aa_buf_free(&o);
    if (!t->init) { t->init = true; snprintf(t->head, sizeof t->head, "%s", cur); return; }
    if (!strcmp(cur, t->head)) return;
    if (own_run_inside(h, path)) { snprintf(t->head, sizeof t->head, "%s", cur); return; }
    const char *nl_old = strchr(t->head, '\n'), *nl_new = strchr(cur, '\n');
    bool branch = !nl_old || !nl_new || strcmp(nl_old, nl_new);
    if (now - t->last_fire < AJ_INT(int64_t, s, "cooldown_ms", 0)) return; /* keep the old head: fires after cooldown */
    aj *p = aj_new(AJ_OBJ);
    char sha[48]; snprintf(sha, sizeof sha, "%.*s", (int)strcspn(cur, "\n"), cur);
    aj_set_str(p, "title", branch ? "branch switched" : "new commit"); aj_set_str(p, "head", sha);
    aj_set_str(p, "ref", nl_new ? nl_new + 1 : ""); aj_set_str(p, "path", path);
    snprintf(t->head, sizeof t->head, "%s", cur); t->last_fire = now;
    fire(h, id, branch ? "branch" : "commit", p);
}
static void tick_command(aa_host *h, const char *id, const aj *s, trig *t, int64_t now) {
    if (!aj_bool(s, "set_up_by_person", false)) return; /* never a command that did not come through the person-only gate */
    if (t->running) { /* drain output (keep a 2 KB tail) and collect the exit */
        char b[4096]; ssize_t k;
        while (t->proc.out >= 0 && (k = read(t->proc.out, b, sizeof b)) > 0) { aa_buf_put(&t->tail, b, (size_t)k); if (t->tail.n > 4096) { memmove(t->tail.p, t->tail.p + t->tail.n - 2048, 2048); t->tail.n = 2048; } }
        int64_t lim = AJ_INT(int64_t, s, "interval_ms", 60000);
        if (!aa_proc_poll_exit(&t->proc)) {
            if (aa_mono_ms() - t->run_started > lim) { aa_proc_stop(&t->proc, 100, 100); }
            return;
        }
        aa_proc_close_fds(&t->proc); t->running = false;
        int code = aa_proc_exit_code(&t->proc);
        if (code != 0 && now - t->last_fire >= AJ_INT(int64_t, s, "cooldown_ms", 0)) {
            aj *p = aj_new(AJ_OBJ); char title[200]; snprintf(title, sizeof title, "%s failed (exit %d)", aj_str(s, "name", "command"), code);
            aj_set_str(p, "title", title); aj_set_num(p, "exit_code", code);
            aj_set_str(p, "output", aa_buf_cstr(&t->tail));
            t->last_fire = now;
            fire(h, id, "failed", p);
        }
        t->tail.n = 0;
        return;
    }
    if (now < t->next_poll) return;
    t->next_poll = now + AJ_INT(int64_t, s, "interval_ms", 60000);
    const aj *av = aj_get(s, "argv");
    const char *argv[33]; int n = 0;
    for (size_t i = 0; av && av->t == AJ_ARR && i < av->len && n < 32; i++) { const aj *e = aj_at(av, i); if (e && e->t == AJ_STR) argv[n++] = e->s; }
    argv[n] = NULL;
    if (!n) return;
    const char *cwd = aj_str(s, "path", "");
    aa_spawn_opts o = { .argv = argv, .cwd = *cwd ? cwd : NULL, .merge_stderr = true };
    if (aa_proc_spawn(&t->proc, &o)) return;
    if (t->proc.in >= 0) { close(t->proc.in); t->proc.in = -1; }
    if (t->proc.out >= 0) aa_set_nonblock(t->proc.out);
    t->running = true; t->run_started = aa_mono_ms();
}

void cmd_triggers_tick(aa_host *h, int64_t now) {
    if (g_for != h) { /* a new host (tests open several): forget runtime state */
        for (int i = 0; i < MAX_TRIG; i++) { if (g_t[i].running) { aa_proc_stop(&g_t[i].proc, 100, 100); aa_proc_close_fds(&g_t[i].proc); } aa_buf_free(&g_t[i].tail); }
        memset(g_t, 0, sizeof g_t); g_for = h;
    }
    g_budget = 40000;
    static size_t rot; rot++; /* a different source goes first each tick: the budget cannot starve one */
    aa_coll *cs = aa_host_coll(h, AC_COLL_SOURCES);
    size_t total = cs->n;
    for (size_t j = 0; j < total && j < cs->n; j++) {
        size_t i = (j + rot) % cs->n;
        const aj *s = cs->o[i].v; const char *k = aj_str(s, "kind", "");
        bool f = !strcmp(k, "folder"), g = !strcmp(k, "git"), c = !strcmp(k, "command");
        if (!(f || g || c) || !aj_bool(s, "on", true)) continue;
        char id[48]; snprintf(id, sizeof id, "%s", cs->o[i].id);
        trig *t = slot(id); if (!t) continue;
        if (f) tick_folder(h, id, s, t, now); else if (g) tick_git(h, id, s, t, now); else tick_command(h, id, s, t, now);
        cs = aa_host_coll(h, AC_COLL_SOURCES); /* firing may have written to the store */
    }
}
bool cmd_triggers_active(aa_host *h) {
    aa_coll *cs = aa_host_coll(h, AC_COLL_SOURCES);
    for (size_t i = 0; i < cs->n; i++) { const char *k = aj_str(cs->o[i].v, "kind", ""); if (!strcmp(k, "folder") || !strcmp(k, "git") || !strcmp(k, "command")) return true; }
    return false;
}
