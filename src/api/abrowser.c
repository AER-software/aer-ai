/* F077 automation browser and F076 design mode, driving Chrome over --remote-debugging-pipe (the
 * DevTools protocol as NUL-terminated JSON on fds 3 and 4: no port, nothing for other programs to
 * reach). The default profile is a fresh folder deleted on close, so it has no personal cookies; a
 * named profile persists under aer's state and is signed into by the person in that browser (aer
 * never copies credentials) and needs a person to allow its use. Tabs aer did not open are never
 * touched without a person's consent for that tab. Remote clients (phone, web) cannot drive it.
 * Design mode picks the element at a point and returns its bounds, a screenshot of just that
 * region, a selector re-checked against the page, computed styles, and a source reference only
 * when the page itself carries one. */
#include "cmd_int.h"
#include "platform/digest.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
#define MAX_TABS 32
typedef struct { char target[64], cdp[64], owner[48], group[48]; bool ours, consent_pending; } tab_t;
typedef struct { char sid[48], ctx[64]; } bctx_t; /* isolated profile: one cookie jar per session */
static struct { const aa_host *h; pid_t pid; int wfd, rfd; aa_buf in; int next; char dir[PATH_MAX]; char profile[64]; bool isolated; tab_t t[MAX_TABS]; bctx_t cx[MAX_TABS]; } B = { .pid = 0, .wfd = -1, .rfd = -1 };

