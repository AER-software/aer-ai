/* F041 coordinator: a goal split into steps (implement, test, review by default), each run by a
 * worker session once the steps it depends on are accepted. A step is accepted only with evidence:
 * an implementation must have changed files, a test step must have run a command that passed,
 * and an implementation counts as done only after its tests passed. Workers' pending decisions
 * are escalated in the status. When every step is settled, one final summary with evidence and
 * unresolved items is fixed and posted. */
#include "cmd_int.h"
#include "core/fsm.h"
#include "platform/digest.h"

#define MAX_STEPS 12

static aj *coord_raw(aa_host *h, const char *id) { char k[80]; snprintf(k, sizeof k, "coord:%s", id ? id : ""); return obj_get(h, AC_COLL_SETTINGS, k); }
static aj *coord_get(aa_host *h, const aa_caller *c, const char *id) {
    aj *r = coord_raw(h, id); if (!r) return NULL;
    const char *corg = c && c->org ? c->org : "", *cp = c && c->principal ? c->principal : "";
    return strcmp(aj_str(r, "org", ""), corg) || strcmp(aj_str(r, "principal", ""), cp) ? NULL : r; /* the person who started it */
}
static const aj *step_named(const aj *steps, const char *n) { for (const aj *x = steps->child; x; x = x->next) if (!strcmp(aj_str(x, "name", ""), n)) return x; return NULL; }

/* what a worker's transcript shows: tool events by kind and outcome */
typedef struct { int edits_ok, exec_ok, exec_fail; } evid;
static evid evidence(aa_host *h, const char *sid) {
    evid e = {0}; aa_transcript *t = aa_host_transcript(h, sid);
    for (size_t i = 0; t && i < t->n; i++) {
        const char *j = t->e[i].json;
        if (!strstr(j, "\"k\":\"tool\"")) continue;
        bool ok = strstr(j, "\"ok\":true") != NULL;
        if (strstr(j, "\"op\":\"exec\"")) { if (ok) e.exec_ok++; else e.exec_fail++; }
        else if (ok && (strstr(j, "\"op\":\"edit\"") || strstr(j, "\"op\":\"write\""))) e.edits_ok++;
    }
    return e;
}

static void set_step(aj *st, const char *state, const char *why) { aj_set_str(st, "state", state); if (why) aj_set_str(st, "why", why); }

