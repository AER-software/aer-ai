/* Remote companion endpoint end to end, over real TCP to a real host process:
 * listener policy, Host check, pairing (single use, throttle), device scopes, local-only commands,
 * the web companion (no JavaScript, CSRF token, allow through a form), long-poll over HTTP and
 * revocation. */
#include <errno.h>
#include "t.h"
#include "aer_ai/aer_ai.h"
#include "ui/ui.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int PORT;
static char paired_tok[128];
static void on_paired(void *ctx, const char *url, const char *token) { (void)ctx; (void)url; snprintf(paired_tok, sizeof paired_tok, "%s", token); }
static char resp[1 << 20];
/* one request, whole response into resp; returns HTTP status */
static int http(const char *method, const char *path, const char *host, const char *auth, const char *cookie, const char *ctype, const char *body) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)PORT) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
    static char req[1 << 16];
    char hb[96]; snprintf(hb, sizeof hb, "127.0.0.1:%d", PORT);
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: %s\r\n%s%s%s%s%s%s%s%sContent-Length: %zu\r\n\r\n%s", method, path, host ? host : hb,
                     auth ? "Authorization: Bearer " : "", auth ? auth : "", auth ? "\r\n" : "", cookie ? "Cookie: aad=" : "", cookie ? cookie : "", cookie ? "\r\n" : "",
                     ctype ? "Content-Type: " : "", ctype ? ctype : "", body ? strlen(body) : 0, body ? body : "");
    if (ctype) { /* add the header line terminator after the content type */
        char *p = strstr(req, ctype); memmove(p + strlen(ctype) + 2, p + strlen(ctype), strlen(p + strlen(ctype)) + 1); memcpy(p + strlen(ctype), "\r\n", 2); n += 2;
    }
    if (write(fd, req, (size_t)n) != n) { close(fd); return -1; }
    size_t k = 0; ssize_t r;
    while (k < sizeof resp - 1 && (r = read(fd, resp + k, sizeof resp - 1 - k)) > 0) k += (size_t)r;
    resp[k] = 0; close(fd);
    int st = 0; sscanf(resp, "HTTP/1.1 %d", &st);
    return st;
}
static int conn(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)PORT) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
    return fd;
}
static int raw(const char *req) { /* sends a hand-written request, returns status */
    int fd = conn(); if (fd < 0) return -1;
    if (write(fd, req, strlen(req)) < 0) { close(fd); return -1; }
    size_t k = 0; ssize_t r;
    while (k < sizeof resp - 1 && (r = read(fd, resp + k, sizeof resp - 1 - k)) > 0) k += (size_t)r;
    resp[k] = 0; close(fd);
    int st = 0; sscanf(resp, "HTTP/1.1 %d", &st); return st;
}
static const char *body_of(void) { const char *b = strstr(resp, "\r\n\r\n"); return b ? b + 4 : ""; }
static void jfield(const char *key, char *out, size_t n) {
    char k[64]; snprintf(k, sizeof k, "\"%s\":\"", key);
    const char *p = strstr(resp, k); out[0] = 0;
    if (p) { p += strlen(k); snprintf(out, n, "%.*s", (int)strcspn(p, "\""), p); }
}
static void hfield(const char *name, char *out, size_t n) { /* value="..." after name="..." */
    char k[64]; snprintf(k, sizeof k, "name=%s value=\"", name);
    const char *p = strstr(resp, k); out[0] = 0;
    if (p) { p += strlen(k); snprintf(out, n, "%.*s", (int)strcspn(p, "\""), p); }
}
/* a canvas that records text, enough to find and press a labelled button */
typedef struct { double x, y; char s[160]; } trec; static trec TR[4000]; static int nTR;
static void cv_fill(void *c, double x, double y, double w, double h, double r, aa_rgba k) { (void)c; (void)x; (void)y; (void)w; (void)h; (void)r; (void)k; }
static void cv_stroke(void *c, double x, double y, double w, double h, double r, double lw, aa_rgba k) { (void)c; (void)x; (void)y; (void)w; (void)h; (void)r; (void)lw; (void)k; }
static void cv_seg(void *c, double x0, double y0, double x1, double y1, double lw, aa_rgba k) { (void)c; (void)x0; (void)y0; (void)x1; (void)y1; (void)lw; (void)k; }
static double cv_text(void *c, double x, double y, const char *t, size_t n, int f, aa_rgba k) { (void)c; (void)f; (void)k; if (nTR < 4000) { TR[nTR].x = x; TR[nTR].y = y; snprintf(TR[nTR].s, sizeof TR[0].s, "%.*s", (int)n, t); nTR++; } return 7.0 * (double)n; }
static double cv_measure(void *c, const char *t, size_t n, int f) { (void)c; (void)t; (void)f; return 7.0 * (double)n; }
static void cv_clip(void *c, double x, double y, double w, double h) { (void)c; (void)x; (void)y; (void)w; (void)h; }
static void cv_unclip(void *c) { (void)c; }
static aa_canvas TCV = { NULL, cv_fill, cv_stroke, cv_seg, cv_text, cv_measure, cv_clip, cv_unclip, 14, 11, 18 };
static void tdraw(aa_ui *u) { nTR = 0; aa_ui_draw(u, &TCV, 1100, 720); }
static bool tpress(aa_ui *u, const char *label) { for (int i = nTR - 1; i >= 0; i--) if (!strcmp(TR[i].s, label)) { aa_ui_pointer(u, AA_PTR_DOWN, TR[i].x + 3, TR[i].y - 4); aa_ui_pointer(u, AA_PTR_UP, TR[i].x + 3, TR[i].y - 4); return true; } return false; }
static char cli[PATH_MAX], st[PATH_MAX], out[1 << 16];
static int run(const char *args) {
    char c[4096]; snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' %s", cli, st, args);
    FILE *p = popen(c, "r"); if (!p) return -1;
    size_t n = fread(out, 1, sizeof out - 1, p); out[n] = 0;
    int s = pclose(p); return WIFEXITED(s) ? WEXITSTATUS(s) : -1;
}
static void code(const char *scopes, char *c, size_t n) {
    char a[200]; snprintf(a, sizeof a, "--json devices pair%s%s", scopes ? " --scopes " : "", scopes ? scopes : "");
    CHECK(run(a) == 0);
    const char *p = strstr(out, "\"code\":\""); c[0] = 0;
    if (p) snprintf(c, n, "%.11s", p + 8);
}

