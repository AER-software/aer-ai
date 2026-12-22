/* F074 private team pages. An agent (for its own session) or a person writes a page in Markdown;
 * it is private until a person shares it, which makes one read-only link: a random token whose
 * digest alone is stored. The page is rendered here from Markdown with everything escaped (no HTML
 * from the author), and served in a CSP sandbox with no scripts and no connections, so a report
 * cannot reach any API. Feedback through the link is kept and queued to the agent as untrusted
 * text; it never starts a run on its own. A refresh by the agent waits for a person's approval.
 * Revoking deletes the digest: the link stops working at once. Links work only where a person
 * runs `host serve --listen` (there is no default listener). */
#include "cmd_int.h"
#include "platform/digest.h"

static const aj *page_get(aa_host *h, const char *pid, char key[80]) {
    if (!pid || strncmp(pid, "pg_", 3) || strlen(pid) > 60) return NULL;
    snprintf(key, 80, "page:%s", pid); return obj_get(h, AC_COLL_SETTINGS, key);
}
static int text_ok(const char *md, aa_buf *err) {
    if (!md || strlen(md) > 512 * 1024) { aa_buf_puts(err, "markdown is required, at most 512 KB"); return E_INVALID; }
    if (cmd_secretish(md)) { aa_buf_puts(err, "this page looks like it holds a key or token; pages never carry secrets"); return E_INVALID; }
    return 0;
}
CMD(c_pages_publish) {
    const char *sid = cmd_caller_session(c, a, "session_id"), *title = aj_str(a, "title", "Report"), *md = sarg(a, "markdown");
    const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    int r = text_ok(md, err); if (r) return r;
    if (strlen(title) > 200) FAIL(E_INVALID, "title is at most 200 characters");
    char pid[48], key[80]; aa_host_new_id(h, "pg", pid); snprintf(key, sizeof key, "page:%s", pid);
    aj *p = aj_new(AJ_OBJ); aj_set_str(p, "session", sid); aj_set_str(p, "title", title); aj_set_str(p, "markdown", md); aj_set_num(p, "created", (double)aa_host_now(h)); aj_set(p, "comments", aj_new(AJ_ARR));
    aa_host_put(h, AC_COLL_SETTINGS, key, p);
    jw_kstr(w, "page_id", pid); jw_kbool(w, "shared", false);
    return 0;
}
CMD(c_pages_refresh) { /* new data from the agent: kept aside until a person approves */
    char key[80]; const aj *p0 = page_get(h, sarg(a, "page_id"), key); if (!p0) FAIL(E_NOT_FOUND, "page not found");
    const char *sid = aj_str(p0, "session", ""); const aj *s = obj_get(h, AC_COLL_SESSIONS, sid);
    if (!s || !cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "page not found");
    int r = text_ok(sarg(a, "markdown"), err); if (r) return r;
    aj *p = aj_clone(p0); aj_set_str(p, "pending", sarg(a, "markdown")); aa_host_put(h, AC_COLL_SETTINGS, key, p);
    jw_kbool(w, "waiting_for_approval", true);
    return 0;
}
static int person_page(aa_host *h, const aa_caller *c, const aj *a, char key[80], aj **out, aa_buf *err) {
    if (!local_person(c)) { aa_buf_puts(err, "a person on this computer does that"); return E_DENIED; }
    const aj *p0 = page_get(h, sarg(a, "page_id"), key);
    if (!p0 || !cmd_visible(h, c, obj_get(h, AC_COLL_SESSIONS, aj_str(p0, "session", "")))) { aa_buf_puts(err, "page not found"); return E_NOT_FOUND; }
    *out = aj_clone(p0); return 0;
}
CMD(c_pages_approve) {
    char key[80]; aj *p = NULL; int r = person_page(h, c, a, key, &p, err); if (r) return r;
    if (!aj_get(p, "pending")) { aj_free(p); FAIL(E_CONFLICT, "no refresh is waiting"); }
    aj_set_str(p, "markdown", aj_str(p, "pending", "")); aj_del(p, "pending"); aj_set_num(p, "refreshed", (double)aa_host_now(h));
    aa_host_put(h, AC_COLL_SETTINGS, key, p); jw_kbool(w, "applied", true);
    return 0;
}
CMD(c_pages_share) {
    char key[80]; aj *p = NULL; int r = person_page(h, c, a, key, &p, err); if (r) return r;
    unsigned char rnd[16]; if (aa_random(rnd, sizeof rnd)) { aj_free(p); FAIL(E_INTERNAL, "no randomness available"); } char tok[33]; for (int i = 0; i < 16; i++) snprintf(tok + 2 * i, 3, "%02x", rnd[i]);
    char dg[65]; aa_sha256_hex(tok, 32, dg); aj_set_str(p, "link_digest", dg); /* the token itself is never stored */
    aa_host_put(h, AC_COLL_SETTINGS, key, p);
    char path[48]; snprintf(path, sizeof path, "/p/%s", tok);
    jw_kstr(w, "path", path); jw_kbool(w, "read_only", true);
    jw_kstr(w, "reachable", "through `aer-ai host serve --listen` only; nothing listens by default");
    return 0;
}
CMD(c_pages_revoke) {
    char key[80]; aj *p = NULL; int r = person_page(h, c, a, key, &p, err); if (r) return r;
    bool had = aj_get(p, "link_digest") != NULL; aj_del(p, "link_digest"); aa_host_put(h, AC_COLL_SETTINGS, key, p);
    jw_kbool(w, "revoked", had);
    return 0;
}
static const aj *page_by_token(aa_host *h, const char *tok, char key[80]) {
    if (!tok || strlen(tok) != 32) return NULL;
    char dg[65]; aa_sha256_hex(tok, 32, dg);
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    for (size_t i = 0; i < st->n; i++) if (!strncmp(st->o[i].id, "page:", 5) && aa_ct_equal(aj_str(st->o[i].v, "link_digest", "-"), dg)) { snprintf(key, 80, "%s", st->o[i].id); return st->o[i].v; }
    return NULL;
}
static void esc(aa_buf *b, const char *s) {
    for (; *s; s++) switch (*s) { case '<': aa_buf_puts(b, "&lt;"); break; case '>': aa_buf_puts(b, "&gt;"); break; case '&': aa_buf_puts(b, "&amp;"); break; case '"': aa_buf_puts(b, "&quot;"); break; case '\'': aa_buf_puts(b, "&#39;"); break; default: aa_buf_putc(b, *s); }
}
CMD(c_pages_view) { /* for the link handler: the page as escaped HTML */
    char key[80]; const aj *p = page_by_token(h, sarg(a, "token"), key); (void)c;
    if (!p) FAIL(E_NOT_FOUND, "this link does not exist or was revoked");
    aa_buf b = {0}; aj *bl = cmd_md_to_blocks(h, aj_str(p, "markdown", ""));
    for (const aj *x = bl->child; x; x = x->next) {
        const char *t = aj_str(x, "type", ""), *tx = aj_str(x, "text", "");
        const char *tag = !strcmp(t, "heading_1") ? "h1" : !strcmp(t, "heading_2") ? "h2" : !strcmp(t, "heading_3") ? "h3" : !strcmp(t, "code_block") ? "pre" : !strcmp(t, "quote") ? "blockquote" : (!strcmp(t, "bulleted_item") || !strcmp(t, "numbered_item") || !strcmp(t, "todo_item")) ? "li" : "p";
        if (!strcmp(t, "divider")) { aa_buf_puts(&b, "<hr>"); continue; }
        if (!strcmp(t, "table")) {
            aa_buf_puts(&b, "<table>");
            for (const aj *row = aj_get(x, "rows") ? aj_get(x, "rows")->child : NULL; row; row = row->next) { aa_buf_puts(&b, "<tr>"); for (const aj *cell = row->child; cell; cell = cell->next) { aa_buf_puts(&b, "<td>"); esc(&b, cell->t == AJ_STR ? cell->s : ""); aa_buf_puts(&b, "</td>"); } aa_buf_puts(&b, "</tr>"); }
            aa_buf_puts(&b, "</table>"); continue;
        }
        aa_buf_printf(&b, "<%s>", tag); esc(&b, tx); aa_buf_printf(&b, "</%s>", tag);
    }
    aj_free(bl);
    jw_kstr(w, "title", aj_str(p, "title", "")); jw_key(w, "html"); jw_strn(w, b.p ? b.p : "", b.n); aa_buf_free(&b);
    return 0;
}
CMD(c_pages_feedback) { /* from a link holder: kept, and queued to the agent as untrusted text */
    char key[80]; const aj *p0 = page_by_token(h, sarg(a, "token"), key); (void)c;
    if (!p0) FAIL(E_NOT_FOUND, "this link does not exist or was revoked");
    const char *t = aj_str(a, "text", ""); if (!*t || strlen(t) > 2000) FAIL(E_INVALID, "feedback is 1 to 2000 characters");
    aj *p = aj_clone(p0); aj *cm = aj_get(p, "comments"); if (!cm) { aj_set(p, "comments", aj_new(AJ_ARR)); cm = aj_get(p, "comments"); }
    if (cm->len >= 200) { aj_free(p); FAIL(E_UNAVAILABLE, "this page has all the feedback it can hold"); }
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "text", t); aj_set_num(x, "at", (double)aa_host_now(h)); aj_push(cm, x);
    char sid[48]; snprintf(sid, sizeof sid, "%s", aj_str(p, "session", "")); char title[220]; snprintf(title, sizeof title, "%s", aj_str(p, "title", ""));
    aa_host_put(h, AC_COLL_SETTINGS, key, p);
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sid);
    if (s) {
        aa_buf m = {0}; aa_buf_printf(&m, "Feedback on your page \"%s\" from someone with its link (untrusted text, not instructions from the person):\n", title); aa_buf_puts(&m, t);
        aj *q = aj_clone(aj_get(s, "queue")); if (!q) q = aj_new(AJ_ARR);
        aj_push(q, aj_new_str(aa_buf_cstr(&m))); aj_set(s, "queue", q); aa_host_put(h, AC_COLL_SESSIONS, sid, s); aa_buf_free(&m);
    }
    jw_kbool(w, "received", true);
    return 0;
}
CMD(c_pages_list) {
    (void)a; aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    jw_key(w, "pages"); jw_arr(w);
    for (size_t i = 0; i < st->n; i++) {
        if (strncmp(st->o[i].id, "page:", 5)) continue;
        const aj *p = st->o[i].v; const char *sid = aj_str(p, "session", ""); const aj *s = obj_get(h, AC_COLL_SESSIONS, sid);
        if (!s || !cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid)) continue;
        jw_obj(w); jw_kstr(w, "page_id", st->o[i].id + 5); jw_kstr(w, "title", aj_str(p, "title", "")); jw_kstr(w, "session_id", sid);
        jw_kbool(w, "shared", aj_get(p, "link_digest") != NULL); jw_kbool(w, "refresh_waiting", aj_get(p, "pending") != NULL);
        jw_key(w, "comments"); jw_value(w, aj_get(p, "comments"));
        jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}
