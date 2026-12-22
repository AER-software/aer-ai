/* F030 several accounts per agent. Each account is its own config folder inside aer's state
 * (CLAUDE_CONFIG_DIR for Claude, CODEX_HOME for Codex); signing in uses the agent's own login in
 * that folder, so aer never handles the credentials. A session keeps the account it was opened
 * with; switching applies to the next turn and starts a new conversation in that account.
 * Diagnostics never include account names, folders or files. */
#define _XOPEN_SOURCE 700
#include "cmd_int.h"
#include <ctype.h>
#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

static bool name_ok(const char *s) { if (!s || !*s || strlen(s) > 48) return false; for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '-' || *s == '_')) return false; return true; }
static const char *var_for(const char *agent) {
    if (!agent) return NULL;
    if (!strcmp(agent, "codex")) return "CODEX_HOME";
    if (!strcmp(agent, "claude") || !strcmp(agent, "fixture")) return "CLAUDE_CONFIG_DIR"; /* fixture stands in for claude in tests */
    return NULL;
}
static void akey(const char *agent, const char *name, char k[128]) { snprintf(k, 128, "account:%s:%s", agent, name); }
static void adir(aa_host *h, const char *agent, const char *name, char *out, size_t n) { snprintf(out, n, "%s/accounts/%s/%s", aa_host_dir(h), agent, name); }
/* signed in as far as files show: claude keeps .credentials.json (or the system keychain), codex auth.json */
static const char *signed_in(const char *agent, const char *dir) {
    char p[PATH_MAX]; struct stat st;
    snprintf(p, sizeof p, "%s/%s", dir, !strcmp(agent, "codex") ? "auth.json" : ".credentials.json");
    if (!stat(p, &st)) return "yes";
    return !strcmp(agent, "codex") ? "no" : "unknown (may be in the system keychain)";
}

int cmd_account_env(aa_host *h, const char *agent, const char *name, aa_strv *env, aa_buf *err); /* used by host.c */
/* environment for a session's account; -1 with err when it is gone */
int cmd_account_env(aa_host *h, const char *agent, const char *name, aa_strv *env, aa_buf *err) {
    const char *v = var_for(agent); char k[128]; akey(agent, name, k);
    if (!v || !obj_get(h, AC_COLL_SETTINGS, k)) { aa_buf_printf(err, "account %s for %s was removed; choose another", name, agent); return -1; }
    char d[PATH_MAX]; adir(h, agent, name, d, sizeof d);
    aa_buf b = {0}; aa_buf_printf(&b, "%s=%s", v, d); aa_strv_push(env, aa_buf_cstr(&b)); aa_buf_free(&b);
    return 0;
}
int cmd_account_check(aa_host *h, const char *agent, const char *name, aa_buf *err) {
    char k[128]; akey(agent, name, k);
    if (!var_for(agent)) { aa_buf_printf(err, "%s does not support separate accounts here", agent); return E_UNAVAILABLE; }
    if (!name_ok(name) || !obj_get(h, AC_COLL_SETTINGS, k)) { aa_buf_printf(err, "no %s account %s", agent, name ? name : ""); return E_NOT_FOUND; }
    return 0;
}

static void login_hint(aa_jw *w, const char *agent, const char *dir) {
    jw_key(w, "login"); jw_obj(w);
    jw_kstr(w, "variable", var_for(agent)); jw_kstr(w, "folder", dir);
    jw_key(w, "argv"); jw_arr(w); jw_str(w, !strcmp(agent, "codex") ? "codex" : "claude"); if (!strcmp(agent, "codex")) jw_str(w, "login"); else jw_str(w, "/login"); jw_end_arr(w);
    jw_kstr(w, "note", "the agent's own sign-in, run with that variable set (aer never sees the password or token)");
    jw_end_obj(w);
}

