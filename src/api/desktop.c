/* F078 desktop automation broker. A person approves apps; a worker must hold a window's lease
 * (one holder, renewed or it lapses) to queue steps (inspect, click, type, scroll) for that window.
 * Text typed into protected fields is kept only as dots. The client that drives the
 * accessibility API (AXUIElement on macOS, a plain C API) takes pending steps in order and reports
 * each one; pause holds them; Stop revokes every pending step and every lease at once. Background
 * input that an app does not accept is skipped with a reason, never forced. Which app owns a window
 * is told by that client, never by the worker; the executor refuses a step whose window's owner
 * differs from the step's app. */
#include "cmd_int.h"

#define LEASE_MS 30000
/* protected text lives only in memory until its step runs or is revoked: never in the store or journal */
#define MAX_SECRETS 64
typedef struct { const aa_host *h; char id[48]; char *t; } secret_t;
static secret_t g_sec[MAX_SECRETS];
static void sec_drop(const char *id) { for (int i = 0; i < MAX_SECRETS; i++) if (g_sec[i].t && (!id || !strcmp(g_sec[i].id, id))) { memset(g_sec[i].t, 0, strlen(g_sec[i].t)); free(g_sec[i].t); g_sec[i].t = NULL; } }
static const char *sec_get(const aa_host *h, const char *id) { for (int i = 0; i < MAX_SECRETS; i++) if (g_sec[i].t && g_sec[i].h == h && !strcmp(g_sec[i].id, id)) return g_sec[i].t; return NULL; }
static bool sec_put(const aa_host *h, const char *id, const char *t) { for (int i = 0; i < MAX_SECRETS; i++) if (!g_sec[i].t) { g_sec[i].h = h; snprintf(g_sec[i].id, sizeof g_sec[i].id, "%s", id); g_sec[i].t = strdup(t); return g_sec[i].t != NULL; } return false; }
static bool app_ok(const char *s) { if (!s || !*s || strlen(s) > 200) return false; for (; *s; s++) if ((unsigned char)*s < 0x20) return false; return true; }
static aj *state(aa_host *h) { const aj *d = obj_get(h, AC_COLL_SETTINGS, "desktop"); aj *x = d ? aj_clone(d) : aj_new(AJ_OBJ);
    const char *k[5] = { "apps", "leases", "steps", "windows", NULL }; for (int i = 0; k[i]; i++) if (!aj_get(x, k[i])) aj_set(x, k[i], i == 2 ? aj_new(AJ_ARR) : aj_new(AJ_OBJ));
    return x; }
static void save(aa_host *h, aj *x) { aa_host_put(h, AC_COLL_SETTINGS, "desktop", x); }

