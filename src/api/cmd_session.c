/* Sessions, delegation, decisions, git review commands. */
#include "cmd_int.h"
#include "git/wtcopy.h"
#include "platform/proc.h"
#include <ctype.h>
#include <limits.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEPTH 8
#define MAX_BATCH 20

const char *cmd_caller_session(const aa_caller *c, const aj *a, const char *key) {
    const char *s = sarg(a, key);
    return s ? s : (c && c->session_id && *c->session_id ? c->session_id : NULL);
}
bool cmd_visible(aa_host *h, const aa_caller *c, const aj *s) {
    (void)h;
    if (!s) return false;
    const char *org = aj_str(s, "org", "");
    const char *corg = c && c->org ? c->org : "";
    if (strcmp(org, corg)) return false; /* F091: other organizations' ids do not resolve */
    const char *role = cmd_role(h, c, s);
    if (!role) return false; /* F103: a shared session (or one made from it) is seen by its members only */
    if (strcmp(role, "observer")) return true;
    /* observers: deny by default; only these reads reach the session, whatever the lookup path */
    static const char *const reads[] = { "session.read", "session.follow", "session.members", NULL };
    for (int i = 0; reads[i]; i++) if (g_aa_cmd_now && !strcmp(g_aa_cmd_now, reads[i])) return true;
    return false;
}
/* F103: who may act on a session comes from its own member list or from acl_root, the shared
 * session it was made from, stamped once at creation (or at sharing) and never changed by moves.
 * A missing root fails closed: only the session's own principal keeps it. */
const char *cmd_acl_root_of(aa_host *h, const char *sid) {
    const aj *s = sid && *sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s) return NULL;
    if (aj_get(s, "members")) return sid;
    return *aj_str(s, "acl_root", "") ? aj_str(s, "acl_root", "") : NULL;
}
const char *cmd_role(aa_host *h, const aa_caller *c, const aj *s) {
    const char *p = c && c->principal ? c->principal : "local-user";
    const aj *root = aj_get(s, "members") ? s : NULL;
    if (!root && *aj_str(s, "acl_root", "")) {
        root = obj_get(h, AC_COLL_SESSIONS, aj_str(s, "acl_root", ""));
        if (!root || !aj_get(root, "members")) return !strcmp(p, aj_str(s, "principal", "local-user")) ? "owner" : NULL; /* fail closed */
    }
    if (!root) return "owner"; /* never shared: as before, everyone in the organization acts on it */
    if (!strcmp(p, aj_str(root, "principal", "local-user"))) return "owner";
    const aj *x = aj_get(aj_get(root, "members"), p);
    return x ? aj_str(x, "role", NULL) : NULL;
}
static aj *visible_session(aa_host *h, const aa_caller *c, const char *sid) {
    aj *s = obj_get(h, AC_COLL_SESSIONS, sid);
    return s && cmd_visible(h, c, s) ? s : NULL;
}
/* Agents act with at most their own mode, and only on themselves or their descendants:
 * an agent must not drive, widen or stop work it did not start. Humans (no session) are unlimited. */
int cmd_caller_mode_cap(aa_host *h, const aa_caller *c) {
    if (!c || !c->session_id) return AM_FULL;
    int m = aa_mode_parse(aj_str(obj_get(h, AC_COLL_SESSIONS, c->session_id), "mode", "plan"));
    return m < 0 ? AM_PLAN : m;
}
bool cmd_agent_controls(aa_host *h, const aa_caller *c, const char *sid) {
    if (!c || !c->session_id) return true;
    char cur[48]; snprintf(cur, sizeof cur, "%s", sid);
    for (int d = 0; d <= 64 && cur[0]; d++) {
        if (!strcmp(cur, c->session_id)) return true;
        snprintf(cur, sizeof cur, "%s", aj_str(obj_get(h, AC_COLL_SESSIONS, cur), "parent", ""));
    }
    return false;
}
static aj *controlled_session(aa_host *h, const aa_caller *c, const char *sid) {
    aj *s = visible_session(h, c, sid);
    return s && cmd_agent_controls(h, c, sid) ? s : NULL;
}

void cmd_write_session(aa_jw *w, aa_host *h, const char *sid, const aj *s) {
    (void)h;
    jw_obj(w);
    jw_kstr(w, "id", sid);
    static const char *const str_fields[] = { "title", "kind", "agent", "model", "mode", "state", "cwd", "project", "parent", "host", "branch", "last_result", "icon", "native_id", "worktree", "setup_warning", "setup_state", "imported_from", "surface", NULL };
    for (int i = 0; str_fields[i]; i++) { const char *v = aj_str(s, str_fields[i], NULL); if (v) jw_kstr(w, str_fields[i], v); }
    static const char *const num_fields[] = { "attempt", "created", "updated", "snoozed_until", "pid", "copied_files", "copied_bytes", "limit_until", "limit_probes", NULL };
    for (int i = 0; num_fields[i]; i++) { aj *v = aj_get(s, num_fields[i]); if (v && v->t == AJ_NUM) jw_kint(w, num_fields[i], (long long)v->num); }
    static const char *const b_fields[] = { "archived", "pinned", "unread", "settled", "git", "result_ok", "read_only", "sign_in_needed", "limit_reset_known", NULL };
    for (int i = 0; b_fields[i]; i++) { aj *v = aj_get(s, b_fields[i]); if (v && (v->t == AJ_TRUE || v->t == AJ_FALSE)) jw_kbool(w, b_fields[i], v->t == AJ_TRUE); }
    if (aj_get(s, "usage")) { jw_key(w, "usage"); jw_value(w, aj_get(s, "usage")); }
    if (aj_get(s, "moved_to")) jw_kstr(w, "moved_to_host", aj_str(aj_get(s, "moved_to"), "host", "")); /* F096: it runs there; it can be brought back */
    if (*aj_str(s, "migrating", "")) jw_kbool(w, "migrating", true);
    { const aj *mb = aj_get(s, "members"); if (mb && mb->len) jw_kbool(w, "shared", true); } /* F103: the app asks who is here only then */
    aj *q = aj_get(s, "queue"); jw_kint(w, "queued", q ? (long long)q->len : 0);
    const char *st = aj_str(s, "state", "");
    jw_kbool(w, "needs_you", !strncmp(st, "waiting_", 8) || !strcmp(st, "uncertain") || !strcmp(st, "interrupted"));
    jw_end_obj(w);
}

static int depth_of(aa_host *h, const char *sid) {
    int d = 0;
    for (aj *s = obj_get(h, AC_COLL_SESSIONS, sid); s && d <= MAX_DEPTH + 1; d++) {
        const char *p = aj_str(s, "parent", "");
        if (!*p) break;
        s = obj_get(h, AC_COLL_SESSIONS, p);
    }
    return d;
}

/* F050 linked folder check, at link time and again before every start: an existing absolute folder whose
 * real path is not the whole disk, nor the state folder or inside or above it. rp gets the real path. */
const char *cmd_linked_check(aa_host *h, const char *path, char rp[PATH_MAX]) {
    static char m[PATH_MAX + 80]; struct stat lst;
    char sd[PATH_MAX]; if (!realpath(aa_host_dir(h), sd)) snprintf(sd, sizeof sd, "%s", aa_host_dir(h));
    size_t L = strlen(sd);
    if (path[0] != '/' || !realpath(path, rp) || stat(rp, &lst) || !S_ISDIR(lst.st_mode)) return "linked folders are existing absolute folder paths";
    if (strchr(rp, '\n')) return "folder names with line breaks cannot be linked";
    size_t R = strlen(rp);
    if (!strcmp(rp, "/") || (!strncmp(rp, sd, L) && (rp[L] == 0 || rp[L] == '/')) || (!strncmp(sd, rp, R) && sd[R] == '/')) { snprintf(m, sizeof m, "%s cannot be linked (the whole disk or the aer ai state folder)", rp); return m; }
    return NULL;
}
/* F050 naming template -> branch. Placeholders expand to safe characters only, so checking the template's
 * literal text is enough to keep the result a valid, option-proof ref name. */
static const char *const TPL[] = { "{slug}", "{id}", "{agent}", "{date}" };
bool cmd_branch_template_ok(const char *t) {
    if (!*t || *t == '-' || *t == '/' || strstr(t, "..") || strstr(t, "//") || strlen(t) > 100) return false;
    size_t L = strlen(t); if (t[L - 1] == '/' || t[L - 1] == '.' || (L >= 5 && !strcmp(t + L - 5, ".lock"))) return false;
    for (const char *p = t; *p;) {
        if (*p == '{') { bool k = false; for (size_t i = 0; i < 4; i++) if (!strncmp(p, TPL[i], strlen(TPL[i]))) { p += strlen(TPL[i]); k = true; break; } if (!k) return false; continue; }
        if (!(isalnum((unsigned char)*p) || strchr("/-_.", *p))) return false;
        p++;
    }
    return true;
}
static void branch_from(const char *tpl, const char *sl, const char *id6, const char *agent, char *out, size_t n) {
    char date[16]; time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); strftime(date, sizeof date, "%Y%m%d", &tm);
    char ag[24] = ""; for (size_t i = 0; agent && agent[i] && i < sizeof ag - 1; i++) ag[i] = isalnum((unsigned char)agent[i]) ? agent[i] : '-';
    const char *val[4] = { *sl ? sl : "task", id6, *ag ? ag : "agent", date };
    size_t o = 0; out[0] = 0;
    for (const char *p = tpl; *p && o + 1 < n;) {
        bool k = false;
        for (size_t i = 0; i < 4; i++) if (!strncmp(p, TPL[i], strlen(TPL[i]))) { int w = snprintf(out + o, n - o, "%s", val[i]); o += w > 0 ? (size_t)w : 0; if (o >= n) o = n - 1; p += strlen(TPL[i]); k = true; break; }
        if (!k) { out[o++] = *p++; out[o] = 0; }
    }
}
static void slug(const char *in, char *out, size_t n) {
    size_t k = 0;
    for (const char *p = in; *p && k + 1 < n && k < 40; p++) {
        char ch = *p;
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) out[k++] = ch;
        else if (ch >= 'A' && ch <= 'Z') out[k++] = (char)(ch - 'A' + 'a');
        else if (k && out[k - 1] != '-') out[k++] = '-';
    }
    while (k && out[k - 1] == '-') k--;
    out[k] = 0;
}

