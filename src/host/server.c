#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* SO_PEERCRED, struct ucred */
#endif
/* Host server: newline-delimited JSON over a unix socket in the 0700 state directory.
 * One host per state dir (flock). Peers must have our uid (transport authentication); every
 * request then goes through the same command validation and authorization (aa_host_call).
 * The loop sleeps in a single poll() over the socket, clients and agent pipes: no periodic
 * wakeups while idle. Exits when nothing needs it (no clients, jobs or armed schedules). */
#include "server.h"
#include "api/cmd.h"
#include "platform/digest.h"
#include "remote/remote.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include "remote/forward.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include <unistd.h>

#define MAX_CLIENTS 64
#define MAX_REQ (32u << 20)
#define MAX_PENDING 256
#define MAX_OUTBUF (64u << 20) /* a client that stops reading is disconnected, never buffered without bound */

typedef struct { int fd; aa_buf in, out; char kind[16]; bool closing; char pinned[48];
                 bool http, got, drain; int64_t since; } client; /* http: one request, reply, close after flush */
#define HTTP_HEADER_MS 10000
#define MAX_HTTP 32 /* remote connections have their own pool: they can never take local client slots */

/* peer process -> agent session pin (same-uid agents cannot pose as the user by omitting their token) */
static pid_t parent_of(pid_t p) {
#if defined(__APPLE__)
    struct kinfo_proc kp; size_t l = sizeof kp; int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, p };
    if (sysctl(mib, 4, &kp, &l, NULL, 0) || l == 0) return -1;
    return kp.kp_eproc.e_ppid;
#else
    char path[64], buf[512]; snprintf(path, sizeof path, "/proc/%d/stat", (int)p);
    FILE *f = fopen(path, "r"); if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
    char *rp = strrchr(buf, ')'); int pp = -1;
    if (!rp || sscanf(rp + 2, "%*c %d", &pp) != 1) return -1;
    return pp;
#endif
}
/* The agent run (if any) among the peer's ancestors or process groups. shortcut: a process that
 * double-forks away from its agent (reparented to init) is not caught; see docs/threat-model.md. */
static const char *agent_of_peer(aa_host *h, pid_t p) {
    for (int d = 0; p > 1 && d < 64; d++) {
        const char *s = aa_host_session_for_pgid(h, p);
        if (!s) s = aa_host_session_for_pgid(h, getpgid(p));
        if (s) return s;
        p = parent_of(p);
    }
    return NULL;
}
/* uid of the peer on a unix socket (transport authentication) */
static int peer_uid(int fd, uid_t *uid) {
#if defined(SO_PEERCRED) && defined(__linux__)
    struct ucred u; socklen_t l = sizeof u;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &l)) return -1;
    *uid = u.uid; return 0;
#else
    gid_t g; return getpeereid(fd, uid, &g);
#endif
}
static pid_t peer_pid(int fd) {
#if defined(__APPLE__)
    pid_t p = 0; socklen_t l = sizeof p;
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &p, &l)) return -1;
    return p;
#elif defined(SO_PEERCRED)
    struct ucred u; socklen_t l = sizeof u;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &l)) return -1;
    return u.pid;
#else
    (void)fd; return -1;
#endif
}
typedef struct { int cfd; long long id; char cmd[64]; aj *args; aa_caller c; char sess[48], kind[16], org[64], dev[48]; } pending;
/* caller strings live inside the slot; re-point after every copy or move */
static void fixptr(pending *p) { p->c.session_id = p->sess[0] ? p->sess : NULL; p->c.kind = p->kind; p->c.client_id = p->dev[0] ? p->dev : p->kind; p->c.org = p->org; p->c.principal = "local-user"; }

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }


static void reply(client *cl, long long id, const char *json, size_t n) {
    if (cl->http) { aa_http_json(&cl->out, 200, json, n); cl->drain = true; return; }
    aa_buf_printf(&cl->out, "{\"id\":%lld,\"result\":", id);
    aa_buf_put(&cl->out, json, n);
    aa_buf_puts(&cl->out, "}\n");
    if (cl->out.n > MAX_OUTBUF) cl->closing = true;
}

/* session identity comes only from a capability token the host handed to that agent run */
static void resolve_caller(aa_host *h, const aj *req, aa_caller *c, char sess[48], char kind[16]) {
    memset(c, 0, sizeof *c);
    sess[0] = 0;
    snprintf(kind, 16, "%s", aj_str(req, "client", "cli"));
    if (!strcmp(kind, "agent")) snprintf(kind, 16, "mcp"); /* "agent" is only granted by token below */
    c->kind = kind; c->client_id = kind; c->principal = "local-user"; c->org = ""; /* org comes from authenticated state only */
    const char *tok = aj_str(req, "session_token", NULL);
    if (tok && *tok) {
        char dg[65]; aa_sha256_hex(tok, strlen(tok), dg);
        aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
        for (size_t i = 0; i < ss->n; i++) if (aa_ct_equal(aj_str(ss->o[i].v, "token_digest", ""), dg)) {
            snprintf(sess, 48, "%s", ss->o[i].id); c->session_id = sess; snprintf(kind, 16, "agent");
            c->org = aj_str(ss->o[i].v, "org", "");
            break;
        }
    }
}

