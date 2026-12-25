/* Remote companion endpoint: HTTP/1.1 (one request per connection), JSON API for native companions
 * and a C-rendered web companion that works with JavaScript disabled. See remote.h for the model. */
#include "remote.h"
#include "api/cmd.h"
#include "core/json.h"
#include "platform/digest.h"
#include "platform/proc.h"
#include "policy/decision.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_HEAD 16384
#define MAX_BODY (1u << 20)
#define CODE_TTL_MS (10 * 60 * 1000)
#define MAX_CODES 8

static char g_addr[128];                 /* bound address as clients must name it (Host header) */
typedef struct { char code[16], name[64], scopes[64]; int64_t exp; bool live; } pcode;
static pcode g_codes[MAX_CODES];
static int64_t g_fail_window; static int g_fails;

/* ---------- listener ---------- */
int aa_remote_listen(const char *addr, bool allow_lan, char *err, size_t n) {
    char host[96]; const char *port;
    if (addr[0] == '[') {
        const char *e = strchr(addr, ']');
        if (!e || e[1] != ':' || (size_t)(e - addr - 1) >= sizeof host) { snprintf(err, n, "use ADDR:PORT or [IPv6]:PORT"); return -1; }
        snprintf(host, sizeof host, "%.*s", (int)(e - addr - 1), addr + 1); port = e + 2;
    } else {
        const char *c = strrchr(addr, ':');
        if (!c || (size_t)(c - addr) >= sizeof host) { snprintf(err, n, "use ADDR:PORT, e.g. 127.0.0.1:8765"); return -1; }
        snprintf(host, sizeof host, "%.*s", (int)(c - addr), addr); port = c + 1;
    }
    struct addrinfo hints = { .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV, .ai_socktype = SOCK_STREAM }, *ai = NULL;
    if (getaddrinfo(host, port, &hints, &ai) || !ai) { snprintf(err, n, "'%s' is not a numeric address and port", addr); return -1; }
    bool loop;
    if (!aa_remote_private_addr(ai->ai_addr, &loop) && !allow_lan) {
        freeaddrinfo(ai);
        snprintf(err, n, "refusing to listen on %s: only loopback and Tailscale addresses are encrypted or private. "
                 "aer ai has no TLS of its own; pass --allow-lan only on a network you trust", host);
        return -1;
    }
    int fd = socket(ai->ai_family, SOCK_STREAM, 0), one = 1;
    if (fd < 0) { freeaddrinfo(ai); snprintf(err, n, "socket: %s", strerror(errno)); return -1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, ai->ai_addr, ai->ai_addrlen) || listen(fd, 16)) {
        snprintf(err, n, "cannot listen on %s: %s", addr, strerror(errno)); close(fd); freeaddrinfo(ai); return -1;
    }
    freeaddrinfo(ai);
    fcntl(fd, F_SETFD, FD_CLOEXEC); aa_set_nonblock(fd);
    snprintf(g_addr, sizeof g_addr, "%s", addr);
    return fd;
}

/* ---------- HTTP framing ---------- */
static const char *hdr(const char *h, size_t hn, const char *name, size_t *vlen) {
    size_t nl = strlen(name);
    for (const char *p = h; p < h + hn; ) {
        const char *e = memchr(p, '\n', (size_t)(h + hn - p)); if (!e) break;
        if ((size_t)(e - p) > nl + 1 && !strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1; while (v < e && (*v == ' ' || *v == '\t')) v++;
            const char *ve = e; if (ve > v && ve[-1] == '\r') ve--;
            *vlen = (size_t)(ve - v); return v;
        }
        p = e + 1;
    }
    return NULL;
}
long aa_http_complete(const char *p, size_t n) {
    size_t lim = n < MAX_HEAD ? n : MAX_HEAD;
    const char *e = NULL;
    for (size_t i = 3; i < lim; i++) if (p[i] == '\n' && p[i - 1] == '\r' && p[i - 2] == '\n' && p[i - 3] == '\r') { e = p + i + 1; break; }
    if (!e) return n >= MAX_HEAD ? -1 : 0;
    size_t hn = (size_t)(e - p), vl;
    if (hdr(p, hn, "Transfer-Encoding", &vl)) return -1; /* no chunked bodies */
    const char *cl = hdr(p, hn, "Content-Length", &vl);
    unsigned long len = 0;
    if (cl) { char t[24]; if (vl == 0 || vl >= sizeof t) return -1; memcpy(t, cl, vl); t[vl] = 0; char *x; len = strtoul(t, &x, 10); if (*x || len > MAX_BODY) return -1; }
    return n >= hn + len ? (long)(hn + len) : 0;
}
static void respond(aa_buf *r, int status, const char *type, const char *extra, const char *body, size_t n) {
    const char *st = status == 200 ? "OK" : status == 303 ? "See Other" : status == 400 ? "Bad Request" : status == 401 ? "Unauthorized" : status == 403 ? "Forbidden" :
                     status == 404 ? "Not Found" : status == 405 ? "Method Not Allowed" : status == 413 ? "Payload Too Large" : status == 429 ? "Too Many Requests" : "Error";
    aa_buf_printf(r, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\nCache-Control: no-store\r\n"
                  "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\nX-Frame-Options: DENY\r\n"
                  "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'\r\n%s\r\n",
                  status, st, type, n, extra ? extra : "");
    aa_buf_put(r, body, n);
}
void aa_http_json(aa_buf *r, int status, const char *json, size_t n) { respond(r, status, "application/json", NULL, json, n); }
static void json_err(aa_buf *r, int status, const char *code, const char *msg) {
    aa_buf b = {0}; aa_buf_printf(&b, "{\"ok\":false,\"error\":{\"code\":\"%s\",\"message\":", code); aa_json_escape(&b, msg, strlen(msg)); aa_buf_puts(&b, "}}");
    aa_http_json(r, status, b.p, b.n); aa_buf_free(&b);
}