int cmd_open_session(aa_host *h, const aa_caller *c, const aj *a, char sid[48], aa_buf *err) {
    /* an explicit executable is a local-user choice; agents and remote clients cannot pick binaries */
    if (sarg(a, "exe") && (!c || !c->kind || (strcmp(c->kind, "cli") && strcmp(c->kind, "ui") && strcmp(c->kind, "sdk")))) FAIL(E_DENIED, "only a local client may choose an agent executable");
    if (sarg(a, "exe") && sarg(a, "exe")[0] != '/') FAIL(E_INVALID, "exe must be an absolute path");
    const char *kind = aj_str(a, "kind", "chat");
    const char *agent = sarg(a, "agent") ? sarg(a, "agent") : sarg(a, "model_id") && sarg(a, "model_id")[0] == '@' ? sarg(a, "model_id") : NULL;
    if (!agent && (!strcmp(kind, "claude") || !strcmp(kind, "codex") || !strcmp(kind, "gemini") || !strcmp(kind, "agy") || !strcmp(kind, "pi") ||
                   !strcmp(kind, "opencode") || !strcmp(kind, "cursor") || !strcmp(kind, "amp"))) agent = !strcmp(kind, "gemini") ? "agy" : kind;
    if (!agent) agent = "fixture";
    const aa_profile *p = aa_profile_find(agent);
    bool terminal = !strcmp(kind, "terminal") || !strcmp(kind, "shell");
    if (!p && !terminal) FAIL(E_INVALID, "unknown agent '%s'; run `aer-ai agents` to list profiles", agent);
    bool shell = terminal || (p && !strcmp(p->id, "shell"));
    if (shell && !terminal) FAIL(E_INVALID, "a shell opens only as a plain terminal (kind terminal)");
    /* a shell runs whatever it is given with no approval: only a person at this computer opens one (not agents, schedules, routes or devices) */
    if (shell && !local_person(c)) FAIL(E_DENIED, "a shell is opened only by a person at this computer; it runs commands with no approval");
    const char *parent = cmd_caller_session(c, a, "parent_session_id");
    aj *ps = parent ? visible_session(h, c, parent) : NULL;
    if (parent && !ps) FAIL(E_NOT_FOUND, "parent session not found");
    if (ps && depth_of(h, parent) + 1 > MAX_DEPTH) FAIL(E_DENIED, "delegation depth limit (%d) reached", MAX_DEPTH);
    const char *cwd = sarg(a, "cwd");
    if (!cwd && sarg(a, "project")) { aj *pr = obj_get(h, AC_COLL_PROJECTS, sarg(a, "project")); cwd = pr ? aj_str(pr, "path", NULL) : sarg(a, "project"); }
    if (!cwd && ps) cwd = aj_str(ps, "cwd", NULL);
    char real[PATH_MAX];
    if (!cwd || !realpath(cwd, real)) FAIL(E_INVALID, "folder not found: %s", cwd ? cwd : "(none given)");
    struct stat st; if (stat(real, &st) || !S_ISDIR(st.st_mode)) FAIL(E_INVALID, "not a folder: %s", real);
    char defmode[16]; cmd_setting(h, real, "session.mode", defmode, sizeof defmode); /* F014: live default */
    int mode = aa_mode_parse(aj_str(a, "mode", ps ? aj_str(ps, "mode", defmode) : defmode));
    if (mode < 0) FAIL(E_INVALID, "mode must be plan, ask, auto or full");
    if (ps) { int pm = aa_mode_parse(aj_str(ps, "mode", "ask")); if (pm >= 0 && mode > pm) mode = pm; } /* child scope <= parent scope */
    if (mode > cmd_caller_mode_cap(h, c)) mode = cmd_caller_mode_cap(h, c); /* nor wider than the agent asking */
    if (sarg(a, "effort")) { /* it becomes part of an agent's argument (codex -c model_reasoning_effort=...): known words only */
        static const char *const EF[] = { "minimal", "low", "medium", "high", "xhigh", NULL }; bool okf = false;
        for (int i = 0; EF[i]; i++) if (!strcmp(sarg(a, "effort"), EF[i])) okf = true;
        if (!okf) FAIL(E_INVALID, "effort must be minimal, low, medium, high or xhigh");
    }
    char deny[2200] = ""; /* F029 per-session tool selection, checked before anything is created */
    if (aj_get(a, "deny_tools")) {
        const aj *dt = aj_get(a, "deny_tools"); size_t k = 0; bool bad = dt->t != AJ_ARR || dt->len > 32;
        for (const aj *x = bad ? NULL : dt->child; x && !bad; x = x->next) {
            if (x->t != AJ_STR || !*x->s || strlen(x->s) > 64) { bad = true; break; }
            for (const char *q = x->s; *q; q++) if (!(isalnum((unsigned char)*q) || strchr("_*():-", *q))) bad = true;
            k += (size_t)snprintf(deny + k, sizeof deny - k, "%s%s", k ? "," : "", x->s);
        }
        if (bad) FAIL(E_INVALID, "deny_tools: up to 32 tool names (letters, digits, _ * ( ) : -)");
    }
    for (int src = 0; src < 2; src++) { /* a child never gets tools its parent, or the agent opening it, was denied */
        const aj *ds = src == 0 ? ps : (c && c->session_id ? obj_get(h, AC_COLL_SESSIONS, c->session_id) : NULL);
        if (!ds || !*aj_str(ds, "deny_tools", "")) continue;
        char merged[2200]; snprintf(merged, sizeof merged, "%s", aj_str(ds, "deny_tools", ""));
        for (char *tok = deny, *e; *tok; tok = *e ? e + 1 : e) {
            e = strchr(tok, ','); if (!e) e = tok + strlen(tok);
            char one[80]; snprintf(one, sizeof one, "%.*s", (int)(e - tok), tok);
            char pad[2204]; snprintf(pad, sizeof pad, ",%s,", merged); char needle[84]; snprintf(needle, sizeof needle, ",%s,", one);
            if (!strstr(pad, needle) && strlen(merged) + strlen(one) + 2 < sizeof merged) { strcat(merged, ","); strcat(merged, one); }
        }
        snprintf(deny, sizeof deny, "%s", merged);
    }
    if (deny[0] && terminal && c && c->session_id) FAIL(E_DENIED, "this session has tools denied; a terminal cannot keep them denied, so its agent cannot open one");
    if (deny[0] && !terminal && p->proto != AP_CLAUDE_STREAM && p->proto != AP_FIXTURE) FAIL(E_DENIED, "%s has no way to deny single tools, and this session would have tools denied (%s)", p->name, deny); /* fail closed */
    aa_repo repo; aa_git_inspect(real, &repo);
    char model[128] = ""; /* F018: alias -> id; removed/disabled refused; project default; "" = provider default */
    if (!terminal) { const char *rq = sarg(a, "model_id") && sarg(a, "model_id")[0] != '@' ? sarg(a, "model_id") : sarg(a, "model");
        int mr = cmd_model_resolve(h, p->id, rq, repo.is_git ? repo.root : real, model, sizeof model, err); if (mr) return mr; }
    { /* F030/F033: a person chooses accounts and providers; an agent may only keep its own */
        const aj *own = c && c->session_id ? obj_get(h, AC_COLL_SESSIONS, c->session_id) : NULL;
        static const char *const K[][2] = { { "account", "account" }, { "provider_id", "provider" } };
        for (int i = 0; i < 2; i++) if (sarg(a, K[i][0]) && !local_person(c) && !(own && !strcmp(aj_str(own, K[i][1], ""), sarg(a, K[i][0]))))
            FAIL(E_DENIED, "only a person at this computer chooses a session's %s", i ? "provider" : "account");
    }
    if (sarg(a, "account")) { if (terminal) FAIL(E_INVALID, "a terminal has no agent account"); int ar = cmd_account_check(h, p->id, sarg(a, "account"), err); if (ar) return ar; } /* F030 */
    char endp[300] = ""; /* F033: the endpoint that will receive this session's data */
    if (sarg(a, "provider_id")) { if (terminal) FAIL(E_INVALID, "a terminal has no provider"); int pr = cmd_provider_check(h, p->id, sarg(a, "provider_id"), endp, sizeof endp, err); if (pr) return pr; }
    aj *linked = NULL; /* F050 linked folders: a person names extra directories the agent may reach */
    if (aj_get(a, "linked_folders")) {
        const aj *lf = aj_get(a, "linked_folders");
        if (c && c->session_id) FAIL(E_DENIED, "a person links folders to a session");
        if (terminal) FAIL(E_INVALID, "a terminal has no agent to give folders to");
        if (lf->len > 8) FAIL(E_INVALID, "at most 8 linked folders");
        linked = aj_new(AJ_ARR);
        for (const aj *x = lf->child; x; x = x->next) {
            char rp[PATH_MAX]; const char *bad = x->t == AJ_STR ? cmd_linked_check(h, x->s, rp) : "linked folders are existing absolute folder paths";
            if (bad) { char m[300]; snprintf(m, sizeof m, "%s", bad); aj_free(linked); FAIL(strstr(m, "cannot be linked") ? E_DENIED : E_INVALID, "%s", m); }
            aj_push(linked, aj_new_str(rp));
        }
    }
    aa_host_new_id(h, "s", sid);
    aj *s = aj_new(AJ_OBJ);
    if (linked) aj_set(s, "linked_folders", linked); /* owned by s from here, so every later failure frees it; shortcut: forks and tagged children do not inherit them (narrower is safer) */
    char defwt[8]; cmd_setting(h, real, "session.worktree", defwt, sizeof defwt);
    bool want_wt = aj_bool(a, "worktree", !strcmp(defwt, "true") && repo.is_git && !terminal) || aj_bool(a, "isolate", false);
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s", real);
    if (want_wt) {
        if (!repo.is_git) { aj_free(s); FAIL(E_UNAVAILABLE, "a separate copy needs a Git repository; %s is a plain folder (you can still chat and edit in place)", real); }
        char sl[48]; slug(sarg(a, "title") ? sarg(a, "title") : sarg(a, "prompt") ? sarg(a, "prompt") : sid, sl, sizeof sl);
        char br[128]; snprintf(br, sizeof br, "%s", sarg(a, "branch") ? sarg(a, "branch") : "");
        if (!br[0]) { char tpl[208]; cmd_setting(h, real, "worktree.branch_template", tpl, sizeof tpl); /* checked when set; an invalid file value is ignored for the default */
                      branch_from(cmd_branch_template_ok(tpl) ? tpl : "aer/{slug}-{id}", sl, sid + strlen(sid) - 6, sarg(a, "agent"), br, sizeof br); }
        char wtdir[PATH_MAX]; snprintf(wtdir, sizeof wtdir, "%s/worktrees", aa_host_dir(h)); mkdir(wtdir, 0700);
        const char *base = strrchr(repo.root, '/');
        snprintf(path, sizeof path, "%s/%s-%s", wtdir, base ? base + 1 : "repo", sid);
        aa_buf e2 = {0};
        if (aa_git_worktree_add(repo.root, path, br, sarg(a, "base"), &e2)) { aj_free(s); aa_buf_printf(err, "%s", aa_buf_cstr(&e2)); aa_buf_free(&e2); return E_INTERNAL; }
        aa_buf_free(&e2);
        { /* F051: copy rules and optional uncommitted changes */
            aa_wt_plan wp; aa_buf e3 = {0};
            int prc = cmd_wt_plan(c, a, repo.root, &wp, &e3);
            if (prc) { aj_free(s); aa_git_worktree_remove(repo.root, path, true, NULL); aa_buf_printf(err, "%s", aa_buf_cstr(&e3)); aa_buf_free(&e3); return prc; }
            if (aa_wt_plan_apply(repo.root, path, &wp, &e3) == 0 && aj_bool(a, "carry_changes", false)) cmd_wt_carry(repo.root, path, &e3);
            aj_set_num(s, "copied_files", (double)wp.ncopy); aj_set_num(s, "copied_bytes", (double)wp.bytes);
            if (e3.n) aj_set_str(s, "setup_warning", aa_buf_cstr(&e3));
            aa_wt_plan_free(&wp); aa_buf_free(&e3);
        }
        aj_set_str(s, "worktree", path); aj_set_bool(s, "worktree_managed", true); aj_set_str(s, "branch", br);
        aj_set_str(s, "repo_root", repo.root);
    } else if (repo.is_git) { aj_set_str(s, "branch", repo.branch); aj_set_str(s, "repo_root", repo.root); }
    aj_set_str(s, "kind", terminal ? "terminal" : kind);
    aj_set_str(s, "agent", terminal ? "shell" : p->id);
    if (deny[0]) aj_set_str(s, "deny_tools", deny);
    if (model[0]) { aj_set_str(s, "model", model); cmd_model_used(h, p->id, model); }
    if (endp[0]) { aj_set_str(s, "provider", sarg(a, "provider_id")); aj_set_str(s, "endpoint", endp); }
    if (sarg(a, "account")) aj_set_str(s, "account", sarg(a, "account"));
    if (sarg(a, "model")) aj_set_str(s, "model", sarg(a, "model"));
    if (sarg(a, "effort")) aj_set_str(s, "effort", sarg(a, "effort"));
    aj_set_str(s, "mode", aa_mode_name((aa_mode)mode));
    aj_set_str(s, "cwd", path);
    aj_set_str(s, "project", repo.is_git ? repo.root : real);
    aj_set_bool(s, "git", repo.is_git);
    aj_set_str(s, "title", sarg(a, "title") ? sarg(a, "title") : sarg(a, "prompt") ? sarg(a, "prompt") : "New session");
    aj_set_str(s, "parent", parent ? parent : "");
    { const char *ar = cmd_acl_root_of(h, parent); if (ar) aj_set_str(s, "acl_root", ar); } /* F103: made under a shared session, shared with it */
    { const aj *psess = parent && *parent ? obj_get(h, AC_COLL_SESSIONS, parent) : NULL; if (*aj_str(psess, "route", "")) aj_set_str(s, "route", aj_str(psess, "route", "")); }
    if (c && c->session_id) { const aj *me = obj_get(h, AC_COLL_SESSIONS, c->session_id); if (*aj_str(me, "route", "")) aj_set_str(s, "route", aj_str(me, "route", "")); } /* and whatever an agent of a routed session opens */ /* F084: a routed session's children keep its posting limits */
    aj_set_str(s, "host", sarg(a, "host") ? sarg(a, "host") : "local");
    if (aj_get(a, "lease_s")) { /* F047: a worker placed from another host stops itself unless its lease is renewed */
        int ls = AJ_INT(int, a, "lease_s", 0); if (ls < 30 || ls > 3600) { aj_free(s); FAIL(E_INVALID, "lease_s is 30-3600"); }
        aj_set_num(s, "lease_s", ls); aj_set_num(s, "lease_until", (double)(aa_now_ms() + (int64_t)ls * 1000));
    }
    aj_set_str(s, "state", "succeeded"); /* idle: no attempt yet; a prompt starts attempt 1 */
    aj_set_num(s, "attempt", 0); aj_set_num(s, "gen", 0);
    aj_set_num(s, "created", (double)aa_host_now(h));
    aj_set_str(s, "principal", c && c->principal ? c->principal : "local-user");
    aj_set_str(s, "org", c && c->org ? c->org : "");
    aj_set_str(s, "opened_by", c && c->kind ? c->kind : "cli");
    if (sarg(a, "fixture_scenario")) aj_set_str(s, "fixture_scenario", sarg(a, "fixture_scenario"));
    if (aj_get(a, "fixture_args")) aj_set(s, "fixture_args", aj_clone(aj_get(a, "fixture_args")));
    if (aj_get(a, "result_schema")) aj_set(s, "result_schema", aj_clone(aj_get(a, "result_schema")));
    if (sarg(a, "exe")) aj_set_str(s, "exe", sarg(a, "exe"));
    if (aj_bool(a, "report_to_parent", false) && parent) aj_set_bool(s, "report_to_parent", true);
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    if (ps) { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "child"); aj_set_str(ev, "child", sid); aj_set_str(ev, "agent", p ? p->id : "shell"); aa_host_event(h, parent, ev); }
    if (terminal) { /* plain terminal: the user's shell in a PTY, no AI involvement */
        aj *s2 = obj_copy(h, AC_COLL_SESSIONS, sid);
        const char *sh = getenv("SHELL") && getenv("SHELL")[0] == '/' ? getenv("SHELL") : "/bin/sh";
        aj_set_str(s2, "agent", "shell"); aj_set_str(s2, "exe", sh); aj_set_bool(s2, "shell_by_person", true);
        aa_host_put(h, AC_COLL_SESSIONS, sid, s2);
    }
    const char *prompt = sarg(a, "prompt");
    bool held = !terminal && aj_bool(obj_get(h, AC_COLL_SESSIONS, sid), "worktree_managed", false) && cmd_auto_setup(h, c, sid, prompt); /* F052 */
    if (prompt && !terminal && !held) {
        if (aa_host_start_run(h, sid, prompt, err)) return E_UNAVAILABLE;
    }
    return 0;
}

