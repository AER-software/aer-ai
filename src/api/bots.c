/* F087 bots: a saved identity (agent, model, project, instructions, memory, connectors, schedule)
 * that starts sessions. Profiles hold no secrets: anything that looks like a key or token is refused.
 * Memory changes are proposals shown as a line diff; a person applies them. A run gets only the
 * connectors that are still connected; revoked ones are named and left out. */
#include "cmd_int.h"

static aj *bot_get(aa_host *h, const aa_caller *c, const char *id) {
    char k[96]; snprintf(k, sizeof k, "bot:%s", id ? id : "");
    aj *b = obj_get(h, AC_COLL_SETTINGS, k);
    if (b && c && strcmp(aj_str(b, "org", ""), c->org ? c->org : "")) return NULL; /* other organizations never see it */
    return b;
}
/* key-looking text: provider prefixes, or long unbroken base64/hex runs */
const char *cmd_secretish(const char *s) {
    static const char *const pre[] = { "sk-", "sk_live_", "sk-ant-", "ghp_", "gho_", "github_pat_", "xoxb-", "xoxp-", "AKIA", "AIza", "glpat-", "-----BEGIN", NULL };
    for (const char *p = s; p && *p; p++) {
        for (int i = 0; pre[i]; i++) if (!strncmp(p, pre[i], strlen(pre[i])) && (p == s || !(((p[-1] | 32) >= 'a' && (p[-1] | 32) <= 'z') || (p[-1] >= '0' && p[-1] <= '9')))) return pre[i];
        size_t run = 0; while (p[run] && (((p[run] | 32) >= 'a' && (p[run] | 32) <= 'z') || (p[run] >= '0' && p[run] <= '9') || p[run] == '_' || p[run] == '-' || p[run] == '+' || p[run] == '/')) run++;
        if (run >= 40) { bool dig = false, alpha = false; for (size_t i = 0; i < run; i++) { if (p[i] >= '0' && p[i] <= '9') dig = true; else if (((p[i] | 32) >= 'a' && (p[i] | 32) <= 'z')) alpha = true; } if (dig && alpha) return "a long token-like string"; }
        if (run) p += run - 1;
    }
    return NULL;
}
/* the same check on what a JSON value says once decoded (escapes like \u002d cannot hide a key),
 * every string and member name; a value that does not parse counts as key-looking (fail closed) */
static bool val_secretish(const aj *v) {
    if (!v) return false;
    if (v->key && cmd_secretish(v->key)) return true;
    if (v->t == AJ_STR && v->s) for (size_t o = 0; o <= v->sn; o += strlen(v->s + o) + 1) { if (cmd_secretish(v->s + o)) return true; if (o >= v->sn) break; } /* each piece around an embedded NUL */
    for (const aj *x = v->child; x; x = x->next) if (val_secretish(x)) return true;
    return false;
}
bool cmd_json_secretish(const char *json) {
    if (!json) return false;
    const char *e = NULL; aj *v = aj_parse(json, strlen(json), &e);
    bool r = !v || val_secretish(v) || cmd_secretish(json);
    aj_free(v);
    return r;
}
static int check_secrets(const aj *v, aa_buf *err) {
    if (!v) return 0;
    if (v->t == AJ_STR) { const char *w = cmd_secretish(v->s); if (w) { aa_buf_printf(err, "this looks like a key or token (%s); bots never store secrets — use the provider's own sign-in or a secret_env reference on a source", w); return E_INVALID; } return 0; }
    for (const aj *x = v->child; x; x = x->next) {
        if (x->key) { static const char *const bad[] = { "api_key", "apikey", "token", "secret", "password", "auth", NULL }; for (int i = 0; bad[i]; i++) if (strstr(x->key, bad[i])) { aa_buf_printf(err, "field '%s': bots never store secrets", x->key); return E_INVALID; } }
        int r = check_secrets(x, err); if (r) return r;
    }
    return 0;
}
static const char *const FIELDS[] = { "name", "agent", "model_id", "project", "instructions", "memory", "schedule", NULL };