/* ---------- pairing and devices ---------- */
static void hexrand(char *out, size_t bytes) { unsigned char b[64]; aa_random(b, bytes); for (size_t i = 0; i < bytes; i++) snprintf(out + 2 * i, 3, "%02x", b[i]); }
int aa_remote_new_code(aa_host *h, const char *name, const char *scopes, char code[16]) {
    static const char al[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"; /* no 0/O, 1/I/L */
    int64_t now = aa_host_now(h);
    int slot = 0;
    for (int i = 0; i < MAX_CODES; i++) { if (!g_codes[i].live || g_codes[i].exp <= now) { slot = i; break; } if (g_codes[i].exp < g_codes[slot].exp) slot = i; }
    unsigned char r[10]; aa_random(r, sizeof r);
    for (int i = 0, k = 0; i < 10; i++) { if (i == 5) code[k++] = '-'; code[k++] = al[r[i] % 31]; code[k] = 0; } /* 31^10 ≈ 2^49.5; bias negligible at this size */
    pcode *c = &g_codes[slot];
    snprintf(c->code, sizeof c->code, "%s", code);
    snprintf(c->name, sizeof c->name, "%s", name && *name ? name : "device");
    snprintf(c->scopes, sizeof c->scopes, "%s", scopes && *scopes ? scopes : "read,respond,work");
    c->exp = now + CODE_TTL_MS; c->live = true;
    return 0;
}
static bool scope_ok(const char *list) {
    char t[64]; snprintf(t, sizeof t, "%s", list);
    for (char *s = strtok(t, ","); s; s = strtok(NULL, ",")) if (strcmp(s, "read") && strcmp(s, "respond") && strcmp(s, "work")) return false;
    return true;
}
const char *aa_remote_addr(void) { return g_addr; }
bool aa_remote_scopes_valid(const char *s) { return s && *s && strlen(s) < 64 && scope_ok(s); }

/* exchanges a code for a device token; token returned once, only its digest is stored */
static int pair(aa_host *h, const char *code, const char *name, char tok[80], char did[40], char *why, size_t wn) {
    int64_t now = aa_host_now(h);
    if (now - g_fail_window > 60000) { g_fail_window = now; g_fails = 0; }
    if (g_fails >= 10) { snprintf(why, wn, "too many wrong codes; wait a minute"); return 429; }
    char norm[16]; size_t k = 0;
    for (const char *p = code ? code : ""; *p && k < 15; p++) { int c = toupper((unsigned char)*p); if (c == '-' || c == ' ') continue; norm[k++] = (char)c; if (k == 5) norm[k++] = '-'; }
    norm[k] = 0;
    pcode *hit = NULL;
    for (int i = 0; i < MAX_CODES; i++) if (g_codes[i].live && g_codes[i].exp > now && aa_ct_equal(g_codes[i].code, norm)) hit = &g_codes[i];
    if (!hit) { g_fails++; snprintf(why, wn, "that pairing code is wrong, used or expired"); return 403; }
    hit->live = false; /* single use, even if the rest fails */
    char t[65], c[33]; hexrand(t, 32); hexrand(c, 16); hexrand(did + 2, 6); did[0] = 'd'; did[1] = '_';
    snprintf(tok, 80, "aad_%s", t);
    char dg[65]; aa_sha256_hex(tok, strlen(tok), dg);
    aj *v = aj_new(AJ_OBJ);
    aj_set_str(v, "name", name && *name ? name : hit->name); aj_set_str(v, "token_digest", dg); aj_set_str(v, "csrf", c);
    aj_set_str(v, "scopes", hit->scopes); aj_set_num(v, "created", (double)now);
    if (aa_host_put(h, AC_COLL_DEVICES, did, v) || aa_host_sync(h)) { snprintf(why, wn, "could not store the device durably"); return 500; }
    return 200;
}
static const aj *device_for(aa_host *h, const char *tok, size_t tn, const char **id) {
    if (tn < 10 || tn > 100) return NULL;
    char t[101]; memcpy(t, tok, tn); t[tn] = 0;
    char dg[65]; aa_sha256_hex(t, tn, dg);
    aa_coll *ds = aa_host_coll(h, AC_COLL_DEVICES);
    for (size_t i = 0; i < ds->n; i++) if (aa_ct_equal(aj_str(ds->o[i].v, "token_digest", ""), dg)) { *id = ds->o[i].id; return ds->o[i].v; }
    return NULL;
}
static bool has_scope(const aj *dev, const char *s) {
    char t[64]; snprintf(t, sizeof t, "%s", aj_str(dev, "scopes", ""));
    for (char *x = strtok(t, ","); x; x = strtok(NULL, ",")) if (!strcmp(x, s)) return true;
    return false;
}
/* which commands a device may run: never host or device management; scopes for the rest */
static const char *remote_denies(const aj *dev, const char *cmd, const aj *args) {
    static const char *const local_only[] = { "host.stop", "device.pair_code", "device.list", "device.revoke", "grant.create", "grants.revoke", "sessions.discover", "sessions.import", "open.preview", NULL };
    for (int i = 0; local_only[i]; i++) if (!strcmp(cmd, local_only[i])) return "that command is available only on the host computer";
    const aa_cmd *c = aa_cmd_find(cmd);
    if (!c) return NULL; /* aa_host_call reports unknown commands */
    if (args && (aj_get(args, "remember_prefix") || aj_get(args, "remember_until"))) return "a paired device cannot create a reusable grant";
    if (!c->mutating) return has_scope(dev, "read") ? NULL : "this device may not read";
    if (!strcmp(c->name, "decision.resolve") || !strcmp(c->name, "question.answer")) return has_scope(dev, "respond") ? NULL : "this device may not answer requests";
    return has_scope(dev, "work") ? NULL : "this device may not start or change work";
}

/* ---------- request parsing ---------- */
typedef struct { char method[8]; char path[512]; const char *head; size_t hn; const char *body; size_t bn; } req_t;
static int parse(const char *p, size_t n, req_t *r) {
    memset(r, 0, sizeof *r);
    const char *sp = memchr(p, ' ', n < 16 ? n : 16); if (!sp) return -1;
    snprintf(r->method, sizeof r->method, "%.*s", (int)(sp - p), p);
    const char *ps = sp + 1, *pe = memchr(ps, ' ', (size_t)(p + n - ps)); if (!pe || pe - ps >= (long)sizeof r->path || pe == ps || *ps != '/') return -1;
    snprintf(r->path, sizeof r->path, "%.*s", (int)(pe - ps), ps);
    const char *hs = memchr(p, '\n', n); if (!hs) return -1; hs++;
    const char *he = NULL; for (const char *q = hs; q + 3 < p + n; q++) if (!memcmp(q, "\r\n\r\n", 4)) { he = q + 4; break; }
    if (!he && !memcmp(hs, "\r\n", 2)) he = hs + 2;
    if (!he) return -1;
    r->head = hs; r->hn = (size_t)(he - hs); r->body = he; r->bn = (size_t)(p + n - he);
    return 0;
}
/* Host header must name this listener (defeats DNS rebinding from a web page) */
static bool host_ok(const req_t *r) {
    size_t vl; const char *v = hdr(r->head, r->hn, "Host", &vl);
    if (!v) return false;
    if (vl == strlen(g_addr) && !memcmp(v, g_addr, vl)) return true;
    const char *port = strrchr(g_addr, ':');
    char lh[160]; snprintf(lh, sizeof lh, "localhost%s", port ? port : "");
    bool loop = !strncmp(g_addr, "127.", 4) || !strncmp(g_addr, "[::1]", 5);
    return loop && vl == strlen(lh) && !memcmp(v, lh, vl);
}
/* Browsers send Sec-Fetch-Site and Origin on form posts; when present they must name this origin. */
static bool same_origin(const req_t *r) {
    size_t vl; const char *v = hdr(r->head, r->hn, "Sec-Fetch-Site", &vl);
    if (v && !(vl == 11 && !strncasecmp(v, "same-origin", 11)) && !(vl == 4 && !strncasecmp(v, "none", 4))) return false;
    v = hdr(r->head, r->hn, "Origin", &vl);
    if (!v) return true;
    char o[200]; snprintf(o, sizeof o, "http://%s", g_addr);
    if (vl == strlen(o) && !memcmp(v, o, vl)) return true;
    const char *port = strrchr(g_addr, ':');
    snprintf(o, sizeof o, "http://localhost%s", port ? port : "");
    return (!strncmp(g_addr, "127.", 4) || !strncmp(g_addr, "[::1]", 5)) && vl == strlen(o) && !memcmp(v, o, vl);
}
static void url_decode(const char *s, size_t n, char *out, size_t on) {
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1 < on; i++) {
        if (s[i] == '+') out[k++] = ' ';
        else if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) { char h[3] = { s[i + 1], s[i + 2], 0 }; out[k++] = (char)strtol(h, NULL, 16); i += 2; }
        else out[k++] = s[i];
    }
    out[k] = 0;
}
static bool form(const req_t *r, const char *key, char *out, size_t on) {
    size_t kl = strlen(key);
    for (const char *p = r->body; p < r->body + r->bn; ) {
        const char *e = memchr(p, '&', (size_t)(r->body + r->bn - p)); if (!e) e = r->body + r->bn;
        const char *eq = memchr(p, '=', (size_t)(e - p));
        if (eq && (size_t)(eq - p) == kl && !memcmp(p, key, kl)) { url_decode(eq + 1, (size_t)(e - eq - 1), out, on); return true; }
        p = e + 1;
    }
    out[0] = 0; return false;
}