CMD(c_session_open) {
    char sid[48];
    int r = cmd_open_session(h, c, a, sid, err);
    if (r) return r;
    jw_key(w, "session"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
    return 0;
}

static void subst_n(const char *in, int n, aa_buf *out) {
    for (const char *p = in; *p; p++) {
        if (p[0] == '{' && p[1] == 'n' && p[2] == '}') { aa_buf_printf(out, "%d", n); p += 2; }
        else aa_buf_putc(out, *p);
    }
}
CMD(c_session_open_many) {
    aj *list = aj_get(a, "sessions");
    int count = list && list->t == AJ_ARR ? (int)list->len : AJ_INT(int, a, "count", 0);
    if (count < 1 || count > MAX_BATCH) FAIL(E_INVALID, "open between 1 and %d sessions per request", MAX_BATCH);
    jw_key(w, "sessions"); jw_arr(w);
    int failed = 0;
    for (int i = 0; i < count; i++) {
        aj *one = list ? aj_clone(aj_at(list, (size_t)i)) : aj_new(AJ_OBJ);
        if (!one || one->t != AJ_OBJ) { aj_free(one); one = aj_new(AJ_OBJ); }
        static const char *const shared[] = { "host", "model_id", "cwd", "parent_session_id", "agent", "mode", "fixture_scenario", "project", NULL };
        for (int k = 0; shared[k]; k++) if (!aj_get(one, shared[k]) && aj_get(a, shared[k])) aj_set(one, shared[k], aj_clone(aj_get(a, shared[k])));
        if (!aj_get(one, "fixture_args") && aj_get(a, "fixture_args")) aj_set(one, "fixture_args", aj_clone(aj_get(a, "fixture_args")));
        if (!aj_get(one, "worktree") && aj_get(a, "worktree")) aj_set(one, "worktree", aj_clone(aj_get(a, "worktree")));
        if (!aj_get(one, "result_schema") && aj_get(a, "result_schema")) aj_set(one, "result_schema", aj_clone(aj_get(a, "result_schema")));
        static const char *const tmpl[] = { "prompt", "title", NULL };
        for (int k = 0; tmpl[k]; k++) if (!aj_get(one, tmpl[k]) && sarg(a, tmpl[k])) { aa_buf b = {0}; subst_n(sarg(a, tmpl[k]), i + 1, &b); aj_set_str(one, tmpl[k], aa_buf_cstr(&b)); aa_buf_free(&b); }
        char sid[48]; aa_buf e2 = {0};
        int r = cmd_open_session(h, c, one, sid, &e2);
        if (r) { failed++; jw_obj(w); jw_kint(w, "index", i); jw_kstr(w, "error", aa_buf_cstr(&e2)); jw_end_obj(w); }
        else cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
        aa_buf_free(&e2); aj_free(one);
    }
    jw_end_arr(w);
    jw_kint(w, "failed", failed);
    return 0;
}

static bool ci_find(const char *hay, const char *needle, bool prefix, size_t *at);
/* F004/F005 ordering: pinned first, then optional group, then the chosen sort */
typedef struct { const aj *s; const char *id; const char *grp; } lrow;
static int g_sort; /* 0 recent, 1 order, 2 created; the host is single-threaded */
static int lrow_cmp(const void *x, const void *y) {
    const lrow *a = x, *b = y;
    int pa = aj_bool(a->s, "pinned", false), pb = aj_bool(b->s, "pinned", false);
    if (pa != pb) return pb - pa;
    int g = strcmp(a->grp, b->grp); if (g) return g;
    double ka, kb;
    if (g_sort == 1) { ka = aj_num(a->s, "order", 1e15); kb = aj_num(b->s, "order", 1e15); if (ka != kb) return ka < kb ? -1 : 1; }
    const char *f = g_sort == 2 ? "created" : "updated";
    ka = aj_num(a->s, f, aj_num(a->s, "created", 0)); kb = aj_num(b->s, f, aj_num(b->s, "created", 0));
    if (ka != kb) return ka > kb ? -1 : 1;
    return strcmp(b->id, a->id); /* newer ids sort later in time: most recent first */
}
static const char *group_key(const aj *s, const char *by) {
    if (!by) return "";
    if (!strcmp(by, "folder")) return aj_str(s, "project", aj_str(s, "cwd", ""));
    if (!strcmp(by, "host")) return aj_str(s, "host", "local");
    if (!strcmp(by, "parent")) return aj_str(s, "parent", "");
    return "";
}
CMD(c_session_list) {
    bool arch = aj_bool(a, "include_archived", false), running = aj_bool(a, "running_only", false);
    bool snoozed = aj_bool(a, "include_snoozed", false), pinned_only = aj_bool(a, "pinned_only", false), hide_settled = aj_bool(a, "hide_settled", false);
    const char *proj = sarg(a, "project"), *parent = sarg(a, "parent_session_id"), *host = sarg(a, "host"), *state = sarg(a, "state"), *qry = sarg(a, "query");
    const char *sort = sarg(a, "sort"), *by = sarg(a, "group_by");
    g_sort = sort && !strcmp(sort, "order") ? 1 : sort && !strcmp(sort, "created") ? 2 : 0;
    if (by && strcmp(by, "folder") && strcmp(by, "host") && strcmp(by, "parent")) FAIL(E_INVALID, "group_by is folder, host or parent");
    int64_t now = aa_host_now(h); size_t qat;
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    lrow *rows = calloc(ss->n + 1, sizeof *rows); size_t nr = 0;
    if (!rows) FAIL(E_INTERNAL, "out of memory");
    for (size_t i = ss->n; i-- > 0;) {
        aj *s = ss->o[i].v;
        if (!cmd_visible(h, c, s)) continue;
        if (!arch && aj_bool(s, "archived", false)) continue;
        if (!snoozed && aj_num(s, "snoozed_until", 0) > (double)now) continue;
        if (pinned_only && !aj_bool(s, "pinned", false)) continue;
        if (hide_settled && aj_bool(s, "settled", false)) continue;
        const char *st = aj_str(s, "state", "");
        if (running && (aa_state_terminal((aa_state)aa_state_parse(st)))) continue;
        if (state && strcmp(st, state)) continue;
        if (proj && !strstr(aj_str(s, "project", ""), proj) && !strstr(aj_str(s, "title", ""), proj)) continue;
        if (qry && !ci_find(aj_str(s, "title", ""), qry, false, &qat) && !ci_find(aj_str(s, "cwd", ""), qry, false, &qat)) continue;
        if (parent && strcmp(aj_str(s, "parent", ""), parent)) continue;
        if (host && strcmp(aj_str(s, "host", "local"), host)) continue;
        if (!strcmp(aj_str(s, "kind", ""), "workspace")) continue;
        rows[nr++] = (lrow){ s, ss->o[i].id, group_key(s, by) };
    }
    qsort(rows, nr, sizeof *rows, lrow_cmp);
    size_t limit = AJ_INT(size_t, a, "limit", 500), off = AJ_INT(size_t, a, "offset", 0), emitted = 0;
    jw_key(w, "sessions"); jw_arr(w);
    for (size_t i = off; i < nr && emitted < limit; i++, emitted++) cmd_write_session(w, h, rows[i].id, rows[i].s);
    jw_end_arr(w);
    jw_kint(w, "next_offset", (long long)(off + emitted < nr ? off + emitted : 0));
    if (by) {
        jw_key(w, "groups"); jw_arr(w);
        for (size_t i = 0; i < nr; ) {
            size_t k = i; while (k < nr && !strcmp(rows[k].grp, rows[i].grp) && aj_bool(rows[k].s, "pinned", false) == aj_bool(rows[i].s, "pinned", false)) k++;
            jw_obj(w); jw_kstr(w, "key", rows[i].grp); jw_kbool(w, "pinned", aj_bool(rows[i].s, "pinned", false)); jw_kint(w, "count", (long long)(k - i)); jw_end_obj(w);
            i = k;
        }
        jw_end_arr(w);
    }
    free(rows);
    return 0;
}

static bool is_step(const char *k) {
    static const char *const shown[] = { "user", "text", "result", "question", "approval", "decision", "answer", "status", "refused", "error", "child_result", "revert", "replay", "rate_limit", "team" };
    for (size_t i = 0; i < sizeof shown / sizeof *shown; i++) if (!strcmp(k, shown[i])) return false;
    return true;
}

CMD(c_session_read) {
    const char *sid = cmd_caller_session(c, a, "session_id");
    aj *s = sid ? visible_session(h, c, sid) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    cmd_presence_seen(h, c, sid); /* F103 */
    long last_n = AJ_INT(long, a, "last_n", 10);
    bool steps = aj_bool(a, "include_steps", false);
    long max_chars = AJ_INT(long, a, "max_chars", 16000);
    int64_t after = AJ_INT(int64_t, a, "after", -1);
    if (last_n < 1) last_n = 1;
    if (max_chars < 256) max_chars = 256;
    bool observer = !strcmp(cmd_role(h, c, s), "observer");
    if (observer) { /* the record itself can carry results, paths and arguments: observers get its outline */
        const char *tl = aj_str(s, "title", "");
        jw_key(w, "session"); jw_obj(w); jw_kstr(w, "id", sid); jw_kstr(w, "state", aj_str(s, "state", "")); jw_kstr(w, "title", cmd_secretish(tl) ? "(hidden from observers)" : tl); jw_kstr(w, "you", "observer"); jw_end_obj(w);
    } else { jw_key(w, "session"); cmd_write_session(w, h, sid, s); }
    aa_transcript *t = aa_host_transcript(h, sid);
    jw_key(w, "events"); jw_arr(w);
    size_t start = 0, picked = 0;
    for (size_t i = t ? t->n : 0; i-- > 0;) {
        const char *err2; aj *e = aj_parse(t->e[i].json, strlen(t->e[i].json), &err2);
        bool ok = e && (steps || !is_step(aj_str(e, "k", ""))) && t->e[i].seq > after;
        aj_free(e);
        if (ok && ++picked >= (size_t)last_n) { start = i; break; }
        if (t->e[i].seq <= after) { start = i + 1; break; }
    }
    long used = 0; bool truncated = false;
    for (size_t i = start; t && i < t->n; i++) {
        if (t->e[i].seq <= after) continue;
        const char *err2; aj *e = aj_parse(t->e[i].json, strlen(t->e[i].json), &err2);
        if (e && (steps || !is_step(aj_str(e, "k", "")))) {
            long len = (long)strlen(t->e[i].json);
            if (used + len > max_chars) { truncated = true; aj_free(e); break; }
            used += len;
            if (observer && cmd_json_secretish(t->e[i].json)) { jw_obj(w); jw_kint(w, "seq", t->e[i].seq); jw_kstr(w, "k", "hidden"); jw_kstr(w, "t", "hidden from observers: it looks like a key or token"); jw_end_obj(w); }
            else jw_raw(w, t->e[i].json);
        }
        aj_free(e);
    }
    jw_end_arr(w);
    jw_kbool(w, "truncated", truncated); /* explicit: never silently cut */
    if (aj_get(s, "submitted_result")) { char *rd = aj_dump(aj_get(s, "submitted_result")); bool hide = observer && cmd_json_secretish(rd); free(rd);
        if (!hide) { jw_key(w, "result"); jw_value(w, aj_get(s, "submitted_result")); } }
    jw_kint(w, "last_seq", t && t->n ? t->e[t->n - 1].seq : 0);
    return 0;
}

CMD(c_session_follow) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? visible_session(h, c, sid) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    cmd_presence_seen(h, c, sid); /* F103 */
    int64_t after = AJ_INT(int64_t, a, "after", 0);
    aa_transcript *t = aa_host_transcript(h, sid);
    size_t lim = AJ_INT(size_t, a, "limit", 1000), k = 0;
    bool have = t && t->n && t->e[t->n - 1].seq > after;
    if (!have && aj_bool(a, "wait", false) && aj_num(a, "_deadline", 0) > (double)aa_host_now(h) && !aa_state_terminal((aa_state)aa_state_parse(aj_str(s, "state", "")))) return AA_RC_PENDING;
    jw_kstr(w, "state", aj_str(s, "state", ""));
    jw_key(w, "events"); jw_arr(w);
    int64_t last = after;
    bool observer = !strcmp(cmd_role(h, c, s), "observer"); /* F103: observers follow live, with what session.read hides hidden here too */
    for (size_t i = 0; t && i < t->n && k < lim; i++) if (t->e[i].seq > after) {
        if (observer && cmd_json_secretish(t->e[i].json)) { jw_obj(w); jw_kint(w, "seq", t->e[i].seq); jw_kstr(w, "k", "hidden"); jw_kstr(w, "t", "hidden from observers: it looks like a key or token"); jw_end_obj(w); }
        else jw_raw(w, t->e[i].json);
        last = t->e[i].seq; k++;
    }
    jw_end_arr(w);
    jw_kint(w, "cursor", last);
    return 0;
}