/* moves the plan forward; returns true when the record changed */
static bool advance(aa_host *h, const aa_caller *c, aj *rec) {
    aj *steps = aj_get(rec, "steps"); bool changed = false;
    for (int pass = 0; pass < MAX_STEPS; pass++) {
        bool again = false;
        for (aj *st = steps->child; st; st = st->next) {
            const char *state = aj_str(st, "state", "pending"), *role = aj_str(st, "role", "other");
            if (!strcmp(state, "running")) {
                aj *s = obj_get(h, AC_COLL_SESSIONS, aj_str(st, "session", ""));
                const char *ss = s ? aj_str(s, "state", "") : "gone";
                if (!strcmp(ss, "succeeded")) {
                    evid e = evidence(h, aj_str(st, "session", ""));
                    aj_set_num(st, "edits", e.edits_ok); aj_set_num(st, "commands_passed", e.exec_ok); aj_set_num(st, "commands_failed", e.exec_fail);
                    if (!strcmp(role, "implement") && !e.edits_ok) set_step(st, "rejected", "the worker reported success but changed no files");
                    else if (!strcmp(role, "test") && !e.exec_ok) set_step(st, "rejected", "no test command ran; an untested result is not accepted");
                    else if (!strcmp(role, "test") && e.exec_fail) set_step(st, "rejected", "a test command failed");
                    else set_step(st, "accepted", NULL);
                    aj_set_str(st, "result", s ? aj_str(s, "last_result", "") : "");
                    changed = again = true;
                } else if (!strcmp(ss, "failed") || !strcmp(ss, "stopped") || !strcmp(ss, "gone") || !strcmp(ss, "spawn_failed")) {
                    set_step(st, "failed", s ? aj_str(s, "last_result", ss) : "the worker session is gone"); changed = again = true;
                }
                continue;
            }
            if (strcmp(state, "pending")) continue;
            bool ready = true, blocked = false; const char *bwhy = NULL;
            for (const aj *d = aj_get(st, "after") ? aj_get(st, "after")->child : NULL; d; d = d->next) {
                const aj *dep = step_named(steps, d->s); const char *ds = aj_str(dep, "state", "");
                if (!strcmp(ds, "accepted")) continue;
                ready = false;
                if (!strcmp(ds, "failed") || !strcmp(ds, "rejected") || !strcmp(ds, "blocked")) { blocked = true; bwhy = aj_str(dep, "name", ""); }
            }
            if (blocked) { char why[160]; snprintf(why, sizeof why, "waits on %s, which was not accepted", bwhy); set_step(st, "blocked", why); changed = again = true; continue; }
            if (!ready) continue;
            aa_buf p = {0}; aa_buf_printf(&p, "%s\n\nGoal: %s", aj_str(st, "prompt", ""), aj_str(rec, "goal", ""));
            for (const aj *d = aj_get(st, "after") ? aj_get(st, "after")->child : NULL; d; d = d->next) {
                const aj *dep = step_named(steps, d->s);
                aa_buf_printf(&p, "\n\nStep %s (%s) finished: %s", aj_str(dep, "name", ""), aj_str(dep, "role", ""), aj_str(dep, "result", ""));
            }
            aj *oa = aj_new(AJ_OBJ);
            aj_set_str(oa, "cwd", aj_str(rec, "cwd", "")); aj_set_str(oa, "prompt", aa_buf_cstr(&p)); aj_set_bool(oa, "worktree", false); aa_buf_free(&p);
            char t[160]; snprintf(t, sizeof t, "%s: %s", aj_str(rec, "goal", ""), aj_str(st, "name", "")); aj_set_str(oa, "title", t);
            static const char *const PASS[] = { "agent", "model_id", "mode", "fixture_scenario", NULL };
            for (int i = 0; PASS[i]; i++) if (sarg(st, PASS[i])) aj_set_str(oa, PASS[i], aj_str(st, PASS[i], ""));
            if (aj_get(st, "fixture_args")) aj_set(oa, "fixture_args", aj_clone(aj_get(st, "fixture_args")));
            if (!sarg(st, "agent") && sarg(rec, "agent")) aj_set_str(oa, "agent", aj_str(rec, "agent", ""));
            char sid[48]; aa_buf e2 = {0};
            int r = cmd_open_session(h, c, oa, sid, &e2); aj_free(oa);
            if (r) set_step(st, "failed", aa_buf_cstr(&e2));
            else {
                aj_set_str(st, "session", sid); set_step(st, "running", NULL);
                aj *ws = obj_copy(h, AC_COLL_SESSIONS, sid); if (ws) { aj_set_str(ws, "coordinator", aj_str(rec, "id", "")); aa_host_put(h, AC_COLL_SESSIONS, sid, ws); }
            }
            aa_buf_free(&e2); changed = true;
        }
        if (!again) break;
    }
    return changed;
}

static bool settled(const char *s) { return !strcmp(s, "accepted") || !strcmp(s, "rejected") || !strcmp(s, "failed") || !strcmp(s, "blocked"); }

