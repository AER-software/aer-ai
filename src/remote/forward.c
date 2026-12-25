/* F055 forwarding a held port to a paired phone.
 *
 * Each forward is its own listener on the device listener's address, at a port of its own, so the
 * forwarded app never shares an origin with the companion pages (its scripts cannot read them or use
 * their form tokens). A browser proves it was given the link: GET /__aer/<token> sets a cookie for that
 * port and redirects to /; every later request must carry it. Every request head is rewritten before
 * one byte reaches the app: aer's own cookies are removed (the app never sees a device token), Host
 * names the local port, and Connection: close keeps one request per connection so the next one is
 * checked again (a websocket upgrade keeps its connection and is relayed as it is). Response heads lose
 * any Set-Cookie for aer's own names. Forwards end with the claim, after 8 hours, or when the host stops. */
#include "remote/forward.h"
#include "core/json.h"
#include "platform/digest.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define FW_MAX 8
#define FC_MAX 64
#define HEAD_MAX 16384
#define BUF_MAX (1 << 20)
#define HEAD_MS 10000
#define LIFE_MS (8LL * 3600 * 1000)

typedef struct { int lfd, target, lport; char tok[33], dev[48]; int64_t until; } fw_t;
/* a connection: one request head, its declared body, then nothing more from the client unless the app
 * answered 101 to a websocket upgrade (raw both ways after that) */
typedef struct { int c, u, fw; bool fresh, connecting, upg, raw, resp_head, c_eof, u_eof; long long body_left; aa_buf in, c2u, u2c, rh; int64_t since; } fc_t;
static fw_t g_fw[FW_MAX];
static fc_t g_fc[FC_MAX];
static int g_dev = -1;
static aa_fwd_ok_fn g_ok;

static int64_t mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void nb(int fd) { int fl = fcntl(fd, F_GETFL); if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK); fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}
static void fc_close(fc_t *x) {
    if (x->c >= 0) close(x->c);
    if (x->u >= 0) close(x->u);
    aa_buf_free(&x->in); aa_buf_free(&x->c2u); aa_buf_free(&x->u2c); aa_buf_free(&x->rh);
    memset(x, 0, sizeof *x); x->c = x->u = -1;
}
static void fw_close(int i) {
    for (int k = 0; k < FC_MAX; k++) if (g_fc[k].c >= 0 && g_fc[k].fw == i) fc_close(&g_fc[k]);
    if (g_fw[i].lfd >= 0) close(g_fw[i].lfd);
    memset(&g_fw[i], 0, sizeof g_fw[i]); g_fw[i].lfd = -1;
}
static void init_once(void) {
    static bool done; if (done) return; done = true;
    for (int i = 0; i < FW_MAX; i++) g_fw[i].lfd = -1;
    for (int i = 0; i < FC_MAX; i++) { g_fc[i].c = g_fc[i].u = -1; }
}
void aa_fwd_set_listener(int dev_fd, aa_fwd_ok_fn ok) { init_once(); g_dev = dev_fd; g_ok = ok; }
void aa_fwd_close_target(int target) { init_once(); for (int i = 0; i < FW_MAX; i++) if (g_fw[i].lfd >= 0 && g_fw[i].target == target) fw_close(i); }
void aa_fwd_shutdown(void) { init_once(); for (int i = 0; i < FW_MAX; i++) if (g_fw[i].lfd >= 0) fw_close(i); g_dev = -1; }

