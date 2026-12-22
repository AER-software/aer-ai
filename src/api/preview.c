/* F075 per-worktree preview pane. The host keeps each session's pane state (URL, history,
 * zoom, its own browser profile so cookies stay in that worktree) and checks local ports; it
 * never starts a browser itself: the client draws the pane (WKWebView with a per-profile data
 * store on Apple systems) only when a person opens it. */
#include "cmd_int.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#define HIST_MAX 50
static bool listening(int port) { /* someone accepts on 127.0.0.1:port; never waits more than 100 ms */
    int fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return false;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    struct sockaddr_in a4; memset(&a4, 0, sizeof a4); a4.sin_family = AF_INET; a4.sin_port = htons((uint16_t)port); a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = connect(fd, (struct sockaddr *)&a4, sizeof a4) == 0;
    if (!ok && errno == EINPROGRESS) {
        struct pollfd pf = { fd, POLLOUT, 0 };
        int e = 0; socklen_t el = sizeof e;
        ok = poll(&pf, 1, 100) == 1 && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) && e == 0;
    }
    close(fd);
    return ok;
}
static aj *editable(aa_host *h, const aa_caller *c, const char *sid) { /* an agent previews only sessions it controls */
    aj *s = sid ? obj_copy(h, AC_COLL_SESSIONS, sid) : NULL;
    if (s && (!cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid))) { aj_free(s); s = NULL; }
    return s;
}
static bool url_ok(const char *u) {
    if (!u || strlen(u) > 2000 || (strncmp(u, "http://", 7) && strncmp(u, "https://", 8))) return false;
    for (const char *p = u; *p; p++) if ((unsigned char)*p <= ' ' || *p == 0x7f) return false;
    return true;
}
static void out(aa_jw *w, const char *sid, const aj *pv) {
    jw_key(w, "preview"); jw_obj(w);
    jw_kstr(w, "session_id", sid); jw_kstr(w, "url", aj_str(pv, "url", "")); jw_key(w, "zoom"); jw_num(w, aj_num(pv, "zoom", 1));
    jw_kint(w, "index", (long long)aj_num(pv, "index", 0)); jw_kint(w, "reload_seq", (long long)aj_num(pv, "reload_seq", 0));
    jw_kstr(w, "profile", aj_str(pv, "profile", "")); jw_kbool(w, "devtools", aj_bool(pv, "devtools", false));
    jw_key(w, "history"); jw_value(w, aj_get(pv, "history"));
    jw_kbool(w, "can_back", aj_num(pv, "index", 0) > 0); jw_kbool(w, "can_forward", aj_num(pv, "index", 0) + 1 < (double)aj_get(pv, "history")->len);
    jw_end_obj(w);
}
static void push_url(aj *pv, const char *u) { /* a new page drops the forward history, like any browser */
    aj *hs = aj_get(pv, "history"); double di = aj_num(pv, "index", -1) + 1; size_t idx = di > 0 ? (size_t)di : 0;
    while (hs->len > idx) aj_free(aj_detach_at(hs, hs->len - 1));
    aj_push(hs, aj_new_str(u));
    while (hs->len > HIST_MAX) aj_free(aj_detach_at(hs, 0));
    aj_set_num(pv, "index", (double)hs->len - 1); aj_set_str(pv, "url", u);
}