static int send_core(ARGS);
static int send_checked(ARGS);
/* F101: a message carrying client_msg_id is taken once per session: a companion that could not tell
 * whether its send arrived (the connection broke) sends it again, and the copy is answered, not run */
CMD(c_session_send) {
    const char *cm = sarg(a, "client_msg_id"), *sid = sarg(a, "session_id");
    if (cm && (strlen(cm) < 8 || strlen(cm) > 64)) FAIL(E_INVALID, "client_msg_id is 8-64 characters");
    aj *s0 = cm && sid ? controlled_session(h, c, sid) : NULL;
    for (const aj *x = s0 && aj_get(s0, "client_ids") ? aj_get(s0, "client_ids")->child : NULL; x; x = x->next)
        if (x->s && !strcmp(x->s, cm)) { jw_kbool(w, "duplicate", true); jw_kstr(w, "note", "this message was already received; it was not sent again"); return 0; }
    int r = send_checked(h, c, a, w, err);
    if (!r && cm && !aj_bool(a, "dry_run", false) && obj_get(h, AC_COLL_SESSIONS, sid)) { /* the last 64 ids */
        aj *ns = obj_copy(h, AC_COLL_SESSIONS, sid); aj *ids = aj_new(AJ_ARR); const aj *old = aj_get(ns, "client_ids");
        size_t n = old ? old->len : 0, k = 0;
        for (const aj *x = old ? old->child : NULL; x; x = x->next, k++) if (n - k < 64 && x->s) aj_push(ids, aj_new_str(x->s));
        aj_push(ids, aj_new_str(cm)); aj_set(ns, "client_ids", ids); aa_host_put(h, AC_COLL_SESSIONS, sid, ns);
    }
    return r;
}
/* F025: attachments are checked and expanded before anything is sent; dry_run shows where they go */
static int send_checked(ARGS) {
    const aj *att = aj_get(a, "attachments");
    if (!att && !aj_bool(a, "dry_run", false)) return send_core(h, c, a, w, err);
    const char *sid = sarg(a, "session_id");
    aj *s0 = sid ? controlled_session(h, c, sid) : NULL;
    if (!s0) FAIL(E_NOT_FOUND, "session not found");
    aa_buf extra = {0};
    int r = cmd_attachments(h, c, s0, att, &extra, aj_bool(a, "dry_run", false) ? w : NULL, err);
    if (r || aj_bool(a, "dry_run", false)) {
        if (!r) { jw_kbool(w, "dry_run", true); jw_kstr(w, "agent", aj_str(s0, "agent", "")); jw_kint(w, "message_bytes", (long long)(strlen(aj_str(a, "prompt", "")) + extra.n)); }
        aa_buf_free(&extra); return r;
    }
    aj *na = aj_clone(a); aa_buf full = {0};
    aa_buf_printf(&full, "%s", aj_str(a, "prompt", "")); aa_buf_put(&full, extra.p ? extra.p : "", extra.n);
    aj_set_str(na, "prompt", aa_buf_cstr(&full)); aa_buf_free(&full); aa_buf_free(&extra);
    r = send_core(h, c, na, w, err); aj_free(na);
    if (!r) jw_kint(w, "attachments", (long long)att->len);
    return r;
}
static int send_core(ARGS) {
    const char *sid = sarg(a, "session_id"), *prompt = sarg(a, "prompt");
    aj *s0 = sid ? controlled_session(h, c, sid) : NULL;
    if (!s0) FAIL(E_NOT_FOUND, "session not found");
    if (!prompt) FAIL(E_INVALID, "prompt is required");
    if (!strcmp(aj_str(s0, "agent", ""), "shell") && !local_person(c)) FAIL(E_DENIED, "only a person at this computer types into a shell");
    if (aj_bool(s0, "read_only", false)) FAIL(E_CONFLICT, "this session is in use in %s elsewhere, so it is read-only here; import it again when it is idle", aj_str(s0, "imported_from", "another app"));
    if (!strcmp(aj_str(s0, "surface", "chat"), "terminal") && aa_profile_find(aj_str(s0, "agent", "")) && aa_profile_find(aj_str(s0, "agent", ""))->proto != AP_PTY)
        FAIL(E_CONFLICT, "this conversation is open in the agent's terminal; type there, or switch back to chat to send"); /* F017: never a second writer */
    if (*aj_str(s0, "migrating", "") || aj_get(s0, "moved_to")) FAIL(E_CONFLICT, "this session is moving or has moved to another machine; it has one writer, there (session.migrate_status)");
    aa_run *r = aa_host_find_run(h, sid);
    aj *s = aj_clone(s0);
    if (sarg(a, "model_id")) { /* F018: a replacement, resolved like at open */
        char m2[128]; int mr = cmd_model_resolve(h, aj_str(s, "agent", ""), sarg(a, "model_id"), NULL, m2, sizeof m2, err);
        if (mr) { aj_free(s); return mr; }
        aj_set_str(s, "model", m2); cmd_model_used(h, aj_str(s, "agent", ""), m2);
    } else if (cmd_model_retired(h, aj_str(s, "agent", ""), aj_str(s, "model", NULL)) && !(r && aj_bool(a, "steer", false))) { /* steering stays inside the current run */
        char m3[160]; snprintf(m3, sizeof m3, "%s", aj_str(s, "model", "")); aj_free(s);
        FAIL(E_CONFLICT, "this session's model %s was removed; send again with model_id set to a replacement", m3);
    }
    if (r || aj_bool(s0, "setup_wait", false)) { /* F052: while the setup script runs, messages queue like during a turn */
        if (!r && aj_bool(a, "steer", false)) { aj_free(s); FAIL(E_CONFLICT, "the project's setup script is still running; queue the message instead"); }
        if (aj_bool(a, "steer", false)) {
            const aa_profile *p = r->prof; /* the running form: a terminal run (F017) cannot be steered as chat */
            if (!p || !(p->caps & AC_STEER) || aa_host_send_input(h, sid, "user", NULL, false, prompt)) { aj_free(s); FAIL(E_UNAVAILABLE, "this agent cannot be steered mid-turn; queue the message instead"); }
            aj_free(s);
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "user"); aj_set_str(ev, "t", prompt); aj_set_bool(ev, "steer", true);
            aa_host_event(h, sid, ev);
            jw_kstr(w, "delivery", "steered");
            return 0;
        }
        if (!strcmp(aj_str(s, "agent", ""), "shell")) { aj_free(s); FAIL(E_CONFLICT, "a shell takes input only while it runs; nothing is queued for later"); }
        aj *q = aj_clone(aj_get(s, "queue")); if (!q || q->t != AJ_ARR) { aj_free(q); q = aj_new(AJ_ARR); }
        if (q->len >= 64) { aj_free(q); aj_free(s); FAIL(E_CONFLICT, "queue is full (64)"); }
        aj_push(q, aj_new_str(prompt)); aj_set(s, "queue", q);
        aa_host_put(h, AC_COLL_SESSIONS, sid, s);
        jw_kstr(w, "delivery", "queued"); jw_kint(w, "position", (long long)aj_get(obj_get(h, AC_COLL_SESSIONS, sid), "queue")->len);
        return 0;
    }
    aj_set_bool(s, "resume_native", aj_get(s, "native_id") != NULL);
    aj_set_bool(s, "queue_paused", false);
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    if (aa_host_start_run(h, sid, prompt, err)) return E_UNAVAILABLE;
    jw_kstr(w, "delivery", "started");
    jw_key(w, "session"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
    return 0;
}

static bool turn_over(const char *st) {
    int s = aa_state_parse(st);
    return s < 0 || aa_state_terminal((aa_state)s) || aa_state_waiting((aa_state)s) || s == AA_ST_UNCERTAIN || s == AA_ST_INTERRUPTED || s == AA_ST_RATE_LIMITED || s == AA_ST_PAUSED;
}
CMD(c_session_wait) {
    const char *ids[MAX_BATCH + 1]; size_t n = 0;
    if (sarg(a, "session_id")) ids[n++] = sarg(a, "session_id");
    aj *arr = aj_get(a, "session_ids");
    for (aj *x = arr && arr->t == AJ_ARR ? arr->child : NULL; x && n < MAX_BATCH; x = x->next) if (x->s) ids[n++] = x->s;
    if (!n) FAIL(E_INVALID, "session_id or session_ids is required");
    for (size_t i = 0; i < n; i++) {
        aj *s = visible_session(h, c, ids[i]);
        if (!s) FAIL(E_NOT_FOUND, "session %s not found", ids[i]);
        if (turn_over(aj_str(s, "state", "")) && !aa_host_find_run(h, ids[i]) && !(aj_get(s, "queue") && aj_get(s, "queue")->len && !aj_bool(s, "queue_paused", false))) {
            jw_kstr(w, "session_id", ids[i]);
            jw_kstr(w, "state", aj_str(s, "state", ""));
            jw_kstr(w, "answer", aj_str(s, "last_result", ""));
            jw_kbool(w, "timed_out", false);
            if (aj_get(s, "submitted_result")) { jw_key(w, "result"); jw_value(w, aj_get(s, "submitted_result")); }
            return 0;
        }
    }
    if (aj_num(a, "_deadline", 0) > (double)aa_host_now(h)) return AA_RC_PENDING;
    jw_kbool(w, "timed_out", true); /* never invent success on a timeout (F044) */
    jw_key(w, "states"); jw_obj(w);
    for (size_t i = 0; i < n; i++) jw_kstr(w, ids[i], aj_str(obj_get(h, AC_COLL_SESSIONS, ids[i]), "state", ""));
    jw_end_obj(w);
    return 0;
}

CMD(c_session_stop) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? controlled_session(h, c, sid) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    if (aj_bool(s, "surface_pending", false)) { aj *ns = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_bool(ns, "surface_pending", false); aa_host_put(h, AC_COLL_SESSIONS, sid, ns); s = obj_get(h, AC_COLL_SESSIONS, sid); } /* Stop also cancels a waiting F017 switch */
    int r = aa_host_stop_run(h, sid);
    if (cmd_setup_cancel(h, sid)) { r = 0; s = obj_get(h, AC_COLL_SESSIONS, sid); jw_kbool(w, "setup_cancelled", true); } /* F052: the held prompt stays unsent */
    bool waited = aj_num(s, "limit_until", 0) > 0;
    if (waited) { aj *ns = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_num(ns, "limit_until", 0); aa_host_put(h, AC_COLL_SESSIONS, sid, ns); jw_kbool(w, "limit_resume_cancelled", true); } /* F031 */
    /* Stop also cancels tagged child work started from this session (F024) */
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS); int kids = 0;
    for (size_t i = 0; i < ss->n; i++) if (!strcmp(aj_str(ss->o[i].v, "parent", ""), sid) && aj_bool(ss->o[i].v, "tagged", false)) { char k[48]; snprintf(k, sizeof k, "%s", ss->o[i].id); if (!aa_host_stop_run(h, k)) kids++; }
    jw_kbool(w, "stopping", r == 0);
    jw_kint(w, "children_stopped", kids);
    if (r && !waited) jw_kstr(w, "note", "nothing was running");
    return 0;
}

CMD(c_session_close) {
    const char *sid = sarg(a, "session_id");
    if (sid && c && c->session_id && !strcmp(c->session_id, sid)) FAIL(E_DENIED, "an agent cannot close its own session");
    aj *s0 = sid ? controlled_session(h, c, sid) : NULL;
    if (!s0) FAIL(E_NOT_FOUND, "session not found");
    if (aa_host_find_run(h, sid)) {
        if (!aj_bool(a, "force", false)) FAIL(E_CONFLICT, "session is running; pass force to stop it");
        aa_host_stop_run(h, sid);
    }
    if (cmd_setup_cancel(h, sid)) s0 = obj_get(h, AC_COLL_SESSIONS, sid); /* F052: a closed session never starts when setup ends */
    aj *s = aj_clone(s0); aj_set_bool(s, "archived", true); aj_set_bool(s, "closed", true);
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    jw_kbool(w, "closed", true);
    jw_kstr(w, "note", "results are kept; reopen from history");
    return 0;
}