CMD(c_accounts_add) {
    if (!local_person(c)) FAIL(E_DENIED, "accounts are added by a person at this computer");
    const char *agent = sarg(a, "agent"), *name = sarg(a, "name");
    if (!var_for(agent)) FAIL(E_INVALID, "agent is claude or codex");
    if (!name_ok(name)) FAIL(E_INVALID, "name: letters, digits, - _");
    char k[128]; akey(agent, name, k); if (obj_get(h, AC_COLL_SETTINGS, k)) FAIL(E_CONFLICT, "%s already has an account named %s", agent, name);
    char d[PATH_MAX]; snprintf(d, sizeof d, "%s/accounts", aa_host_dir(h)); mkdir(d, 0700);
    snprintf(d, sizeof d, "%s/accounts/%s", aa_host_dir(h), agent); mkdir(d, 0700);
    adir(h, agent, name, d, sizeof d); if (mkdir(d, 0700) && errno != EEXIST) FAIL(E_INTERNAL, "cannot create %s", d);
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "agent", agent); aj_set_str(x, "name", name); if (sarg(a, "label")) aj_set_str(x, "label", sarg(a, "label"));
    aa_host_put(h, AC_COLL_SETTINGS, k, x);
    jw_kstr(w, "account", name); jw_kstr(w, "agent", agent); login_hint(w, agent, d);
    return 0;
}
CMD(c_accounts_login) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer signs in");
    const char *agent = sarg(a, "agent"), *name = sarg(a, "name");
    int r = cmd_account_check(h, agent, name, err); if (r) return r;
    char d[PATH_MAX]; adir(h, agent, name, d, sizeof d);
    jw_kstr(w, "signed_in", signed_in(agent, d)); login_hint(w, agent, d);
    jw_kstr(w, "restart", "sessions already running keep their sign-in until their next turn");
    return 0;
}
CMD(c_accounts_list) {
    (void)a; (void)err;
    if (!local_person(c)) FAIL(E_DENIED, "accounts are listed to a person at this computer");
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS), *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    jw_key(w, "accounts"); jw_arr(w);
    for (size_t i = 0; i < st->n; i++) if (!strncmp(st->o[i].id, "account:", 8)) {
        const aj *x = st->o[i].v; const char *ag = aj_str(x, "agent", ""), *nm = aj_str(x, "name", "");
        char d[PATH_MAX]; adir(h, ag, nm, d, sizeof d);
        int running = 0;
        for (size_t j = 0; j < ss->n; j++) if (!strcmp(aj_str(ss->o[j].v, "account", ""), nm) && !strcmp(aj_str(ss->o[j].v, "agent", ""), ag) && aa_host_find_run(h, ss->o[j].id)) running++;
        jw_obj(w); jw_kstr(w, "agent", ag); jw_kstr(w, "name", nm); if (sarg(x, "label")) jw_kstr(w, "label", aj_str(x, "label", ""));
        jw_kstr(w, "signed_in", signed_in(ag, d)); jw_kint(w, "running_sessions", running); jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kstr(w, "default", "sessions without an account use the agent's usual sign-in");
    return 0;
}
static int rm_cb(const char *p, const struct stat *sb, int fl, struct FTW *f) { (void)sb; (void)fl; (void)f; return remove(p); }
CMD(c_accounts_remove) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer removes accounts");
    const char *agent = sarg(a, "agent"), *name = sarg(a, "name");
    int r = cmd_account_check(h, agent, name, err); if (r) return r;
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    for (size_t j = 0; j < ss->n; j++) if (!strcmp(aj_str(ss->o[j].v, "account", ""), name) && !strcmp(aj_str(ss->o[j].v, "agent", ""), agent) && aa_host_find_run(h, ss->o[j].id))
        FAIL(E_CONFLICT, "session %s is running on this account; stop it first", ss->o[j].id);
    char k[128]; akey(agent, name, k); aa_host_del(h, AC_COLL_SETTINGS, k);
    char d[PATH_MAX]; adir(h, agent, name, d, sizeof d); nftw(d, rm_cb, 16, FTW_DEPTH | FTW_PHYS); /* aer's own folder: its sign-in goes with it */
    jw_kbool(w, "removed", true);
    return 0;
}
/* switch a session's account; it applies from the next turn, which starts a new conversation */
CMD(c_session_set_account) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer switches accounts");
    const char *sid = sarg(a, "session_id"); aj *s0 = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s0 || !cmd_visible(h, c, s0)) FAIL(E_NOT_FOUND, "session not found");
    char agent[64]; snprintf(agent, sizeof agent, "%s", aj_str(s0, "agent", ""));
    const char *name = sarg(a, "account");
    if (name && *name) { int r = cmd_account_check(h, agent, name, err); if (r) return r; }
    static const char *const SETTLED[] = { "succeeded", "failed", "cancelled", "interrupted", "spawn_failed", "timeout", "paused", "idle", "new", NULL };
    const char *st = aj_str(s0, "state", "new"); bool settled = false;
    for (int i = 0; SETTLED[i]; i++) if (!strcmp(st, SETTLED[i])) settled = true;
    if (aa_host_find_run(h, sid) || !settled || (aj_get(s0, "queue") && aj_get(s0, "queue")->len)) FAIL(E_CONFLICT, "the session is %s; switching needs a restart: stop it, then switch", st);
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sid);
    bool changed = strcmp(aj_str(s, "account", ""), name ? name : "");
    if (name && *name) aj_set_str(s, "account", name); else aj_del(s, "account");
    if (changed) aj_set_bool(s, "resume_native", false); /* the conversation lives in the old account */
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    jw_kstr(w, "account", name && *name ? name : "default");
    jw_kstr(w, "restart", changed ? "the next turn starts a new conversation in this account; the history stays here" : "unchanged");
    return 0;
}