/* the final summary, fixed once every step is settled */
static void finalize(aa_host *h, aj *rec) {
    aj *steps = aj_get(rec, "steps");
    if (!steps || !steps->len) return; /* nothing ran: never complete */
    for (const aj *st = steps->child; st; st = st->next) if (!settled(aj_str(st, "state", ""))) return;
    aj *sum = aj_new(AJ_OBJ), *ev = aj_new(AJ_ARR), *un = aj_new(AJ_ARR);
    bool all = true;
    for (const aj *st = steps->child; st; st = st->next) {
        const char *name = aj_str(st, "name", ""), *state = aj_str(st, "state", ""); char line[600];
        if (!strcmp(state, "accepted")) {
            snprintf(line, sizeof line, "%s (%s, session %s): %d file edit%s, %d command%s passed. %s", name, aj_str(st, "role", ""), aj_str(st, "session", ""),
                     (int)aj_num(st, "edits", 0), aj_num(st, "edits", 0) == 1 ? "" : "s", (int)aj_num(st, "commands_passed", 0), aj_num(st, "commands_passed", 0) == 1 ? "" : "s", aj_str(st, "result", ""));
            aj_push(ev, aj_new_str(line));
        } else { all = false; snprintf(line, sizeof line, "%s: %s (%s)", name, state, aj_str(st, "why", "")); aj_push(un, aj_new_str(line)); }
    }
    /* an implementation is done only when a test step that follows it was accepted */
    for (const aj *st = steps->child; st; st = st->next) {
        if (strcmp(aj_str(st, "role", ""), "implement") || strcmp(aj_str(st, "state", ""), "accepted")) continue;
        bool tested = false;
        for (const aj *t = steps->child; t; t = t->next) if (!strcmp(aj_str(t, "role", ""), "test") && !strcmp(aj_str(t, "state", ""), "accepted"))
            for (const aj *d = aj_get(t, "after") ? aj_get(t, "after")->child : NULL; d; d = d->next) if (!strcmp(d->s, aj_str(st, "name", ""))) tested = true;
        if (!tested) { all = false; char line[300]; snprintf(line, sizeof line, "%s: changes were made but no accepted test covers them", aj_str(st, "name", "")); aj_push(un, aj_new_str(line)); }
    }
    aj_set_bool(sum, "complete", all); aj_set(sum, "evidence", ev); aj_set(sum, "unresolved", un);
    aj_set(rec, "summary", sum); aj_set_str(rec, "state", all ? "complete" : "incomplete");
    (void)h;
}