CMD(c_desktop_allow) {
    if (!local_person(c)) FAIL(E_DENIED, "a person on this computer approves apps for automation");
    const char *app = sarg(a, "app"); if (!app_ok(app)) FAIL(E_INVALID, "app: its bundle id or name");
    aj *x = state(h);
    if (aj_bool(a, "allow", true)) { aj *o = aj_new(AJ_OBJ); aj_set_bool(o, "background_input", aj_bool(a, "background_input", false)); aj_set(aj_get(x, "apps"), app, o); }
    else { /* revoking an app ends its leases and every step still waiting for it */
        aj_del(aj_get(x, "apps"), app);
        for (aj *st = aj_get(x, "steps")->child; st; st = st->next) if (!strcmp(aj_str(st, "app", ""), app) && !strcmp(aj_str(st, "state", ""), "pending")) { aj_set_str(st, "state", "revoked"); aj_set_str(st, "reason", "the app's approval was withdrawn"); sec_drop(aj_str(st, "id", "")); }
        aj *ls = aj_get(x, "leases"); for (aj *l = ls->child; l;) { aj *nx = l->next; if (!strcmp(aj_str(l, "app", ""), app)) aj_del(ls, l->key); l = nx; }
    }
    save(h, x); jw_kstr(w, "app", app); jw_kbool(w, "allowed", aj_bool(a, "allow", true));
    return 0;
}
/* the local accessibility client says which app owns each window it sees; a lease names a window, never an app */
CMD(c_desktop_windows) {
    if (!local_person(c)) FAIL(E_DENIED, "only the client on this computer reports windows");
    const aj *ws = aj_get(a, "windows"); if (!ws || ws->t != AJ_OBJ || ws->len > 500) FAIL(E_INVALID, "windows: {window_id: app}");
    aj *x = state(h); aj *m = aj_new(AJ_OBJ);
    for (const aj *e = ws->child; e; e = e->next) { if (!e->key || strlen(e->key) > 64 || e->t != AJ_STR || !app_ok(e->s)) { aj_free(m); aj_free(x); FAIL(E_INVALID, "bad window entry"); } aj_set_str(m, e->key, e->s); }
    aj_set(x, "windows", m);
    aj *ls = aj_get(x, "leases"); for (aj *l = ls->child; l;) { aj *nx = l->next; if (strcmp(aj_str(m, l->key, ""), aj_str(l, "app", ""))) aj_del(ls, l->key); l = nx; } /* a closed or re-owned window loses its lease */
    long long nw = (long long)m->len; save(h, x); jw_kint(w, "windows", nw); /* save hands x (and m) to the store */
    return 0;
}
CMD(c_desktop_lease) {
    const char *sid = cmd_caller_session(c, a, "session_id"), *win = sarg(a, "window_id");
    const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; if (!s || !cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    if (!win || !*win || strlen(win) > 64) FAIL(E_INVALID, "window_id is required");
    aj *x = state(h);
    char app[201]; snprintf(app, sizeof app, "%s", aj_str(aj_get(x, "windows"), win, ""));
    if (!*app) { aj_free(x); FAIL(E_NOT_FOUND, "the accessibility client has not reported window %s", win); }
    if (sarg(a, "app") && strcmp(sarg(a, "app"), app)) { aj_free(x); FAIL(E_CONFLICT, "window %s belongs to %s", win, app); }
    if (!aj_get(aj_get(x, "apps"), app)) { aj_free(x); FAIL(E_DENIED, "%s is not approved for automation; a person allows it first", app); }
    if (aj_bool(x, "stopped", false)) { aj_free(x); FAIL(E_CONFLICT, "automation was stopped; a person resumes it first"); }
    int64_t now = aa_host_now(h); aj *l = aj_get(aj_get(x, "leases"), win);
    if (l && strcmp(aj_str(l, "session", ""), sid) && (int64_t)aj_num(l, "until", 0) > now) {
        char m[200]; snprintf(m, sizeof m, "window %s is leased to session %s for %lld ms more", win, aj_str(l, "session", ""), (long long)((int64_t)aj_num(l, "until", 0) - now)); aj_free(x); FAIL(E_CONFLICT, "%s", m);
    }
    aj *n = aj_new(AJ_OBJ); aj_set_str(n, "session", sid); aj_set_str(n, "app", app); aj_set_num(n, "until", (double)(now + LEASE_MS));
    aj_set(aj_get(x, "leases"), win, n); save(h, x);
    jw_kstr(w, "window_id", win); jw_kint(w, "until", now + LEASE_MS);
    return 0;
}
CMD(c_desktop_act) {
    const char *sid = cmd_caller_session(c, a, "session_id"), *win = sarg(a, "window_id"), *act = aj_str(a, "action", "");
    const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; if (!s || !cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    if (strcmp(act, "inspect") && strcmp(act, "click") && strcmp(act, "type") && strcmp(act, "scroll")) FAIL(E_INVALID, "action is inspect, click, type or scroll");
    aj *x = state(h); int64_t now = aa_host_now(h);
    if (aj_bool(x, "stopped", false)) { aj_free(x); FAIL(E_CONFLICT, "automation was stopped"); }
    const aj *l = win ? aj_get(aj_get(x, "leases"), win) : NULL;
    if (!l || strcmp(aj_str(l, "session", ""), sid) || (int64_t)aj_num(l, "until", 0) <= now) { aj_free(x); FAIL(E_CONFLICT, "this session does not hold the lease on that window"); }
    const aj *ap = aj_get(aj_get(x, "apps"), aj_str(l, "app", ""));
    if (!ap) { aj_free(x); FAIL(E_DENIED, "that app is no longer approved"); }
    aj *st = aj_new(AJ_OBJ); char id[48]; aa_host_new_id(h, "dk", id);
    { size_t pend = 0, mine = 0; for (const aj *q = aj_get(x, "steps")->child; q; q = q->next) if (!strcmp(aj_str(q, "state", ""), "pending")) { pend++; if (!strcmp(aj_str(q, "session", ""), sid)) mine++; }
      if (pend >= 200 || mine >= 50) { aj_free(st); aj_free(x); FAIL(E_UNAVAILABLE, "too many steps are waiting; let them run first"); } }
    aj_set_str(st, "id", id); aj_set_str(st, "session", sid); aj_set_str(st, "window", win); aj_set_str(st, "app", aj_str(l, "app", "")); aj_set_str(st, "action", act); aj_set_num(st, "at", (double)now);
    if (aj_get(a, "x")) aj_set_num(st, "x", aj_num(a, "x", 0));
    if (aj_get(a, "y")) aj_set_num(st, "y", aj_num(a, "y", 0));
    if (!strcmp(act, "scroll")) aj_set_num(st, "dy", aj_numr(a, "dy", 0, -10000, 10000));
    if (!strcmp(act, "type")) {
        const char *t = aj_str(a, "text", ""); if (strlen(t) > 4096) { aj_free(st); aj_free(x); FAIL(E_INVALID, "text is at most 4 KB"); }
        bool prot = aj_bool(a, "protected", false) || cmd_secretish(t);
        if (prot) {
            if (!aj_bool(a, "background", false) && !sec_put(h, id, t)) { aj_free(st); aj_free(x); FAIL(E_UNAVAILABLE, "too many protected inputs are waiting; let them run first"); }
            aj_set_bool(st, "protected", true); char dots[33]; size_t n = strlen(t) < 32 ? strlen(t) : 32; memset(dots, '*', n); dots[n] = 0; aj_set_str(st, "shown", dots);
        }
        else aj_set_str(st, "shown", t);
    }
    const char *stt = "pending";
    if (aj_bool(a, "background", false) && !aj_bool(ap, "background_input", false)) { stt = "skipped"; aj_set_str(st, "reason", "this app does not accept input while in the background; bring it forward or approve background input"); }
    aj_set_str(st, "state", stt);
    aj_push(aj_get(x, "steps"), st);
    for (size_t i = 0; aj_get(x, "steps")->len > 500 && i < aj_get(x, "steps")->len;) { /* forget the oldest finished steps only */
        aj *q = aj_at(aj_get(x, "steps"), i);
        if (!strcmp(aj_str(q, "state", ""), "pending")) { i++; continue; }
        sec_drop(aj_str(q, "id", "")); aj_free(aj_detach_at(aj_get(x, "steps"), i));
    }
    save(h, x); jw_kstr(w, "step_id", id); jw_kstr(w, "state", stt);
    return 0;
}
/* the executor (a person's client on this computer) takes the next pending step, then reports it */
CMD(c_desktop_next) {
    if (!local_person(c)) FAIL(E_DENIED, "only the client on this computer drives input");
    aj *x = state(h);
    if (aj_bool(x, "paused", false) || aj_bool(x, "stopped", false)) { jw_kbool(w, "held", true); aj_free(x); return 0; }
    for (aj *st = aj_get(x, "steps")->child; st; st = st->next) if (!strcmp(aj_str(st, "state", ""), "pending")) {
        if (!aj_get(aj_get(x, "apps"), aj_str(st, "app", "")) || strcmp(aj_str(aj_get(x, "windows"), aj_str(st, "window", ""), ""), aj_str(st, "app", ""))) { /* re-checked right before it runs */
            aj_set_str(st, "state", "revoked"); aj_set_str(st, "reason", "the app is no longer approved or the window changed owner"); sec_drop(aj_str(st, "id", "")); save(h, x); jw_kbool(w, "retry", true); return 0;
        }
        jw_key(w, "step"); jw_obj(w); jw_kstr(w, "id", aj_str(st, "id", "")); jw_kstr(w, "window", aj_str(st, "window", "")); jw_kstr(w, "app", aj_str(st, "app", "")); jw_kstr(w, "action", aj_str(st, "action", ""));
        if (aj_get(st, "x")) { jw_kint(w, "x", (long long)aj_num(st, "x", 0)); jw_kint(w, "y", (long long)aj_num(st, "y", 0)); }
        if (aj_get(st, "dy")) jw_kint(w, "dy", (long long)aj_num(st, "dy", 0));
        if (!strcmp(aj_str(st, "action", ""), "type")) {
            const char *t = aj_bool(st, "protected", false) ? sec_get(h, aj_str(st, "id", "")) : aj_str(st, "shown", "");
            if (!t) { /* the host restarted: the protected text is gone, by design */
                aj_set_str(st, "state", "revoked"); aj_set_str(st, "reason", "protected text is never stored; it was lost when aer restarted, so the step was not run");
                save(h, x); jw_end_obj(w); jw_kbool(w, "retry", true); return 0;
            }
            jw_kstr(w, "text", t);
        }
        jw_end_obj(w); aj_free(x); return 0;
    }
    aj_free(x); return 0;
}
CMD(c_desktop_report) {
    if (!local_person(c)) FAIL(E_DENIED, "only the client on this computer reports steps");
    const char *id = sarg(a, "step_id"); aj *x = state(h);
    for (aj *st = aj_get(x, "steps")->child; st; st = st->next) if (!strcmp(aj_str(st, "id", ""), id ? id : "")) {
        if (strcmp(aj_str(st, "state", ""), "pending")) { char m[80]; snprintf(m, sizeof m, "that step is already %s", aj_str(st, "state", "")); aj_free(x); FAIL(E_CONFLICT, "%s", m); }
        aj_set_str(st, "state", aj_bool(a, "ok", false) ? "done" : "failed"); sec_drop(id);
        if (sarg(a, "observed")) aj_set_str(st, "observed", sarg(a, "observed"));
        save(h, x); jw_kbool(w, "recorded", true); return 0;
    }
    aj_free(x); FAIL(E_NOT_FOUND, "no such step");
}
CMD(c_desktop_control) { /* pause, resume, stop (emergency: revokes pending input and every lease) */
    if (!local_person(c)) FAIL(E_DENIED, "a person controls automation");
    const char *op = aj_str(a, "op", ""); aj *x = state(h); int revoked = 0;
    if (!strcmp(op, "pause")) aj_set_bool(x, "paused", true);
    else if (!strcmp(op, "resume")) { aj_set_bool(x, "paused", false); aj_set_bool(x, "stopped", false); }
    else if (!strcmp(op, "stop")) {
        aj_set_bool(x, "stopped", true);
        for (aj *st = aj_get(x, "steps")->child; st; st = st->next) if (!strcmp(aj_str(st, "state", ""), "pending")) { aj_set_str(st, "state", "revoked"); revoked++; }
        sec_drop(NULL);
        aj_set(x, "leases", aj_new(AJ_OBJ));
    } else { aj_free(x); FAIL(E_INVALID, "op is pause, resume or stop"); }
    save(h, x); jw_kint(w, "revoked", revoked);
    return 0;
}
CMD(c_desktop_timeline) {
    const char *sid = sarg(a, "session_id"); aj *x = state(h);
    jw_kbool(w, "paused", aj_bool(x, "paused", false)); jw_kbool(w, "stopped", aj_bool(x, "stopped", false));
    jw_key(w, "steps"); jw_arr(w);
    for (const aj *st = aj_get(x, "steps")->child; st; st = st->next) {
        const aj *ss = obj_get(h, AC_COLL_SESSIONS, aj_str(st, "session", "")); if (!ss || !cmd_visible(h, c, ss)) continue;
        if (sid && strcmp(sid, aj_str(st, "session", ""))) continue;
        jw_obj(w);
        static const char *const k[] = { "id", "session", "window", "action", "state", "shown", "reason", "observed", NULL };
        for (int i = 0; k[i]; i++) if (aj_get(st, k[i])) jw_kstr(w, k[i], aj_str(st, k[i], ""));
        if (aj_get(st, "x")) { jw_kint(w, "x", (long long)aj_num(st, "x", 0)); jw_kint(w, "y", (long long)aj_num(st, "y", 0)); }
        jw_kint(w, "at", (long long)aj_num(st, "at", 0)); if (aj_bool(st, "protected", false)) jw_kbool(w, "protected", true);
        jw_end_obj(w);
    }
    jw_end_arr(w); aj_free(x);
    return 0;
}
