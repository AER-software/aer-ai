/* F018 models: per-agent list with aliases, enabled flag, removal that keeps history, last used,
 * per-project defaults. No model chosen = the provider's own default (provider-managed fallback).
 * A removed or disabled model never starts a new request: a session that used it must name a
 * replacement; a run already going keeps its model, and the session record keeps its identity. */
#include "cmd_int.h"

static void mkey(const char *agent, char out[96]) { snprintf(out, 96, "models:%s", agent); }
static const aj *reg(aa_host *h, const char *agent) { char k[96]; mkey(agent, k); return obj_get(h, AC_COLL_SETTINGS, k); }
static const aj *find_model(const aj *r, const char *id_or_alias) {
    const aj *ms = aj_get(r, "models");
    for (const aj *m = ms ? ms->child : NULL; m; m = m->next) if (!strcmp(aj_str(m, "id", ""), id_or_alias)) return m;
    for (const aj *m = ms ? ms->child : NULL; m; m = m->next) if (*aj_str(m, "alias", "") && !strcmp(aj_str(m, "alias", ""), id_or_alias)) return m;
    return NULL;
}
static bool usable(const aj *m) { return m && aj_bool(m, "enabled", true) && !aj_bool(m, "removed", false); }

/* for session.open/send: requested (id or alias, may be NULL) -> model id in out ("" = provider default).
 * Returns 0, or an error code with a message. */
int cmd_model_resolve(aa_host *h, const char *agent, const char *requested, const char *project_root, char *out, size_t n, aa_buf *err) {
    out[0] = 0;
    const aj *r = reg(h, agent ? agent : "");
    if (!requested && project_root) { /* per-project default */
        aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS); char k[96]; snprintf(k, sizeof k, "default_model:%s", agent ? agent : "");
        for (size_t i = 0; i < ps->n; i++) if (!strcmp(aj_str(ps->o[i].v, "path", ""), project_root) && *aj_str(ps->o[i].v, k, "")) requested = aj_str(ps->o[i].v, k, "");
    }
    if (!requested || !*requested) return 0;
    if (!r) { snprintf(out, n, "%s", requested); return 0; } /* no list kept for this agent: passed through */
    const aj *m = find_model(r, requested);
    if (!m) { aa_buf_printf(err, "model %s is not in the enabled list for %s (models.list)", requested, agent); return E_INVALID; }
    if (!usable(m)) { aa_buf_printf(err, "model %s was %s; choose a replacement", aj_str(m, "id", ""), aj_bool(m, "removed", false) ? "removed" : "disabled"); return E_CONFLICT; }
    snprintf(out, n, "%s", aj_str(m, "id", ""));
    return 0;
}
/* a session's current model may no longer be used for a new request */
bool cmd_model_retired(aa_host *h, const char *agent, const char *model) {
    if (!model || !*model) return false;
    const aj *r = reg(h, agent ? agent : ""); if (!r) return false;
    const aj *m = find_model(r, model);
    return m && !usable(m);
}
void cmd_model_used(aa_host *h, const char *agent, const char *model) {
    const aj *r = reg(h, agent ? agent : ""); if (!r || !model || !*model || !strcmp(aj_str(r, "last_used", ""), model)) return;
    char k[96]; mkey(agent, k); aj *nr = aj_clone(r); aj_set_str(nr, "last_used", model); aa_host_put(h, AC_COLL_SETTINGS, k, nr);
}