/* ---------- web companion (no JavaScript) ---------- */
static void esc(aa_buf *b, const char *s) {
    for (; s && *s; s++) switch (*s) {
        case '<': aa_buf_puts(b, "&lt;"); break; case '>': aa_buf_puts(b, "&gt;"); break; case '&': aa_buf_puts(b, "&amp;"); break;
        case '"': aa_buf_puts(b, "&quot;"); break; case '\'': aa_buf_puts(b, "&#39;"); break;
        default: aa_buf_putc(b, *s);
    }
}
static void page_head(aa_buf *b, const char *title, int refresh) {
    aa_buf_puts(b, "<!doctype html><html lang=en><head><meta charset=utf-8><meta name=viewport content=\"width=device-width,initial-scale=1\">");
    if (refresh) aa_buf_printf(b, "<meta http-equiv=refresh content=%d>", refresh);
    aa_buf_puts(b, "<title>"); esc(b, title); aa_buf_puts(b, " · aer ai</title><style>"
        /* aer design tokens: flat layers, hairlines, one accent, 4 px grid, no motion */
        ":root{--bg:#101114;--sf:#181A1F;--rs:#22242A;--bd:#343740;--tx:#F2F3F5;--mu:#9297A3;--ac:#FF3038;--at:#101114}"
        "@media(prefers-color-scheme:light){:root{--bg:#F8F9FA;--sf:#E9EAED;--rs:#FFFFFF;--bd:#D5D8DE;--tx:#17181C;--mu:#626873;--ac:#D52B27;--at:#FFFFFF}}"
        "*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--tx);font:15px/1.45 -apple-system,system-ui,sans-serif}"
        "header{background:var(--sf);height:44px;display:flex;align-items:center;gap:4px;padding:0 12px}"
        "header a{color:var(--mu);text-decoration:none;padding:2px 14px;border-radius:12px;background:var(--rs)}header a.cur{background:var(--ac);color:var(--at)}"
        "main{max-width:820px;padding:16px 16px 48px}h1{font-size:17px;margin:8px 0 4px}h2{font-size:13px;color:var(--mu);font-weight:400;margin:24px 0 8px}"
        ".m{color:var(--mu)}.card{background:var(--rs);border:1px solid var(--bd);border-radius:8px;padding:12px 16px;margin:8px 0;border-left:3px solid var(--ac)}"
        ".row{display:block;color:var(--tx);text-decoration:none;padding:8px 12px;border-radius:6px}.row:hover{background:var(--rs)}"
        "button,input,select,textarea{font:inherit;color:var(--tx);background:var(--rs);border:1px solid var(--bd);border-radius:6px;padding:8px 12px;min-height:44px}"
        "button.p{background:var(--ac);color:var(--at);border-color:var(--ac)}textarea{width:100%;min-height:88px}form.i{display:inline}"
        ".ev{margin:6px 0;white-space:pre-wrap;word-break:break-word}.u{background:var(--rs);border-radius:8px;padding:6px 12px;margin-left:20%}"
        "code{font:13px ui-monospace,Menlo,monospace;word-break:break-all}"
        "</style></head><body>");
}
static void nav(aa_buf *b, int cur, int waiting) {
    aa_buf_printf(b, "<header><a href=/ %s>Needs you%s", cur == 0 ? "class=cur" : "", waiting ? " " : "");
    if (waiting) aa_buf_printf(b, "%d", waiting);
    aa_buf_printf(b, "</a><a href=/sessions %s>Sessions</a><a href=/new %s>+</a></header><main>", cur == 1 ? "class=cur" : "", cur == 2 ? "class=cur" : "");
}
static aj *callj(aa_host *h, const aa_caller *c, const char *cmd, const char *args) {
    const char *e; aj *a = aj_parse(args, strlen(args), &e);
    aa_buf o = {0}; aa_host_call(h, c, cmd, a, &o); aj_free(a);
    aj *v = aj_parse(o.p ? o.p : "{}", o.n ? o.n : 2, &e); aa_buf_free(&o);
    return v;
}
static void hidden(aa_buf *b, const char *k, const char *v) { aa_buf_printf(b, "<input type=hidden name=%s value=\"", k); esc(b, v); aa_buf_puts(b, "\">"); }
static void web_inbox(aa_host *h, const aa_caller *c, const aj *dev, aa_buf *b) {
    aj *v = callj(h, c, "inbox", "{}");
    aj *ds = aj_get(v, "decisions");
    page_head(b, "Needs you", 0); nav(b, 0, ds ? (int)ds->len : 0);
    if (!ds || !ds->len) aa_buf_puts(b, "<p class=m>Nothing needs you. <a href=/ style=color:inherit>Refresh</a></p>");
    for (aj *d = ds ? ds->child : NULL; d; d = d->next) {
        bool q = !strcmp(aj_str(d, "kind", ""), "question");
        aa_buf_puts(b, "<div class=card><div class=m>"); esc(b, aj_str(d, "session_title", "")); aa_buf_puts(b, "</div><p><b>");
        if (q) esc(b, aj_str(d, "text", aj_str(d, "detail", "")));
        bool whole = true;
        if (!q) {
            aa_buf rq = {0}; whole = aa_dec_shown_request(d, &rq);
            const char *tab = memchr(rq.p ? rq.p : "", '\t', rq.n);
            aa_buf_puts(b, "Wants to "); if (tab) { aa_buf k = {0}; aa_buf_put(&k, rq.p, (size_t)(tab - rq.p)); esc(b, aa_buf_cstr(&k)); aa_buf_free(&k); }
            aa_buf_puts(b, "</b></p><p><code>"); esc(b, tab ? tab + 1 : ""); aa_buf_puts(b, "</code></p>");
            if (!tab) whole = false;
            const char *note = aj_str(d, "detail", "");
            if (*note) { aa_buf_puts(b, "<p class=m>The agent's note (not checked): "); esc(b, note); aa_buf_puts(b, "</p>"); }
            if (!whole) aa_buf_puts(b, "<p><b>Too long to show in full here. Review it on the host computer before allowing.</b></p>");
            aa_buf_free(&rq);
            aa_buf_puts(b, "<p><b>");
        }
        aa_buf_puts(b, "</b></p><p class=m>");
        if (!q) { aa_buf_puts(b, "in "); esc(b, aj_str(d, "cwd", "")); aa_buf_puts(b, " · on "); esc(b, aj_str(d, "host", "")); aa_buf_puts(b, " · requested by "); esc(b, aj_str(d, "requested_by", "")); }
        aa_buf_puts(b, "</p><form method=post action=/act>");
        hidden(b, "t", aj_str(dev, "csrf", "")); hidden(b, "id", aj_str(d, "id", ""));
        aa_buf_printf(b, "<input type=hidden name=rev value=%d>", AJ_INT(int, d, "revision", 1));
        if (q) {
            for (aj *ch = aj_get(d, "choices") ? aj_get(d, "choices")->child : NULL; ch; ch = ch->next) {
                const char *l = ch->t == AJ_STR ? ch->s : aj_str(ch, "label", "");
                aa_buf_puts(b, "<button name=text value=\""); esc(b, l); aa_buf_puts(b, "\">"); esc(b, l); aa_buf_puts(b, "</button> ");
            }
            aa_buf_puts(b, "<input name=answer placeholder=\"Or type an answer\" aria-label=Answer> <button name=a value=answer>Send answer</button>");
            aa_buf_puts(b, "<input type=hidden name=a value=answer>");
        } else aa_buf_printf(b, "%s<button name=a value=deny>Deny</button>", whole ? "<button class=p name=a value=allow>Allow once</button> " : "");
        aa_buf_puts(b, "</form></div>");
    }
    aj_free(v);
}
static void web_sessions(aa_host *h, const aa_caller *c, aa_buf *b) {
    aj *v = callj(h, c, "session.list", "{}");
    page_head(b, "Sessions", 0); nav(b, 1, 0);
    aj *ss = aj_get(v, "sessions");
    if (!ss || !ss->len) aa_buf_puts(b, "<p class=m>No sessions yet.</p>");
    for (aj *s = ss ? ss->child : NULL; s; s = s->next) {
        aa_buf_puts(b, "<a class=row href=\"/s/"); esc(b, aj_str(s, "id", "")); aa_buf_puts(b, "\">");
        esc(b, *aj_str(s, "title", "") ? aj_str(s, "title", "") : aj_str(s, "id", ""));
        aa_buf_puts(b, "<br><span class=m>"); esc(b, aj_str(s, "agent", "")); aa_buf_puts(b, " · "); esc(b, aj_str(s, "state", "")); aa_buf_puts(b, " · "); esc(b, aj_str(s, "host", ""));
        aa_buf_puts(b, "</span></a>");
    }
    aj_free(v);
}
static void web_session(aa_host *h, const aa_caller *c, const aj *dev, const char *sid, aa_buf *b, int *status) {
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); aa_json_escape(&a, sid, strlen(sid)); aa_buf_puts(&a, ",\"last_n\":200}");
    aj *v = callj(h, c, "session.read", a.p); aa_buf_free(&a);
    if (!aj_bool(v, "ok", false)) { aj_free(v); *status = 404; page_head(b, "Not found", 0); nav(b, 1, 0); aa_buf_puts(b, "<p>No such session.</p>"); return; }
    aj *s = aj_get(v, "session");
    const char *st = aj_str(s, "state", "");
    bool live = !strcmp(st, "running") || !strcmp(st, "starting") || !strcmp(st, "queued") || !strcmp(st, "completing");
    page_head(b, aj_str(s, "title", sid), live ? 5 : 0); nav(b, 1, 0);
    aa_buf_puts(b, "<h1>"); esc(b, aj_str(s, "title", sid)); aa_buf_puts(b, "</h1><p class=m>");
    esc(b, aj_str(s, "agent", "")); aa_buf_puts(b, " · "); esc(b, st); aa_buf_puts(b, " · "); esc(b, aj_str(s, "host", "")); aa_buf_puts(b, " · "); esc(b, aj_str(s, "cwd", ""));
    aa_buf_puts(b, "</p>");
    for (aj *e = aj_get(v, "events") ? aj_get(v, "events")->child : NULL; e; e = e->next) {
        const char *k = aj_str(e, "k", ""), *t = aj_str(e, "t", "");
        if (!strcmp(k, "user")) { aa_buf_puts(b, "<div class=\"ev u\">"); esc(b, t); aa_buf_puts(b, "</div>"); }
        else if (!strcmp(k, "text") || !strcmp(k, "result") || !strcmp(k, "question") || !strcmp(k, "status") || !strcmp(k, "error")) { aa_buf_printf(b, "<div class=\"ev%s\">", strcmp(k, "text") ? " m" : ""); esc(b, t); aa_buf_puts(b, "</div>"); }
        else if (!strcmp(k, "approval") || !strcmp(k, "tool")) { aa_buf_puts(b, "<div class=\"ev m\"><code>"); esc(b, aj_str(e, "op", "")); aa_buf_puts(b, "</code></div>"); }
        else if (!strcmp(k, "decision")) { aa_buf_puts(b, "<div class=\"ev m\">"); esc(b, aj_str(e, "outcome", "")); aa_buf_puts(b, "</div>"); }
    }
    aa_buf_puts(b, "<form method=post action=/act>"); hidden(b, "t", aj_str(dev, "csrf", "")); hidden(b, "sid", sid);
    aa_buf_puts(b, "<textarea name=text placeholder=\"Message the agent\" aria-label=Message></textarea><p><button class=p name=a value=send>Send</button>");
    if (live || !strncmp(st, "waiting_", 8)) aa_buf_puts(b, " <button name=a value=stop>Stop</button>");
    aa_buf_puts(b, " <a href=\"\" class=m>Refresh</a></p></form>");
    aj_free(v);
}
static void web_new(aa_host *h, const aa_caller *c, const aj *dev, aa_buf *b) {
    page_head(b, "New session", 0); nav(b, 2, 0);
    aa_buf_puts(b, "<h1>New session</h1><form method=post action=/act>"); hidden(b, "t", aj_str(dev, "csrf", ""));
    aa_buf_puts(b, "<p><label>Project<br><select name=cwd>");
    aj *p = callj(h, c, "projects.list", "{}");
    for (aj *x = aj_get(p, "projects") ? aj_get(p, "projects")->child : NULL; x; x = x->next) { aa_buf_puts(b, "<option value=\""); esc(b, aj_str(x, "path", "")); aa_buf_puts(b, "\">"); esc(b, aj_str(x, "path", "")); aa_buf_puts(b, "</option>"); }
    aj_free(p);
    aa_buf_puts(b, "</select></label></p><p><label>Agent<br><select name=agent>");
    aj *ag = callj(h, c, "agents.list", "{\"probe\":true}");
    for (aj *x = aj_get(ag, "agents") ? aj_get(ag, "agents")->child : NULL; x; x = x->next) if (!strcmp(aj_str(x, "status", ""), "ready")) { aa_buf_puts(b, "<option>"); esc(b, aj_str(x, "id", "")); aa_buf_puts(b, "</option>"); }
    aj_free(ag);
    aa_buf_puts(b, "</select></label></p><p><label>Mode<br><select name=mode><option value=plan>Plan</option><option value=ask selected>Ask first</option><option value=auto>Auto</option></select></label></p>"
                   "<p><textarea name=text placeholder=\"What should change?\" aria-label=Task></textarea></p><p><button class=p name=a value=open>Start</button></p></form>");
}