/* steps from the caller, or from a planner's reply (only name, role, prompt and after: a model never picks agents, modes or models) */
static int parse_steps(const aj *in, bool planned, aj *steps, char *why, size_t wn) {
    if (!in || in->t != AJ_ARR || !in->len || in->len > MAX_STEPS) { snprintf(why, wn, "steps: 1 to %d entries", MAX_STEPS); return -1; }
    for (const aj *x = in->child; x; x = x->next) {
        const char *n = x->t == AJ_OBJ ? sarg(x, "name") : NULL, *role = x->t == AJ_OBJ && sarg(x, "role") ? sarg(x, "role") : "other";
        if (!n || !*n || strlen(n) > 40 || !sarg(x, "prompt") || strlen(sarg(x, "prompt")) > 4000 || step_named(steps, n)) { snprintf(why, wn, "each step needs a unique name (up to 40 characters) and a prompt"); return -1; }
        if (strcmp(role, "implement") && strcmp(role, "test") && strcmp(role, "review") && strcmp(role, "other")) { snprintf(why, wn, "role is implement, test, review or other"); return -1; }
        for (const aj *d = aj_get(x, "after") && aj_get(x, "after")->t == AJ_ARR ? aj_get(x, "after")->child : NULL; d; d = d->next)
            if (!d->s || !step_named(steps, d->s)) { snprintf(why, wn, "step %s waits on %s, which is not an earlier step", n, d->s ? d->s : "?"); return -1; }
        /* only these fields come from the caller; session, result and evidence are the coordinator's own */
        aj *st = aj_new(AJ_OBJ); aj_set_str(st, "name", n); aj_set_str(st, "role", role); aj_set_str(st, "prompt", aj_str(x, "prompt", ""));
        if (planned) aj_set_str(st, "mode", "ask"); /* replaced by the starter's worker_mode, if given; never the session default */
        if (!planned) {
            static const char *const PASS[] = { "agent", "model_id", "mode", "fixture_scenario", NULL };
            for (int i = 0; PASS[i]; i++) if (sarg(x, PASS[i])) aj_set_str(st, PASS[i], aj_str(x, PASS[i], ""));
            if (aj_get(x, "fixture_args") && aj_get(x, "fixture_args")->t == AJ_ARR) aj_set(st, "fixture_args", aj_clone(aj_get(x, "fixture_args")));
        }
        aj *af = aj_new(AJ_ARR);
        for (const aj *d = aj_get(x, "after") && aj_get(x, "after")->t == AJ_ARR ? aj_get(x, "after")->child : NULL; d; d = d->next) aj_push(af, aj_new_str(d->s));
        aj_set(st, "after", af);
        aj_push(steps, st);
    }
    return 0;
}
/* a planning session finished: its reply's JSON array becomes the steps, or the coordinator ends with why */
static bool plan_check(aa_host *h, aj *rec) {
    aj *ps = obj_get(h, AC_COLL_SESSIONS, aj_str(rec, "plan_session", ""));
    const char *ss = ps ? aj_str(ps, "state", "") : "gone";
    int sv = aa_state_parse(ss);
    bool same_turn = ps && aj_num(ps, "attempt", 0) == aj_num(rec, "plan_attempt", -1);
    if (!strcmp(ss, "succeeded") && same_turn) {
        const char *txt = aj_str(ps, "last_result", ""), *b = strchr(txt, '['), *e = strrchr(txt, ']');
        char why[200] = "the plan had no JSON array of steps"; aj *steps = aj_new(AJ_ARR); bool ok = false;
        if (b && e && e > b) {
            const char *perr; aj *arr = aj_parse(b, (size_t)(e - b + 1), &perr);
            if (arr && !parse_steps(arr, true, steps, why, sizeof why)) ok = true;
            aj_free(arr);
        }
        if (ok) { /* proposed, not run: the person who started it reads and approves these exact steps */
            for (aj *st = steps->child; st; st = st->next) { aj_set_str(st, "state", "pending"); if (*aj_str(rec, "worker_mode", "")) aj_set_str(st, "mode", aj_str(rec, "worker_mode", "")); }
            char *js = aj_dump(steps); char dg[65]; aa_sha256_hex(js ? js : "", js ? strlen(js) : 0, dg); free(js);
            aj_set(rec, "steps", steps); aj_set_str(rec, "steps_digest", dg); aj_set_str(rec, "state", "plan_ready");
        } else {
            aj_free(steps); char w2[260]; snprintf(w2, sizeof w2, "the planner's reply could not be used: %s", why);
            aj_set_str(rec, "state", "incomplete"); aj *sum = aj_new(AJ_OBJ), *un = aj_new(AJ_ARR); aj_push(un, aj_new_str(w2));
            aj_set_bool(sum, "complete", false); aj_set(sum, "evidence", aj_new(AJ_ARR)); aj_set(sum, "unresolved", un); aj_set(rec, "summary", sum);
        }
        return true;
    }
    if (!ps || !same_turn || (sv >= 0 && aa_state_terminal((aa_state)sv)) || sv < 0) { /* any other end (failed, stopped, cancelled, a later turn...): no plan */
        aj_set_str(rec, "state", "incomplete"); aj *sum = aj_new(AJ_OBJ), *un = aj_new(AJ_ARR); aj_push(un, aj_new_str("the planning session did not finish"));
        aj_set_bool(sum, "complete", false); aj_set(sum, "evidence", aj_new(AJ_ARR)); aj_set(sum, "unresolved", un); aj_set(rec, "summary", sum);
        return true;
    }
    return false;
}
CMD(c_coord_start) {
    const char *goal = sarg(a, "goal"), *cwd = sarg(a, "cwd");
    if (!goal || !*goal || !cwd) FAIL(E_INVALID, "goal and cwd are required");
    if (c && c->session_id) FAIL(E_DENIED, "a person starts a coordinator");
    const aj *in = aj_get(a, "steps"), *plan = aj_get(a, "plan");
    if (in && plan) FAIL(E_INVALID, "give steps or plan, not both");
    aj *steps = aj_new(AJ_ARR); char why[200];
    if (plan) { /* steps come later, from a planning session's reply */ }
    else if (!in) { /* the default split */
        static const char *const D[][4] = { { "implement", "implement", "Implement this. Change only what it needs.", "" },
                                            { "test", "test", "Write or run the tests for the change and report exactly which commands ran and their results.", "implement" },
                                            { "review", "review", "Review the change and its tests; list problems or say it is ready.", "test" } };
        for (int i = 0; i < 3; i++) { aj *st = aj_new(AJ_OBJ); aj_set_str(st, "name", D[i][0]); aj_set_str(st, "role", D[i][1]); aj_set_str(st, "prompt", D[i][2]);
            aj *af = aj_new(AJ_ARR); if (*D[i][3]) aj_push(af, aj_new_str(D[i][3])); aj_set(st, "after", af); aj_push(steps, st); }
    } else {
        if (parse_steps(in, false, steps, why, sizeof why)) { aj_free(steps); FAIL(E_INVALID, "%s", why); }
    }
    const char *wm = sarg(a, "worker_mode"); /* bounds every step: given, default or planned */
    for (aj *st = steps->child; st; st = st->next) {
        aj_set_str(st, "state", "pending");
        if (!wm) continue;
        if (!sarg(st, "mode")) aj_set_str(st, "mode", wm);
        else if (aa_mode_parse(sarg(st, "mode")) > aa_mode_parse(wm)) { char nm[48]; snprintf(nm, sizeof nm, "%s", aj_str(st, "name", "")); aj_free(steps); FAIL(E_INVALID, "step %s asks for a wider mode than worker_mode %s", nm, wm); }
    }
    char id[48]; aa_host_new_id(h, "co", id);
    aj *rec = aj_new(AJ_OBJ); aj_set_str(rec, "id", id); aj_set_str(rec, "goal", goal); aj_set_str(rec, "cwd", cwd); aj_set_str(rec, "org", c && c->org ? c->org : ""); aj_set_str(rec, "principal", c && c->principal ? c->principal : "");
    if (sarg(a, "agent")) aj_set_str(rec, "agent", sarg(a, "agent"));
    if (wm) aj_set_str(rec, "worker_mode", wm);
    aj_set_str(rec, "by_kind", c && c->kind ? c->kind : "cli"); aj_set_str(rec, "by_client", c && c->client_id ? c->client_id : ""); /* the tick acts as exactly this caller */
    aj_set_str(rec, "state", "running"); aj_set(rec, "steps", steps);
    if (plan) { /* a read-only planning session proposes the steps */
        aj *oa = aj_new(AJ_OBJ); aa_buf p = {0};
        aa_buf_printf(&p, "Plan this goal as steps for workers. Do not change anything. Reply with only a JSON array of at most %d steps, each "
            "{\"name\": a short unique name, \"role\": \"implement\", \"test\", \"review\" or \"other\", \"prompt\": what that worker does, \"after\": [names of earlier steps it waits for]}. "
            "Every implement step needs a test step after it.\n\nGoal: %s", MAX_STEPS, goal);
        aj_set_str(oa, "cwd", cwd); aj_set_str(oa, "prompt", aa_buf_cstr(&p)); aj_set_bool(oa, "worktree", false); aj_set_str(oa, "mode", "plan"); aa_buf_free(&p);
        char t[160]; snprintf(t, sizeof t, "%s: plan", goal); aj_set_str(oa, "title", t);
        static const char *const PP[] = { "agent", "model_id", "fixture_scenario", NULL };
        for (int i = 0; PP[i]; i++) if (sarg(plan, PP[i])) aj_set_str(oa, PP[i], aj_str(plan, PP[i], ""));
        if (!sarg(plan, "agent") && sarg(a, "agent")) aj_set_str(oa, "agent", sarg(a, "agent"));
        if (aj_get(plan, "fixture_args") && aj_get(plan, "fixture_args")->t == AJ_ARR) aj_set(oa, "fixture_args", aj_clone(aj_get(plan, "fixture_args")));
        char psid[48]; int r = cmd_open_session(h, c, oa, psid, err); aj_free(oa);
        if (r) { aj_free(rec); return r; }
        aj_set_str(rec, "plan_session", psid); aj_set_str(rec, "state", "planning");
        aj_set_num(rec, "plan_attempt", aj_num(obj_get(h, AC_COLL_SESSIONS, psid), "attempt", 1)); /* only this turn's reply counts */
    } else advance(h, c, rec);
    char k[80]; snprintf(k, sizeof k, "coord:%s", id); aa_host_put(h, AC_COLL_SETTINGS, k, rec);
    jw_kstr(w, "coordinator_id", id); jw_key(w, "steps"); jw_value(w, aj_get(coord_raw(h, id), "steps"));
    return 0;
}

