/* F103 shared sessions: an owner, editors who act, observers who follow; membership changes and
 * owner hand-offs are recorded in the session; observers never see key-looking text. */
#include "cmd_int.h"
#include <ctype.h>

static bool principal_ok(const char *p) { if (!p || !*p || strlen(p) > 100) return false; for (; *p; p++) if (!(isalnum((unsigned char)*p) || strchr("@._-", *p))) return false; return true; }
static int owner_only(aa_host *h, const aa_caller *c, const char *sid, aj **out, aa_buf *err) {
    const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) { aa_buf_puts(err, "session not found"); return E_NOT_FOUND; }
    if ((c && c->session_id) || strcmp(c && c->principal ? c->principal : "local-user", aj_str(s, "principal", "local-user"))) { /* the owner's own account, even before sharing */ aa_buf_puts(err, "only the session's owner manages who takes part"); return E_DENIED; }
    *out = obj_copy(h, AC_COLL_SESSIONS, sid); return 0;
}
static void audit(aa_host *h, const char *sid, const aa_caller *c, const char *what, const char *who, const char *role) {
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "team"); char t[300];
    snprintf(t, sizeof t, "%s %s %s%s%s", c && c->principal ? c->principal : "local-user", what, who, role ? " as " : "", role ? role : "");
    aj_set_str(ev, "t", t); aa_host_event(h, sid, ev);
}

/* sessions already made from this one (children, forks, their children) take it as their acl_root */
static void stamp_descendants(aa_host *h, const char *root) {
    for (int pass = 0, changed = 1; changed && pass < 32; pass++) {
        changed = 0; aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
        for (size_t i = 0; i < ss->n; i++) {
            const aj *x = ss->o[i].v; if (*aj_str(x, "acl_root", "") || aj_get(x, "members")) continue;
            const char *up1 = aj_str(x, "parent", ""), *up2 = aj_str(aj_get(x, "forked_from"), "session_id", "");
            bool under = !strcmp(up1, root) || !strcmp(up2, root);
            if (!under) { const char *r1 = cmd_acl_root_of(h, up1), *r2 = cmd_acl_root_of(h, up2); under = (r1 && !strcmp(r1, root)) || (r2 && !strcmp(r2, root)); }
            if (!under) continue;
            char id[64]; snprintf(id, sizeof id, "%s", ss->o[i].id);
            aj *y = aj_clone(x); aj_set_str(y, "acl_root", root); aa_host_put(h, AC_COLL_SESSIONS, id, y); changed = 1;
            ss = aa_host_coll(h, AC_COLL_SESSIONS);
        }
    }
}
CMD(c_session_share) {
    const char *sid = sarg(a, "session_id"), *p = sarg(a, "principal"), *role = aj_str(a, "role", "observer");
    if (!principal_ok(p)) FAIL(E_INVALID, "principal: the person's account name");
    if (strcmp(role, "observer") && strcmp(role, "editor")) FAIL(E_INVALID, "role is observer or editor (the owner hands over with session.transfer_owner)");
    aj *s = NULL; int r = owner_only(h, c, sid, &s, err); if (r) return r;
    if (!strcmp(p, aj_str(s, "principal", "local-user"))) { aj_free(s); FAIL(E_INVALID, "that is the owner"); }
    aj *m = aj_get(s, "members"); if (!m) { aj_set(s, "members", aj_new(AJ_OBJ)); m = aj_get(s, "members"); }
    if (m->len >= 50) { aj_free(s); FAIL(E_CONFLICT, "a session has at most 50 members"); }
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "role", role); aj_set_num(x, "since", (double)aa_host_now(h)); aj_set(m, p, x);
    bool first = !aj_get(obj_get(h, AC_COLL_SESSIONS, sid), "members");
    aa_host_put(h, AC_COLL_SESSIONS, sid, s); audit(h, sid, c, "added", p, role);
    if (first) stamp_descendants(h, sid);
    jw_kstr(w, "principal", p); jw_kstr(w, "role", role);
    return 0;
}
CMD(c_session_unshare) {
    const char *sid = sarg(a, "session_id"), *p = sarg(a, "principal");
    aj *s = NULL; int r = owner_only(h, c, sid, &s, err); if (r) return r;
    aj *m = aj_get(s, "members"); if (!m || !p || !aj_get(m, p)) { aj_free(s); FAIL(E_NOT_FOUND, "not a member"); }
    aj_del(m, p); aa_host_put(h, AC_COLL_SESSIONS, sid, s); audit(h, sid, c, "removed", p, NULL);
    jw_kbool(w, "removed", true);
    return 0;
}
/* hand-off between people: the new owner must already be an editor; the old owner stays an editor */
CMD(c_session_transfer_owner) {
    const char *sid = sarg(a, "session_id"), *p = sarg(a, "principal");
    aj *s = NULL; int r = owner_only(h, c, sid, &s, err); if (r) return r;
    aj *m = aj_get(s, "members"); const aj *x = m && p ? aj_get(m, p) : NULL;
    if (!x || strcmp(aj_str(x, "role", ""), "editor")) { aj_free(s); FAIL(E_CONFLICT, "the new owner must be an editor of this session first"); }
    char old[128]; snprintf(old, sizeof old, "%s", aj_str(s, "principal", "local-user"));
    aj_set_str(s, "principal", p); aj_del(m, p);
    aj *o = aj_new(AJ_OBJ); aj_set_str(o, "role", "editor"); aj_set_num(o, "since", (double)aa_host_now(h)); aj_set(m, old, o);
    aa_host_put(h, AC_COLL_SESSIONS, sid, s); audit(h, sid, c, "handed the session to", p, "owner");
    jw_kstr(w, "owner", p);
    return 0;
}
CMD(c_session_members) {
    const char *sid = sarg(a, "session_id"); const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    jw_kstr(w, "owner", aj_str(s, "principal", "local-user")); jw_kstr(w, "you", cmd_role(h, c, s));
    jw_key(w, "members"); jw_arr(w);
    for (const aj *x = aj_get(s, "members") ? aj_get(s, "members")->child : NULL; x; x = x->next) { jw_obj(w); jw_kstr(w, "principal", x->key); jw_kstr(w, "role", aj_str(x, "role", "")); jw_end_obj(w); }
    jw_end_arr(w);
    return 0;
}