static int handle_line(aa_host *h, client *cl, const char *line, size_t n, pending *pq, int *npq) {
    const char *err;
    aj *req = aj_parse(line, n, &err);
    if (!req || req->t != AJ_OBJ) {
        aj_free(req);
        const char *m = "{\"ok\":false,\"error\":{\"code\":\"invalid_argument\",\"message\":\"malformed request frame\"}}";
        reply(cl, -1, m, strlen(m));
        return 0; /* a bad frame fails without killing unrelated work */
    }
    long long id = AJ_INT(long long, req, "id", 0);
    const char *cmd = aj_str(req, "cmd", "");
    aj *args = aj_clone(aj_get(req, "args"));
    if (!args) args = aj_new(AJ_OBJ);
    double tmo = aj_num(args, "timeout_s", aj_num(req, "timeout_s", 300));
    if (tmo < 0) tmo = 0;
    if (tmo > 86400) tmo = 86400;
    if (args->t == AJ_OBJ) aj_set_num(args, "_deadline", (double)(aa_host_now(h) + (int64_t)(tmo * 1000)));
    pending p = { .cfd = cl->fd, .id = id, .args = args };
    snprintf(p.cmd, sizeof p.cmd, "%s", cmd);
    resolve_caller(h, req, &p.c, p.sess, p.kind);
    if (cl->pinned[0] && strcmp(p.sess, cl->pinned)) { snprintf(p.sess, sizeof p.sess, "%s", cl->pinned); snprintf(p.kind, sizeof p.kind, "agent"); p.c.org = ""; }
    snprintf(p.org, sizeof p.org, "%s", p.c.org ? p.c.org : "");
    aj_free(req);
    aa_buf out = {0};
    fixptr(&p);
    int r = aa_host_call(h, &p.c, p.cmd, p.args, &out);
    if (r == AA_RC_PENDING) {
        if (*npq >= MAX_PENDING) {
            const char *m = "{\"ok\":false,\"error\":{\"code\":\"unavailable\",\"message\":\"too many waiting requests\"}}";
            reply(cl, id, m, strlen(m)); aj_free(p.args); return 0;
        }
        pq[*npq] = p; fixptr(&pq[*npq]); (*npq)++;
        return 0;
    }
    reply(cl, id, out.p ? out.p : "{}", out.n ? out.n : 2);
    if (!strcmp(p.cmd, "host.stop") && strstr(out.p ? out.p : "", "\"stopping\":true")) g_stop = 1;
    aa_buf_free(&out); aj_free(p.args);
    return 0;
}

static bool needs_host(aa_host *h) {
    if (aa_host_busy(h)) return true;
    aa_coll *sc = aa_host_coll(h, AC_COLL_SCHEDULES);
    for (size_t i = 0; i < sc->n; i++) if (!aj_bool(sc->o[i].v, "paused", false)) return true; /* schedule while closed */
    aa_coll *src = aa_host_coll(h, AC_COLL_SOURCES);
    return src->n > 0;
}