CMD(c_session_tag) {
    const char *agent = sarg(a, "agent"), *prompt = sarg(a, "prompt");
    if (!agent || !prompt) FAIL(E_INVALID, "agent and prompt are required");
    aj *b = aj_clone(a);
    aj_set_str(b, "agent", agent[0] == '@' ? agent : agent);
    aj_set_bool(b, "report_to_parent", true);
    if (!aj_get(b, "title")) { char t[96]; snprintf(t, sizeof t, "%s: %.70s", agent, prompt); aj_set_str(b, "title", t); }
    char sid[48];
    int r = cmd_open_session(h, c, b, sid, err);
    aj_free(b);
    if (r) return r;
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_bool(s, "tagged", true); aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    jw_key(w, "session"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
    return 0;
}

CMD(c_session_update) {
    const char *sid = sarg(a, "session_id");
    aj *s0 = sid ? controlled_session(h, c, sid) : NULL;
    if (!s0) FAIL(E_NOT_FOUND, "session not found");
    aj *s = aj_clone(s0);
    if (sarg(a, "title")) aj_set_str(s, "title", sarg(a, "title"));
    if (sarg(a, "icon")) aj_set_str(s, "icon", sarg(a, "icon"));
    static const char *const flags[] = { "pinned", "archived", "settled", "unread", NULL };
    for (int i = 0; flags[i]; i++) if (aj_get(a, flags[i])) aj_set_bool(s, flags[i], aj_bool(a, flags[i], false));
    if (aj_get(a, "snooze_until")) aj_set_num(s, "snoozed_until", aj_num(a, "snooze_until", 0));
    if (aj_get(a, "order")) aj_set_num(s, "order", aj_num(a, "order", 0));
    if (sarg(a, "mode")) { int m = aa_mode_parse(sarg(a, "mode")); if (m < 0) { aj_free(s); FAIL(E_INVALID, "bad mode"); }
        if (m > cmd_caller_mode_cap(h, c)) { aj_free(s); FAIL(E_DENIED, "an agent cannot raise a mode above its own"); } aj_set_str(s, "mode", sarg(a, "mode")); }
    if (sarg(a, "model")) aj_set_str(s, "model", sarg(a, "model"));
    if ((aj_get(a, "queue") || aj_get(a, "resume_queue")) && !strcmp(aj_str(s, "agent", ""), "shell")) { aj_free(s); FAIL(E_CONFLICT, "a shell has no message queue"); }
    if (aj_get(a, "queue")) { aj *q = aj_get(a, "queue"); if (q->t != AJ_ARR || q->len > 64) { aj_free(s); FAIL(E_INVALID, "queue must be an array of at most 64 messages"); } aj_set(s, "queue", aj_clone(q)); }
    if (aj_get(a, "resume_queue")) aj_set_bool(s, "queue_paused", !aj_bool(a, "resume_queue", false));
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    jw_key(w, "session"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
    return 0;
}

/* F005 batch: the same update on many sessions (a UI range selection sends its ids) */
CMD(c_session_update_many) {
    aj *ids = aj_get(a, "session_ids");
    if (!ids || ids->t != AJ_ARR || ids->len == 0 || ids->len > 200) FAIL(E_INVALID, "session_ids: 1 to 200 ids");
    jw_key(w, "results"); jw_arr(w);
    int okn = 0;
    for (size_t i = 0; i < ids->len; i++) {
        const aj *e = aj_at(ids, i); const char *id = e && e->t == AJ_STR ? e->s : "";
        aj *one = aj_clone(a); aj_set_str(one, "session_id", id);
        aa_jw sub; aa_buf sb = {0}, se = {0}; jw_init(&sub, &sb); jw_obj(&sub);
        int r = c_session_update(h, c, one, &sub, &se);
        aj_free(one);
        jw_obj(w); jw_kstr(w, "session_id", id); jw_kbool(w, "ok", r == 0);
        if (r) jw_kstr(w, "error", aa_buf_cstr(&se)); else okn++;
        jw_end_obj(w);
        aa_buf_free(&sb); aa_buf_free(&se);
    }
    jw_end_arr(w);
    jw_kint(w, "updated", okn);
    return 0;
}
CMD(c_whoami) {
    const char *sid = c && c->session_id ? c->session_id : NULL;
    jw_kstr(w, "session_id", sid ? sid : "");
    jw_kstr(w, "principal", c && c->principal ? c->principal : "local-user");
    jw_kstr(w, "client", c && c->kind ? c->kind : "");
    aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    jw_kstr(w, "parent_session_id", s ? aj_str(s, "parent", "") : "");
    jw_key(w, "children"); jw_arr(w);
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    for (size_t i = 0; sid && i < ss->n; i++) if (!strcmp(aj_str(ss->o[i].v, "parent", ""), sid)) jw_str(w, ss->o[i].id);
    jw_end_arr(w);
    return 0;
}
CMD(c_children) {
    const char *p = cmd_caller_session(c, a, "parent_session_id");
    if (!p) FAIL(E_INVALID, "parent_session_id is required outside an agent");
    aj *b = aj_clone(a); aj_set_str(b, "parent_session_id", p);
    int r = c_session_list(h, c, b, w, err);
    aj_free(b);
    return r;
}
CMD(c_report_to_parent) {
    const char *me = c && c->session_id ? c->session_id : sarg(a, "session_id");
    aj *s = me ? visible_session(h, c, me) : NULL;
    const char *parent = sarg(a, "parent_session_id") ? sarg(a, "parent_session_id") : s ? aj_str(s, "parent", "") : "";
    if (!parent || !*parent || !visible_session(h, c, parent)) FAIL(E_NOT_FOUND, "no parent session to report to");
    const char *status = aj_str(a, "status", "done");
    if (strcmp(status, "update") && strcmp(status, "done") && strcmp(status, "blocked") && strcmp(status, "failed")) FAIL(E_INVALID, "status must be update, done, blocked or failed");
    char mid[48]; aa_host_new_id(h, "m", mid);
    aj *m = aj_new(AJ_OBJ);
    aj_set_str(m, "from", me ? me : ""); aj_set_str(m, "to", parent); aj_set_str(m, "status", status);
    aj_set_str(m, "summary", aj_str(a, "summary", "")); aj_set_str(m, "details", aj_str(a, "details", ""));
    aj_set_num(m, "ts", (double)aa_host_now(h)); aj_set_bool(m, "consumed", false);
    aa_host_put(h, AC_COLL_MAIL, mid, m);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "report"); aj_set_str(ev, "from", me ? me : ""); aj_set_str(ev, "status", status);
    aj_set_str(ev, "t", aj_str(a, "summary", "")); aj_set_str(ev, "mail", mid);
    aa_host_event(h, parent, ev);
    jw_kstr(w, "mail_id", mid);
    return 0;
}

/* Minimal JSON Schema subset: type, required, properties, items, enum. */
static bool schema_ok(const aj *sc, const aj *v, aa_buf *why, const char *path) {
    if (!sc || sc->t != AJ_OBJ) return true;
    const char *t = aj_str(sc, "type", NULL);
    if (t) {
        bool ok = (!strcmp(t, "object") && v->t == AJ_OBJ) || (!strcmp(t, "array") && v->t == AJ_ARR) || (!strcmp(t, "string") && v->t == AJ_STR) ||
                  (!strcmp(t, "number") && v->t == AJ_NUM) || (!strcmp(t, "integer") && v->t == AJ_NUM && v->num == (double)(long long)v->num) ||
                  (!strcmp(t, "boolean") && (v->t == AJ_TRUE || v->t == AJ_FALSE)) || (!strcmp(t, "null") && v->t == AJ_NULL);
        if (!ok) { aa_buf_printf(why, "%s should be %s", *path ? path : "result", t); return false; }
    }
    aj *en = aj_get(sc, "enum");
    if (en && v->t == AJ_STR) { bool hit = false; for (aj *e = en->child; e; e = e->next) if (e->s && !strcmp(e->s, v->s)) hit = true; if (!hit) { aa_buf_printf(why, "%s is not one of the allowed values", path); return false; } }
    if (v->t == AJ_OBJ) {
        for (aj *r = aj_get(sc, "required") ? aj_get(sc, "required")->child : NULL; r; r = r->next)
            if (r->s && !aj_get(v, r->s)) { aa_buf_printf(why, "%s%s%s is required", path, *path ? "." : "", r->s); return false; }
        aj *props = aj_get(sc, "properties");
        for (aj *p = props ? props->child : NULL; p; p = p->next) {
            aj *x = aj_get(v, p->key);
            char sub[256]; snprintf(sub, sizeof sub, "%s%s%s", path, *path ? "." : "", p->key);
            if (x && !schema_ok(p, x, why, sub)) return false;
        }
    }
    if (v->t == AJ_ARR && aj_get(sc, "items")) { size_t i = 0; for (aj *x = v->child; x; x = x->next, i++) { char sub[256]; snprintf(sub, sizeof sub, "%s[%zu]", path, i); if (!schema_ok(aj_get(sc, "items"), x, why, sub)) return false; } }
    return true;
}
CMD(c_submit_result) {
    const char *me = c && c->session_id ? c->session_id : sarg(a, "session_id");
    aj *s = me ? visible_session(h, c, me) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "submit_result must be called from a session");
    aj *res = aj_get(a, "result");
    if (!res) FAIL(E_INVALID, "result is required");
    aa_buf why = {0};
    if (!schema_ok(aj_get(s, "result_schema"), res, &why, "")) { aa_buf_printf(err, "result does not match the requested shape: %s", aa_buf_cstr(&why)); aa_buf_free(&why); return E_INVALID; }
    aa_buf_free(&why);
    aj *s2 = aj_clone(s); aj_set(s2, "submitted_result", aj_clone(res)); aa_host_put(h, AC_COLL_SESSIONS, me, s2);
    jw_kbool(w, "accepted", true);
    return 0;
}
CMD(c_set_parent) {
    const char *sid = cmd_caller_session(c, a, "session_id");
    const char *np = aj_str(a, "parent_session_id", NULL);
    aj *s = sid ? visible_session(h, c, sid) : NULL;
    if (!s || !np) FAIL(E_INVALID, "session_id and parent_session_id are required");
    if (c && c->session_id) { /* agents rearrange only their own subtree, and never detach themselves from their parent */
        if (!strcmp(sid, c->session_id)) FAIL(E_DENIED, "an agent cannot change its own parent");
        if (!*np) FAIL(E_DENIED, "an agent cannot move a session out of its own tree");
        if (!cmd_agent_controls(h, c, sid) || (*np && !cmd_agent_controls(h, c, np))) FAIL(E_NOT_FOUND, "session not found");
    }
    if (*np) {
        if (!visible_session(h, c, np)) FAIL(E_NOT_FOUND, "parent not found");
        for (const char *x = np; x && *x; ) { /* reject cyclic ancestry */
            if (!strcmp(x, sid)) FAIL(E_INVALID, "that would make the session its own ancestor");
            aj *xs = obj_get(h, AC_COLL_SESSIONS, x); x = xs ? aj_str(xs, "parent", "") : NULL;
        }
        if (depth_of(h, np) + 1 > MAX_DEPTH) FAIL(E_DENIED, "depth limit");
    }
    aj *s2 = aj_clone(s); aj_set_str(s2, "parent", np); aa_host_put(h, AC_COLL_SESSIONS, sid, s2);
    jw_kstr(w, "parent_session_id", np);
    return 0;
}

