/* B14 (headless part): the same remote task through the native client path (C SDK over the
 * remote API, as the iOS/iPadOS/macOS/Linux apps use it) and through the no-JS web companion.
 * Both talk to a real `aer-ai host serve --listen 127.0.0.1:PORT` with the fixture agent.
 * Measured per step: wall latency over loopback and bytes on the wire (both directions; the
 * native path goes through a counting TCP relay). Not measured here: touch latency and battery,
 * which need a physical device.
 * Usage: bench_companion --cli PATH --agent PATH [--reps N] [--out DIR --build ID] */
#include "aer_ai/aer_ai.h"
#include "core/json.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static const char *cli, *fake;
static char state[256], proj[256];
static int host_port = 18790, relay_port = 18791;
static atomic_long relay_bytes;

static bool dbg;
#define STEP(...) do { if (dbg) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static int tcp(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) { if (fd >= 0) close(fd); return -1; }
    return fd;
}

/* ---- counting relay 127.0.0.1:relay_port -> host_port (one connection at a time) ---- */
static void *relay(void *arg) {
    (void)arg;
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)relay_port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 16)) { perror("relay"); exit(1); }
    for (;;) {
        int c = accept(ls, NULL, NULL); if (c < 0) continue;
        int u = tcp(host_port); if (u < 0) { close(c); continue; }
        struct pollfd p[2] = { { c, POLLIN, 0 }, { u, POLLIN, 0 } };
        char buf[65536];
        for (bool open = true; open; ) {
            if (poll(p, 2, -1) < 0) break;
            for (int i = 0; i < 2; i++) if (p[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t k = read(p[i].fd, buf, sizeof buf);
                if (k <= 0) { open = false; break; }
                atomic_fetch_add(&relay_bytes, (long)k);
                if (i == 0) { /* client->host: the host checks Host against its own port; same length, so counts are unchanged */
                    char from[16], to[16]; snprintf(from, sizeof from, ":%d", relay_port); snprintf(to, sizeof to, ":%d", host_port);
                    for (char *q = buf; (q = memmem(q, (size_t)(buf + k - q), from, strlen(from))); q += strlen(to)) memcpy(q, to, strlen(to));
                }
                for (ssize_t o = 0; o < k; ) { ssize_t w = write(p[1 - i].fd, buf + o, (size_t)(k - o)); if (w <= 0) { open = false; break; } o += w; }
            }
        }
        close(c); close(u);
    }
    return NULL;
}

/* ---- one HTTP/1.1 request on its own connection; returns status, fills body, counts bytes ---- */
static int http(const char *method, const char *path, const char *cookie, const char *form, aa_buf *resp, long *bytes) {
    int fd = tcp(host_port); if (fd < 0) return -1;
    aa_buf q = { 0 };
    aa_buf_printf(&q, "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n", method, path, host_port);
    if (cookie && *cookie) aa_buf_printf(&q, "Cookie: aad=%s\r\n", cookie);
    if (form) aa_buf_printf(&q, "Origin: http://127.0.0.1:%d\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: %zu\r\n\r\n%s", host_port, strlen(form), form);
    else aa_buf_puts(&q, "\r\n");
    if (write(fd, q.p, q.n) != (ssize_t)q.n) { close(fd); aa_buf_free(&q); return -1; }
    *bytes += (long)q.n; aa_buf_free(&q);
    resp->n = 0; char b[65536]; ssize_t k;
    while ((k = read(fd, b, sizeof b)) > 0) aa_buf_put(resp, b, (size_t)k);
    close(fd);
    *bytes += (long)resp->n;
    int st = 0; if (resp->n > 12) sscanf(resp->p, "HTTP/1.1 %d", &st);
    return st;
}
static bool between(const char *s, const char *a, const char *b, char *out, size_t cap) {
    const char *p = s ? strstr(s, a) : NULL; if (!p) return false;
    p += strlen(a); const char *e = strstr(p, b); if (!e || (size_t)(e - p) >= cap) return false;
    memcpy(out, p, (size_t)(e - p)); out[e - p] = 0; return true;
}