int aa_fwd_open(int target, const char *device, char *url, size_t un, aa_buf *err) {
    init_once();
    if (!device) device = "";
    if (g_dev < 0) { aa_buf_printf(err, "no device listener: start the host with --listen to reach phones"); return -1; }
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    if (getsockname(g_dev, (struct sockaddr *)&ss, &sl)) { aa_buf_printf(err, "device listener address unknown"); return -1; }
    int slot = -1;
    for (int i = 0; i < FW_MAX; i++) if (g_fw[i].lfd >= 0 && g_fw[i].target == target && !strcmp(g_fw[i].dev, device) && g_fw[i].until > mono()) slot = i; /* one forward per port and device; its link again */
    if (slot < 0) {
        for (int i = 0; i < FW_MAX && slot < 0; i++) if (g_fw[i].lfd < 0) slot = i;
        if (slot < 0) { aa_buf_printf(err, "%d forwards are open already; release a port first", FW_MAX); return -1; }
        int fd = socket(ss.ss_family, SOCK_STREAM, 0);
        if (fd < 0) { aa_buf_printf(err, "socket: %s", strerror(errno)); return -1; }
        int one = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (ss.ss_family == AF_INET) ((struct sockaddr_in *)&ss)->sin_port = 0; else ((struct sockaddr_in6 *)&ss)->sin6_port = 0; /* same address, a port of its own */
        if (bind(fd, (struct sockaddr *)&ss, sl) || listen(fd, 16)) { aa_buf_printf(err, "could not listen for the forward: %s", strerror(errno)); close(fd); return -1; }
        nb(fd);
        sl = sizeof ss; getsockname(fd, (struct sockaddr *)&ss, &sl);
        unsigned char rb[16]; if (aa_random(rb, sizeof rb)) { close(fd); aa_buf_printf(err, "no randomness"); return -1; }
        for (int k = 0; k < 16; k++) snprintf(g_fw[slot].tok + 2 * k, 3, "%02x", rb[k]);
        snprintf(g_fw[slot].dev, sizeof g_fw[slot].dev, "%s", device);
        g_fw[slot].lfd = fd; g_fw[slot].target = target; g_fw[slot].until = mono() + LIFE_MS;
        g_fw[slot].lport = ntohs(ss.ss_family == AF_INET ? ((struct sockaddr_in *)&ss)->sin_port : ((struct sockaddr_in6 *)&ss)->sin6_port);
    } else { sl = sizeof ss; getsockname(g_fw[slot].lfd, (struct sockaddr *)&ss, &sl); }
    char host[INET6_ADDRSTRLEN] = "";
    if (ss.ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, host, sizeof host);
    else inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, host, sizeof host);
    snprintf(url, un, ss.ss_family == AF_INET6 ? "http://[%s]:%d/__aer/%s" : "http://%s:%d/__aer/%s", host, g_fw[slot].lport, g_fw[slot].tok);
    return g_fw[slot].lport;
}