static aj *checkpoint_for(aj *s, long attempt) {
    aj *cps = aj_get(s, "checkpoints");
    if (!cps || !cps->len) return NULL;
    if (attempt <= 0) return aj_at(cps, cps->len - 1);
    for (aj *x = cps->child; x; x = x->next) if (AJ_INT(long, x, "attempt", 0) == attempt) return x;
    return NULL;
}
CMD(c_session_diff) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? visible_session(h, c, sid) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    if (!aj_bool(s, "git", false)) FAIL(E_UNAVAILABLE, "this folder is not a Git repository, so there is no recorded diff");
    aj *cp = checkpoint_for(s, AJ_INT(long, a, "attempt", 0));
    if (!cp) FAIL(E_NOT_FOUND, "no turn has run yet");
    char live[64];
    const char *to = aj_str(cp, "after", NULL);
    if ((!to || aj_bool(a, "live", false)) && !controlled_session(h, c, sid)) FAIL(E_DENIED, "a live diff snapshots the checkout; agents may do that only for their own sessions");
    if (!to || aj_bool(a, "live", false)) { if (aa_git_checkpoint(aj_str(s, "cwd", "."), live)) FAIL(E_INTERNAL, "could not snapshot the working tree"); to = live; }
    aa_buf d = {0}, st = {0}, names = {0};
    aa_git_diff(aj_str(s, "cwd", "."), aj_str(cp, "before", ""), to, true, &st);
    aa_git_changed_paths(aj_str(s, "cwd", "."), aj_str(cp, "before", ""), to, &names);
    if (!aj_bool(a, "stat", false)) aa_git_diff(aj_str(s, "cwd", "."), aj_str(cp, "before", ""), to, false, &d);
    size_t files = 0; for (size_t i = 0; i < names.n; i++) files += names.p[i] == '\n';
    jw_kint(w, "files_changed", (long long)files);
    jw_kstr(w, "stat", aa_buf_cstr(&st));
    size_t cap = AJ_INT(size_t, a, "max_bytes", 1 << 20);
    jw_key(w, "patch"); jw_strn(w, aa_buf_cstr(&d), d.n < cap ? d.n : cap);
    jw_kbool(w, "truncated", d.n > cap);
    jw_kstr(w, "from", aj_str(cp, "before", "")); jw_kstr(w, "to", to);
    aa_buf_free(&d); aa_buf_free(&st); aa_buf_free(&names);
    return 0;
}
CMD(c_session_revert) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? controlled_session(h, c, sid) : NULL; /* reverting changes files: agents only on their own subtree */
    if (s && c && c->session_id && aj_bool(a, "force", false)) FAIL(E_DENIED, "only a person may force a revert over newer changes");
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    if (aa_host_find_run(h, sid)) FAIL(E_CONFLICT, "stop the running turn before reverting");
    if (!aj_bool(s, "git", false)) FAIL(E_UNAVAILABLE, "revert needs a Git repository (checkpoints are Git objects)");
    aj *cp = checkpoint_for(s, AJ_INT(long, a, "attempt", 0));
    if (!cp) FAIL(E_NOT_FOUND, "no checkpoint for that turn");
    aj *cps = aj_get(s, "checkpoints");
    aj *latest = aj_at(cps, cps->len - 1);
    const char *expected = aj_str(latest, "after", NULL);
    if (aj_bool(a, "dry_run", false)) {
        aa_buf names = {0}; char live[64];
        if (aa_git_checkpoint(aj_str(s, "cwd", "."), live)) FAIL(E_INTERNAL, "snapshot failed");
        aa_git_changed_paths(aj_str(s, "cwd", "."), aj_str(cp, "before", ""), live, &names);
        jw_kstr(w, "would_change", aa_buf_cstr(&names));
        aa_buf_free(&names);
        return 0;
    }
    char rec[64]; aa_buf e2 = {0};
    int r = aa_git_restore(aj_str(s, "cwd", "."), aj_str(cp, "before", ""), expected, aj_bool(a, "force", false), rec, &e2);
    if (r == 1) { aa_buf_printf(err, "%s\nNothing was changed. Review these files, or pass force (a recovery snapshot is always taken first).", aa_buf_cstr(&e2)); aa_buf_free(&e2); return E_CONFLICT; }
    if (r) { aa_buf_printf(err, "%s", aa_buf_cstr(&e2)); aa_buf_free(&e2); return E_INTERNAL; }
    aa_buf_free(&e2);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "revert"); aj_set_str(ev, "to", aj_str(cp, "before", "")); aj_set_str(ev, "recovery", rec);
    aa_host_event(h, sid, ev);
    jw_kstr(w, "restored_to", aj_str(cp, "before", ""));
    jw_kstr(w, "recovery_checkpoint", rec);
    jw_kstr(w, "note", "files reverted; conversation and Git history are unchanged");
    return 0;
}

CMD(c_split_pane) {
    const char *dir = sarg(a, "direction");
    if (!dir || (strcmp(dir, "left") && strcmp(dir, "right") && strcmp(dir, "bottom"))) FAIL(E_INVALID, "direction must be left, right or bottom");
    char sid[48];
    if (sarg(a, "session_id")) { if (!visible_session(h, c, sarg(a, "session_id"))) FAIL(E_NOT_FOUND, "session not found"); snprintf(sid, sizeof sid, "%s", sarg(a, "session_id")); }
    else { int r = cmd_open_session(h, c, a, sid, err); if (r) return r; }
    const char *target = cmd_caller_session(c, a, "target_session_id");
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "layout"); aj_set_str(ev, "split", dir); aj_set_str(ev, "session", sid);
    aa_host_event(h, target ? target : "_layout", ev);
    jw_kstr(w, "session_id", sid); jw_kstr(w, "direction", dir);
    return 0;
}
CMD(c_open_browser) {
    const char *url = sarg(a, "url");
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))) FAIL(E_INVALID, "url must be http(s)");
    const char *target = cmd_caller_session(c, a, "target_session_id");
    char sid[48]; aa_host_new_id(h, "b", sid);
    aj *s = aj_new(AJ_OBJ);
    aj_set_str(s, "kind", "browser"); aj_set_str(s, "url", url); aj_set_str(s, "title", aj_str(a, "title", url));
    aj_set_str(s, "parent", target ? target : ""); { const char *ar = cmd_acl_root_of(h, target); if (ar) aj_set_str(s, "acl_root", ar); } aj_set_str(s, "state", "succeeded"); aj_set_str(s, "org", c && c->org ? c->org : "");
    aj_set_str(s, "agent", "browser"); aj_set_num(s, "created", (double)aa_host_now(h));
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "layout"); aj_set_str(ev, "split", aj_str(a, "split", "right")); aj_set_str(ev, "session", sid); aj_set_str(ev, "url", url);
    aa_host_event(h, target ? target : "_layout", ev);
    jw_kstr(w, "session_id", sid);
    jw_kstr(w, "note", "the preview opens in the native UI on demand; headless clients get the session only");
    return 0;
}

CMD(c_inbox) {
    aa_coll *ds = aa_host_coll(h, AC_COLL_DECISIONS);
    jw_key(w, "decisions"); jw_arr(w);
    int64_t now = aa_host_now(h);
    for (size_t i = 0; i < ds->n; i++) {
        aj *d = ds->o[i].v;
        if (strcmp(aj_str(d, "state", ""), "pending")) continue;
        aj *s = obj_get(h, AC_COLL_SESSIONS, aj_str(d, "session", ""));
        if (!cmd_visible(h, c, s)) continue;
        jw_obj(w);
        jw_kstr(w, "id", ds->o[i].id);
        static const char *const f[] = { "kind", "session", "op", "detail", "cwd", "host", "principal", "requested_by", "text", NULL };
        for (int k = 0; f[k]; k++) if (aj_get(d, f[k])) jw_kstr(w, f[k], aj_str(d, f[k], ""));
        if (aj_get(d, "argv")) { jw_key(w, "argv"); jw_value(w, aj_get(d, "argv")); }
        if (aj_get(d, "choices")) { jw_key(w, "choices"); jw_value(w, aj_get(d, "choices")); }
        jw_kint(w, "revision", AJ_INT(long long, d, "revision", 1));
        jw_kbool(w, "destructive", aj_bool(d, "destructive", false));
        if (aj_get(d, "expires")) jw_kint(w, "expires_in_ms", AJ_INT(long long, d, "expires", 0) - (long long)now);
        jw_kstr(w, "session_title", s ? aj_str(s, "title", "") : "");
        jw_end_obj(w);
    }
    jw_end_arr(w);
    if (!aj_bool(a, "sessions", true)) return 0; /* OPT-5: clients that list sessions separately skip the O(unread) part */
    jw_key(w, "sessions"); jw_arr(w);
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    for (size_t i = ss->n; i-- > 0;) {
        aj *s = ss->o[i].v;
        if (!cmd_visible(h, c, s) || aj_bool(s, "archived", false) || aj_bool(s, "settled", false)) continue;
        if (aj_num(s, "snoozed_until", 0) > (double)now) continue;
        const char *st = aj_str(s, "state", "");
        bool needs = !strncmp(st, "waiting_", 8) || !strcmp(st, "uncertain") || !strcmp(st, "interrupted") || !strcmp(st, "rate_limited") || aj_bool(s, "unread", false);
        if (needs) cmd_write_session(w, h, ss->o[i].id, s);
    }
    jw_end_arr(w);
    return 0;
}

static int resolve_common(aa_host *h, const aa_caller *c, const aj *a, aa_jw *w, aa_buf *err, bool question) {
    const char *did = sarg(a, "decision_id");
    aj *d0 = did ? obj_get(h, AC_COLL_DECISIONS, did) : NULL;
    if (!d0) FAIL(E_NOT_FOUND, "decision not found");
    /* copies: d0 and its strings are freed when the decision is replaced below */
    char sid[48], areq[64]; snprintf(sid, sizeof sid, "%s", aj_str(d0, "session", "")); snprintf(areq, sizeof areq, "%s", aj_str(d0, "agent_req", ""));
    if (!visible_session(h, c, sid)) FAIL(E_NOT_FOUND, "decision not found");
    if (question != !strcmp(aj_str(d0, "kind", ""), "question")) FAIL(E_INVALID, question ? "that is a permission request; use decide" : "that is a question; use answer");
    if (c && c->session_id && !strcmp(c->session_id, sid)) FAIL(E_DENIED, "an agent cannot approve its own request");
    if (c && c->session_id && !question) FAIL(E_DENIED, "permission requests are decided by a person, not by an agent");
    if (c && c->session_id && !cmd_agent_controls(h, c, sid)) FAIL(E_DENIED, "an agent may only answer questions from its own sub-agents");
    aj *d = aj_clone(d0);
    int64_t now = aa_host_now(h);
    uint32_t rev = AJ_INT(uint32_t, a, "revision", aj_num(d, "revision", 1));
    const char *state = aj_str(d, "state", "");
    if (aj_get(d, "expires") && now >= AJ_INT(int64_t, d, "expires", 0) && !strcmp(state, "pending")) {
        aj_set_str(d, "state", "expired"); aj_set_num(d, "revision", aj_num(d, "revision", 1) + 1); aj_set_str(d, "reason", "timed out: denied");
        aa_host_put(h, AC_COLL_DECISIONS, did, d);
        aa_host_send_input(h, sid, "permission_response", areq, false, "timed out");
        FAIL(E_CONFLICT, "this request expired and was denied");
    }
    if (strcmp(state, "pending")) { char m[160]; snprintf(m, sizeof m, "already %s by %s", state, aj_str(d, "resolver", "another client")); aj_free(d); FAIL(E_CONFLICT, "%s", m); }
    if (rev != AJ_INT(uint32_t, d, "revision", 1)) { aj_free(d); FAIL(E_CONFLICT, "stale request: it changed since you saw it"); }
    aa_run *r = aa_host_find_run(h, sid);
    if (!r || r->gen != AJ_INT(uint64_t, d, "gen", 0)) { /* fencing: an old attempt's request never reaches a new one */
        aj_set_str(d, "state", "cancelled"); aj_set_str(d, "reason", "the turn that asked has ended");
        aj_set_num(d, "revision", aj_num(d, "revision", 1) + 1);
        aa_host_put(h, AC_COLL_DECISIONS, did, d);
        FAIL(E_CONFLICT, "stale: the turn that asked has ended");
    }
    bool allow = question ? true : aj_bool(a, "allow", false);
    const char *reason = aj_str(a, question ? "text" : "reason", "");
    aj_set_str(d, "state", question ? "answered" : allow ? "allowed" : "denied");
    aj_set_num(d, "revision", aj_num(d, "revision", 1) + 1);
    aj_set_str(d, "resolver", c && c->client_id ? c->client_id : c && c->kind ? c->kind : "unknown");
    aj_set_str(d, "reason", reason);
    aj_set_num(d, "resolved_at", (double)now);
    char agent_req[64]; snprintf(agent_req, sizeof agent_req, "%s", aj_str(d, "agent_req", ""));
    /* optional reusable grant: never for destructive operations, only narrowing */
    const char *gp = sarg(a, "remember_prefix");
    char gid[48] = "";
    if (!question && allow && gp) {
        aa_decision dd; aa_dec_init(&dd, did, aj_str(d, "op", ""), aj_str(d, "host", ""), aj_str(d, "principal", ""), aj_str(d, "project", ""), 0, "", now, 0, aj_bool(d, "destructive", false));
        dd.st = AD_ALLOWED;
        aa_grant g; aa_dec_err ge = aa_grant_from(&dd, gp, AJ_INT(int64_t, a, "remember_until", 0), &g);
        if (ge != AD_OK) { aj_free(d); FAIL(E_DENIED, "cannot remember this approval: %s", aa_dec_err_name(ge)); }
        aa_host_new_id(h, "g", gid);
        aj *gj = aj_new(AJ_OBJ);
        aj_set_str(gj, "op_prefix", g.op_prefix); aj_set_str(gj, "host", g.host); aj_set_str(gj, "principal", g.principal);
        aj_set_str(gj, "project", g.project); aj_set_num(gj, "expires_ms", (double)g.expires_ms); aj_set_str(gj, "from", did);
        aa_host_put(h, AC_COLL_GRANTS, gid, gj);
    }
    bool bridge = aj_bool(d, "bridge", false); /* d is owned by the put below */
    aa_host_put(h, AC_COLL_DECISIONS, did, d);
    int sr = bridge ? 0 : question ? aa_host_send_input(h, sid, "answer", agent_req, true, reason)
                      : aa_host_send_input(h, sid, "permission_response", agent_req, allow, reason);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", question ? "answer" : "decision"); aj_set_str(ev, "decision", did);
    aj_set_str(ev, "outcome", question ? "answered" : allow ? "allowed" : "denied"); aj_set_str(ev, "by", c && c->kind ? c->kind : "");
    if (*reason) aj_set_str(ev, "t", reason);
    aa_host_event(h, sid, ev);
    aa_host_transition(h, sid, AA_EV_RESOLVED);
    jw_kstr(w, "decision_id", did);
    jw_kstr(w, "outcome", question ? "answered" : allow ? "allowed" : "denied");
    jw_kbool(w, "delivered", sr == 0);
    if (gid[0]) jw_kstr(w, "grant_id", gid);
    if (!question && !allow) jw_kstr(w, "next_step", "The agent was told why. Send a message with what to do instead, or revert the turn.");
    return 0;
}
CMD(c_decision_resolve) { return resolve_common(h, c, a, w, err, false); }
CMD(c_question_answer) { return resolve_common(h, c, a, w, err, true); }