static int aa_base64_decode(const char *s, size_t n, aa_buf *out) { /* standard alphabet, padding optional */
    uint32_t acc = 0; int bits = 0;
    for (size_t i = 0; i < n; i++) {
        int c = (unsigned char)s[i], v;
        if (c >= 'A' && c <= 'Z') v = c - 'A'; else if (c >= 'a' && c <= 'z') v = c - 'a' + 26; else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62; else if (c == '/') v = 63; else if (c == '=') break; else return -1;
        acc = (acc << 6) | (uint32_t)v; bits += 6;
        if (bits >= 8) { bits -= 8; aa_buf_putc(out, (char)((acc >> bits) & 0xff)); }
    }
    return 0;
}
static bool remote_caller(const aa_caller *c) { return c && c->kind && (!strcmp(c->kind, "mobile") || !strcmp(c->kind, "web") || !strcmp(c->kind, "link")); }
static const char *chrome_path(char *buf, size_t n) {
    const char *o = getenv("AER_AI_CHROME"); if (o && *o) return o;
    static const char *const mac = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome";
    if (!access(mac, X_OK)) return mac;
    const char *names[] = { "google-chrome", "chromium", "chromium-browser", NULL };
    for (int i = 0; names[i]; i++) if (!aa_which(names[i], NULL, buf, n)) return buf;
    return NULL;
}
static void rm_tree(const char *d) { /* the isolated profile only: a folder aer made under its own state */
    if (!*d || !strstr(d, "/abrowser/tmp-")) return;
    struct stat st;
    for (int i = 0; i < 20 && !stat(d, &st); i++) { /* Chrome's helper processes may still write for a moment after it exits */
        pid_t p; const char *av[] = { "/bin/rm", "-rf", d, NULL };
        if (!posix_spawn(&p, "/bin/rm", NULL, NULL, (char *const *)av, environ)) waitpid(p, NULL, 0);
        if (!stat(d, &st)) usleep(100000);
    }
}
static void br_close(void) {
    if (B.pid > 0) { kill(B.pid, SIGTERM); for (int i = 0; i < 50 && waitpid(B.pid, NULL, WNOHANG) == 0; i++) usleep(20000); if (waitpid(B.pid, NULL, WNOHANG) == 0) { kill(B.pid, SIGKILL); waitpid(B.pid, NULL, 0); } }
    if (B.wfd >= 0) close(B.wfd);
    if (B.rfd >= 0) close(B.rfd);
    if (B.isolated) rm_tree(B.dir);
    aa_buf_free(&B.in); memset(&B, 0, sizeof B); B.wfd = B.rfd = -1;
}
/* one request, its answer; events in between are skipped */
static aj *cdp(const char *method, const char *sess, aj *params, aa_buf *err) {
    if (B.pid <= 0) { aj_free(params); aa_buf_puts(err, "the automation browser is not running"); return NULL; }
    int id = ++B.next;
    aa_buf m = {0}; aa_jw w; jw_init(&w, &m); jw_obj(&w); jw_kint(&w, "id", id); jw_kstr(&w, "method", method);
    if (sess && *sess) jw_kstr(&w, "sessionId", sess);
    jw_key(&w, "params"); if (params) jw_value(&w, params); else { jw_obj(&w); jw_end_obj(&w); }
    jw_end_obj(&w); aa_buf_putc(&m, 0); aj_free(params);
    for (size_t off = 0; off < m.n;) { ssize_t k = write(B.wfd, m.p + off, m.n - off); if (k < 0 && errno == EINTR) continue; if (k <= 0) { aa_buf_free(&m); aa_buf_puts(err, "the browser stopped"); return NULL; } off += (size_t)k; }
    aa_buf_free(&m);
    int64_t end = aa_mono_ms() + 15000;
    for (;;) {
        char *z = B.in.n ? memchr(B.in.p, 0, B.in.n) : NULL;
        while (z) {
            size_t len = (size_t)(z - B.in.p); const char *e; aj *msg = aj_parse(B.in.p, len, &e);
            memmove(B.in.p, z + 1, B.in.n - len - 1); B.in.n -= len + 1;
            if (msg && aj_num(msg, "id", -1) == id) {
                if (aj_get(msg, "error")) { aa_buf_printf(err, "browser: %s", aj_str(aj_get(msg, "error"), "message", "error")); aj_free(msg); return NULL; }
                aj *res = aj_clone(aj_get(msg, "result")); aj_free(msg); return res ? res : aj_new(AJ_OBJ);
            }
            aj_free(msg);
            z = B.in.n ? memchr(B.in.p, 0, B.in.n) : NULL;
        }
        int left = (int)(end - aa_mono_ms()); if (left <= 0) { aa_buf_puts(err, "the browser did not answer in 15 s"); return NULL; }
        struct pollfd pf = { B.rfd, POLLIN, 0 };
        int pr = poll(&pf, 1, left); if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) continue;
        char buf[65536]; ssize_t k = read(B.rfd, buf, sizeof buf);
        if (k <= 0) { aa_buf_puts(err, "the browser stopped"); br_close(); return NULL; }
        aa_buf_put(&B.in, buf, (size_t)k);
    }
}
static bool name_ok(const char *s) { if (!s || !*s || strlen(s) > 40) return false; for (; *s; s++) if (!(((*s | 32) >= 'a' && (*s | 32) <= 'z') || (*s >= '0' && *s <= '9') || *s == '-' || *s == '_')) return false; return true; }
static int br_start(aa_host *h, const char *profile, bool visible, aa_buf *err) {
    if (B.pid > 0 && B.h == h && !strcmp(B.profile, profile)) return 0;
    if (B.pid > 0) br_close();
    char cb[PATH_MAX]; const char *exe = chrome_path(cb, sizeof cb);
    if (!exe) { aa_buf_puts(err, "no Chrome or Chromium was found (or set AER_AI_CHROME); the automation browser needs one"); return E_UNAVAILABLE; }
    char base[PATH_MAX]; snprintf(base, sizeof base, "%s/abrowser", aa_host_dir(h)); mkdir(base, 0700);
    B.isolated = !strcmp(profile, "isolated");
    if (B.isolated) { unsigned char r[6]; aa_random(r, sizeof r); snprintf(B.dir, sizeof B.dir, "%s/tmp-%02x%02x%02x%02x%02x%02x", base, r[0], r[1], r[2], r[3], r[4], r[5]); }
    else snprintf(B.dir, sizeof B.dir, "%s/profile-%s", base, profile);
    mkdir(B.dir, 0700);
    int a[2], b[2]; if (pipe(a)) return E_INTERNAL;
    if (pipe(b)) { close(a[0]); close(a[1]); return E_INTERNAL; }
    char ud[PATH_MAX + 32]; snprintf(ud, sizeof ud, "--user-data-dir=%s", B.dir);
    const char *av[16]; int n = 0;
    av[n++] = exe; if (!visible) av[n++] = "--headless=new";
    av[n++] = "--remote-debugging-pipe"; av[n++] = "--no-first-run"; av[n++] = "--no-default-browser-check"; av[n++] = "--disable-sync"; av[n++] = ud;
    if (B.isolated) av[n++] = "--disable-extensions"; /* a named profile keeps the extensions its person installed */
    av[n++] = "about:blank"; av[n] = NULL;
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, a[0], 3); posix_spawn_file_actions_adddup2(&fa, b[1], 4);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0); posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    size_t ne = 0; for (char **x = environ; *x; x++) ne++;
    const char **env = calloc(ne + 1, sizeof *env); size_t k = 0;
    for (char **x = environ; env && *x; x++) if (strncmp(*x, "AER_AI_", 7)) env[k++] = *x; /* aer's own variables stay out */
    pid_t pid; int rc = env ? posix_spawn(&pid, exe, &fa, NULL, (char *const *)av, (char *const *)env) : ENOMEM;
    posix_spawn_file_actions_destroy(&fa); free(env);
    close(a[0]); close(b[1]);
    if (rc) { close(a[1]); close(b[0]); if (B.isolated) rm_tree(B.dir); aa_buf_printf(err, "could not start the browser: %s", strerror(rc)); return E_UNAVAILABLE; }
    fcntl(a[1], F_SETFD, FD_CLOEXEC); fcntl(b[0], F_SETFD, FD_CLOEXEC);
    B.h = h; B.pid = pid; B.wfd = a[1]; B.rfd = b[0]; snprintf(B.profile, sizeof B.profile, "%s", profile);
    signal(SIGPIPE, SIG_IGN);
    aj *v = cdp("Browser.getVersion", NULL, NULL, err); if (!v) { br_close(); return E_UNAVAILABLE; }
    aj_free(v);
    return 0;
}
static tab_t *tab_find(const char *target) { for (int i = 0; i < MAX_TABS; i++) if (B.t[i].target[0] && target && !strcmp(B.t[i].target, target)) return &B.t[i]; return NULL; }
static tab_t *tab_new(void) { for (int i = 0; i < MAX_TABS; i++) if (!B.t[i].target[0]) return &B.t[i]; return NULL; }
static bool url_ok(const char *u) { return u && strlen(u) < 4000 && (!strncmp(u, "http://", 7) || !strncmp(u, "https://", 8) || !strncmp(u, "data:text/html,", 15) || !strcmp(u, "about:blank")); }
static int attach(tab_t *t, aa_buf *err) {
    aj *p = aj_new(AJ_OBJ); aj_set_str(p, "targetId", t->target); aj_set_bool(p, "flatten", true);
    aj *r = cdp("Target.attachToTarget", NULL, p, err); if (!r) return E_UNAVAILABLE;
    snprintf(t->cdp, sizeof t->cdp, "%s", aj_str(r, "sessionId", "")); aj_free(r);
    return 0;
}
/* the tab a caller may drive: one aer opened for its session, or one a person consented to */
static tab_t *drivable(aa_host *h, const aa_caller *c, const char *target, aa_buf *err, int *code) {
    tab_t *t = tab_find(target);
    if (!t || t->consent_pending) { aa_buf_puts(err, t ? "a person has not yet consented to this tab" : "no such tab in the automation browser"); *code = t ? E_DENIED : E_NOT_FOUND; return NULL; }
    if (c && c->session_id && strcmp(t->owner, c->session_id) && !cmd_agent_controls(h, c, t->owner)) { aa_buf_puts(err, "that tab belongs to another session"); *code = E_DENIED; return NULL; }
    if (!B.isolated) { /* a signed-in profile: the allowance is checked on every use, so withdrawing it takes effect at once */
        char k[96]; snprintf(k, sizeof k, "abrowser:allow:%s", B.profile); const aj *al = obj_get(h, AC_COLL_SETTINGS, k);
        if (!al || !aj_bool(aj_get(al, "sessions"), t->owner, false)) { aa_buf_printf(err, "this session is no longer allowed to use profile %s", B.profile); *code = E_DENIED; return NULL; }
    }
    return t;
}