static bool ct_eq(const char *a, const char *b, size_t n) { unsigned char d = 0; for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]); return d == 0; }
static void deny(fc_t *x, int code, const char *why) {
    const char *t = code == 403 ? "Forbidden" : code == 411 ? "Length Required" : code == 502 ? "Bad Gateway" : "Bad Request";
    x->u2c.n = 0;
    aa_buf_printf(&x->u2c, "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s", code, t, strlen(why), why);
    x->u_eof = true; x->resp_head = false; x->raw = false; x->body_left = 0;
    if (x->u >= 0) { close(x->u); x->u = -1; }
}
/* a line as the browser reads it too: no CR except the one before its LF, no NUL or other control but tab */
static bool line_ok(const char *q, size_t n) { if (n && q[n - 1] == '\r') n--; for (size_t i = 0; i < n; i++) { unsigned char c = (unsigned char)q[i]; if ((c < 0x20 && c != '\t') || c == 0x7f) return false; } return true; }
static bool name_ok(const char *q, size_t n) { for (size_t i = 0; i < n; i++) { unsigned char c = (unsigned char)q[i]; if (!(isalnum(c) || strchr("!#$%&'*+-.^_`|~", c)) || !c) return false; } return true; } /* RFC 9110 token */
static bool aer_cookie(const char *name, size_t n) { return n >= 3 && (!strncmp(name, "aad", 3) || !strncmp(name, "aaf", 3)); }
static bool sp(char ch) { return ch == ' ' || ch == '\t'; }
/* a comma-separated header value holds tok (case ignored, spaces and tabs trimmed) */
static bool has_token(const char *v, size_t vn, const char *tok) {
    size_t tl = strlen(tok);
    for (const char *p = v, *e = v + vn; p < e; ) {
        const char *c = memchr(p, ',', (size_t)(e - p)); if (!c) c = e;
        const char *a = p, *b = c; while (a < b && sp(*a)) a++; while (b > a && sp(b[-1])) b--;
        if ((size_t)(b - a) == tl && !strncasecmp(a, tok, tl)) return true;
        p = c + 1;
    }
    return false;
}
/* the request head: check the link or cookie, then rewrite it for the app */
static void on_head(fc_t *x, size_t hlen) {
    fw_t *f = &g_fw[x->fw]; const char *p = x->in.p;
    const char *le = memchr(p, '\n', hlen); if (!le) { deny(x, 400, "bad request"); return; }
    const char *sp1 = memchr(p, ' ', (size_t)(le - p)), *sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(le - sp1 - 1)) : NULL;
    if (!sp1 || !sp2 || !line_ok(p, (size_t)(le - p))) { deny(x, 400, "bad request"); return; }
    const char *path = sp1 + 1; size_t pl = (size_t)(sp2 - path);
    if (pl >= 39 && !memcmp(path, "/__aer/", 7) && ct_eq(path + 7, f->tok, 32) && (pl == 39 || path[39] == '?' || path[39] == '/')) {
        aa_buf_printf(&x->u2c, "HTTP/1.1 302 Found\r\nLocation: /\r\nSet-Cookie: aaf%d=%s; HttpOnly; SameSite=Lax; Path=/\r\nCache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", f->lport, f->tok);
        x->u_eof = true; return;
    }
    char want[24]; int wn = snprintf(want, sizeof want, "aaf%d=", f->lport);
    bool authed = false, conn_up = false, ws = false, chunked = false, bad = false; long long clen = -1;
    aa_buf h = {0}, up = {0}; aa_buf_put(&h, p, (size_t)(le - p + 1)); /* request line as sent */
    for (const char *q = le + 1; q < p + hlen; ) {
        const char *e = memchr(q, '\n', (size_t)(p + hlen - q)); if (!e) break;
        size_t ln = (size_t)(e - q); if (ln && q[ln - 1] == '\r') ln--;
        if (!ln) break;
        const char *colon = memchr(q, ':', ln); size_t kn = colon ? (size_t)(colon - q) : ln;
        const char *v = colon ? colon + 1 : q + ln; while (v < q + ln && sp(*v)) v++;
        size_t vn = (size_t)(q + ln - v); while (vn && sp(v[vn - 1])) vn--;
        if (!colon || !kn || !line_ok(q, ln) || !name_ok(q, kn)) { bad = true; break; } /* no folded, spaced or control-bearing lines: one reading for us and the app */
        if (kn == 6 && !strncasecmp(q, "Cookie", 6)) { /* keep the app's own cookies, drop aer's */
            aa_buf ck = {0};
            for (const char *c = v; c < v + vn; ) {
                while (c < v + vn && (sp(*c) || *c == ';')) c++;
                if (c >= v + vn) break;
                const char *ce = memchr(c, ';', (size_t)(v + vn - c)); if (!ce) ce = v + vn;
                const char *cb = ce; while (cb > c && sp(cb[-1])) cb--;
                if ((size_t)(cb - c) == (size_t)wn + 32 && !memcmp(c, want, (size_t)wn) && ct_eq(c + wn, f->tok, 32)) authed = true;
                const char *eq = memchr(c, '=', (size_t)(cb - c)); const char *ne = eq ? eq : cb; while (ne > c && sp(ne[-1])) ne--;
                if (cb > c && !aer_cookie(c, (size_t)(ne - c))) { if (ck.n) aa_buf_puts(&ck, "; "); aa_buf_put(&ck, c, (size_t)(cb - c)); }
                c = ce;
            }
            if (ck.n) { aa_buf_puts(&h, "Cookie: "); aa_buf_put(&h, ck.p, ck.n); aa_buf_puts(&h, "\r\n"); }
            aa_buf_free(&ck);
        } else if (kn == 4 && !strncasecmp(q, "Host", 4)) aa_buf_printf(&h, "Host: 127.0.0.1:%d\r\n", f->target);
        else if (kn == 10 && !strncasecmp(q, "Connection", 10)) { if (has_token(v, vn, "upgrade")) conn_up = true; }
        else if (kn == 10 && !strncasecmp(q, "Keep-Alive", 10)) {}
        else if (kn == 7 && !strncasecmp(q, "Upgrade", 7)) { if (has_token(v, vn, "websocket")) ws = true; aa_buf_put(&up, q, ln); aa_buf_puts(&up, "\r\n"); }
        else if (kn == 17 && !strncasecmp(q, "Transfer-Encoding", 17)) chunked = true;
        else {
            if (kn == 14 && !strncasecmp(q, "Content-Length", 14)) {
                long long n = 0; bool dig = vn > 0 && vn < 12;
                for (size_t i = 0; dig && i < vn; i++) { if (v[i] < '0' || v[i] > '9') dig = false; else n = n * 10 + (v[i] - '0'); }
                if (!dig || (clen >= 0 && clen != n)) bad = true; else clen = n;
            }
            aa_buf_put(&h, q, ln); aa_buf_puts(&h, "\r\n");
        }
        q = e + 1;
    }
    if (bad) { aa_buf_free(&h); aa_buf_free(&up); deny(x, 400, "bad request"); return; }
    if (!authed) { aa_buf_free(&h); aa_buf_free(&up); deny(x, 403, "Open this forward from the aer ai app; the link is only for the device it was made for."); return; }
    if (chunked) { aa_buf_free(&h); aa_buf_free(&up); deny(x, 411, "A request body needs a Content-Length here."); return; } /* one request per connection: its end must be known */
    if (!g_ok || !g_ok(f->target, true, f->dev)) { aa_buf_free(&h); aa_buf_free(&up); deny(x, 403, "That port is no longer held by aer, nothing listens on it, or this device was removed."); return; }
    x->upg = conn_up && ws;
    if (x->upg) { aa_buf_put(&h, up.p, up.n); aa_buf_puts(&h, "Connection: Upgrade\r\n\r\n"); } else aa_buf_puts(&h, "Connection: close\r\n\r\n");
    aa_buf_free(&up);
    int u = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a4; memset(&a4, 0, sizeof a4); a4.sin_family = AF_INET; a4.sin_port = htons((uint16_t)f->target); a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (u >= 0) nb(u); /* never wait in the host loop: the connection completes on POLLOUT */
    int cr = u >= 0 ? connect(u, (struct sockaddr *)&a4, sizeof a4) : -1;
    if (u < 0 || (cr && errno != EINPROGRESS)) { if (u >= 0) close(u); aa_buf_free(&h); deny(x, 502, "The app on that port is not answering."); return; }
    x->u = u; x->connecting = cr != 0; x->since = mono(); x->fresh = false; x->resp_head = true;
    aa_buf_put(&x->c2u, h.p, h.n); aa_buf_free(&h);
    x->body_left = clen > 0 ? clen : 0;
    size_t extra = x->in.n - hlen, take = (long long)extra < x->body_left ? extra : (size_t)x->body_left;
    if (take) { aa_buf_put(&x->c2u, x->in.p + hlen, take); x->body_left -= (long long)take; } /* bytes past the body are not relayed */
    x->in.n = 0;
}
/* the app's response heads: aer's cookie names and its connection headers are removed; the final one says Connection: close
 * unless it switches a websocket the browser asked for. Interim 1xx heads are filtered the same way. */