static char *pair_code(void) {
    char cmd[600]; snprintf(cmd, sizeof cmd, "'%s' --state '%s' --json devices pair --name bench", cli, state);
    FILE *f = popen(cmd, "r"); static char out[512]; size_t n = f ? fread(out, 1, sizeof out - 1, f) : 0; if (f) pclose(f); out[n] = 0;
    static char code[32]; return between(out, "\"code\":\"", "\"", code, sizeof code) ? code : NULL;
}
static aer_ai_client *local;
static void seed_edit(char sid[64]) { /* setup outside the measured window: an edit that needs approval */
    char a[700]; snprintf(a, sizeof a, "{\"cwd\":\"%s\",\"agent\":\"fixture\",\"mode\":\"ask\",\"prompt\":\"edit\",\"fixture_scenario\":\"edit\",\"fixture_args\":[\"--file\",\"b.txt\",\"--content\",\"x\"]}", proj);
    char *o = NULL; aer_ai_call(local, "session.open", a, 10, &o);
    sid[0] = 0; between(o, "\"id\":\"", "\"", sid, 64); aer_ai_free(o);
}

typedef struct { const char *step; double ms[64]; long bytes[64]; int n; } stat_t;
static void rec(stat_t *s, double ms, long b) { if (s->n < 64) { s->ms[s->n] = ms; s->bytes[s->n] = b; s->n++; } }
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static FILE *raw;
static char build_id[64] = "dev";
static void report(const char *client, stat_t *s) {
    double m[64]; long bsum = 0; memcpy(m, s->ms, sizeof m);
    qsort(m, (size_t)s->n, sizeof *m, cmpd);
    for (int i = 0; i < s->n; i++) bsum += s->bytes[i];
    printf("  %-6s %-22s median %8.2f ms  p95 %8.2f ms  bytes/op %7ld  (n=%d)\n", client, s->step, m[s->n / 2], m[(int)((s->n - 1) * 0.95)], s->n ? bsum / s->n : 0, s->n);
    if (raw) for (int i = 0; i < s->n; i++) {
        fprintf(raw, "%s,none,loopback,B14,fixture,%s,0,%d,%d,%s_ms,ms,%.4f,1,,\n", build_id, client, i, i, s->step, s->ms[i]);
        fprintf(raw, "%s,none,loopback,B14,fixture,%s,0,%d,%d,%s_bytes,B,%ld,1,,\n", build_id, client, i, i, s->step, s->bytes[i]);
    }
}