CMD(c_preview_open) {
    const char *sid = cmd_caller_session(c, a, "session_id");
    aj *s = editable(h, c, sid);
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    char u[2100];
    if (aj_get(a, "port")) {
        int port = AJ_INT(int, a, "port", 0); if (port < 1 || port > 65535) { aj_free(s); FAIL(E_INVALID, "port is 1-65535"); }
        const char *path = aj_str(a, "path", "/"); if (*path != '/') { aj_free(s); FAIL(E_INVALID, "path starts with /"); }
        snprintf(u, sizeof u, "http://127.0.0.1:%d%s", port, path);
        jw_kbool(w, "listening", listening(port));
    } else snprintf(u, sizeof u, "%s", aj_str(a, "url", ""));
    if (!url_ok(u)) { aj_free(s); FAIL(E_INVALID, "a preview shows http(s) pages only"); }
    aj *pv = aj_get(s, "preview") ? aj_clone(aj_get(s, "preview")) : aj_new(AJ_OBJ);
    if (!aj_get(pv, "history")) { aj_set(pv, "history", aj_new(AJ_ARR)); aj_set_num(pv, "index", -1); aj_set_num(pv, "zoom", 1); }
    char prof[80]; snprintf(prof, sizeof prof, "wt-%s", sid); aj_set_str(pv, "profile", prof); /* cookies and storage belong to this worktree */
    push_url(pv, u);
    aj_set(s, "preview", pv); aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    out(w, sid, aj_get(obj_get(h, AC_COLL_SESSIONS, sid), "preview"));
    return 0;
}
CMD(c_preview_nav) {
    const char *sid = cmd_caller_session(c, a, "session_id"), *op = aj_str(a, "op", "");
    aj *s = editable(h, c, sid);
    if (!s) FAIL(E_NOT_FOUND, "session not found");
    aj *pv = aj_get(s, "preview"); if (!pv) { aj_free(s); FAIL(E_CONFLICT, "no preview is open for this session"); }
    double idx = aj_num(pv, "index", 0); size_t n = aj_get(pv, "history")->len;
    if (!strcmp(op, "back")) { if (idx > 0) idx--; }
    else if (!strcmp(op, "forward")) { if (idx + 1 < (double)n) idx++; }
    else if (!strcmp(op, "reload")) aj_set_num(pv, "reload_seq", aj_num(pv, "reload_seq", 0) + 1);
    else if (!strcmp(op, "zoom")) { double z = aj_numr(a, "zoom", 1, 0.25, 5); aj_set_num(pv, "zoom", z); }
    else if (!strcmp(op, "devtools")) { if (c && c->session_id) { aj_free(s); FAIL(E_DENIED, "developer tools are opened by a person"); } aj_set_bool(pv, "devtools", aj_bool(a, "on", true)); }
    else if (!strcmp(op, "go")) { const char *u = sarg(a, "url"); if (!url_ok(u)) { aj_free(s); FAIL(E_INVALID, "a preview shows http(s) pages only"); } push_url(pv, u); idx = aj_num(pv, "index", 0); }
    else { aj_free(s); FAIL(E_INVALID, "op is back, forward, reload, zoom, devtools or go"); }
    aj_set_num(pv, "index", idx); aj_set_str(pv, "url", aj_at(aj_get(pv, "history"), (size_t)idx)->s);
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    out(w, sid, aj_get(obj_get(h, AC_COLL_SESSIONS, sid), "preview"));
    return 0;
}
/* servers worth previewing: local ports of earlier previews, each with whether it answers now (claimed ports: ports.list) */
CMD(c_preview_recent) {
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS); int seen[16]; size_t ns = 0; /* at most 16 probes of 100 ms */
    jw_key(w, "servers"); jw_arr(w);
    for (size_t i = 0; i < ss->n && ns < 16; i++) {
        const aj *pv = aj_get(ss->o[i].v, "preview"); if (!pv || !cmd_visible(h, c, ss->o[i].v)) continue;
        for (const aj *x = aj_get(pv, "history") ? aj_get(pv, "history")->child : NULL; x && ns < 16; x = x->next) {
            int port = 0; if (sscanf(x->s, "http://127.0.0.1:%d", &port) != 1 && sscanf(x->s, "http://localhost:%d", &port) != 1) continue;
            bool dup = false; for (size_t k = 0; k < ns; k++) if (seen[k] == port) dup = true;
            if (dup) continue;
            seen[ns++] = port;
            jw_obj(w); jw_kint(w, "port", port); jw_kstr(w, "session_id", ss->o[i].id); jw_kbool(w, "listening", listening(port)); jw_end_obj(w);
        }
    }
    jw_end_arr(w);
    return 0;
}