static void redirect(aa_buf *r, const char *to) {
    char ex[600]; snprintf(ex, sizeof ex, "Location: %s\r\n", to);
    respond(r, 303, "text/plain", ex, "", 0);
}
static void web_act(aa_host *h, const aa_caller *c, const aj *dev, const req_t *rq, aa_buf *r) {
    static char a[16], t[80], id[64], rev[16], text[8192], sid[64], cwd[1024], agent[64], mode[16], ans[4096];
    form(rq, "t", t, sizeof t); form(rq, "a", a, sizeof a);
    if (!aa_ct_equal(t, aj_str(dev, "csrf", "-"))) { respond(r, 403, "text/plain", NULL, "bad form token", 14); return; }
    form(rq, "id", id, sizeof id); form(rq, "rev", rev, sizeof rev); form(rq, "text", text, sizeof text); form(rq, "sid", sid, sizeof sid);
    form(rq, "cwd", cwd, sizeof cwd); form(rq, "agent", agent, sizeof agent); form(rq, "mode", mode, sizeof mode); form(rq, "answer", ans, sizeof ans);
    aa_buf j = {0}; const char *cmd = NULL; const char *back = "/";
    #define JS(k, v) do { aa_buf_puts(&j, "\"" k "\":"); aa_json_escape(&j, v, strlen(v)); } while (0)
    aa_buf_putc(&j, '{');
    if (!strcmp(a, "allow")) { /* the page offered Allow only for a request shown whole; re-check against the live record */
        aj *ib = callj(h, c, "inbox", "{}"); bool whole = false;
        for (aj *d = aj_get(ib, "decisions") ? aj_get(ib, "decisions")->child : NULL; d; d = d->next)
            if (!strcmp(aj_str(d, "id", ""), id)) { aa_buf sr = {0}; whole = aa_dec_shown_request(d, &sr); aa_buf_free(&sr); }
        aj_free(ib);
        if (!whole) { aa_buf_free(&j); respond(r, 409, "text/plain", NULL, "review this request on the host computer", 40); return; }
    }
    if (!strcmp(a, "allow") || !strcmp(a, "deny")) { cmd = "decision.resolve"; JS("decision_id", id); aa_buf_printf(&j, ",\"allow\":%s,\"revision\":%d", a[0] == 'a' ? "true" : "false", atoi(rev)); }
    else if (!strcmp(a, "answer")) { cmd = "question.answer"; JS("decision_id", id); aa_buf_putc(&j, ','); JS("text", *text ? text : ans); aa_buf_printf(&j, ",\"revision\":%d", atoi(rev)); }
    else if (!strcmp(a, "send")) { cmd = "session.send"; JS("session_id", sid); aa_buf_putc(&j, ','); JS("prompt", text); }
    else if (!strcmp(a, "stop")) { cmd = "session.stop"; JS("session_id", sid); }
    else if (!strcmp(a, "open")) { cmd = "session.open"; JS("cwd", cwd); aa_buf_putc(&j, ','); JS("agent", agent); aa_buf_putc(&j, ','); JS("mode", mode); aa_buf_putc(&j, ','); JS("prompt", text); }
    #undef JS
    aa_buf_putc(&j, '}');
    if (!cmd) { aa_buf_free(&j); respond(r, 400, "text/plain", NULL, "unknown action", 14); return; }
    const char *e; aj *args = aj_parse(j.p, j.n, &e); aa_buf_free(&j);
    const char *why = remote_denies(dev, cmd, args);
    aa_buf o = {0};
    if (!why) aa_host_call(h, c, cmd, args, &o);
    aj *res = why ? NULL : aj_parse(o.p ? o.p : "{}", o.n ? o.n : 2, &e);
    aj_free(args); aa_buf_free(&o);
    char loc[300];
    if (!why && res && aj_bool(res, "ok", false)) {
        if (!strcmp(a, "open")) { snprintf(loc, sizeof loc, "/s/%s", aj_str(aj_get(res, "session"), "id", "")); back = loc; }
        else if (*sid) { snprintf(loc, sizeof loc, "/s/%s", sid); back = loc; }
        aj_free(res); redirect(r, back); return;
    }
    aa_buf b = {0}; page_head(&b, "Not done", 0); nav(&b, -1, 0);
    aa_buf_puts(&b, "<div class=card><p><b>That did not happen.</b></p><p>");
    esc(&b, why ? why : aj_str(aj_get(res, "error"), "message", "unknown error"));
    aa_buf_puts(&b, "</p><p><a href=/ style=color:inherit>Back</a></p></div>");
    aj_free(res);
    respond(r, why ? 403 : 409, "text/html; charset=utf-8", NULL, b.p, b.n); aa_buf_free(&b);
}