static void on_resp(fc_t *x, const char *b, size_t n) {
    if (!x->resp_head) { aa_buf_put(&x->u2c, b, n); return; }
    aa_buf_put(&x->rh, b, n);
    while (x->resp_head) {
        const char *he = NULL; for (size_t i = 0; i + 3 < x->rh.n; i++) if (!memcmp(x->rh.p + i, "\r\n\r\n", 4)) { he = x->rh.p + i + 4; break; }
        if (!he) { if (x->rh.n > HEAD_MAX) { x->rh.n = 0; deny(x, 502, "The app's response head is too large."); } return; } /* fail closed */
        int code = 0; if (sscanf(x->rh.p, "HTTP/1.%*d %d", &code) != 1) { x->rh.n = 0; deny(x, 502, "The app did not answer in HTTP/1."); return; }
        bool sw = code == 101;
        if (sw && !x->upg) { x->rh.n = 0; deny(x, 502, "The app switched protocols without being asked."); return; }
        bool interim = code >= 100 && code < 200 && !sw;
        const char *le = memchr(x->rh.p, '\n', (size_t)(he - x->rh.p));
        if (!line_ok(x->rh.p, (size_t)(le - x->rh.p))) { x->rh.n = 0; x->u2c.n = 0; deny(x, 502, "The app sent a malformed status line."); return; }
        aa_buf_put(&x->u2c, x->rh.p, (size_t)(le - x->rh.p + 1));
        for (const char *q = le + 1; q < he; ) {
            const char *e = memchr(q, '\n', (size_t)(he - q)); if (!e) break;
            size_t ln = (size_t)(e - q); if (ln && q[ln - 1] == '\r') ln--;
            if (!ln) break;
            const char *colon = memchr(q, ':', ln); size_t kn = colon ? (size_t)(colon - q) : ln;
            if (!colon || !kn || !line_ok(q, ln) || !name_ok(q, kn)) { x->rh.n = 0; x->u2c.n = 0; deny(x, 502, "The app sent a malformed response header."); return; } /* one reading for us and the browser */
            bool drop = false;
            if (kn == 10 && !strncasecmp(q, "Set-Cookie", 10)) { /* a nameless cookie ("=aad=x") comes back to the host as "aad=x": dropped too */
                const char *v = colon + 1; while (v < q + ln && sp(*v)) v++;
                size_t rl = v < q + ln ? (size_t)(q + ln - v) : 0;
                const char *eq = rl ? memchr(v, '=', rl) : NULL; const char *ne = eq ? eq : v; while (ne > v && sp(ne[-1])) ne--;
                if (!eq || ne == v || aer_cookie(v, (size_t)(ne - v))) drop = true;
            }
            if (!sw && ((kn == 10 && !strncasecmp(q, "Connection", 10)) || (kn == 10 && !strncasecmp(q, "Keep-Alive", 10)))) drop = true;
            if (!drop) { aa_buf_put(&x->u2c, q, ln); aa_buf_puts(&x->u2c, "\r\n"); }
            q = e + 1;
        }
        aa_buf_puts(&x->u2c, interim || sw ? "\r\n" : "Connection: close\r\n\r\n");
        size_t used = (size_t)(he - x->rh.p);
        memmove(x->rh.p, x->rh.p + used, x->rh.n - used); x->rh.n -= used;
        if (!interim) { x->resp_head = false; if (sw) x->raw = true; aa_buf_put(&x->u2c, x->rh.p, x->rh.n); x->rh.n = 0; }
    }
}