int aa_host_lock(const char *dir) {
    char lockp[PATH_MAX]; snprintf(lockp, sizeof lockp, "%s/host.lock", dir);
    if (mkdir(dir, 0700) && errno != EEXIST) return -errno;
    int lk = open(lockp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    int got = -1;
    for (int i = 0; lk >= 0 && i < 300 && (got = flock(lk, LOCK_EX | LOCK_NB)) != 0; i++) usleep(10000); /* a predecessor may be finishing its idle exit */
    if (lk < 0 || got) { if (lk >= 0) close(lk); return -EEXIST; } /* another host owns this state */
    return lk;
}

int aa_host_serve(aa_host *h, const char *dir, int idle_exit_ms, int tcp, int lk) {
    if (lk < 0) return -EEXIST;
    char sp[PATH_MAX];
    if (aa_sock_path(dir, sp, sizeof sp)) { close(lk); return -ENAMETOOLONG; }
    unlink(sp); /* safe: we hold the lock, so any socket file is stale */
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un su = { .sun_family = AF_UNIX };
    snprintf(su.sun_path, sizeof su.sun_path, "%s", sp);
    mode_t old = umask(0077);
    int br = bind(ls, (struct sockaddr *)&su, sizeof su);
    umask(old);
    if (br || listen(ls, 16)) { close(ls); close(lk); return -errno; }
    fcntl(ls, F_SETFD, FD_CLOEXEC);
    aa_set_nonblock(ls);
    struct sigaction sa = { .sa_handler = on_sig }; sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    char pidp[PATH_MAX]; snprintf(pidp, sizeof pidp, "%s/host.pid", dir);
    FILE *pf = fopen(pidp, "w"); if (pf) { fprintf(pf, "%ld\n", (long)getpid()); fclose(pf); }

    client cl[MAX_CLIENTS + MAX_HTTP]; int ncl = 0, nhttp = 0, nlocal = 0;
    static pending pq[MAX_PENDING]; int npq = 0;
    int64_t idle_since = aa_mono_ms();
    struct pollfd fds[2 + MAX_CLIENTS + MAX_HTTP + 1024 + 256];
    aa_fwd_set_listener(tcp, cmd_port_ok); /* F055: forwards sit beside the device listener */
    while (!g_stop) {
        int n = 0;
        fds[n++] = (struct pollfd){ ls, POLLIN, 0 };
        fds[n++] = (struct pollfd){ tcp, POLLIN, 0 }; /* fd -1 is ignored by poll */
        for (int i = 0; i < ncl; i++) fds[n++] = (struct pollfd){ cl[i].fd, (short)(POLLIN | (cl[i].out.n ? POLLOUT : 0)), 0 };
        int base = n, timeout = -1;
        int hn = aa_host_pollfds(h, fds + base, 1024, &timeout);
        /* pending waits need a deadline check */
        for (int i = 0; i < npq; i++) {
            int64_t d = AJ_INT(int64_t, pq[i].args, "_deadline", 0) - aa_host_now(h);
            int dd = d < 0 ? 0 : d > 60000 ? 60000 : (int)d;
            if (timeout < 0 || dd < timeout) timeout = dd;
        }
        for (int i = 0; i < ncl; i++) if (cl[i].http && !cl[i].got) {
            int64_t left = cl[i].since + HTTP_HEADER_MS - aa_mono_ms();
            int l = left < 0 ? 0 : (int)left;
            if (timeout < 0 || l < timeout) timeout = l;
        }
        bool idle = ncl == 0 && npq == 0 && tcp < 0 && !needs_host(h); /* a device listener keeps the host up */
        if (idle && idle_exit_ms >= 0) {
            int64_t left = idle_since + idle_exit_ms - aa_mono_ms();
            if (left <= 0) { struct pollfd q = { ls, POLLIN, 0 }; if (poll(&q, 1, 0) <= 0) break; idle_since = aa_mono_ms(); }
            if (timeout < 0 || left < timeout) timeout = (int)left;
        } else idle_since = aa_mono_ms();
        int fn = aa_fwd_pollfds(fds + base + hn, 256, &timeout);
        int pr = poll(fds, (nfds_t)(base + hn + fn), timeout);
        if (pr < 0 && errno != EINTR) break;
        if (pr < 0) for (int i = 0; i < base + hn + fn; i++) fds[i].revents = 0;
        aa_host_process(h, fds + base, hn);
        aa_fwd_process(fds + base + hn, fn);
        int polled = base - 2; /* clients present in this poll set; later accepts wait for the next round */
        if (fds[0].revents & POLLIN) {
            for (;;) {
                int fd = accept(ls, NULL, NULL);
                if (fd < 0) break;
                uid_t euid;
                if (peer_uid(fd, &euid) || euid != getuid() || nlocal >= MAX_CLIENTS) { close(fd); continue; }
                fcntl(fd, F_SETFD, FD_CLOEXEC); aa_set_nonblock(fd);
#ifdef SO_NOSIGPIPE
                int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
                cl[ncl] = (client){ .fd = fd, .since = aa_mono_ms() };
                pid_t pp = peer_pid(fd);
                const char *ps = pp > 0 ? agent_of_peer(h, pp) : NULL;
                if (ps) snprintf(cl[ncl].pinned, sizeof cl[ncl].pinned, "%s", ps);
                ncl++; nlocal++;
            }
        }
        if (fds[1].revents & POLLIN) {
            for (;;) { /* device connections: authenticated per request by device token (remote.c) */
                int fd = accept(tcp, NULL, NULL);
                if (fd < 0) break;
                if (nhttp >= MAX_HTTP) { close(fd); continue; }
                fcntl(fd, F_SETFD, FD_CLOEXEC); aa_set_nonblock(fd);
#ifdef SO_NOSIGPIPE
                int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
                cl[ncl++] = (client){ .fd = fd, .http = true, .since = aa_mono_ms() }; nhttp++;
            }
        }
        for (int i = 0; i < polled; i++) {
            short re = fds[2 + i].revents;
            if ((re & POLLIN) && cl[i].http) {
                char b[65536];
                ssize_t k = read(cl[i].fd, b, sizeof b);
                if (k <= 0) cl[i].closing = true;
                else if (!cl[i].got) {
                    aa_buf_put(&cl[i].in, b, (size_t)k);
                    long L = aa_http_complete(cl[i].in.p, cl[i].in.n);
                    if (L < 0) { aa_http_json(&cl[i].out, 413, "{\"ok\":false}", 12); cl[i].got = cl[i].drain = true; }
                    else if (L > 0) {
                        cl[i].got = true;
                        aa_remote_call rc = { 0 };
                        int r = aa_remote_handle(h, cl[i].in.p, (size_t)L, &cl[i].out, &rc);
                        if (r == AA_RC_PENDING) {
                            if (npq >= MAX_PENDING) { aa_http_json(&cl[i].out, 503, "{\"ok\":false}", 12); cl[i].drain = true; aj_free(rc.args); }
                            else {
                                pending *p = &pq[npq++]; *p = (pending){ .cfd = cl[i].fd, .args = rc.args };
                                snprintf(p->cmd, sizeof p->cmd, "%s", rc.cmd); snprintf(p->kind, sizeof p->kind, "%s", rc.kind); snprintf(p->dev, sizeof p->dev, "%s", rc.device);
                                fixptr(p);
                            }
                        } else cl[i].drain = true;
                    }
                }
                re &= (short)~POLLIN;
            }
            if (re & POLLIN) {
                char b[65536];
                ssize_t k = read(cl[i].fd, b, sizeof b);
                if (k <= 0) cl[i].closing = true;
                else {
                    aa_buf_put(&cl[i].in, b, (size_t)k);
                    if (cl[i].in.n > MAX_REQ) cl[i].closing = true; /* bounded frames */
                    char *nl;
                    while (!cl[i].closing && cl[i].in.n && (nl = memchr(cl[i].in.p, '\n', cl[i].in.n))) {
                        size_t ln = (size_t)(nl - cl[i].in.p);
                        handle_line(h, &cl[i], cl[i].in.p, ln, pq, &npq);
                        memmove(cl[i].in.p, nl + 1, cl[i].in.n - ln - 1); cl[i].in.n -= ln + 1;
                    }
                }
            }
            if (cl[i].http && !cl[i].got && aa_mono_ms() - cl[i].since > HTTP_HEADER_MS) cl[i].closing = true; /* slow or idle sender */
            if ((re & POLLOUT) && cl[i].out.n) {
                ssize_t k = write(cl[i].fd, cl[i].out.p, cl[i].out.n);
                if (k > 0) { memmove(cl[i].out.p, cl[i].out.p + k, cl[i].out.n - (size_t)k); cl[i].out.n -= (size_t)k; }
                else if (k < 0 && errno != EAGAIN) cl[i].closing = true;
            }
            if (re & (POLLHUP | POLLERR) && !(re & POLLIN)) cl[i].closing = true;
        }
        /* retry deferred calls (waits/follows) */
        for (int i = 0; i < npq; i++) {
            client *c = NULL;
            for (int k = 0; k < ncl; k++) if (cl[k].fd == pq[i].cfd && !cl[k].closing) c = &cl[k];
            aa_buf out = {0};
            fixptr(&pq[i]);
            int r = c ? aa_host_call(h, &pq[i].c, pq[i].cmd, pq[i].args, &out) : 0;
            if (r == AA_RC_PENDING) continue;
            if (c) reply(c, pq[i].id, out.p ? out.p : "{}", out.n ? out.n : 2);
            aa_buf_free(&out); aj_free(pq[i].args);
            pq[i] = pq[--npq]; i--;
        }
        for (int i = 0; i < ncl; i++) {
            if (cl[i].drain && !cl[i].out.n) cl[i].closing = true; /* HTTP response fully written */
            if (!cl[i].closing || cl[i].out.n) { if (!cl[i].closing) continue; }
            /* a closing client's leftover output is dropped: it disconnected */
            close(cl[i].fd); aa_buf_free(&cl[i].in); aa_buf_free(&cl[i].out);
            if (cl[i].http) nhttp--; else nlocal--;
            cl[i] = cl[--ncl]; i--;
        }
    }
    for (int i = 0; i < npq; i++) aj_free(pq[i].args);
    for (int i = 0; i < ncl; i++) { if (cl[i].out.n) { ssize_t k = write(cl[i].fd, cl[i].out.p, cl[i].out.n); (void)k; } close(cl[i].fd); aa_buf_free(&cl[i].in); aa_buf_free(&cl[i].out); }
    aa_fwd_shutdown(); unlink(sp); close(ls); if (tcp >= 0) close(tcp); unlink(pidp); /* new clients now start a fresh host, which waits for our lock */
    aa_host_shutdown(h); /* explicit host termination stops owned children; detaching a UI never does */
    close(lk);
    return 0;
}