CMD(c_grants_list) {
    (void)a; (void)err; (void)c;
    aa_coll *g = aa_host_coll(h, AC_COLL_GRANTS);
    jw_key(w, "grants"); jw_arr(w);
    for (size_t i = 0; i < g->n; i++) { jw_obj(w); jw_kstr(w, "id", g->o[i].id); for (aj *x = g->o[i].v->child; x; x = x->next) { jw_key(w, x->key); jw_value(w, x); } jw_end_obj(w); }
    jw_end_arr(w);
    return 0;
}
CMD(c_grant_revoke) {
    (void)c;
    const char *id = sarg(a, "grant_id");
    aj *g = id ? obj_copy(h, AC_COLL_GRANTS, id) : NULL;
    if (!g) FAIL(E_NOT_FOUND, "grant not found");
    aj_set_bool(g, "revoked", true);
    aa_host_put(h, AC_COLL_GRANTS, id, g);
    jw_kbool(w, "revoked", true);
    return 0;
}

CMD(c_terminals_create) {
    aj *b = aj_clone(a); aj_set_str(b, "kind", "terminal");
    char sid[48]; int r = cmd_open_session(h, c, b, sid, err); aj_free(b);
    if (r) return r;
    jw_key(w, "terminal"); cmd_write_session(w, h, sid, obj_get(h, AC_COLL_SESSIONS, sid));
    return 0;
}

CMD(c_worktree_cleanup) {
    (void)c;
    bool dry = aj_bool(a, "dry_run", true);
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    jw_key(w, "worktrees"); jw_arr(w);
    for (size_t i = 0; i < ss->n; i++) {
        aj *s = ss->o[i].v;
        if (!aj_bool(s, "worktree_managed", false) || aj_bool(s, "worktree_removed", false)) continue;
        jw_obj(w); jw_kstr(w, "session", ss->o[i].id); jw_kstr(w, "path", aj_str(s, "worktree", ""));
        if (aa_host_find_run(h, ss->o[i].id)) { jw_kstr(w, "action", "kept: job running"); jw_end_obj(w); continue; }
        aa_buf why = {0};
        if (dry) {
            aa_repo r; aa_git_inspect(aj_str(s, "worktree", ""), &r);
            jw_kstr(w, "action", r.dirty ? "kept: uncommitted changes" : "removable if merged");
        } else {
            int x = aa_git_worktree_remove(aj_str(s, "repo_root", ""), aj_str(s, "worktree", ""), false, &why);
            jw_kstr(w, "action", x == 0 ? "removed" : aa_buf_cstr(&why));
            if (x == 0) { char sid[48]; snprintf(sid, sizeof sid, "%s", ss->o[i].id); aj *s2 = aj_clone(s); aj_set_bool(s2, "worktree_removed", true); jw_end_obj(w); aa_buf_free(&why); aa_host_put(h, AC_COLL_SESSIONS, sid, s2); continue; }
        }
        aa_buf_free(&why);
        jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kbool(w, "dry_run", dry);
    return 0;
}

CMD(c_usage) {
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    const char *by = aj_str(a, "by", "agent");
    double since = aj_num(a, "since", 0);
    aj *agg = aj_new(AJ_OBJ);
    for (size_t i = 0; i < ss->n; i++) {
        aj *s = ss->o[i].v;
        if (!cmd_visible(h, c, s) || aj_num(s, "created", 0) < since) continue;
        aj *u = aj_get(s, "usage"); if (!u) continue;
        const char *key = !strcmp(by, "project") ? aj_str(s, "project", "") : !strcmp(by, "model") ? aj_str(s, "model", aj_str(s, "model_reported", "default")) : aj_str(s, "agent", "");
        aj *row = aj_get(agg, key);
        if (!row) { aj_set(agg, key, aj_new(AJ_OBJ)); row = aj_get(agg, key); aj_set_bool(row, "cost_known", true); }
        aj_set_num(row, "input_tokens", aj_num(row, "input_tokens", 0) + aj_num(u, "input_tokens", 0));
        aj_set_num(row, "output_tokens", aj_num(row, "output_tokens", 0) + aj_num(u, "output_tokens", 0));
        aj_set_num(row, "cached_tokens", aj_num(row, "cached_tokens", 0) + aj_num(u, "cached_tokens", 0));
        aj *cost = aj_get(u, "cost_usd");
        if (cost && cost->t == AJ_NUM) aj_set_num(row, "estimated_cost_usd", aj_num(row, "estimated_cost_usd", 0) + cost->num);
        else aj_set_bool(row, "cost_known", false); /* unreported data stays unknown */
        aj_set_num(row, "turns", aj_num(row, "turns", 0) + aj_num(s, "attempt", 0));
    }
    jw_key(w, "usage"); jw_value(w, agg); aj_free(agg);
    jw_kstr(w, "note", "cost is an estimate from provider reports; subscription limits are not costs");
    (void)err;
    return 0;
}

/* MCP approval bridge (Claude --permission-prompt-tool): the calling agent's own session asks. */
CMD(c_approval_request) {
    const char *sid = c && c->session_id ? c->session_id : NULL;
    if (!sid) FAIL(E_DENIED, "approval requests must come from an agent session (capability token)");
    const char *tool = aj_str(a, "tool_name", "");
    const aj *in = aj_get(a, "input");
    const char *kind = !strcmp(tool, "Bash") ? "exec" : (!strcmp(tool, "Edit") || !strcmp(tool, "Write") || !strcmp(tool, "MultiEdit") || !strcmp(tool, "NotebookEdit")) ? "write" : tool;
    const char *detail = !strcmp(kind, "exec") ? aj_str(in, "command", "") : !strcmp(kind, "write") ? aj_str(in, "file_path", aj_str(in, "notebook_path", "")) : "";
    aj *argv = aj_new(AJ_ARR);
    if (!strcmp(kind, "exec")) { aj_push(argv, aj_new_str("sh")); aj_push(argv, aj_new_str("-c")); aj_push(argv, aj_new_str(detail)); }
    else { char *d = in ? aj_dump(in) : strdup("{}"); aj_push(argv, aj_new_str(d)); free(d); }
    char id[48];
    int r = aa_host_request_permission(h, sid, kind, detail, argv, aj_str(a, "tool_use_id", ""), true, id);
    aj_free(argv);
    if (r < 0) FAIL(E_NOT_FOUND, "session not found");
    jw_kstr(w, "decision_id", id);
    jw_kstr(w, "state", r == 0 ? "pending" : r == 1 ? "allowed" : "denied");
    return 0;
}
CMD(c_decision_wait) {
    const char *id = sarg(a, "decision_id");
    aj *d = id ? obj_get(h, AC_COLL_DECISIONS, id) : NULL;
    if (!d || !visible_session(h, c, aj_str(d, "session", ""))) FAIL(E_NOT_FOUND, "decision not found");
    if (c && c->session_id && strcmp(c->session_id, aj_str(d, "session", ""))) FAIL(E_NOT_FOUND, "decision not found");
    const char *st = aj_str(d, "state", "");
    if (!strcmp(st, "pending") && aj_num(a, "_deadline", 0) > (double)aa_host_now(h)) return AA_RC_PENDING;
    jw_kstr(w, "state", st);
    jw_kstr(w, "reason", aj_str(d, "reason", ""));
    jw_kbool(w, "allowed", !strcmp(st, "allowed"));
    return 0;
}

/* ---------------- history: search, export, redaction, purge (F040) ---------------- */
static bool ci_find(const char *hay, const char *needle, bool prefix, size_t *at) {
    size_t nl = strlen(needle);
    if (!nl) return false;
    for (size_t i = 0; hay[i]; i++) {
        if (prefix && i > 0 && (isalnum((unsigned char)hay[i - 1]) || hay[i - 1] == '_')) continue; /* word starts only */
        if (!strncasecmp(hay + i, needle, nl)) { *at = i; return true; }
    }
    return false;
}
static void snippet(aa_jw *w, const char *t, size_t at, size_t nl) {
    size_t a = at > 40 ? at - 40 : 0, e = at + nl + 60;
    while (a > 0 && ((unsigned char)t[a] & 0xC0) == 0x80) a--;   /* stay on UTF-8 boundaries */
    size_t len = strlen(t); if (e > len) e = len;
    while (e < len && ((unsigned char)t[e] & 0xC0) == 0x80) e++;
    jw_key(w, "snippet"); jw_strn(w, t + a, e - a);
}
/* text of one transcript event ("t"), else the raw JSON (argv, tool input, ...) */
static const char *ev_text(const aj *ev, const char *raw) { const char *t = aj_str(ev, "t", NULL); return t ? t : raw; }
CMD(c_history_search) {
    (void)err;
    const char *q = aj_str(a, "query", "");
    bool prefix = aj_bool(a, "prefix", false), arch = aj_bool(a, "include_archived", false);
    int limit = AJ_INT(int, a, "limit", 50); if (limit < 1) limit = 1; if (limit > 500) limit = 500;
    int64_t from = AJ_INT(int64_t, a, "from_ms", 0), to = AJ_INT(int64_t, a, "to_ms", 0);
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    int n = 0;
    jw_key(w, "results"); jw_arr(w);
    for (size_t i = ss->n; i-- > 0 && n < limit;) {
        aj *s = ss->o[i].v; const char *sid = ss->o[i].id;
        if (!cmd_visible(h, c, s) || (!arch && aj_bool(s, "archived", false))) continue;
        int64_t ts = AJ_INT(int64_t, s, "created", 0);
        if ((from && ts < from) || (to && ts > to)) continue;
        size_t at;
        const char *title = aj_str(s, "title", "");
        if (ci_find(title, q, prefix, &at)) {
            jw_obj(w); jw_kstr(w, "session_id", sid); jw_kstr(w, "title", title); jw_kstr(w, "where", "title"); jw_kint(w, "created", ts); snippet(w, title, at, strlen(q)); jw_end_obj(w); n++;
            continue;
        }
        aa_transcript *t = aa_host_transcript(h, sid);
        for (size_t k = 0; t && k < t->n && n < limit; k++) {
            const char *e; aj *ev = aj_parse(t->e[k].json, strlen(t->e[k].json), &e);
            const char *tx = ev_text(ev, t->e[k].json);
            if (ci_find(tx, q, prefix, &at)) {
                jw_obj(w); jw_kstr(w, "session_id", sid); jw_kstr(w, "title", title); jw_kstr(w, "where", "transcript"); jw_kint(w, "seq", t->e[k].seq);
                jw_kint(w, "created", ts); snippet(w, tx, at, strlen(q)); jw_end_obj(w); n++;
                aj_free(ev); break; /* one hit per session; open the transcript for more */
            }
            aj_free(ev);
        }
    }
    jw_end_arr(w);
    return 0;
}
CMD(c_session_export) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? visible_session(h, c, sid) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    bool md = !strcmp(aj_str(a, "format", "markdown"), "markdown");
    aa_transcript *t = aa_host_transcript(h, sid);
    aa_buf o = {0};
    if (md) aa_buf_printf(&o, "# %s\n\n%s · %s · %s\n\n", aj_str(s, "title", "Session"), aj_str(s, "agent", ""), aj_str(s, "cwd", ""), aj_str(s, "state", ""));
    else aa_buf_putc(&o, '[');
    for (size_t k = 0; t && k < t->n; k++) {
        if (!md) { if (k) aa_buf_putc(&o, ','); aa_buf_puts(&o, t->e[k].json); continue; }
        const char *e; aj *ev = aj_parse(t->e[k].json, strlen(t->e[k].json), &e);
        const char *ek = aj_str(ev, "k", "event"), *tx = aj_str(ev, "t", NULL);
        if (tx && !strcmp(ek, "user")) aa_buf_printf(&o, "**You**\n\n%s\n\n", tx);
        else if (tx && !strcmp(ek, "text")) aa_buf_printf(&o, "**Agent**\n\n%s\n\n", tx);
        else if (tx) aa_buf_printf(&o, "_%s: %s_\n\n", ek, tx);
        aj_free(ev);
    }
    if (!md) aa_buf_putc(&o, ']');
    jw_kstr(w, "format", md ? "markdown" : "json"); jw_key(w, "content"); jw_strn(w, o.p ? o.p : "", o.n);
    aa_buf_free(&o);
    return 0;
}
static bool person_local(const aa_caller *c) { /* a person at the host computer: not an agent, not a paired device */
    return c && !c->session_id && c->kind && (!strcmp(c->kind, "cli") || !strcmp(c->kind, "ui") || !strcmp(c->kind, "sdk"));
}
static bool live_state(const char *st) { return !strcmp(st, "running") || !strncmp(st, "waiting_", 8) || !strcmp(st, "starting") || !strcmp(st, "queued"); }
/* replaces every occurrence of `needle` inside string values (keys untouched); returns count */
static int redact_value(aj *v, const char *needle) {
    int n = 0;
    if (v->t == AJ_STR && v->s) { /* over the whole length: strings may hold NUL bytes */
        size_t nl = strlen(needle), len = v->sn, i = 0, last = 0; aa_buf b = {0}; int m = 0;
        while (nl && i + nl <= len) {
            if (v->s[i] == needle[0] && !memcmp(v->s + i, needle, nl)) { aa_buf_put(&b, v->s + last, i - last); aa_buf_puts(&b, "[redacted]"); m++; i += nl; last = i; }
            else i++;
        }
        if (m) { aa_buf_put(&b, v->s + last, len - last); free(v->s); v->sn = b.n; v->s = aa_buf_take(&b); n += m; }
        else aa_buf_free(&b);
    }
    for (aj *ch = v->child; ch; ch = ch->next) n += redact_value(ch, needle);
    return n;
}
static int drop_drafts(aa_host *h, const char *sid);
/* the worker record a move of this session created (its prompt holds the conversation summary) */
static void worker_key_of(aa_host *h, const char *sid, char out[96]) {
    char k[96]; snprintf(k, sizeof k, "migration:%s", sid); const aj *m = obj_get(h, AC_COLL_SETTINGS, k);
    const char *wid = aj_str(m, "worker", aj_str(aj_get(obj_get(h, AC_COLL_SESSIONS, sid), "moved_to"), "worker", ""));
    out[0] = 0; if (*wid) snprintf(out, 96, "worker:%s", wid);
}
CMD(c_session_redact) {
    if (!person_local(c)) FAIL(E_DENIED, "redaction is done by a person on the host computer");
    const char *sid = sarg(a, "session_id"), *needle = aj_str(a, "text", "");
    aj *s = sid ? visible_session(h, c, sid) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    if (strlen(needle) < 4 || strlen(needle) > (1u << 20)) FAIL(E_INVALID, "text to redact must be 4 characters to 1 MiB");
    if (cmd_root_carry_held(h, sid)) FAIL(E_CONFLICT, "this session's root test still holds its carried changes; release the root first (root.release), then redact");
    aa_transcript *t = aa_host_transcript(h, sid);
    int n = 0;
    for (size_t k = 0; t && k < t->n; k++) {
        if (!strstr(t->e[k].json, needle) && !strchr(needle, '\\') && !strchr(needle, '"')) {
            /* fast path: the raw JSON cannot contain an escaped form of a plain needle without the plain form */
            bool plain = true; for (const char *p = needle; *p; p++) if ((unsigned char)*p < 0x20 || (unsigned char)*p >= 0x80) plain = false;
            if (plain) continue;
        }
        const char *e; aj *ev = aj_parse(t->e[k].json, strlen(t->e[k].json), &e);
        if (!ev) continue;
        int m = redact_value(ev, needle);
        if (m) { aa_buf b = {0}; aa_jw jw; jw_init(&jw, &b); jw_value(&jw, ev); free(t->e[k].json); t->e[k].json = aa_buf_take(&b); n += m; }
        aj_free(ev);
    }
    aj *s2 = aj_clone(s); int m = redact_value(s2, needle); n += m;
    if (m) aa_host_put(h, AC_COLL_SESSIONS, sid, s2); else aj_free(s2);
    n += drop_drafts(h, sid); /* unsent text may hold what is being redacted */
    n += cmd_pages_redact(h, sid, needle); /* F074: pages and their feedback too */
    { /* approvals and review comments of this session can quote the same text */
        aa_coll *ds = aa_host_coll(h, AC_COLL_DECISIONS);
        for (size_t i = 0; i < ds->n; i++) {
            if (strcmp(aj_str(ds->o[i].v, "session", ""), sid)) continue;
            aj *d2 = aj_clone(ds->o[i].v); int dm = redact_value(d2, needle);
            if (dm) { char id[96]; snprintf(id, sizeof id, "%s", ds->o[i].id); aa_host_put(h, AC_COLL_DECISIONS, id, d2); ds = aa_host_coll(h, AC_COLL_DECISIONS); n += dm; } else aj_free(d2);
        }
        char wkey[96] = ""; worker_key_of(h, sid, wkey);
        aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
        for (size_t i = 0; i < st->n; i++) {
            const char *k = st->o[i].id;
            bool mine = ((!strncmp(k, "review:", 7) || !strncmp(k, "trash:", 6)) && !strcmp(aj_str(st->o[i].v, "session", ""), sid))
                     || (!strncmp(k, "deliver:", 8) && !strcmp(k + 8, sid)) || (!strncmp(k, "migration:", 10) && !strcmp(k + 10, sid))
                     || (!strcmp(k, wkey) && *wkey); /* the worker that carried its prompt to another machine */
            if (!mine) continue;
            aj *x2 = aj_clone(st->o[i].v); int xm = redact_value(x2, needle);
            if (xm) { char id[160]; snprintf(id, sizeof id, "%s", k); aa_host_put(h, AC_COLL_SETTINGS, id, x2); st = aa_host_coll(h, AC_COLL_SETTINGS); n += xm; } else aj_free(x2);
        }
    }
    { int tn = aa_host_term_redact(h, sid, needle, "[redacted]"); if (tn < 0) FAIL(E_INTERNAL, "could not rewrite the terminal history; nothing there was changed, retry"); n += tn; } /* F037 term log */
    if (n && aa_host_checkpoint(h)) FAIL(E_INTERNAL, "redacted in memory but could not rewrite the store; retry");
    jw_kint(w, "replaced", n);
    jw_kstr(w, "note", "the journal is rewritten; earlier backups or quarantined files (journal.aaj.corrupt.*) are not changed");
    return 0;
}
/* drafts of a session (any org: keys are draft:<org>:<sid>) hold unsent text: removed with it */
static int drop_drafts(aa_host *h, const char *sid) {
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS); int n = 0; size_t sl = strlen(sid);
    for (size_t i = st->n; i-- > 0;) {
        const char *k = st->o[i].id, *colon = strrchr(k, ':');
        if ((!strncmp(k, "draft:", 6) || !strncmp(k, "dict:draft:", 11)) && colon && strlen(colon + 1) == sl && !strcmp(colon + 1, sid)) { aa_host_del(h, AC_COLL_SETTINGS, k); n++; st = aa_host_coll(h, AC_COLL_SETTINGS); }
    }
    return n;
}
CMD(c_session_purge) {
    if (!person_local(c)) FAIL(E_DENIED, "purging is done by a person on the host computer");
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? visible_session(h, c, sid) : NULL;
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    if (live_state(aj_str(s, "state", ""))) FAIL(E_CONFLICT, "stop the session before purging it");
    if (cmd_root_carry_held(h, sid)) FAIL(E_CONFLICT, "this session's root test still holds its carried changes; release the root first (root.release), then purge");
    aa_coll *ds = aa_host_coll(h, AC_COLL_DECISIONS);
    for (size_t i = ds->n; i-- > 0;) if (!strcmp(aj_str(ds->o[i].v, "session", ""), sid)) aa_host_del(h, AC_COLL_DECISIONS, ds->o[i].id);
    aa_host_transcript_drop(h, sid);
    drop_drafts(h, sid);
    cmd_pages_drop(h, sid); /* F074 */
    { /* other per-session records: review comments, delivery and move records (trash entries keep their files until restored or emptied) */
        char wkey[96] = ""; worker_key_of(h, sid, wkey);
        if (*wkey) aa_host_del(h, AC_COLL_SETTINGS, wkey); /* read before the migration record goes */
        aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS); size_t sl = strlen(sid);
        for (size_t i = st->n; i-- > 0;) {
            const char *k = st->o[i].id;
            bool mine = (!strncmp(k, "review:", 7) && !strcmp(aj_str(st->o[i].v, "session", ""), sid))
                     || ((!strncmp(k, "deliver:", 8) || !strncmp(k, "migration:", 10)) && strlen(k) > sl && !strcmp(k + strlen(k) - sl, sid) && k[strlen(k) - sl - 1] == ':');
            if (mine) { aa_host_del(h, AC_COLL_SETTINGS, k); st = aa_host_coll(h, AC_COLL_SETTINGS); }
        }
    }
    aa_host_del(h, AC_COLL_SESSIONS, sid);
    if (aa_host_checkpoint(h)) FAIL(E_INTERNAL, "purged in memory but could not rewrite the store; retry");
    jw_kbool(w, "purged", true);
    jw_kstr(w, "note", "removed from the live store and its journal; files in the worktree, git history, your backups and quarantined journal tails are not touched");
    return 0;
}