int main(int argc, char **argv) {
    int reps = 20; const char *outdir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--cli") && i + 1 < argc) cli = argv[++i];
        else if (!strcmp(argv[i], "--agent") && i + 1 < argc) fake = argv[++i];
        else if (!strcmp(argv[i], "--reps") && i + 1 < argc) reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) outdir = argv[++i];
        else if (!strcmp(argv[i], "--build") && i + 1 < argc) snprintf(build_id, sizeof build_id, "%s", argv[++i]);
    }
    dbg = getenv("AA_BENCH_DEBUG") != NULL;
    if (!cli) cli = getenv("AA_CLI");
    if (!fake) fake = getenv("AA_FAKE_AGENT");
    if (!cli || !fake) { fputs("usage: bench_companion --cli aer-ai --agent aer-ai-fake-agent [--reps N]\n", stderr); return 2; }
    if (reps < 1 || reps > 64) reps = 20;
    signal(SIGPIPE, SIG_IGN);
    setenv("AA_FAKE_AGENT", fake, 1);
    snprintf(state, sizeof state, "/tmp/aab14s.XXXXXX"); if (!mkdtemp(state)) return 1;
    snprintf(proj, sizeof proj, "/tmp/aab14p.XXXXXX"); if (!mkdtemp(proj)) return 1;
    char cmd[800]; snprintf(cmd, sizeof cmd, "cd '%s' && git init -q && echo a > b.txt && git add . && git -c user.email=b@b -c user.name=b commit -qm init", proj);
    if (system(cmd)) return 1;
    char listen_arg[32]; snprintf(listen_arg, sizeof listen_arg, "127.0.0.1:%d", host_port);
    char *hargv[] = { (char *)cli, "--state", state, "host", "serve", "--listen", listen_arg, NULL };
    pid_t hp; if (posix_spawn(&hp, cli, NULL, NULL, hargv, environ)) return 1;
    for (int i = 0; i < 100; i++) { int fd = tcp(host_port); if (fd >= 0) { close(fd); break; } usleep(50000); }
    if (aer_ai_connect(state, 0, &local)) { fputs("no local connection\n", stderr); return 1; }
    pthread_t rt; pthread_create(&rt, NULL, relay, NULL); pthread_detach(rt); usleep(100000);
    if (outdir) { char p[512]; snprintf(p, sizeof p, "%s/B14-%s.csv", outdir, build_id); raw = fopen(p, "w"); }

    /* ---- native client path ---- */
    stat_t n_pair = { .step = "pair" }, n_start = { .step = "start_task" }, n_seen = { .step = "approval_visible" }, n_appr = { .step = "approve" }, n_rev = { .step = "review" }, n_res = { .step = "resume" };
    char rurl[64]; snprintf(rurl, sizeof rurl, "http://127.0.0.1:%d", relay_port);
    for (int r = 0; r < reps; r++) {
        char *code = pair_code(), *tok = NULL; if (!code) { fputs("pair code failed\n", stderr); return 1; }
        STEP("native %d pair %s", r, code);
        long b0 = atomic_load(&relay_bytes); double t0 = now_ms();
        if (aer_ai_pair(rurl, code, "bench", &tok)) { fputs("native pair failed\n", stderr); return 1; }
        rec(&n_pair, now_ms() - t0, atomic_load(&relay_bytes) - b0);
        aer_ai_client *c = NULL; aer_ai_connect_remote(rurl, tok, &c);
        char a[700], sid[64] = "", did[64] = "", rev[16] = "1"; char *o = NULL;
        snprintf(a, sizeof a, "{\"cwd\":\"%s\",\"agent\":\"fixture\",\"mode\":\"ask\",\"prompt\":\"edit\",\"fixture_scenario\":\"edit\",\"fixture_args\":[\"--file\",\"b.txt\",\"--content\",\"n%d\"]}", proj, r);
        STEP("native open");
        b0 = atomic_load(&relay_bytes); t0 = now_ms();
        aer_ai_status s = aer_ai_call(c, "session.open", a, 10, &o);
        rec(&n_start, now_ms() - t0, atomic_load(&relay_bytes) - b0);
        if (s) { fprintf(stderr, "native open: %s\n", o ? o : "?"); return 1; }
        between(o, "\"id\":\"", "\"", sid, sizeof sid); aer_ai_free(o);
        b0 = atomic_load(&relay_bytes); t0 = now_ms();
        long long seq = -1;
        for (int k = 0; k < 500 && !did[0]; k++) { /* what an app does: refresh the inbox until the decision shows */
            o = NULL; aer_ai_call(c, "inbox", getenv("AA_B14_FULL_INBOX") ? "{}" : "{\"sessions\":false}", 10, &o); /* FULL = before OPT-5 */
            STEP("  inbox %zu bytes", o ? strlen(o) : 0);
            const char *p = o ? strstr(o, sid) : NULL;
            if (p) { const char *q = p; while (q > o && strncmp(q, "{\"id\":\"", 7)) q--; between(q, "{\"id\":\"", "\"", did, sizeof did); between(q, "\"revision\":", ",", rev, sizeof rev); }
            aer_ai_free(o);
            if (!did[0]) { /* as the apps do: block on the change cursor, then refresh */
                char wa[96]; snprintf(wa, sizeof wa, "{\"after\":%lld,\"timeout_s\":5}", seq);
                o = NULL; aer_ai_call(c, "changes.wait", wa, 10, &o);
                STEP("  wait -> %s", o ? o : "?");
                const char *sp = o ? strstr(o, "\"seq\":") : NULL; if (sp) seq = atoll(sp + 6);
                aer_ai_free(o);
            }
        }
        STEP("native seen %s rev %s", did, rev);
        STEP("  seen-window bytes %ld", atomic_load(&relay_bytes) - b0);
        rec(&n_seen, now_ms() - t0, atomic_load(&relay_bytes) - b0);
        snprintf(a, sizeof a, "{\"decision_id\":\"%s\",\"allow\":true,\"revision\":%s}", did, rev);
        b0 = atomic_load(&relay_bytes); t0 = now_ms(); o = NULL;
        s = aer_ai_call(c, "decision.resolve", a, 10, &o);
        rec(&n_appr, now_ms() - t0, atomic_load(&relay_bytes) - b0);
        if (s) { fprintf(stderr, "native approve: %s\n", o ? o : "?"); return 1; }
        aer_ai_free(o);
        STEP("native wait");
        snprintf(a, sizeof a, "{\"session_id\":\"%s\",\"timeout_s\":10}", sid); o = NULL; aer_ai_call(c, "session.wait", a, 15, &o); aer_ai_free(o);
        snprintf(a, sizeof a, "{\"session_id\":\"%s\"}", sid);
        b0 = atomic_load(&relay_bytes); t0 = now_ms();
        o = NULL; aer_ai_call(c, "session.read", a, 10, &o); aer_ai_free(o);
        o = NULL; aer_ai_call(c, "session.diff", a, 10, &o); aer_ai_free(o);
        rec(&n_rev, now_ms() - t0, atomic_load(&relay_bytes) - b0);
        aer_ai_disconnect(c);
        b0 = atomic_load(&relay_bytes); t0 = now_ms(); /* the phone app was closed: reconnect and list */
        aer_ai_connect_remote(rurl, tok, &c); o = NULL; aer_ai_call(c, "session.list", "{}", 10, &o); aer_ai_free(o);
        rec(&n_res, now_ms() - t0, atomic_load(&relay_bytes) - b0);
        aer_ai_disconnect(c); aer_ai_free(tok);
    }
    /* ---- web companion path ---- */
    stat_t w_pair = { .step = "pair" }, w_start = { .step = "start_task" }, w_seen = { .step = "approval_visible" }, w_appr = { .step = "approve" }, w_rev = { .step = "review" }, w_res = { .step = "resume" };
    aa_buf resp = { 0 };
    for (int r = 0; r < reps; r++) {
        char *code = pair_code(); char form[1200], cookie[160] = "", csrf[96] = "", sid[64] = "", did[64] = "", rev[16] = "";
        STEP("web %d pair", r);
        long b = 0; double t0 = now_ms();
        snprintf(form, sizeof form, "code=%s", code);
        http("POST", "/pair", NULL, form, &resp, &b);
        between(resp.p, "aad=", ";", cookie, sizeof cookie);
        http("GET", "/", cookie, NULL, &resp, &b); /* the page the redirect lands on */
        rec(&w_pair, now_ms() - t0, b);
        between(resp.p, "name=t value=\"", "\"", csrf, sizeof csrf);
        b = 0; t0 = now_ms();
        snprintf(form, sizeof form, "t=%s&a=open&cwd=%s&agent=fixture&mode=ask&text=hello", csrf, proj);
        int st = http("POST", "/act", cookie, form, &resp, &b);
        rec(&w_start, now_ms() - t0, b);
        if (st != 303) { fprintf(stderr, "web open: %d\n%.*s\n", st, (int)resp.n, resp.p); return 1; }
        STEP("web seed");
        seed_edit(sid);
        STEP("web seeded %s", sid); /* the web form cannot pick a fixture scenario: the approval comes from a seeded edit */
        b = 0; t0 = now_ms();
        for (int k = 0; k < 500 && !did[0]; k++) {
            http("GET", "/", cookie, NULL, &resp, &b);
            const char *p = resp.p ? strstr(resp.p, sid) : NULL; (void)p;
            if (resp.p && strstr(resp.p, "value=allow")) { between(resp.p, "name=id value=\"", "\"", did, sizeof did); between(resp.p, "name=rev value=", ">", rev, sizeof rev); }
            if (!did[0]) usleep(10000);
        }
        rec(&w_seen, now_ms() - t0, b);
        b = 0; t0 = now_ms();
        snprintf(form, sizeof form, "t=%s&a=allow&id=%s&rev=%s", csrf, did, rev);
        st = http("POST", "/act", cookie, form, &resp, &b);
        rec(&w_appr, now_ms() - t0, b);
        if (st != 303) { fprintf(stderr, "web approve: %d %.*s\n", st, (int)resp.n, resp.p); return 1; }
        char a[128]; snprintf(a, sizeof a, "{\"session_id\":\"%s\",\"timeout_s\":10}", sid); char *o = NULL; aer_ai_call(local, "session.wait", a, 15, &o); aer_ai_free(o);
        char path[128]; snprintf(path, sizeof path, "/s/%s", sid);
        b = 0; t0 = now_ms();
        http("GET", path, cookie, NULL, &resp, &b);
        rec(&w_rev, now_ms() - t0, b);
        b = 0; t0 = now_ms();
        http("GET", "/sessions", cookie, NULL, &resp, &b);
        rec(&w_res, now_ms() - t0, b);
    }
    aa_buf_free(&resp);
    printf("B14 headless (loopback, fixture agent, %d reps). Native = C SDK remote API (the apps); web = no-JS companion pages.\n", reps);
    stat_t *ns[] = { &n_pair, &n_start, &n_seen, &n_appr, &n_rev, &n_res }, *ws[] = { &w_pair, &w_start, &w_seen, &w_appr, &w_rev, &w_res };
    for (int i = 0; i < 6; i++) { report("native", ns[i]); report("web", ws[i]); }
    if (raw) fclose(raw);
    char *o = NULL; aer_ai_call(local, "host.stop", "{}", 10, &o); aer_ai_free(o); aer_ai_disconnect(local);
    waitpid(hp, NULL, 0);
    snprintf(cmd, sizeof cmd, "rm -rf '%s' '%s'", state, proj); (void)system(cmd);
    return 0;
}