int aa_fwd_pollfds(struct pollfd *pf, int max, int *timeout_ms) {
    init_once();
    int n = 0; int64_t now = mono();
    for (int i = 0; i < FW_MAX; i++) {
        if (g_fw[i].lfd < 0) continue;
        if (g_fw[i].until <= now || (g_ok && !g_ok(g_fw[i].target, false, g_fw[i].dev))) { fw_close(i); continue; } /* expired, the claim released, or the device removed */
        if (n < max) pf[n++] = (struct pollfd){ g_fw[i].lfd, POLLIN, 0 };
    }
    for (int i = 0; i < FC_MAX; i++) {
        fc_t *x = &g_fc[i]; if (x->c < 0) continue;
        if ((x->fresh || x->connecting) && now - x->since > HEAD_MS) { fc_close(x); continue; }
        if (x->u_eof && !x->u2c.n) { fc_close(x); continue; }
        short ce = (short)((!x->c_eof && x->c2u.n < BUF_MAX && x->in.n < HEAD_MAX + 1) ? POLLIN : 0); if (x->u2c.n) ce |= POLLOUT;
        if (n < max) pf[n++] = (struct pollfd){ x->c, ce, 0 };
        if (x->u >= 0 && n < max) { short ue = (short)((!x->u_eof && !x->connecting && x->u2c.n < BUF_MAX) ? POLLIN : 0); if (x->c2u.n || x->connecting) ue |= POLLOUT; pf[n++] = (struct pollfd){ x->u, ue, 0 }; }
        if ((x->fresh || x->connecting) && (*timeout_ms < 0 || *timeout_ms > 1000)) *timeout_ms = 1000;
    }
    for (int i = 0; i < FW_MAX; i++) if (g_fw[i].lfd >= 0 && (*timeout_ms < 0 || *timeout_ms > 5000)) *timeout_ms = 5000; /* expiry and revocation checks */
    return n;
}
static short rev_of(const struct pollfd *pf, int n, int fd) { for (int i = 0; i < n; i++) if (pf[i].fd == fd) return pf[i].revents; return 0; }
void aa_fwd_process(struct pollfd *pf, int n) {
    for (int i = 0; i < FW_MAX; i++) {
        if (g_fw[i].lfd < 0 || !(rev_of(pf, n, g_fw[i].lfd) & POLLIN)) continue;
        for (;;) {
            int c = accept(g_fw[i].lfd, NULL, NULL); if (c < 0) break;
            int k = -1; for (int j = 0; j < FC_MAX && k < 0; j++) if (g_fc[j].c < 0) k = j;
            if (k < 0) { close(c); continue; }
            nb(c); memset(&g_fc[k], 0, sizeof g_fc[k]); g_fc[k].c = c; g_fc[k].u = -1; g_fc[k].fw = i; g_fc[k].fresh = true; g_fc[k].since = mono();
        }
    }
    char b[65536];
    for (int i = 0; i < FC_MAX; i++) {
        fc_t *x = &g_fc[i]; if (x->c < 0) continue;
        short cr = rev_of(pf, n, x->c), ur = x->u >= 0 ? rev_of(pf, n, x->u) : 0;
        if (x->u >= 0 && x->connecting && (ur & (POLLOUT | POLLERR | POLLHUP))) {
            int e = 0; socklen_t el = sizeof e; getsockopt(x->u, SOL_SOCKET, SO_ERROR, &e, &el);
            if (e) { deny(x, 502, "The app on that port is not answering."); }
            else { x->connecting = false; ur = 0; }
        }
        if (cr & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t k = read(x->c, b, sizeof b);
            if (k <= 0) { x->c_eof = true; if (x->u >= 0 && !x->connecting) shutdown(x->u, SHUT_WR); else if (x->u < 0) x->u_eof = true; }
            else if (x->fresh) {
                aa_buf_put(&x->in, b, (size_t)k);
                size_t hl = 0; for (size_t j = 0; j + 3 < x->in.n; j++) if (!memcmp(x->in.p + j, "\r\n\r\n", 4)) { hl = j + 4; break; }
                if (hl) { x->fresh = false; on_head(x, hl); }
                else if (x->in.n > HEAD_MAX) { x->fresh = false; deny(x, 400, "request head too large"); }
            } else if (x->u >= 0 && x->raw) aa_buf_put(&x->c2u, b, (size_t)k);
            else if (x->u >= 0 && x->body_left > 0) { size_t t = (long long)k < x->body_left ? (size_t)k : (size_t)x->body_left; aa_buf_put(&x->c2u, b, t); x->body_left -= (long long)t; }
            /* anything else (a second request on this connection) is dropped: each request is checked on a connection of its own */
        }
        if (x->u >= 0 && !x->connecting && (ur & POLLOUT) && x->c2u.n) {
            ssize_t k = write(x->u, x->c2u.p, x->c2u.n);
            if (k > 0) { memmove(x->c2u.p, x->c2u.p + k, x->c2u.n - (size_t)k); x->c2u.n -= (size_t)k; }
            else if (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK) x->u_eof = x->c_eof = true;
        }
        if (x->u >= 0 && !x->connecting && (ur & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t k = read(x->u, b, sizeof b);
            if (k <= 0) { x->u_eof = true; if (x->resp_head && x->rh.n) deny(x, 502, "The app closed before its response head ended."); }
            else on_resp(x, b, (size_t)k);
        }
        if ((cr & POLLOUT) && x->u2c.n) {
            ssize_t k = write(x->c, x->u2c.p, x->u2c.n);
            if (k > 0) { memmove(x->u2c.p, x->u2c.p + k, x->u2c.n - (size_t)k); x->u2c.n -= (size_t)k; }
            else if (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { fc_close(x); continue; }
        }
        if (x->u_eof && !x->u2c.n && !x->rh.n) fc_close(x);
    }
}