CMD(c_bots_save) {
    if (!local_person(c)) FAIL(E_DENIED, "bots are set up by a person at this computer (others propose memory changes)");
    int r = check_secrets(a, err); if (r) return r;
    const char *id = sarg(a, "bot_id"); char bid[48];
    aj *b0 = id ? bot_get(h, c, id) : NULL;
    if (id && !b0) FAIL(E_NOT_FOUND, "bot not found");
    if (!id) { if (!sarg(a, "name") || !sarg(a, "agent")) FAIL(E_INVALID, "name and agent are required"); aa_host_new_id(h, "b", bid); } else snprintf(bid, sizeof bid, "%s", id);
    aj *b = b0 ? aj_clone(b0) : aj_new(AJ_OBJ);
    for (int i = 0; FIELDS[i]; i++) if (sarg(a, FIELDS[i])) aj_set_str(b, FIELDS[i], sarg(a, FIELDS[i]));
    if (aj_get(a, "schedule") && aj_get(a, "schedule")->t == AJ_STR && !*aj_str(a, "schedule", "")) aj_set_str(b, "schedule", ""); /* cleared on purpose */
    if (aj_get(a, "tools")) aj_set(b, "tools", aj_clone(aj_get(a, "tools")));
    if (!b0) { aj_set_str(b, "org", c && c->org ? c->org : ""); aj_set_num(b, "created", (double)aa_now_ms()); }
    aj_set_num(b, "rev", aj_num(b, "rev", 0) + 1);
    if (aj_get(a, "schedule") && aj_get(a, "schedule")->t == AJ_STR) { /* the schedule text is a real schedule that runs this bot; empty removes it. Checked before the bot is saved */
        const char *old = aj_str(b, "schedule_id", ""); aa_buf o2 = {0}; aa_jw w2; jw_init(&w2, &o2); jw_obj(&w2);
        if (*old && !obj_get(h, AC_COLL_SCHEDULES, old)) old = ""; /* deleted by hand since */
        if (!*aj_str(a, "schedule", "")) {
            if (*old) { aj *da = aj_new(AJ_OBJ); aj_set_str(da, "schedule_id", old); r = c_schedule_delete(h, c, da, &w2, err); aj_free(da); }
            aj_del(b, "schedule_id");
        } else {
            aj *sa = aj_new(AJ_OBJ); char nm[96]; snprintf(nm, sizeof nm, "Bot: %.80s", aj_str(b, "name", "bot"));
            aj_set_str(sa, "when", aj_str(a, "schedule", "")); aj_set_str(sa, "name", nm); aj_set_str(sa, "agent", aj_str(b, "agent", "claude"));
            aj_set_str(sa, "cwd", *aj_str(b, "project", "") ? aj_str(b, "project", "") : aa_host_dir(h));
            if (*old) aj_set_str(sa, "schedule_id", old); else aj_set_str(sa, "prompt", "Do your scheduled work.");
            if (aj_get(a, "fixture_scenario")) aj_set(sa, "fixture_scenario", aj_clone(aj_get(a, "fixture_scenario")));
            if (aj_bool(a, "schedule_paused", false)) aj_set_bool(sa, "paused", true);
            r = c_schedule_create(h, c, sa, &w2, err); aj_free(sa);
            if (!r) { /* the id is the one schedule.create just wrote */
                aa_buf_putc(&o2, '}'); aj *so = aj_parse(aa_buf_cstr(&o2), o2.n, NULL); const char *nid = aj_str(aj_get(so, "schedule"), "id", "");
                if (*nid) { aj *sc = obj_copy(h, AC_COLL_SCHEDULES, nid); aj_set_str(sc, "bot", bid); aa_host_put(h, AC_COLL_SCHEDULES, nid, sc); aj_set_str(b, "schedule_id", nid); }
                aj_free(so);
            }
        }
        aa_buf_free(&o2);
        if (r) { aj_free(b); return r; }
    }
    char k[96]; snprintf(k, sizeof k, "bot:%s", bid); aa_host_put(h, AC_COLL_SETTINGS, k, b);
    jw_kstr(w, "bot_id", bid); jw_key(w, "bot"); jw_value(w, bot_get(h, c, bid));
    return 0;
}
CMD(c_bots_list) {
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    jw_key(w, "bots"); jw_arr(w);
    for (size_t i = 0; i < st->n; i++) if (!strncmp(st->o[i].id, "bot:", 4) && !strcmp(aj_str(st->o[i].v, "org", ""), c && c->org ? c->org : "")) {
        jw_obj(w); jw_kstr(w, "bot_id", st->o[i].id + 4);
        for (int f = 0; FIELDS[f]; f++) if (strcmp(FIELDS[f], "memory") && strcmp(FIELDS[f], "instructions")) jw_kstr(w, FIELDS[f], aj_str(st->o[i].v, FIELDS[f], ""));
        jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}

/* line diff of memory (LCS, bounded): "  same", "- removed", "+ added" */
static void line_diff(const char *a0, const char *b0, aa_buf *out) {
    const char *A[400], *B[400]; size_t al[400], bl[400], na = 0, nb = 0;
    for (const char *p = a0; *p && na < 400; ) { const char *e = strchr(p, '\n'); size_t L = e ? (size_t)(e - p) : strlen(p); A[na] = p; al[na++] = L; p += L + (e ? 1 : 0); }
    for (const char *p = b0; *p && nb < 400; ) { const char *e = strchr(p, '\n'); size_t L = e ? (size_t)(e - p) : strlen(p); B[nb] = p; bl[nb++] = L; p += L + (e ? 1 : 0); }
    unsigned short (*L)[401] = calloc(401, sizeof *L); if (!L) return;
    for (size_t i = na; i-- > 0;) for (size_t j = nb; j-- > 0;) L[i][j] = (unsigned short)((al[i] == bl[j] && !memcmp(A[i], B[j], al[i])) ? L[i + 1][j + 1] + 1 : (L[i + 1][j] > L[i][j + 1] ? L[i + 1][j] : L[i][j + 1]));
    size_t i = 0, j = 0;
    while (i < na || j < nb) {
        if (i < na && j < nb && al[i] == bl[j] && !memcmp(A[i], B[j], al[i])) { aa_buf_printf(out, "  %.*s\n", (int)al[i], A[i]); i++; j++; }
        else if (j < nb && (i == na || L[i][j + 1] >= L[i + 1][j])) { aa_buf_printf(out, "+ %.*s\n", (int)bl[j], B[j]); j++; }
        else { aa_buf_printf(out, "- %.*s\n", (int)al[i], A[i]); i++; }
    }
    free(L);
}
CMD(c_bots_memory_propose) {
    aj *b = bot_get(h, c, sarg(a, "bot_id")); const char *mem = sarg(a, "memory");
    if (!b) FAIL(E_NOT_FOUND, "bot not found");
    if (!mem || strlen(mem) > 64 * 1024) FAIL(E_INVALID, "memory: the full proposed text, up to 64 KiB");
    if (c && c->session_id) { aj *s = obj_get(h, AC_COLL_SESSIONS, c->session_id); if (!s || strcmp(aj_str(s, "bot", ""), sarg(a, "bot_id"))) FAIL(E_DENIED, "only the bot's own sessions may propose its memory"); }
    int r = check_secrets(aj_get(a, "memory"), err); if (r) return r;
    aa_buf d = {0}; line_diff(aj_str(b, "memory", ""), mem, &d);
    aj *nb = aj_clone(b); aj *p = aj_new(AJ_OBJ); aj_set_str(p, "memory", mem); aj_set_num(p, "base_rev", aj_num(b, "rev", 0)); aj_set_str(p, "by", c && c->session_id ? c->session_id : "person");
    char pid[48]; aa_host_new_id(h, "mp", pid); aj_set_str(p, "id", pid);
    aj_set(nb, "proposal", p);
    char k[96]; snprintf(k, sizeof k, "bot:%s", sarg(a, "bot_id")); aa_host_put(h, AC_COLL_SETTINGS, k, nb);
    jw_kstr(w, "proposal_id", pid); jw_kstr(w, "diff", aa_buf_cstr(&d)); aa_buf_free(&d);
    return 0;
}
CMD(c_bots_memory_apply) {
    if (!local_person(c)) FAIL(E_DENIED, "a person applies memory changes");
    aj *b = bot_get(h, c, sarg(a, "bot_id"));
    if (!b) FAIL(E_NOT_FOUND, "bot not found");
    const aj *p = aj_get(b, "proposal");
    if (!p || !sarg(a, "proposal_id") || strcmp(aj_str(p, "id", ""), sarg(a, "proposal_id"))) FAIL(E_NOT_FOUND, "no such proposal (it may have been replaced)");
    if (aj_num(p, "base_rev", -1) != aj_num(b, "rev", 0)) FAIL(E_CONFLICT, "the bot changed after this proposal; propose again");
    aj *nb = aj_clone(b);
    if (aj_bool(a, "accept", true)) { aj_set_str(nb, "memory", aj_str(p, "memory", "")); aj_set_num(nb, "rev", aj_num(nb, "rev", 0) + 1); }
    aj_del(nb, "proposal");
    char k[96]; snprintf(k, sizeof k, "bot:%s", sarg(a, "bot_id")); aa_host_put(h, AC_COLL_SETTINGS, k, nb);
    jw_kbool(w, "applied", aj_bool(a, "accept", true));
    return 0;
}

int cmd_bot_start(aa_host *h, const aa_caller *c, const char *bidp, const char *prompt, const aj *extra, char sid[48], aa_buf *gone, aa_buf *kept, aa_buf *err) {
    aj *b = bot_get(h, c, bidp);
    if (!b) FAIL(E_NOT_FOUND, "bot not found");
    char bid[48]; snprintf(bid, sizeof bid, "%s", bidp);
    aa_buf p = {0};
    aa_coll *sc = aa_host_coll(h, AC_COLL_SOURCES);
    for (const aj *t = aj_get(b, "tools") ? aj_get(b, "tools")->child : NULL; t; t = t->next) {
        if (t->t != AJ_STR) continue;
        bool there = false; for (size_t i = 0; i < sc->n; i++) if (!strcmp(sc->o[i].id, t->s) || !strcmp(aj_str(sc->o[i].v, "name", ""), t->s)) there = true;
        aa_buf *dst = there ? kept : gone; aa_buf_printf(dst, "%s%s", dst->n ? ", " : "", t->s);
    }
    aa_buf_printf(&p, "You are the bot \"%s\".\n\n# Instructions\n%s\n", aj_str(b, "name", ""), aj_str(b, "instructions", ""));
    if (*aj_str(b, "memory", "")) aa_buf_printf(&p, "\n# Memory (read-only; propose changes with bots.memory_propose)\n%s\n", aj_str(b, "memory", ""));
    aa_buf_printf(&p, "\n# Connectors available\n%s\n", kept->n ? aa_buf_cstr(kept) : "(none)");
    if (gone->n) aa_buf_printf(&p, "Revoked, not available: %s\n", aa_buf_cstr(gone));
    if (prompt) aa_buf_printf(&p, "\n# Task\n%s\n", prompt);
    aj *oa = aj_new(AJ_OBJ);
    aj_set_str(oa, "agent", aj_str(b, "agent", "claude")); aj_set_str(oa, "title", aj_str(b, "name", "bot"));
    if (*aj_str(b, "model_id", "")) aj_set_str(oa, "model_id", aj_str(b, "model_id", ""));
    aj_set_str(oa, "cwd", *aj_str(b, "project", "") ? aj_str(b, "project", "") : aa_host_dir(h));
    aj_set_bool(oa, "worktree", false); aj_set_str(oa, "prompt", aa_buf_cstr(&p));
    for (const aj *x = extra ? extra->child : NULL; x; x = x->next) if (x->key) aj_set(oa, x->key, aj_clone(x));
    int r = cmd_open_session(h, c, oa, sid, err); aj_free(oa); aa_buf_free(&p);
    if (!r) { aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_str(s, "bot", bid); aa_host_put(h, AC_COLL_SESSIONS, sid, s); }
    return r;
}
CMD(c_bots_run) {
    aa_buf gone = {0}, kept = {0}; char sid[48]; aj *ex = aj_new(AJ_OBJ);
    if (aj_get(a, "fixture_scenario")) aj_set(ex, "fixture_scenario", aj_clone(aj_get(a, "fixture_scenario")));
    int r = cmd_bot_start(h, c, sarg(a, "bot_id"), sarg(a, "prompt"), ex, sid, &gone, &kept, err); aj_free(ex);
    if (!r) { jw_kstr(w, "session_id", sid); jw_kstr(w, "connectors", aa_buf_cstr(&kept)); if (gone.n) jw_kstr(w, "revoked", aa_buf_cstr(&gone)); }
    aa_buf_free(&gone); aa_buf_free(&kept);
    return r;
}

/* readable export: a front-matter header and Markdown sections; import reads the same */
CMD(c_bots_export) {
    aj *b = bot_get(h, c, sarg(a, "bot_id"));
    if (!b) FAIL(E_NOT_FOUND, "bot not found");
    aa_buf o = {0};
    aa_buf_puts(&o, "---\n");
    for (int i = 0; FIELDS[i]; i++) if (strcmp(FIELDS[i], "instructions") && strcmp(FIELDS[i], "memory") && *aj_str(b, FIELDS[i], "")) aa_buf_printf(&o, "%s: %s\n", FIELDS[i], aj_str(b, FIELDS[i], ""));
    aa_buf_puts(&o, "tools:");
    int k = 0; for (const aj *t = aj_get(b, "tools") ? aj_get(b, "tools")->child : NULL; t; t = t->next) if (t->t == AJ_STR) aa_buf_printf(&o, "%s %s", k++ ? "," : "", t->s);
    aa_buf_printf(&o, "\n---\n# Instructions\n%s\n# Memory\n%s\n", aj_str(b, "instructions", ""), aj_str(b, "memory", ""));
    jw_kstr(w, "text", aa_buf_cstr(&o)); aa_buf_free(&o);
    return 0;
}
CMD(c_bots_import) {
    if (!local_person(c)) FAIL(E_DENIED, "bots are set up by a person at this computer");
    const char *t = sarg(a, "text");
    if (!t || strncmp(t, "---\n", 4) || strlen(t) > 256 * 1024) FAIL(E_INVALID, "text: an exported bot (starts with ---)");
    const char *end = strstr(t + 4, "\n---\n"); if (!end) FAIL(E_INVALID, "the header is not closed");
    aj *na = aj_new(AJ_OBJ);
    for (const char *p = t + 4; p < end; ) {
        const char *e = memchr(p, '\n', (size_t)(end - p)); if (!e) e = end;
        const char *colon = memchr(p, ':', (size_t)(e - p));
        if (colon) {
            char key[32], val[1024]; snprintf(key, sizeof key, "%.*s", (int)(colon - p), p);
            const char *v = colon + 1; while (*v == ' ' && v < e) v++; snprintf(val, sizeof val, "%.*s", (int)(e - v), v);
            if (!strcmp(key, "tools")) { aj *arr = aj_new(AJ_ARR); for (char *q = val, *z; *q; q = *z ? z + 1 : z) { while (*q == ' ') q++; z = strchr(q, ','); if (!z) z = q + strlen(q); char one[128]; snprintf(one, sizeof one, "%.*s", (int)(z - q), q); if (*one) aj_push(arr, aj_new_str(one)); } aj_set(na, "tools", arr); }
            else for (int i = 0; FIELDS[i]; i++) if (!strcmp(key, FIELDS[i])) aj_set_str(na, key, val);
        }
        p = e + 1;
    }
    const char *body = end + 5, *ins = strstr(body, "# Instructions\n"), *mem = strstr(body, "\n# Memory\n");
    if (ins) { ins += 15; size_t L = mem && mem > ins ? (size_t)(mem - ins) : strlen(ins); char *x = malloc(L + 1); if (x) { memcpy(x, ins, L); x[L] = 0; aj_set_str(na, "instructions", x); free(x); } }
    if (mem) { mem += 10; size_t L = strlen(mem); while (L && mem[L - 1] == '\n') L--; char *x = malloc(L + 1); if (x) { memcpy(x, mem, L); x[L] = 0; aj_set_str(na, "memory", x); free(x); } }
    aj_set_bool(na, "schedule_paused", true); /* an imported bot does not start running on its own: a person resumes its schedule */
    int r = c_bots_save(h, c, na, w, err); aj_free(na);
    return r;
}

CMD(c_sources_disconnect) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer removes connectors");
    const char *id = sarg(a, "source_id");
    if (!id || !obj_get(h, AC_COLL_SOURCES, id)) FAIL(E_NOT_FOUND, "source not found");
    aa_host_del(h, AC_COLL_SOURCES, id);
    jw_kbool(w, "disconnected", true);
    return 0;
}