/* diagnostics: versions and counts only. No account names or folders, paths, prompts, tokens or
 * settings values. */
CMD(c_diagnostics_export) {
    (void)a; (void)err;
    if (!local_person(c)) FAIL(E_DENIED, "diagnostics are exported by a person at this computer");
    jw_kstr(w, "version", AA_VERSION);
#if defined(__APPLE__)
    jw_kstr(w, "os", "macos");
#elif defined(__linux__)
    jw_kstr(w, "os", "linux");
#else
    jw_kstr(w, "os", "other");
#endif
    size_t np = 0; const aa_profile *ps = aa_profiles(&np);
    jw_key(w, "agents"); jw_arr(w);
    for (size_t i = 0; i < np; i++) { if (!strcmp(ps[i].id, "fixture")) continue; aa_probe pr; aa_probe_profile(&ps[i], NULL, NULL, &pr); jw_obj(w); jw_kstr(w, "id", ps[i].id); jw_kstr(w, "state", aa_probe_state_name(pr.st)); if (pr.st == PS_READY) jw_kstr(w, "version", pr.version); jw_end_obj(w); }
    jw_end_arr(w);
    static const char *const CN[] = { "projects", "sessions", "decisions", "notes", "schedules", "routes", "sources", "evlog", "hosts", "devices", "grants", "mail", "tasks", "org", "settings" };
    jw_key(w, "counts"); jw_obj(w);
    for (int i = 0; i < AC_COLL__COUNT; i++) jw_kint(w, CN[i], (long long)aa_host_coll(h, (aa_coll_id)i)->n);
    jw_end_obj(w);
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS); int st[8] = {0}; static const char *const SN[] = { "running", "succeeded", "failed", "waiting", "other" };
    for (size_t i = 0; i < ss->n; i++) { const char *x = aj_str(ss->o[i].v, "state", ""); st[!strcmp(x, "running") ? 0 : !strcmp(x, "succeeded") ? 1 : !strcmp(x, "failed") ? 2 : !strncmp(x, "waiting", 7) ? 3 : 4]++; }
    jw_key(w, "session_states"); jw_obj(w); for (int i = 0; i < 5; i++) jw_kint(w, SN[i], st[i]); jw_end_obj(w);
    jw_kstr(w, "excluded", "paths, prompts, transcripts, settings values, account names and folders, tokens");
    return 0;
}