/* one step of a coordinator: advance the plan, fix the summary once settled, post it once; returns the record (caller frees) */
static aj *coord_step(aa_host *h, const aa_caller *c, const char *id, aj *r0) {
    aj *rec = aj_clone(r0);
    bool fin_before = aj_get(rec, "summary") != NULL;
    const char *cs = aj_str(rec, "state", "");
    if (strcmp(cs, "planning") && strcmp(cs, "running")) return rec; /* plan_ready waits for approval; stopped, complete and incomplete are settled */
    if (!fin_before && !strcmp(aj_str(rec, "state", ""), "planning")) { /* waits for the plan; then runs it like given steps */
        bool got = plan_check(h, rec);
        if (got && aj_get(rec, "summary")) { char k[80]; snprintf(k, sizeof k, "coord:%s", id); aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec)); return rec; }
        if (!got) return rec;
        char k[80]; snprintf(k, sizeof k, "coord:%s", id); aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec));
        return rec; /* plan_ready: nothing runs until the starter approves */
    }
    if (!fin_before) {
        bool ch = advance(h, c, rec); finalize(h, rec);
        if (ch || aj_get(rec, "summary")) { char k[80]; snprintf(k, sizeof k, "coord:%s", id); aa_host_put(h, AC_COLL_SETTINGS, k, aj_clone(rec)); }
        if (aj_get(rec, "summary")) { /* posted once, on the first worker's session */
            const aj *st0 = aj_get(rec, "steps")->child; const char *sid = st0 ? aj_str(st0, "session", "") : "";
            aj *ws = *sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
            if (ws && cmd_visible(h, c, ws) && !strcmp(aj_str(ws, "coordinator", ""), id)) { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status"); char t[200]; snprintf(t, sizeof t, "Coordinator %s finished: %s", id, aj_str(rec, "state", "")); aj_set_str(ev, "t", t); aa_host_event(h, sid, ev); }
        }
    }
    return rec;
}
/* the host advances running coordinators itself, as the person who started each: no client needs to be open */
void cmd_coord_tick(aa_host *h, int64_t now) {
    static int64_t next; static aa_host *for_h;
    if (for_h != h) { for_h = h; next = 0; }
    if (now < next) return;
    next = now + 500;
    char ids[64][48]; int n = 0;
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    for (size_t i = 0; i < st->n && n < 64; i++)
        if (!strncmp(st->o[i].id, "coord:", 6) && (!strcmp(aj_str(st->o[i].v, "state", ""), "running") || !strcmp(aj_str(st->o[i].v, "state", ""), "planning")) && !aj_get(st->o[i].v, "summary")) snprintf(ids[n++], 48, "%s", st->o[i].id + 6);
    for (int i = 0; i < n; i++) {
        aj *r0 = coord_raw(h, ids[i]); if (!r0) continue;
        char org[96], pr[96], kd[32], cid[96];
        snprintf(org, sizeof org, "%s", aj_str(r0, "org", "")); snprintf(pr, sizeof pr, "%s", aj_str(r0, "principal", ""));
        snprintf(kd, sizeof kd, "%s", aj_str(r0, "by_kind", "")); /* missing: not advanced automatically */ snprintf(cid, sizeof cid, "%s", aj_str(r0, "by_client", ""));
        /* the starter's authority now, not when it started: a revoked device, or one without work scope, stops it */
        const char *why = NULL;
        if (!strcmp(kd, "mobile") || !strcmp(kd, "web")) {
            const aj *dev = obj_get(h, AC_COLL_DEVICES, cid); bool work = false;
            char sc[64]; snprintf(sc, sizeof sc, "%s", dev ? aj_str(dev, "scopes", "") : "");
            for (char *sv = NULL, *x = strtok_r(sc, ",", &sv); x; x = strtok_r(NULL, ",", &sv)) if (!strcmp(x, "work")) work = true;
            if (!work) why = "the device that started it was revoked or may no longer start work";
        } else if (strcmp(kd, "cli") && strcmp(kd, "ui") && strcmp(kd, "sdk")) why = "it was not started by a person on this computer or a paired device";
        if (why) {
            aj *rec = aj_clone(r0); aj_set_str(rec, "state", "stopped"); aj_set_str(rec, "why", why);
            char k[80]; snprintf(k, sizeof k, "coord:%s", ids[i]); aa_host_put(h, AC_COLL_SETTINGS, k, rec);
            continue; /* running workers are left to the person; no new step starts */
        }
        aa_caller who = { .kind = kd, .client_id = cid, .session_id = NULL, .principal = pr, .org = org };
        aj_free(coord_step(h, &who, ids[i], r0));
    }
}
/* the starter approves the exact proposed steps (by digest, so steps changed since they read them are refused) */
CMD(c_coord_approve) {
    const char *id = sarg(a, "coordinator_id"); aj *r0 = coord_get(h, c, id);
    if (!r0) FAIL(E_NOT_FOUND, "no coordinator %s", id ? id : "");
    if (c && c->session_id) FAIL(E_DENIED, "a person approves a coordinator's plan");
    if (strcmp(aj_str(r0, "state", ""), "plan_ready")) FAIL(E_CONFLICT, "this coordinator has no plan waiting (%s)", aj_str(r0, "state", ""));
    if (strcmp(aj_str(r0, "steps_digest", ""), aj_str(a, "steps_digest", ""))) FAIL(E_CONFLICT, "the steps are not the ones you read; read coord.status again");
    aj *rec = aj_clone(r0); aj_set_str(rec, "state", "running"); aj_set_str(rec, "approved_by", c && c->principal ? c->principal : "");
    char k[80]; snprintf(k, sizeof k, "coord:%s", id); aa_host_put(h, AC_COLL_SETTINGS, k, rec);
    aj *now = coord_step(h, c, id, coord_raw(h, id));
    jw_kstr(w, "coordinator_id", id); jw_kstr(w, "state", aj_str(now, "state", "")); jw_key(w, "steps"); jw_value(w, aj_get(now, "steps"));
    aj_free(now);
    return 0;
}
/* advances the plan (the host also does so on its own), then reports steps, escalations and (once settled) the final summary */
CMD(c_coord_status) {
    const char *id = sarg(a, "coordinator_id"); aj *r0 = coord_get(h, c, id);
    if (!r0) FAIL(E_NOT_FOUND, "no coordinator %s", id ? id : "");
    if (c && c->session_id) FAIL(E_DENIED, "a person drives a coordinator (it starts workers)");
    aj *rec = coord_step(h, c, id, r0);
    jw_kstr(w, "coordinator_id", id); jw_kstr(w, "goal", aj_str(rec, "goal", "")); jw_kstr(w, "state", aj_str(rec, "state", ""));
    if (!strcmp(aj_str(rec, "state", ""), "plan_ready")) jw_kstr(w, "steps_digest", aj_str(rec, "steps_digest", "")); /* pass it to coord.approve */
    jw_key(w, "steps"); jw_value(w, aj_get(rec, "steps"));
    jw_key(w, "escalations"); jw_arr(w); /* workers waiting for a person */
    aa_coll *ds = aa_host_coll(h, AC_COLL_DECISIONS);
    for (const aj *st = aj_get(rec, "steps")->child; st; st = st->next) {
        if (strcmp(aj_str(st, "state", ""), "running")) continue;
        for (size_t i = 0; i < ds->n; i++) if (!strcmp(aj_str(ds->o[i].v, "session", ""), aj_str(st, "session", "")) && !strcmp(aj_str(ds->o[i].v, "state", ""), "pending")) {
            jw_obj(w); jw_kstr(w, "step", aj_str(st, "name", "")); jw_kstr(w, "decision_id", ds->o[i].id); jw_kstr(w, "kind", aj_str(ds->o[i].v, "kind", ""));
            jw_kstr(w, "text", aj_str(ds->o[i].v, "text", aj_str(ds->o[i].v, "detail", ""))); jw_end_obj(w);
        }
    }
    jw_end_arr(w);
    if (aj_get(rec, "summary")) { jw_key(w, "summary"); jw_value(w, aj_get(rec, "summary")); }
    aj_free(rec);
    return 0;
}