/* ---------- entry ---------- */
int aa_remote_handle(aa_host *h, const char *raw, size_t n, aa_buf *resp, aa_remote_call *call) {
    req_t r;
    if (parse(raw, n, &r)) { respond(resp, 400, "text/plain", NULL, "bad request", 11); return 0; }
    if (!host_ok(&r)) { respond(resp, 403, "text/plain", NULL, "wrong Host", 10); return 0; }
    bool post = !strcmp(r.method, "POST"), get = !strcmp(r.method, "GET");
    if (!post && !get) { respond(resp, 405, "text/plain", NULL, "method not allowed", 18); return 0; }

    /* JSON API for native companions */
    if (!strcmp(r.path, "/api/pair") && post) {
        const char *e; aj *b = aj_parse(r.body, r.bn, &e);
        char tok[80], did[40] = { 0 }, why[160];
        int st = b ? pair(h, aj_str(b, "code", ""), aj_str(b, "name", ""), tok, did, why, sizeof why) : 400;
        aj_free(b);
        if (st != 200) { json_err(resp, st, st == 429 ? "unavailable" : st == 403 ? "permission_denied" : "invalid_argument", st == 400 ? "body must be JSON {code, name}" : why); return 0; }
        char out[300]; int k = snprintf(out, sizeof out, "{\"ok\":true,\"token\":\"%s\",\"device_id\":\"%s\"}", tok, did);
        aa_http_json(resp, 200, out, (size_t)k);
        return 0;
    }
    bool api = !strncmp(r.path, "/api/", 5);
    size_t al; const char *auth = hdr(r.head, r.hn, "Authorization", &al), *tok = NULL; size_t tn = 0;
    if (api) { if (auth && al > 7 && !strncasecmp(auth, "Bearer ", 7)) { tok = auth + 7; tn = al - 7; } } /* the API never accepts the browser cookie */
    else {
        const char *ck = hdr(r.head, r.hn, "Cookie", &al);
        for (const char *p = ck; p && p < ck + al; ) {
            while (p < ck + al && (*p == ' ' || *p == ';')) p++;
            const char *e = memchr(p, ';', (size_t)(ck + al - p)); if (!e) e = ck + al;
            if (e - p >= 4 && !memcmp(p, "aad=", 4)) { if (tok || tn) { tok = NULL; tn = 1; break; } tok = p + 4; tn = (size_t)(e - p - 4); } /* two aad cookies (one tossed by a page on another port of this host): trust neither */
            p = e;
        }
        if (!tok) tn = 0;
    }
    const char *did = NULL;
    const aj *dev = tok ? device_for(h, tok, tn, &did) : NULL;
    aa_caller c = { .kind = api ? "mobile" : "web", .client_id = did, .principal = "local-user", .org = "" };
    if (!strcmp(r.path, "/api/call") && post) {
        if (!dev) { json_err(resp, 401, "permission_denied", "pair this device first"); return 0; }
        const char *e; aj *b = aj_parse(r.body, r.bn, &e);
        const char *cmd = aj_str(b, "cmd", "");
        aj *args = aj_clone(aj_get(b, "args")); if (!args) args = aj_new(AJ_OBJ);
        if (args->t != AJ_OBJ) { aj_free(b); aj_free(args); json_err(resp, 400, "invalid_argument", "args must be an object"); return 0; }
        for (aj *x = args->child, *nx; x; x = nx) { nx = x->next; if (x->key[0] == '_') aj_del(args, x->key); } /* transport-internal keys are ours */
        const char *why = remote_denies(dev, cmd, args);
        if (why) { aj_free(b); aj_free(args); json_err(resp, 403, "permission_denied", why); return 0; }
        double tmo = aj_num(b, "timeout_s", aj_num(args, "timeout_s", 60)); if (tmo < 0) tmo = 0; if (tmo > 300) tmo = 300;
        aj_set_num(args, "_deadline", (double)(aa_host_now(h) + (int64_t)(tmo * 1000)));
        aa_buf o = {0};
        int rc = aa_host_call(h, &c, cmd, args, &o);
        if (rc == AA_RC_PENDING) {
            snprintf(call->cmd, sizeof call->cmd, "%s", cmd); call->args = args;
            snprintf(call->device, sizeof call->device, "%s", did); snprintf(call->kind, sizeof call->kind, "mobile");
            aj_free(b); aa_buf_free(&o); return AA_RC_PENDING;
        }
        aa_http_json(resp, 200, o.p ? o.p : "{}", o.n ? o.n : 2);
        aj_free(b); aj_free(args); aa_buf_free(&o);
        return 0;
    }
    if (api) { json_err(resp, 404, "not_found", "unknown endpoint"); return 0; }

    /* F074 shared pages: a read-only link, no pairing; served sandboxed (no scripts, no connections) */
    if (!strncmp(r.path, "/p/", 3) && strlen(r.path) >= 35 && strlen(r.path) < 80) {
        char tk[33]; memcpy(tk, r.path + 3, 32); tk[32] = 0; const char *rest = r.path + 35;
        aa_caller lc = { .kind = "link", .client_id = "link", .principal = "link", .org = "" };
        aj *args = aj_new(AJ_OBJ); aj_set_str(args, "token", tk);
        aa_buf o = {0};
        if (post && !strcmp(rest, "/feedback")) {
            if (!same_origin(&r)) { aj_free(args); respond(resp, 403, "text/plain", NULL, "cross-site request refused", 26); return 0; }
            char t[2048]; form(&r, "text", t, sizeof t); aj_set_str(args, "text", t);
            aa_host_call(h, &lc, "pages.feedback", args, &o); aj_free(args);
            const char *e; aj *res = aj_parse(o.p ? o.p : "{}", o.n ? o.n : 2, &e); bool okf = aj_bool(res, "ok", false); aj_free(res); aa_buf_free(&o);
            if (!okf) { respond(resp, 404, "text/plain", NULL, "not found", 9); return 0; }
            char ex[120]; snprintf(ex, sizeof ex, "Location: /p/%s\r\n", tk); respond(resp, 303, "text/plain", ex, "", 0); return 0;
        }
        if (!get || *rest) { aj_free(args); respond(resp, 404, "text/plain", NULL, "not found", 9); return 0; }
        aa_host_call(h, &lc, "pages.view", args, &o); aj_free(args);
        const char *e; aj *res = aj_parse(o.p ? o.p : "{}", o.n ? o.n : 2, &e); aa_buf_free(&o);
        if (!aj_bool(res, "ok", false)) { aj_free(res); respond(resp, 404, "text/plain", NULL, "This link does not exist or was revoked.", 40); return 0; }
        aa_buf b = {0};
        aa_buf_puts(&b, "<!doctype html><html lang=en><meta charset=utf-8><meta name=viewport content=\"width=device-width\"><title>"); esc(&b, aj_str(res, "title", ""));
        aa_buf_puts(&b, "</title><style>body{font:15px/1.5 ui-monospace,Menlo,monospace;max-width:760px;margin:32px auto;padding:0 16px;background:#0d0f12;color:#d8dee6}table{border-collapse:collapse}td{border:1px solid #333;padding:4px 8px}pre{white-space:pre-wrap;background:#15181d;padding:8px}textarea{width:100%;min-height:80px;background:#15181d;color:inherit}</style><main><h1>");
        esc(&b, aj_str(res, "title", "")); aa_buf_puts(&b, "</h1>"); aa_buf_puts(&b, aj_str(res, "html", "")); /* escaped by pages.view */
        aa_buf_printf(&b, "<hr><form method=post action=/p/%s/feedback><p><label>Feedback for the agent<br><textarea name=text maxlength=2000 required></textarea></label></p><p><button>Send</button></p></form></main></html>", tk);
        aj_free(res);
        respond(resp, 200, "text/html; charset=utf-8", "Content-Security-Policy: sandbox allow-forms\r\n", b.p, b.n); aa_buf_free(&b);
        return 0;
    }

    /* web companion: state-changing requests must come from our own pages */
    if (post && !same_origin(&r)) { respond(resp, 403, "text/plain", NULL, "cross-site request refused", 26); return 0; }
    aa_buf b = {0};
    if (!strcmp(r.path, "/pair") && post) {
        char code[32], name[64], tk[80], id[40] = { 0 }, why[160];
        form(&r, "code", code, sizeof code); form(&r, "name", name, sizeof name);
        int st = pair(h, code, *name ? name : "browser", tk, id, why, sizeof why);
        if (st == 200) { char ex[200]; snprintf(ex, sizeof ex, "Location: /\r\nSet-Cookie: aad=%s; HttpOnly; SameSite=Strict; Path=/; Max-Age=31536000\r\n", tk); respond(resp, 303, "text/plain", ex, "", 0); return 0; }
        page_head(&b, "Pair", 0); aa_buf_puts(&b, "<main><div class=card><p>"); esc(&b, why); aa_buf_puts(&b, "</p><p><a href=/ style=color:inherit>Try again</a></p></div>");
        respond(resp, st, "text/html; charset=utf-8", NULL, b.p, b.n); aa_buf_free(&b); return 0;
    }
    if (!dev) {
        page_head(&b, "Pair this device", 0);
        aa_buf_puts(&b, "<main><h1>Pair this device</h1><p class=m>On the computer running aer ai, run <code>aer-ai devices pair</code> and type the code it shows. "
                        "The code works once, for 10 minutes.</p><form method=post action=/pair><p><input name=code autocomplete=one-time-code placeholder=XXXXX-XXXXX aria-label=\"Pairing code\" required></p>"
                        "<p><input name=name placeholder=\"Name for this device\" aria-label=\"Device name\"></p><p><button class=p>Pair</button></p></form>");
        respond(resp, 200, "text/html; charset=utf-8", NULL, b.p, b.n); aa_buf_free(&b); return 0;
    }
    int status = 200;
    if (post && !strcmp(r.path, "/act")) { web_act(h, &c, dev, &r, resp); return 0; }
    if (post && !strcmp(r.path, "/forget")) {
        char t[80]; form(&r, "t", t, sizeof t);
        if (!aa_ct_equal(t, aj_str(dev, "csrf", "-"))) { respond(resp, 403, "text/plain", NULL, "bad form token", 14); return 0; }
        aa_host_del(h, AC_COLL_DEVICES, did); aa_host_sync(h);
        respond(resp, 303, "text/plain", "Location: /\r\nSet-Cookie: aad=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0\r\n", "", 0); return 0;
    }
    if (!get) { respond(resp, 405, "text/plain", NULL, "method not allowed", 18); return 0; }
    if (!has_scope(dev, "read")) { respond(resp, 403, "text/plain", NULL, "this device may not read", 24); return 0; }
    if (!strcmp(r.path, "/")) web_inbox(h, &c, dev, &b);
    else if (!strcmp(r.path, "/sessions")) web_sessions(h, &c, &b);
    else if (!strcmp(r.path, "/new")) web_new(h, &c, dev, &b);
    else if (!strncmp(r.path, "/s/", 3) && strlen(r.path) < 64 && !strpbrk(r.path + 3, "/?%")) web_session(h, &c, dev, r.path + 3, &b, &status);
    else { status = 404; page_head(&b, "Not found", 0); nav(&b, -1, 0); aa_buf_puts(&b, "<p>Not found.</p>"); }
    aa_buf_puts(&b, "<form method=post action=/forget style=margin-top:48px>"); hidden(&b, "t", aj_str(dev, "csrf", ""));
    aa_buf_puts(&b, "<button>Forget this device</button></form></main></body></html>");
    respond(resp, status, "text/html; charset=utf-8", NULL, b.p, b.n); aa_buf_free(&b);
    return 0;
}