/* F017: show a conversation as native chat or as the agent's own interactive terminal. The switch
 * may happen while a turn streams: the stream is stopped and the terminal starts only after that
 * process has exited, so exactly one process owns the session. An agent that cannot resume natively
 * gets a labelled transcript handoff instead of a pretend switch. */
CMD(c_session_surface) {
    if (c && c->session_id) FAIL(E_DENIED, "people choose how they view a session");
    const char *sid = sarg(a, "session_id"), *to = aj_str(a, "surface", "");
    aj *s = sid ? visible_session(h, c, sid) : NULL; if (!s) FAIL(E_NOT_FOUND, "session not found");
    if (strcmp(to, "chat") && strcmp(to, "terminal")) FAIL(E_INVALID, "surface is chat or terminal");
    const aa_profile *p = aa_profile_find(aj_str(s, "agent", ""));
    if (!p || !strcmp(aj_str(s, "kind", ""), "terminal") || !strcmp(aj_str(s, "kind", ""), "browser")) FAIL(E_INVALID, "only agent sessions have a chat and a terminal surface");
    const char *cur = aj_str(s, "surface", p->proto == AP_PTY ? "terminal" : "chat");
    jw_kstr(w, "agent", p->id); jw_kstr(w, "target", aj_str(s, "host", "local"));
    if (!strcmp(cur, to)) { jw_kstr(w, "surface", cur); jw_kbool(w, "switched", false); return 0; }
    if (p->proto == AP_PTY) FAIL(E_INVALID, "%s runs only as a terminal program; it has no native chat stream", p->name);
    if (aj_bool(s, "read_only", false)) FAIL(E_CONFLICT, "this session is in use in %s elsewhere, so it is read-only here", aj_str(s, "imported_from", "another app"));
    if (*aj_str(s, "migrating", "") || aj_get(s, "moved_to")) FAIL(E_CONFLICT, "this session is moving or has moved to another machine");
    if (aj_bool(s, "lease_expired", false) || aj_bool(s, "archived", false)) FAIL(E_CONFLICT, "this session is archived or its lease ended");
    bool resumable = (p->caps & AC_RESUME) && *aj_str(s, "native_id", "");
    if (!strcmp(to, "terminal") && !resumable) {
        jw_kstr(w, "surface", cur); jw_kbool(w, "switched", false);
        jw_key(w, "handoff"); jw_obj(w); jw_kstr(w, "command", "session.fork"); jw_kstr(w, "session_id", sid);
        jw_kstr(w, "label", "Transcript handoff: a new session starts from a labelled summary of this one; the agent's own memory does not carry over");
        jw_end_obj(w);
        return 0;
    }
    aa_run *run = aa_host_find_run(h, sid);
    aj *s2 = obj_copy(h, AC_COLL_SESSIONS, sid);
    aj_set_str(s2, "surface", to); aj_set_bool(s2, "resume_native", true);
    if (run && !strcmp(to, "terminal")) aj_set_bool(s2, "surface_pending", true);
    aa_host_put(h, AC_COLL_SESSIONS, sid, s2);
    { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status"); aj_set_str(ev, "t", !strcmp(to, "terminal") ? "Opened in the agent's terminal (same conversation)" : "Back to chat (same conversation)"); aa_host_event(h, sid, ev); }
    if (run) aa_host_stop_run(h, sid); /* the old process goes first */
    else if (!strcmp(to, "terminal")) { if (aa_host_start_run(h, sid, "", err)) return E_CONFLICT; }
    jw_kstr(w, "surface", to); jw_kbool(w, "switched", true); jw_kbool(w, "waiting_for_previous_process", run != NULL);
    return 0;
}