CMD(c_models_list) {
    jw_key(w, "agents"); jw_arr(w);
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    const char *only = sarg(a, "agent");
    for (size_t i = 0; i < st->n; i++) {
        if (strncmp(st->o[i].id, "models:", 7) || (only && strcmp(st->o[i].id + 7, only))) continue;
        jw_obj(w); jw_kstr(w, "agent", st->o[i].id + 7); jw_kstr(w, "last_used", aj_str(st->o[i].v, "last_used", ""));
        jw_key(w, "models"); jw_value(w, aj_get(st->o[i].v, "models")); jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kstr(w, "fallback", "no model chosen: the provider's default");
    return 0;
}
static bool name_ok(const char *s) { if (!s || !*s || strlen(s) > 80) return false; for (; *s; s++) if (!(((*s | 32) >= 'a' && (*s | 32) <= 'z') || (*s >= '0' && *s <= '9') || strchr("-._:/[]", *s))) return false; return true; }
CMD(c_models_set) {
    if (c && c->session_id) FAIL(E_DENIED, "the model list is managed by people");
    const char *agent = sarg(a, "agent"), *id = sarg(a, "id"), *alias = sarg(a, "alias");
    if (!agent || !name_ok(id) || (alias && !name_ok(alias))) FAIL(E_INVALID, "agent and id are required (letters, digits, - . _ : / [ ])");
    char k[96]; mkey(agent, k);
    const aj *r = obj_get(h, AC_COLL_SETTINGS, k);
    aj *nr = r ? aj_clone(r) : aj_new(AJ_OBJ);
    aj *ms = aj_get(nr, "models"); if (!ms) { aj_set(nr, "models", aj_new(AJ_ARR)); ms = aj_get(nr, "models"); }
    if (alias) for (aj *m = ms->child; m; m = m->next) if (strcmp(aj_str(m, "id", ""), id) && (!strcmp(aj_str(m, "alias", ""), alias) || !strcmp(aj_str(m, "id", ""), alias))) { aj_free(nr); FAIL(E_CONFLICT, "alias %s is already used", alias); }
    aj *m = NULL; for (aj *x = ms->child; x; x = x->next) if (!strcmp(aj_str(x, "id", ""), id)) m = x;
    if (!m) { if (ms->len >= 64) { aj_free(nr); FAIL(E_INVALID, "at most 64 models per agent"); } aj *e = aj_new(AJ_OBJ); aj_set_str(e, "id", id); aj_push(ms, e); m = e; }
    if (alias) aj_set_str(m, "alias", alias);
    aj_set_bool(m, "enabled", aj_bool(a, "enabled", aj_bool(m, "enabled", true)));
    aj_set_bool(m, "removed", false);
    aa_host_put(h, AC_COLL_SETTINGS, k, nr);
    jw_kstr(w, "agent", agent); jw_kstr(w, "id", id);
    return 0;
}
CMD(c_models_remove) {
    if (c && c->session_id) FAIL(E_DENIED, "the model list is managed by people");
    const char *agent = sarg(a, "agent"), *id = sarg(a, "id");
    char k[96]; mkey(agent ? agent : "", k);
    const aj *r = obj_get(h, AC_COLL_SETTINGS, k); const aj *m0 = r ? find_model(r, id ? id : "") : NULL;
    if (!m0) FAIL(E_NOT_FOUND, "model not found");
    aj *nr = aj_clone(r); aj *ms = aj_get(nr, "models");
    for (aj *x = ms->child; x; x = x->next) if (!strcmp(aj_str(x, "id", ""), aj_str(m0, "id", ""))) aj_set_bool(x, "removed", true); /* kept: sessions that used it still name it */
    aa_host_put(h, AC_COLL_SETTINGS, k, nr);
    int running = 0; aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    char mid[128]; snprintf(mid, sizeof mid, "%s", aj_str(m0, "id", ""));
    for (size_t i = 0; i < ss->n; i++) {
        if (strcmp(aj_str(ss->o[i].v, "agent", ""), agent) || strcmp(aj_str(ss->o[i].v, "model", ""), mid)) continue;
        if (aa_host_find_run(h, ss->o[i].id)) running++;
        const aj *q = aj_get(ss->o[i].v, "queue");
        if (q && q->len) { /* queued messages wait for a replacement instead of starting on the removed model */
            char sid[48]; snprintf(sid, sizeof sid, "%s", ss->o[i].id);
            aj *ns = aj_clone(ss->o[i].v); aj_set_bool(ns, "queue_paused", true); aa_host_put(h, AC_COLL_SESSIONS, sid, ns);
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status"); char t[220]; snprintf(t, sizeof t, "Model %s was removed; queued messages wait until you choose a replacement", mid); aj_set_str(ev, "t", t); aa_host_event(h, sid, ev);
            ss = aa_host_coll(h, AC_COLL_SESSIONS);
        }
    }
    jw_kbool(w, "removed", true); jw_kint(w, "running_sessions_kept", running);
    jw_kstr(w, "note", "running work keeps this model; its sessions must choose a replacement before the next request");
    return 0;
}
CMD(c_models_default) {
    if (c && c->session_id) FAIL(E_DENIED, "defaults are set by people");
    const char *pid = sarg(a, "project_id"), *agent = sarg(a, "agent"), *model = aj_str(a, "model", "");
    aj *p = pid ? obj_get(h, AC_COLL_PROJECTS, pid) : NULL;
    if (!p || !agent) FAIL(E_NOT_FOUND, "project and agent are required");
    char id[128] = "";
    if (*model) { int r = cmd_model_resolve(h, agent, model, NULL, id, sizeof id, err); if (r) return r; }
    char k[96]; snprintf(k, sizeof k, "default_model:%s", agent);
    aj *np = aj_clone(p); aj_set_str(np, k, id); aa_host_put(h, AC_COLL_PROJECTS, pid, np);
    jw_kstr(w, "agent", agent); jw_kstr(w, "default", *id ? id : "(provider default)");
    return 0;
}