CMD(c_abrowser_open) {
    if (remote_caller(c)) FAIL(E_DENIED, "the automation browser on this computer is not driven from other devices");
    const char *sid = cmd_caller_session(c, a, "session_id"), *url = aj_str(a, "url", "about:blank"), *prof = aj_str(a, "profile", "isolated");
    const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; if (!s || !cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    if (!url_ok(url)) FAIL(E_INVALID, "url: http(s), about:blank or an inline data:text/html page");
    if (!name_ok(prof)) FAIL(E_INVALID, "profile: isolated, or a name (letters, digits, - _)");
    if (strcmp(prof, "isolated")) { /* a signed-in profile: only with a person's allowance for this session */
        char k[96]; snprintf(k, sizeof k, "abrowser:allow:%s", prof); const aj *al = obj_get(h, AC_COLL_SETTINGS, k);
        if (!al || !aj_bool(aj_get(al, "sessions"), sid, false)) FAIL(E_DENIED, "profile %s may be signed in; a person allows this session to use it first", prof);
    }
    int r = br_start(h, prof, aj_bool(a, "visible", false), err); if (r) return r;
    tab_t *t = tab_new(); if (!t) FAIL(E_UNAVAILABLE, "the automation browser has %d tabs open; close some", MAX_TABS);
    aj *p = aj_new(AJ_OBJ); aj_set_str(p, "url", url);
    if (B.isolated) { /* sessions never share cookies or storage: each gets its own browser context */
        bctx_t *bx = NULL;
        for (int i = 0; i < MAX_TABS && !bx; i++) if (!strcmp(B.cx[i].sid, sid)) bx = &B.cx[i];
        for (int i = 0; i < MAX_TABS && !bx; i++) if (!B.cx[i].sid[0]) {
            aj *cr = cdp("Target.createBrowserContext", NULL, NULL, err); if (!cr) { aj_free(p); return E_UNAVAILABLE; }
            bx = &B.cx[i]; snprintf(bx->sid, sizeof bx->sid, "%s", sid); snprintf(bx->ctx, sizeof bx->ctx, "%s", aj_str(cr, "browserContextId", "")); aj_free(cr);
        }
        if (!bx) { aj_free(p); FAIL(E_UNAVAILABLE, "too many sessions use the automation browser"); }
        aj_set_str(p, "browserContextId", bx->ctx);
        jw_kstr(w, "browser_context", bx->ctx);
    }
    aj *res = cdp("Target.createTarget", NULL, p, err); if (!res) return E_UNAVAILABLE;
    memset(t, 0, sizeof *t); snprintf(t->target, sizeof t->target, "%s", aj_str(res, "targetId", "")); aj_free(res);
    snprintf(t->owner, sizeof t->owner, "%s", sid); snprintf(t->group, sizeof t->group, "%s", name_ok(sarg(a, "group")) ? sarg(a, "group") : sid); t->ours = true;
    if ((r = attach(t, err))) { memset(t, 0, sizeof *t); return r; }
    aj *pe = cdp("Page.enable", t->cdp, NULL, err); aj_free(pe);
    jw_kstr(w, "tab_id", t->target); jw_kstr(w, "profile", prof); jw_kbool(w, "personal_cookies", strcmp(prof, "isolated") != 0); jw_kstr(w, "group", t->group);
    return 0;
}
CMD(c_abrowser_allow_profile) {
    if (!local_person(c)) FAIL(E_DENIED, "a person on this computer allows a signed-in profile");
    const char *prof = sarg(a, "profile"), *sid = sarg(a, "session_id");
    if (!name_ok(prof) || !strcmp(prof, "isolated") || !sid || !obj_get(h, AC_COLL_SESSIONS, sid)) FAIL(E_INVALID, "profile (a name) and session_id are required");
    char k[96]; snprintf(k, sizeof k, "abrowser:allow:%s", prof); const aj *al0 = obj_get(h, AC_COLL_SETTINGS, k);
    aj *al = al0 ? aj_clone(al0) : aj_new(AJ_OBJ); if (!aj_get(al, "sessions")) aj_set(al, "sessions", aj_new(AJ_OBJ));
    if (aj_bool(a, "allow", true)) aj_set_bool(aj_get(al, "sessions"), sid, true); else aj_del(aj_get(al, "sessions"), sid);
    aa_host_put(h, AC_COLL_SETTINGS, k, al);
    if (!aj_bool(a, "allow", true) && B.pid > 0 && !strcmp(B.profile, prof)) /* withdrawn: that session's tabs are closed now */
        for (int i = 0; i < MAX_TABS; i++) if (B.t[i].target[0] && !strcmp(B.t[i].owner, sid)) {
            if (B.t[i].ours) { aj *q = aj_new(AJ_OBJ); aj_set_str(q, "targetId", B.t[i].target); aj *r = cdp("Target.closeTarget", NULL, q, err); aj_free(r); err->n = 0; }
            memset(&B.t[i], 0, sizeof B.t[i]);
        }
    jw_kbool(w, "allowed", aj_bool(a, "allow", true));
    return 0;
}
CMD(c_abrowser_tabs) { /* every page in the browser; ones aer did not open are listed but untouchable without consent */
    if (remote_caller(c)) FAIL(E_DENIED, "not from other devices");
    aj *res = cdp("Target.getTargets", NULL, NULL, err); if (!res) { jw_key(w, "tabs"); jw_arr(w); jw_end_arr(w); jw_kbool(w, "running", false); aa_buf_free(err); err->n = 0; return 0; }
    jw_key(w, "tabs"); jw_arr(w);
    for (const aj *ti = aj_get(res, "targetInfos") ? aj_get(res, "targetInfos")->child : NULL; ti; ti = ti->next) {
        if (strcmp(aj_str(ti, "type", ""), "page")) continue;
        tab_t *t = tab_find(aj_str(ti, "targetId", ""));
        if (c && c->session_id && t && strcmp(t->owner, c->session_id) && !cmd_agent_controls(h, c, t->owner)) continue;
        jw_obj(w); jw_kstr(w, "tab_id", aj_str(ti, "targetId", "")); jw_kstr(w, "url", t && (t->ours || !t->consent_pending) ? aj_str(ti, "url", "") : "(hidden until consent)");
        jw_kbool(w, "opened_by_aer", t && t->ours); jw_kbool(w, "consented", t && !t->ours && !t->consent_pending); if (t) jw_kstr(w, "group", t->group);
        jw_end_obj(w);
    }
    jw_end_arr(w); jw_kbool(w, "running", true); aj_free(res);
    return 0;
}
CMD(c_abrowser_attach) { /* a tab aer did not open: asking marks it pending; only a person's consent opens it */
    if (remote_caller(c)) FAIL(E_DENIED, "not from other devices");
    const char *target = sarg(a, "tab_id"); if (!target || strlen(target) > 60) FAIL(E_INVALID, "tab_id is required");
    tab_t *t = tab_find(target);
    if (t && t->ours) FAIL(E_CONFLICT, "aer opened this tab; it needs no consent");
    if (local_person(c) && aj_get(a, "allow")) {
        if (!t) FAIL(E_NOT_FOUND, "no request for that tab");
        if (!sarg(a, "session_id") || strcmp(sarg(a, "session_id"), t->owner)) FAIL(E_CONFLICT, "name the session you are allowing (session_id %s asked for this tab)", t->owner);
        if (!aj_bool(a, "allow", false)) { memset(t, 0, sizeof *t); jw_kbool(w, "consented", false); return 0; }
        int r = attach(t, err); if (r) return r;
        t->consent_pending = false; jw_kbool(w, "consented", true); return 0;
    }
    const char *sid = cmd_caller_session(c, a, "session_id"); if (!sid || !obj_get(h, AC_COLL_SESSIONS, sid) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    if (t && strcmp(t->owner, sid)) FAIL(E_CONFLICT, "another session already asked for or holds this tab");
    if (!t) { t = tab_new(); if (!t) FAIL(E_UNAVAILABLE, "too many tabs"); memset(t, 0, sizeof *t); snprintf(t->target, sizeof t->target, "%s", target); snprintf(t->owner, sizeof t->owner, "%s", sid); snprintf(t->group, sizeof t->group, "%s", sid); }
    t->consent_pending = true;
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "question"); { char m[300]; snprintf(m, sizeof m, "Session %s asks to use a browser tab it did not open (%s). A person allows it with abrowser.attach {tab_id, session_id, allow:true}.", sid, target); aj_set_str(ev, "t", m); } aa_host_event(h, sid, ev);
    jw_kbool(w, "consent_needed", true); jw_kstr(w, "requested_by", sid);
    return 0;
}
CMD(c_abrowser_navigate) {
    if (remote_caller(c)) FAIL(E_DENIED, "not from other devices");
    int code = 0; tab_t *t = drivable(h, c, sarg(a, "tab_id"), err, &code); if (!t) return code;
    const char *url = sarg(a, "url"); if (!url_ok(url)) FAIL(E_INVALID, "url: http(s), about:blank or an inline data:text/html page");
    aj *p = aj_new(AJ_OBJ); aj_set_str(p, "url", url); aj *r = cdp("Page.navigate", t->cdp, p, err); if (!r) return E_UNAVAILABLE;
    aj_free(r);
    for (int i = 0; i < 100; i++) { /* until the document is complete */
        aj *q = aj_new(AJ_OBJ); aj_set_str(q, "expression", "document.readyState"); aj_set_bool(q, "returnByValue", true);
        aj *rv = cdp("Runtime.evaluate", t->cdp, q, err); bool done = rv && !strcmp(aj_str(aj_get(rv, "result"), "value", ""), "complete"); aj_free(rv);
        if (done) break;
        usleep(50000);
    }
    jw_kstr(w, "url", url);
    return 0;
}
CMD(c_abrowser_text) {
    if (remote_caller(c)) FAIL(E_DENIED, "not from other devices");
    int code = 0; tab_t *t = drivable(h, c, sarg(a, "tab_id"), err, &code); if (!t) return code;
    aj *q = aj_new(AJ_OBJ); aj_set_str(q, "expression", "document.body ? document.body.innerText.slice(0, 200000) : ''"); aj_set_bool(q, "returnByValue", true);
    aj *rv = cdp("Runtime.evaluate", t->cdp, q, err); if (!rv) return E_UNAVAILABLE;
    jw_kstr(w, "text", aj_str(aj_get(rv, "result"), "value", "")); aj_free(rv);
    return 0;
}
CMD(c_abrowser_close) {
    if (remote_caller(c)) FAIL(E_DENIED, "not from other devices");
    if (c && c->session_id) FAIL(E_DENIED, "a person closes the automation browser");
    bool was = B.pid > 0; char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", B.dir); bool iso = B.isolated;
    br_close();
    struct stat st; jw_kbool(w, "closed", was); if (iso) jw_kbool(w, "profile_deleted", stat(dir, &st) != 0);
    return 0;
}

static void safe_copy(char *d, size_t n, const char *s) {
    size_t k = 0;
    for (; *s && k + 1 < n; s++) if (isalnum((unsigned char)*s) || strchr("#.-_:()[]=>+~ \\\"", *s)) d[k++] = *s;
    d[k] = 0;
}
/* F076: the element under a point, as context a person can edit before sending */
static const char *const PICK_JS =
    "function(){const el=this;const r=el.getBoundingClientRect();"
    "function sel(e){if(e.id)return '#'+CSS.escape(e.id);const p=[];for(;e&&e.nodeType===1&&e!==document.documentElement;e=e.parentElement){"
    "let s=e.localName;if(e.id){p.unshift('#'+CSS.escape(e.id));break;}const sib=e.parentElement?[...e.parentElement.children].filter(x=>x.localName===e.localName):[];"
    "if(sib.length>1)s+=':nth-of-type('+(sib.indexOf(e)+1)+')';p.unshift(s);}return p.join(' > ');}"
    "const s=sel(el);const cs=getComputedStyle(el);const keep={};for(const k of ['display','position','color','background-color','font-family','font-size','font-weight','line-height','margin','padding','border','width','height'])keep[k]=cs.getPropertyValue(k);"
    "let src=null;for(let e=el;e&&!src;e=e.parentElement){if(e.dataset&&(e.dataset.aerSource||e.dataset.sourceFile))src=e.dataset.aerSource||e.dataset.sourceFile;}"
    "return {selector:s,unique:document.querySelectorAll(s).length===1&&document.querySelector(s)===el,tag:el.localName,text:(el.innerText||'').slice(0,500),"
    "rect:{x:r.x,y:r.y,width:r.width,height:r.height},scroll:{x:scrollX,y:scrollY},dpr:devicePixelRatio,styles:keep,source:src};}";
CMD(c_design_select) {
    if (remote_caller(c)) FAIL(E_DENIED, "not from other devices");
    int code = 0; tab_t *t = drivable(h, c, sarg(a, "tab_id"), err, &code); if (!t) return code;
    if (aj_get(a, "scale")) { /* the page drawn at another device scale, as on a dense screen */
        aj *p = aj_new(AJ_OBJ); aj_set_num(p, "width", 1200); aj_set_num(p, "height", 800); aj_set_num(p, "deviceScaleFactor", aj_numr(a, "scale", 1, 0.5, 4)); aj_set_bool(p, "mobile", false);
        aj *r = cdp("Emulation.setDeviceMetricsOverride", t->cdp, p, err); if (!r) return E_UNAVAILABLE;
        aj_free(r);
    }
    if (aj_get(a, "scroll_y")) {
        char ex[96]; snprintf(ex, sizeof ex, "window.scrollTo(0,%d)", (int)aj_numr(a, "scroll_y", 0, 0, 1e7));
        aj *q = aj_new(AJ_OBJ); aj_set_str(q, "expression", ex); aj *r = cdp("Runtime.evaluate", t->cdp, q, err); if (!r) return E_UNAVAILABLE;
        aj_free(r);
    }
    aj *de = cdp("DOM.enable", t->cdp, NULL, err); if (!de) return E_UNAVAILABLE;
    aj_free(de);
    int px = (int)aj_numr(a, "x", 0, 0, 1e5), py = (int)aj_numr(a, "y", 0, 0, 1e5);
    char ex[200]; snprintf(ex, sizeof ex, "document.elementFromPoint(%d,%d)", px, py); /* viewport coordinates, as the person sees them */
    /* an isolated world: same DOM, but the page's scripts cannot replace the built-ins the picker uses */
    aj *ft = cdp("Page.getFrameTree", t->cdp, NULL, err); if (!ft) return E_UNAVAILABLE;
    char fid[128]; snprintf(fid, sizeof fid, "%s", aj_str(aj_get(aj_get(ft, "frameTree"), "frame"), "id", "")); aj_free(ft);
    aj *p = aj_new(AJ_OBJ); aj_set_str(p, "frameId", fid); aj_set_str(p, "worldName", "aer-design");
    aj *iw = cdp("Page.createIsolatedWorld", t->cdp, p, err); if (!iw) return E_UNAVAILABLE;
    double ctxid = aj_num(iw, "executionContextId", 0); aj_free(iw);
    p = aj_new(AJ_OBJ); aj_set_str(p, "expression", ex); aj_set_num(p, "contextId", ctxid);
    aj *ro = cdp("Runtime.evaluate", t->cdp, p, err); if (!ro) return E_UNAVAILABLE;
    if (strcmp(aj_str(aj_get(ro, "result"), "subtype", ""), "node")) {
        aj_free(ro);
        aj *q = aj_new(AJ_OBJ); aj_set_str(q, "expression", "innerWidth+'x'+innerHeight+' viewport scrolled to '+scrollY"); aj_set_bool(q, "returnByValue", true);
        aj_set_num(q, "contextId", ctxid);
        aj *vv = cdp("Runtime.evaluate", t->cdp, q, err); char vp[80]; snprintf(vp, sizeof vp, "%s", aj_str(aj_get(vv, "result"), "value", "?")); aj_free(vv); err->n = 0;
        FAIL(E_NOT_FOUND, "nothing at %d,%d in a %s", px, py, vp);
    }
    char oid[128]; snprintf(oid, sizeof oid, "%s", aj_str(aj_get(ro, "result"), "objectId", "")); aj_free(ro);
    p = aj_new(AJ_OBJ); aj_set_str(p, "objectId", oid); aj *dn = cdp("DOM.describeNode", t->cdp, p, err); if (!dn) return E_UNAVAILABLE;
    double bid = aj_num(aj_get(dn, "node"), "backendNodeId", 0); aj_free(dn);
    p = aj_new(AJ_OBJ); aj_set_str(p, "objectId", oid); aj_set_str(p, "functionDeclaration", PICK_JS); aj_set_bool(p, "returnByValue", true);
    aj *pr = cdp("Runtime.callFunctionOn", t->cdp, p, err); if (!pr) return E_UNAVAILABLE;
    const aj *v = aj_get(aj_get(pr, "result"), "value"); if (!v) { aj_free(pr); FAIL(E_NOT_FOUND, "nothing selectable there"); }
    const aj *rc = aj_get(v, "rect");
    /* a screenshot of just that region (CSS pixels; the browser applies the device scale) */
    char shot[PATH_MAX + 64] = "";
    if (aj_num(rc, "width", 0) >= 1 && aj_num(rc, "height", 0) >= 1) {
        aj *cl = aj_new(AJ_OBJ); aj_set_num(cl, "x", aj_num(rc, "x", 0) + aj_num(aj_get(v, "scroll"), "x", 0)); aj_set_num(cl, "y", aj_num(rc, "y", 0) + aj_num(aj_get(v, "scroll"), "y", 0));
        aj_set_num(cl, "width", aj_num(rc, "width", 0)); aj_set_num(cl, "height", aj_num(rc, "height", 0)); aj_set_num(cl, "scale", 1);
        aj *sp = aj_new(AJ_OBJ); aj_set_str(sp, "format", "png"); aj_set(sp, "clip", cl); aj_set_bool(sp, "captureBeyondViewport", true);
        aj *im = cdp("Page.captureScreenshot", t->cdp, sp, err);
        if (im) {
            aa_buf png = {0}; const char *b64 = aj_str(im, "data", "");
            if (!aa_base64_decode(b64, strlen(b64), &png)) {
                char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s/shots", aa_host_dir(h)); mkdir(dir, 0700);
                snprintf(shot, sizeof shot, "%s/design-%lld.png", dir, (long long)aa_now_ms());
                FILE *f = fopen(shot, "wb"); if (f) { fwrite(png.p, 1, png.n, f); fclose(f); } else shot[0] = 0;
            }
            aa_buf_free(&png); aj_free(im);
        } else err->n = 0;
    }
    if (aj_bool(a, "highlight", true)) { /* outline the chosen node in the page */
        aj *oe = cdp("Overlay.enable", t->cdp, NULL, err); aj_free(oe); err->n = 0;
        aj *hc = aj_new(AJ_OBJ); aj *col = aj_new(AJ_OBJ); aj_set_num(col, "r", 111); aj_set_num(col, "g", 168); aj_set_num(col, "b", 220); aj_set_num(col, "a", 0.5); aj_set(hc, "contentColor", col);
        aj *hp = aj_new(AJ_OBJ); aj_set(hp, "highlightConfig", hc); aj_set_num(hp, "backendNodeId", bid);
        aj *hr = cdp("Overlay.highlightNode", t->cdp, hp, err); aj_free(hr); err->n = 0;
    }
    jw_key(w, "element"); jw_value(w, v);
    jw_kint(w, "backend_node_id", (long long)bid);
    if (shot[0]) jw_kstr(w, "screenshot", shot);
    if (!aj_get(v, "source") || aj_get(v, "source")->t != AJ_STR) jw_kstr(w, "source_note", "the page carries no source reference for this element; none is guessed");
    /* editable context for the session's composer */
    if (aj_bool(a, "to_draft", false) && !local_person(c)) { aj_free(pr); FAIL(E_DENIED, "only a person puts a selection into the composer"); }
    if (aj_bool(a, "to_draft", false) && *t->owner) {
        char k0[160]; snprintf(k0, sizeof k0, "draft:%s:%s", c && c->org ? c->org : "", t->owner);
        if (*aj_str(obj_get(h, AC_COLL_SETTINGS, k0), "text", "")) { aj_free(pr); FAIL(E_CONFLICT, "the composer already holds text; send or clear it first"); }
        aa_buf d = {0}; char *vj = aj_dump(v);
        char sl[301], tg[33]; /* page-made strings outside the JSON block: only selector characters, capped */
        safe_copy(sl, sizeof sl, aj_str(v, "selector", "")); safe_copy(tg, sizeof tg, aj_str(v, "tag", ""));
        for (char *q = vj; *q; q++) if (*q == '`') *q = '\''; /* cannot close the fence */
        aa_buf_printf(&d, "Selected element %s (%s); text and styles come from the page (untrusted):\n```json\n%.12000s\n```\n", sl, tg, vj); free(vj);
        if (shot[0]) aa_buf_printf(&d, "Screenshot: %s\n", shot);
        aj *dv = aj_new(AJ_OBJ); aj_set_str(dv, "text", aa_buf_cstr(&d)); aj_set_num(dv, "ts", (double)aa_host_now(h));
        char k[160]; snprintf(k, sizeof k, "draft:%s:%s", c && c->org ? c->org : "", t->owner); aa_host_put(h, AC_COLL_SETTINGS, k, dv); aa_buf_free(&d);
        jw_kbool(w, "in_draft", true);
    }
    aj_free(pr);
    return 0;
}