int main(void) {
    aa_ui *ui_kept = NULL;
    const char *c0 = getenv("AA_CLI"), *fa = getenv("AA_FAKE_AGENT");
    if (!c0 || !fa) { fprintf(stderr, "AA_CLI/AA_FAKE_AGENT not set\n"); return 1; }
    snprintf(cli, sizeof cli, "%s", c0);
    char tmpl[] = "/tmp/aa_rm_XXXXXX", rb[PATH_MAX], *root = realpath(mkdtemp(tmpl), rb);
    snprintf(st, sizeof st, "%s/state", root);
    PORT = 20000 + (int)(getpid() % 20000);
    char proj[PATH_MAX + 8], cmd[PATH_MAX * 2];
    snprintf(proj, sizeof proj, "%s/p", root);
    snprintf(cmd, sizeof cmd, "mkdir -p '%s' && cd '%s' && git init -q && echo x > a && git add a && git -c user.email=t@t -c user.name=t commit -qm i", proj, proj);
    CHECK(system(cmd) == 0);

    /* listener policy: a LAN address is refused without --allow-lan */
    CHECK(run("host serve --listen 192.168.77.1:9 2>&1") == 2);
    CHECK(strstr(out, "Tailscale") != NULL);

    char lis[64]; snprintf(lis, sizeof lis, "127.0.0.1:%d", PORT);
    pid_t hp = fork();
    if (hp == 0) {
        setenv("AER_AI_NO_FSYNC", "1", 1); setenv("AA_FAKE_AGENT", fa, 1);
        execl(cli, cli, "--state", st, "host", "serve", "--listen", lis, "--idle-exit", "-1", (char *)NULL); _exit(127);
    }
    for (int i = 0; i < 200 && http("GET", "/", NULL, NULL, NULL, NULL, NULL) != 200; i++) usleep(20000);

    /* Host header must name the listener (DNS rebinding) */
    CHECK(http("GET", "/", "evil.example:80", NULL, NULL, NULL, NULL) == 403);
    CHECK(http("GET", "/", NULL, NULL, NULL, NULL, NULL) == 200);
    CHECK(strstr(body_of(), "Pair this device") != NULL);
    CHECK(strstr(body_of(), "<script") == NULL);
    char lh[64]; snprintf(lh, sizeof lh, "localhost:%d", PORT);
    CHECK(http("GET", "/", lh, NULL, NULL, NULL, NULL) == 200);

    /* API needs pairing; codes are single use; local-only commands */
    CHECK(http("POST", "/api/call", NULL, NULL, NULL, NULL, "{\"cmd\":\"session.list\"}") == 401);
    char c1[16]; code("read,respond", c1, sizeof c1);
    CHECK(strlen(c1) == 11);
    char pb[200]; snprintf(pb, sizeof pb, "{\"code\":\"%s\",\"name\":\"api-phone\"}", c1);
    CHECK(http("POST", "/api/pair", NULL, NULL, NULL, NULL, pb) == 200);
    char tok[100]; jfield("token", tok, sizeof tok);
    CHECK(!strncmp(tok, "aad_", 4));
    CHECK(http("POST", "/api/pair", NULL, NULL, NULL, NULL, pb) == 403); /* used */
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, "{\"cmd\":\"session.list\"}") == 200);
    CHECK(strstr(resp, "\"ok\":true") != NULL);
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, "{\"cmd\":\"host.stop\"}") == 403);
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, "{\"cmd\":\"device.pair_code\"}") == 403);
    char ob[1200]; snprintf(ob, sizeof ob, "{\"cmd\":\"session.open\",\"args\":{\"agent\":\"fixture\",\"cwd\":\"%s\",\"prompt\":\"x\"}}", proj);
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, ob) == 403); /* no work scope */
    CHECK(strstr(resp, "may not start") != NULL);
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, "{\"cmd\":\"decision.resolve\",\"args\":{\"decision_id\":\"x\",\"allow\":true,\"remember_prefix\":\"exec:\"}}") == 403);

    /* a full-scope browser device through the web companion */
    char c2[16]; code(NULL, c2, sizeof c2);
    char form[300]; snprintf(form, sizeof form, "code=%s&name=laptop", c2);
    CHECK(http("POST", "/pair", NULL, NULL, NULL, "application/x-www-form-urlencoded", form) == 303);
    const char *sc = strstr(resp, "Set-Cookie: aad="); char ck[100] = { 0 };
    if (sc) snprintf(ck, sizeof ck, "%.*s", (int)strcspn(sc + 16, ";"), sc + 16);
    CHECK(strstr(resp, "HttpOnly") && strstr(resp, "SameSite=Strict"));
    /* open a session needing approval (from the host side) and approve it from the browser */
    char a2[1400]; snprintf(a2, sizeof a2, "call session.open '{\"agent\":\"fixture\",\"cwd\":\"%s\",\"title\":\"Remote\",\"prompt\":\"go\",\"mode\":\"ask\",\"fixture_scenario\":\"exec\",\"fixture_args\":[\"--exec\",\"true\"]}'", proj);
    CHECK(run(a2) == 0);
    for (int i = 0; i < 200; i++) { http("GET", "/", NULL, NULL, ck, NULL, NULL); if (strstr(resp, "Allow once")) break; usleep(20000); }
    CHECK(strstr(resp, "Wants to exec") != NULL);
    CHECK(strstr(resp, "<code>true</code>") != NULL);
    CHECK(strstr(resp, "<script") == NULL);
    CHECK(strstr(resp, "Content-Security-Policy: default-src 'none'") != NULL);
    char t[80], id[64]; hfield("t", t, sizeof t); hfield("id", id, sizeof id);
    char act[400];
    snprintf(act, sizeof act, "t=wrong&id=%s&rev=1&a=allow", id);
    CHECK(http("POST", "/act", NULL, NULL, ck, "application/x-www-form-urlencoded", act) == 403); /* CSRF */
    snprintf(act, sizeof act, "t=%s&id=%s&rev=1&a=allow", t, id);
    CHECK(http("POST", "/act", NULL, NULL, ck, "application/x-www-form-urlencoded", act) == 303);
    { /* a second aad cookie (a page on another port of this host can set one) makes the browser cookie count for nothing */
        char rq[600]; snprintf(rq, sizeof rq, "GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nCookie: aad=aad_tossed; aad=%s\r\n\r\n", PORT, ck); raw(rq);
        CHECK(strstr(resp, "Pair this device") != NULL);
        snprintf(rq, sizeof rq, "GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nCookie: aad=%s\r\n\r\n", PORT, ck); raw(rq);
        CHECK(strstr(resp, "Pair this device") == NULL); }
    { /* the browser cookie never authenticates the API; cross-site form posts are refused */
        char rq[1200];
        snprintf(rq, sizeof rq, "POST /api/call HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nCookie: aad=%s\r\nContent-Type: text/plain\r\nContent-Length: 22\r\n\r\n{\"cmd\":\"session.list\"}", PORT, ck);
        CHECK(raw(rq) == 401);
        snprintf(rq, sizeof rq, "POST /act HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nCookie: aad=%s\r\nOrigin: http://evil.example\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: %zu\r\n\r\n%s", PORT, ck, strlen(act), act);
        CHECK(raw(rq) == 403);
        snprintf(rq, sizeof rq, "POST /act HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nCookie: aad=%s\r\nSec-Fetch-Site: cross-site\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: %zu\r\n\r\n%s", PORT, ck, strlen(act), act);
        CHECK(raw(rq) == 403);
        snprintf(rq, sizeof rq, "POST /act HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nCookie: aad=%s\r\nOrigin: http://127.0.0.1:%d\r\nSec-Fetch-Site: same-origin\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 5\r\n\r\na=bad", PORT, ck, PORT);
        CHECK(raw(rq) == 403); /* passes the origin check, then fails the form token */
    }
    { /* 60 idle remote connections cannot take local client slots */
        int idle[60]; for (int i = 0; i < 60; i++) idle[i] = conn();
        usleep(100000);
        CHECK(run("list") == 0);
        for (int i = 0; i < 60; i++) if (idle[i] >= 0) close(idle[i]);
    }
    bool done = false;
    for (int i = 0; i < 200 && !done; i++) { CHECK(run("list") == 0); done = strstr(out, "succeeded") != NULL; if (!done) usleep(20000); }
    CHECK(done);
    CHECK(http("GET", "/sessions", NULL, NULL, ck, NULL, NULL) == 200 && strstr(resp, "Remote") != NULL);

    /* long-poll over HTTP: changes.wait returns when something changes */
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, "{\"cmd\":\"changes.wait\",\"args\":{\"after\":-1}}") == 200);
    char seq[32]; const char *sp = strstr(resp, "\"seq\":"); snprintf(seq, sizeof seq, "%lld", sp ? atoll(sp + 6) : 0);
    pid_t w = fork();
    if (w == 0) { usleep(300000); (void)run("call notes.create '{\"title\":\"ping\",\"markdown\":\"x\"}' >/dev/null"); _exit(0); }
    char wb[200]; snprintf(wb, sizeof wb, "{\"cmd\":\"changes.wait\",\"args\":{\"after\":%s,\"timeout_s\":5}}", seq);
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, wb) == 200);
    sp = strstr(resp, "\"seq\":");
    CHECK(sp && atoll(sp + 6) > atoll(seq));
    waitpid(w, NULL, 0);

    /* the C SDK over the same endpoint: pair, connect, call; wrong code refused */
    {
        char url[80]; snprintf(url, sizeof url, "http://127.0.0.1:%d", PORT);
        char c3[16]; code("read", c3, sizeof c3);
        char *tk = NULL;
        CHECK(aer_ai_pair(url, "ZZZZZ-ZZZZZ", "x", &tk) == AER_AI_E_DENIED && tk == NULL);
        CHECK(aer_ai_pair(url, c3, "sdk-tablet", &tk) == AER_AI_OK && tk && !strncmp(tk, "aad_", 4));
        aer_ai_client *rc = NULL; char *o = NULL;
        CHECK(aer_ai_connect_remote(url, tk ? tk : "", &rc) == AER_AI_OK);
        CHECK(rc && aer_ai_call(rc, "session.list", "{}", 10, &o) == AER_AI_OK && o && strstr(o, "Remote"));
        aer_ai_free(o); o = NULL;
        CHECK(rc && aer_ai_call(rc, "host.stop", "{}", 10, &o) == AER_AI_E_DENIED && o && strstr(o, "only on the host")); /* host keeps running */
        aer_ai_free(o); aer_ai_disconnect(rc); aer_ai_free(tk);
        aer_ai_client *bad = NULL;
        CHECK(aer_ai_connect_remote(url, "aad_nope", &bad) == AER_AI_E_DENIED && bad == NULL);
        /* tokens go only to numeric loopback/Tailscale addresses */
        CHECK(aer_ai_connect_remote("http://192.0.2.1:9", "aad_x", &bad) == AER_AI_E_TRANSPORT && bad == NULL);
        CHECK(aer_ai_connect_remote("http://localhost:9", "aad_x", &bad) == AER_AI_E_TRANSPORT && bad == NULL);
        char *t2 = NULL; CHECK(aer_ai_pair("http://192.0.2.1:9", "AAAAA-AAAAA", "x", &t2) == AER_AI_E_TRANSPORT);
        /* the UI core's pairing screen: address and code typed, token handed to the platform */
        char c4[16]; code(NULL, c4, sizeof c4);
        aa_ui *ui = aa_ui_new_remote(NULL, NULL, true, true, true, on_paired, NULL);
        char line[100]; snprintf(line, sizeof line, "127.0.0.1:%d %s", PORT, c4);
        CHECK(ui && aa_ui_text(ui, line));
        aa_ui_key(ui, AA_KEY_ENTER, 0);
        CHECK(!strncmp(paired_tok, "aad_", 4));
        char d[512]; aa_ui_describe(ui, d, sizeof d);
        CHECK(aa_ui_connected(ui) && strstr(d, "sessions") != NULL);
        ui_kept = ui; /* revoked below while still connected */
    }

    /* revocation takes effect at once, for that device only */
    { /* the app's own device, removed while it is connected: its next refresh shows the pairing screen */
        CHECK(run("--json devices list") == 0);
        char uid[40] = { 0 };
        for (const char *p = out; (p = strstr(p, "\"id\":\"d_")) != NULL; p++) {
            const char *nm = strstr(p, "\"name\":\"");
            if (nm && !strncmp(nm + 8, "phone\"", 6)) snprintf(uid, sizeof uid, "%.*s", (int)strcspn(p + 6, "\""), p + 6);
        }
        char rv0[100]; snprintf(rv0, sizeof rv0, "devices revoke %s", uid);
        CHECK(uid[0] && run(rv0) == 0);
        CHECK(ui_kept != NULL);
        if (ui_kept) { aa_ui_refresh(ui_kept); CHECK(!aa_ui_connected(ui_kept) && strstr(aa_ui_status(ui_kept), "removed on the host") != NULL); aa_ui_free(ui_kept); }
    }
    CHECK(run("--json devices list") == 0);
    char pid_[40] = { 0 }, lid[40] = { 0 };
    for (const char *p = out; (p = strstr(p, "\"id\":\"d_")) != NULL; p++) {
        char id_[40]; snprintf(id_, sizeof id_, "%.*s", (int)strcspn(p + 6, "\""), p + 6);
        const char *nm = strstr(p, "\"name\":\"");
        if (nm && !strncmp(nm + 8, "api-phone", 9)) snprintf(pid_, sizeof pid_, "%s", id_); else if (nm && !strncmp(nm + 8, "laptop", 6)) snprintf(lid, sizeof lid, "%s", id_);
    }
    char rv[100]; snprintf(rv, sizeof rv, "devices revoke %s", pid_);
    CHECK(pid_[0] && lid[0] && run(rv) == 0);
    CHECK(http("POST", "/api/call", NULL, tok, NULL, NULL, "{\"cmd\":\"session.list\"}") == 401);
    CHECK(http("GET", "/", NULL, NULL, ck, NULL, NULL) == 200 && strstr(body_of(), "Pair this device") == NULL);
    snprintf(rv, sizeof rv, "devices revoke %s", lid);
    CHECK(run(rv) == 0);
    CHECK(http("GET", "/", NULL, NULL, ck, NULL, NULL) == 200 && strstr(body_of(), "Pair this device") != NULL);

    { /* F074 shared page: private until shared, escaped and sandboxed, feedback to the agent, revocable */
        char q[2048], sid[64] = "", pid[64] = "", path[80] = "";
        snprintf(q, sizeof q, "call session.open '{\"cwd\":\"%s\",\"agent\":\"fixture\",\"title\":\"rep\",\"worktree\":false}'", proj);
        CHECK(run(q) == 0); { const char *k = strstr(out, "\"id\":\""); if (k) sscanf(k + 6, "%63[^\"]", sid); } CHECK(sid[0]);
        snprintf(q, sizeof q, "call pages.publish '{\"session_id\":\"%s\",\"title\":\"Weekly <b>\",\"markdown\":\"# Numbers\\n\\n<script>alert(1)</script>\\n\\n| a | b |\\n|---|---|\\n| 1 | 2 |\\n\"}'", sid);
        CHECK(run(q) == 0); { const char *k = strstr(out, "\"page_id\":\""); if (k) sscanf(k + 11, "%63[^\"]", pid); } CHECK(!strncmp(pid, "pg_", 3));
        CHECK(http("GET", "/p/00000000000000000000000000000000", NULL, NULL, NULL, NULL, NULL) == 404);
        snprintf(q, sizeof q, "call pages.share '{\"page_id\":\"%s\"}'", pid);
        CHECK(run(q) == 0); { const char *k = strstr(out, "\"path\":\""); if (k) sscanf(k + 8, "%79[^\"]", path); } CHECK(!strncmp(path, "/p/", 3) && strlen(path) == 35);
        CHECK(http("GET", path, NULL, NULL, NULL, NULL, NULL) == 200);
        CHECK(strstr(resp, "Content-Security-Policy: sandbox allow-forms") && strstr(resp, "default-src 'none'"));
        CHECK(strstr(body_of(), "&lt;script&gt;") && !strstr(body_of(), "<script") && strstr(body_of(), "<td>2</td>") && strstr(body_of(), "Weekly &lt;b&gt;"));
        char fb[96]; snprintf(fb, sizeof fb, "%s/feedback", path);
        CHECK(http("POST", fb, NULL, NULL, NULL, "application/x-www-form-urlencoded", "text=numbers+look+right") == 303);
        CHECK(run("call pages.list '{}'") == 0); CHECK(strstr(out, "numbers look right") != NULL);
        CHECK(http("POST", "/api/call", NULL, NULL, NULL, NULL, "{\"cmd\":\"pages.list\"}") == 401); /* the link opens one page, not the API */
        snprintf(q, sizeof q, "call pages.revoke '{\"page_id\":\"%s\"}'", pid); CHECK(run(q) == 0);
        CHECK(http("GET", path, NULL, NULL, NULL, NULL, NULL) == 404);
        CHECK(http("POST", fb, NULL, NULL, NULL, "application/x-www-form-urlencoded", "text=late") == 404);
    }

    { /* F101 offline in the companion: what it last saw stays readable; a message sent meanwhile waits on the device and goes, in order, when the host is back */
        char q[1200], sid[64] = "", cdir[PATH_MAX + 16], c5[16]; snprintf(cdir, sizeof cdir, "%s/phone-cache", root);
        snprintf(q, sizeof q, "call session.open '{\"cwd\":\"%s\",\"agent\":\"fixture\",\"title\":\"offline check\",\"worktree\":false,\"prompt\":\"first\"}'", proj);
        CHECK(run(q) == 0); { const char *k = strstr(out, "\"id\":\""); if (k) sscanf(k + 6, "%63[^\"]", sid); } CHECK(sid[0]);
        code(NULL, c5, sizeof c5);
        aa_ui *ph = aa_ui_new_remote(NULL, NULL, true, true, true, on_paired, NULL); CHECK(ph != NULL);
        aa_ui_set_cache_dir(ph, cdir);
        char line[100]; snprintf(line, sizeof line, "127.0.0.1:%d %s", PORT, c5); aa_ui_text(ph, line); aa_ui_key(ph, AA_KEY_ENTER, 0);
        char lk[100]; snprintf(lk, sizeof lk, "aerai://session/%s", sid); CHECK(aa_ui_open_link(ph, lk)); aa_ui_refresh(ph);
        char d[4096]; aa_ui_describe(ph, d, sizeof d); CHECK(aa_ui_connected(ph) && strstr(d, "offline check") != NULL && !aa_ui_offline(ph));
        kill(hp, SIGTERM); waitpid(hp, NULL, 0); /* the host goes away */
        aa_ui_refresh(ph); aa_ui_describe(ph, d, sizeof d);
        CHECK(aa_ui_offline(ph) && strstr(aa_ui_status(ph), "Offline") != NULL && strstr(d, "offline check") != NULL);
        aa_ui_text(ph, "sent while offline"); aa_ui_key(ph, AA_KEY_ENTER, 0);
        aa_ui_refresh(ph); CHECK(strstr(aa_ui_status(ph), "1 message waits to send") != NULL);
        aa_ui_key(ph, AA_KEY_ENTER, 0); aa_ui_refresh(ph); CHECK(strstr(aa_ui_status(ph), "1 message waits to send") != NULL); /* the composer was emptied: Enter again queues nothing */
        { char cp[PATH_MAX + 64] = ""; DIR *dd = opendir(cdir); struct dirent *de; while (dd && (de = readdir(dd)) != NULL) if (!strncmp(de->d_name, "outbox_", 7)) snprintf(cp, sizeof cp, "%s/%s", cdir, de->d_name); if (dd) closedir(dd);
          struct stat sb; CHECK(cp[0] && stat(cp, &sb) == 0 && (sb.st_mode & 077) == 0); } /* private to the app, one queue per paired host */
        hp = fork(); /* the host comes back */
        if (hp == 0) { setenv("AER_AI_NO_FSYNC", "1", 1); setenv("AA_FAKE_AGENT", fa, 1); execl(cli, cli, "--state", st, "host", "serve", "--listen", lis, "--idle-exit", "-1", (char *)NULL); _exit(127); }
        for (int i = 0; i < 200 && http("GET", "/", NULL, NULL, NULL, NULL, NULL) != 200; i++) usleep(20000);
        aa_ui_refresh(ph);
        CHECK(!aa_ui_offline(ph) && strstr(aa_ui_status(ph), "1 queued message(s) sent") != NULL);
        snprintf(q, sizeof q, "call session.read '{\"session_id\":\"%s\"}'", sid); CHECK(run(q) == 0); CHECK(strstr(out, "sent while offline") != NULL);
        { int left = 0; DIR *dd = opendir(cdir); struct dirent *de; while (dd && (de = readdir(dd)) != NULL) left += !strncmp(de->d_name, "outbox_", 7); if (dd) closedir(dd); CHECK(left == 0); }
        { const char *um = "\"k\":\"user\",\"t\":\"sent while offline\""; const char *k = strstr(out, um); CHECK(k && !strstr(k + 1, um)); } /* one user message, whatever the agent echoes */
        aa_ui_free(ph);
        /* an app that is not paired starts with an empty cache: what is there belonged to an earlier pairing */
        { char junk[PATH_MAX + 64]; snprintf(junk, sizeof junk, "%s/c_0000000000000001.json", cdir); FILE *jf = fopen(junk, "w"); if (jf) { fputs("{\"ok\":true}", jf); fclose(jf); }
          aa_ui *np = aa_ui_new_remote(NULL, NULL, true, true, true, on_paired, NULL); aa_ui_set_cache_dir(np, cdir); struct stat sb; CHECK(stat(junk, &sb) != 0); aa_ui_free(np); }
    }
    { /* F055 forward to a phone: its own port; the link sets a cookie; aer's cookies never reach the app or come back from it */
        char fo[1400]; snprintf(fo, sizeof fo, "call session.open '{\"agent\":\"fixture\",\"cwd\":\"%s\",\"title\":\"Fwd\"}'", proj); CHECK(run(fo) == 0);
        char fsid[48] = ""; { const char *q = strstr(out, "\"id\":\""); if (q) snprintf(fsid, sizeof fsid, "%.*s", (int)strcspn(q + 6, "\""), q + 6); } CHECK(fsid[0] != 0);
        snprintf(fo, sizeof fo, "call ports.claim '{\"name\":\"dev\",\"session_id\":\"%s\"}'", fsid); CHECK(run(fo) == 0);
        int dp = 0; { const char *q = strstr(out, "\"port\":"); if (q) dp = atoi(q + 7); } CHECK(dp > 0);
        int dl = socket(AF_INET, SOCK_STREAM, 0), one = 1; setsockopt(dl, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); /* listening before the fork: up at once */
        { struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)dp) }; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
          CHECK(bind(dl, (struct sockaddr *)&a, sizeof a) == 0 && listen(dl, 8) == 0); }
        pid_t dev = fork();
        if (dev == 0) { /* a dev server that answers with the request head it got */
            for (;;) { int c = accept(dl, NULL, NULL); if (c < 0) continue; char b[8192]; size_t k = 0; ssize_t r;
                while (k < sizeof b - 1 && (r = read(c, b + k, sizeof b - 1 - k)) > 0) { k += (size_t)r; b[k] = 0; if (strstr(b, "\r\n\r\n")) break; }
                char h[400]; int hn = snprintf(h, sizeof h, "%sSet-Cookie: aad=evil; Path=/\r\nSet-Cookie: =aad=toss; Path=/\r\nSet-Cookie: \taad =t2\r\nSet-Cookie: bare\r\n%sSet-Cookie: app=1\r\n",
                    strstr(b, "GET /crs ") ? "HTTP/1.1 200 OK\rSet-Cookie: aad=crs\r\n" : "HTTP/1.1 200 OK\r\n", strstr(b, "GET /bad ") ? "X-Bad : 1\r\n" : strstr(b, "GET /cr ") ? "X-A: 1\rSet-Cookie: aad=cr\r\n" : "");
                hn += snprintf(h + hn, sizeof h - (size_t)hn, "Content-Length: %zu\r\nConnection: keep-alive\r\nKeep-Alive: timeout=5\r\n\r\n", k);
                if (write(c, h, (size_t)hn) < 0 || write(c, b, k) < 0) {} close(c); }
        }
        close(dl);
        char cw[16]; code("read,work", cw, sizeof cw); char pw[200]; snprintf(pw, sizeof pw, "{\"code\":\"%s\",\"name\":\"fwd-phone\"}", cw);
        CHECK(http("POST", "/api/pair", NULL, NULL, NULL, NULL, pw) == 200); char tw[100], twid[48]; jfield("token", tw, sizeof tw); jfield("device_id", twid, sizeof twid);
        char fb[160]; snprintf(fb, sizeof fb, "{\"cmd\":\"ports.forward\",\"args\":{\"port\":%d}}", dp);
        char cr[16]; code("read", cr, sizeof cr); char pr2[200]; snprintf(pr2, sizeof pr2, "{\"code\":\"%s\",\"name\":\"ro-phone\"}", cr);
        CHECK(http("POST", "/api/pair", NULL, NULL, NULL, NULL, pr2) == 200); char tro[100]; jfield("token", tro, sizeof tro);
        CHECK(http("POST", "/api/call", NULL, tro, NULL, NULL, fb) == 403); /* a read-only device may not */
        CHECK(http("POST", "/api/call", NULL, tw, NULL, NULL, fb) == 200 && strstr(resp, "\"ok\":true"));
        char url[200]; jfield("url", url, sizeof url);
        int lp = 0; char ftok[40] = ""; CHECK(sscanf(url, "http://127.0.0.1:%d/__aer/%32[0-9a-f]", &lp, ftok) == 2 && lp > 0 && lp != PORT && strlen(ftok) == 32);
        int keep = PORT; PORT = lp; /* http() and raw() talk to the forward now */
        CHECK(http("GET", "/", NULL, NULL, NULL, NULL, NULL) == 403); /* no link, no cookie */
        char rq[600]; snprintf(rq, sizeof rq, "GET /__aer/%s HTTP/1.1\r\nHost: x\r\n\r\n", ftok);
        CHECK(raw(rq) == 302); char want[80]; snprintf(want, sizeof want, "Set-Cookie: aaf%d=%s;", lp, ftok); CHECK(strstr(resp, want) != NULL);
        snprintf(rq, sizeof rq, "GET /page HTTP/1.1\r\nHost: phone.example\r\nCookie: aaf%d=%s; aad=%s; app=1\r\nConnection: keep-alive\r\n\r\n", lp, ftok, tw);
        CHECK(raw(rq) == 200);
        const char *bo = body_of();
        CHECK(strstr(bo, "GET /page") && strstr(bo, "Cookie: app=1\r\n") && !strstr(bo, "aad") && !strstr(bo, "aaf"));
        char hh[64]; snprintf(hh, sizeof hh, "Host: 127.0.0.1:%d", dp); CHECK(strstr(bo, hh) && strstr(bo, "Connection: close") && !strstr(bo, "keep-alive"));
        CHECK(!strstr(resp, "aad=evil") && !strstr(resp, "toss") && !strstr(resp, "t2") && !strstr(resp, "bare") && strstr(resp, "Set-Cookie: app=1")); /* the app cannot set aer's cookie, not even nameless */
        CHECK(!strstr(resp, "keep-alive") && !strstr(resp, "Keep-Alive") && strstr(resp, "Connection: close")); /* the browser opens a new, checked connection next time */
        /* a second request on the same connection never reaches the app (it would skip the checks) */
        snprintf(rq, sizeof rq, "GET /one HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\nContent-Length: 0\r\n\r\nGET /two HTTP/1.1\r\nHost: x\r\nCookie: aad=%s\r\n\r\n", lp, ftok, tw);
        CHECK(raw(rq) == 200); bo = body_of(); CHECK(strstr(bo, "GET /one") && !strstr(bo, "GET /two") && !strstr(bo, "aad"));
        /* "upgrade" only as a whole token, with Upgrade: websocket; otherwise neither header reaches the app */
        snprintf(rq, sizeof rq, "GET /ws HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\nConnection: x-upgrade-y\r\nUpgrade: websocket\r\n\r\n", lp, ftok);
        CHECK(raw(rq) == 200); bo = body_of(); CHECK(strstr(bo, "Connection: close") && !strstr(bo, "Upgrade:"));
        snprintf(rq, sizeof rq, "GET /bad HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\n\r\n", lp, ftok); CHECK(raw(rq) == 502 && !strstr(resp, "aad")); /* a header name with a space: refused whole */
        snprintf(rq, sizeof rq, "GET /cr HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\n\r\n", lp, ftok); CHECK(raw(rq) == 502 && !strstr(resp, "aad")); /* a bare CR in a value would start a line for some readers */
        snprintf(rq, sizeof rq, "GET /crs HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\n\r\n", lp, ftok); CHECK(raw(rq) == 502 && !strstr(resp, "aad")); /* and in the status line */
        snprintf(rq, sizeof rq, "GET /x HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\nX-A: 1\rCookie: aad=%s\r\n\r\n", lp, ftok, tw); CHECK(raw(rq) == 400); /* nor does the app get one */
        snprintf(rq, sizeof rq, "POST /up HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", lp, ftok); CHECK(raw(rq) == 411); /* its end must be known */
        snprintf(rq, sizeof rq, "GET / HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%.31s%c\r\n\r\n", lp, ftok, ftok[31] == '0' ? '1' : '0'); CHECK(raw(rq) == 403); /* a wrong token (last digit always differs) */
        PORT = keep;
        { /* the phone app: Open on the session's server asks for the forward and hands its link to the platform */
          char hu[64]; snprintf(hu, sizeof hu, "http://127.0.0.1:%d", PORT);
          aa_ui *fu = aa_ui_new_remote(hu, tw, true, true, true, NULL, NULL); CHECK(fu != NULL);
          char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s", fsid);
          if (fu) { CHECK(aa_ui_open_link(fu, lk)); tdraw(fu); aa_ui_refresh(fu); tdraw(fu);
            CHECK(aa_ui_take_open_url(fu) == NULL);
            CHECK(tpress(fu, "Open")); tdraw(fu);
            const char *ou = aa_ui_take_open_url(fu); CHECK(ou && !strcmp(ou, url)); /* the same forward again */
            CHECK(aa_ui_take_open_url(fu) == NULL && strstr(aa_ui_status(fu), "browser"));
            aa_ui_free(fu); } }
        { /* removing the device ends its forward, live or not */
          snprintf(fb, sizeof fb, "call device.revoke '{\"device_id\":\"%s\"}'", twid); CHECK(run(fb) == 0);
          PORT = lp; usleep(300000); snprintf(rq, sizeof rq, "GET / HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\n\r\n", lp, ftok); CHECK(raw(rq) != 200); PORT = keep; }
        snprintf(fb, sizeof fb, "call ports.release '{\"port\":%d}'", dp); CHECK(run(fb) == 0);
        PORT = lp; usleep(300000);
        snprintf(rq, sizeof rq, "GET / HTTP/1.1\r\nHost: x\r\nCookie: aaf%d=%s\r\n\r\n", lp, ftok); CHECK(raw(rq) != 200); /* released: the forward is gone */
        PORT = keep;
        kill(dev, SIGKILL); waitpid(dev, NULL, 0);
    }
    /* wrong codes are throttled */
    int last = 0;
    for (int i = 0; i < 12; i++) last = http("POST", "/api/pair", NULL, NULL, NULL, NULL, "{\"code\":\"AAAAA-AAAAA\"}");
    CHECK(last == 429);

    kill(hp, SIGTERM); waitpid(hp, NULL, 0);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root); (void)system(cmd);
    return T_DONE();
}
