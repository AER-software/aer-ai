/* F055 ports: servers started through aer claim ports here. Two claims never share a port:
 * the second gets the next free one or, when it insists, an explanation of who holds it. A port
 * that a program outside aer has bound is reported, never touched: aer stops only what it started
 * (and only while its pid is still its own unreaped child, see aa_proc_stop).
 * Claims live in memory: they belong to running work, which ends with the host. */
#include "cmd_int.h"
#include <arpa/inet.h>
#include <errno.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include "platform/proc.h"
#include <limits.h>
#include "remote/forward.h"

#define MAX_CLAIMS 256
static int RANGE_LO = 41000, RANGE_HI = 41999; /* F055: from the settings ports.range_start and ports.range_size at each claim */
static void read_range(aa_host *h) {
    char v[16]; long lo = strtol(cmd_setting(h, NULL, "ports.range_start", v, sizeof v), NULL, 10), n = strtol(cmd_setting(h, NULL, "ports.range_size", v, sizeof v), NULL, 10);
    if (lo < 1024 || lo > 65000) lo = 41000;
    if (n < 20 || n > 10000) n = 1000;
    if (lo + n - 1 > 65535) n = 65536 - lo;
    RANGE_LO = (int)lo; RANGE_HI = (int)(lo + n - 1);
}
typedef struct { int port; char owner[48], name[48], session[48]; } claim_t;
static claim_t g_c[MAX_CLAIMS];
static aa_host *g_ph;

static void reset_if_new(aa_host *h) { if (g_ph != h) { memset(g_c, 0, sizeof g_c); g_ph = h; } }
static claim_t *held(int port) { for (int i = 0; i < MAX_CLAIMS; i++) if (g_c[i].port == port) return &g_c[i]; return NULL; }
/* bound by anything on this computer right now (IPv4 any, IPv6 any) */
static bool bind4(int port, uint32_t addr) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return false;
    struct sockaddr_in a4; memset(&a4, 0, sizeof a4); a4.sin_family = AF_INET; a4.sin_port = htons((uint16_t)port); a4.sin_addr.s_addr = htonl(addr);
    bool ok = bind(fd, (struct sockaddr *)&a4, sizeof a4) == 0; close(fd);
    return ok;
}
static bool in_use(int port) {
    if (!bind4(port, INADDR_ANY) || !bind4(port, INADDR_LOOPBACK)) return true;
    int fd;
    fd = socket(AF_INET6, SOCK_STREAM, 0); if (fd < 0) return false;
    int one = 1; setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
    struct sockaddr_in6 a6; memset(&a6, 0, sizeof a6); a6.sin6_family = AF_INET6; a6.sin6_port = htons((uint16_t)port); a6.sin6_addr = in6addr_any;
    bool busy = bind(fd, (struct sockaddr *)&a6, sizeof a6) != 0 && errno == EADDRINUSE; close(fd);
    return busy;
}
static bool free_block(int p, int n) { for (int i = 0; i < n; i++) if (p + i > RANGE_HI || held(p + i) || in_use(p + i)) return false; return true; }

/* claim n consecutive ports for owner; want = 0 picks any. Returns the first port, or -1 with err set. */
int cmd_port_claim(aa_host *h, const char *owner, const char *name, const char *session, int want, int n, bool insist, aa_buf *err) {
    reset_if_new(h); read_range(h);
    if (n < 1 || n > 20) n = 1;
    int got = -1;
    if (want > 0) {
        claim_t *c = NULL; bool other = false;
        for (int i = 0; i < n; i++) { c = held(want + i); if (c && strcmp(c->owner, owner)) break; c = NULL; if (in_use(want + i) && !held(want + i)) { other = true; break; } }
        if (!c && !other && want + n - 1 <= 65535) got = want;
        else if (insist) {
            if (c) aa_buf_printf(err, "port %d is held by %s (%s%s%s); choose another or stop that first", c->port, c->name, c->owner, *c->session ? ", session " : "", c->session);
            else aa_buf_printf(err, "port %d is in use by a program aer did not start; aer will not stop it", want);
            return -1;
        }
    }
    for (int p = RANGE_LO; got < 0 && p + n - 1 <= RANGE_HI; p += n) if (free_block(p, n)) got = p;
    if (got < 0) { aa_buf_printf(err, "no free ports left in %d-%d", RANGE_LO, RANGE_HI); return -1; }
    int placed = 0;
    for (int i = 0; i < MAX_CLAIMS && placed < n; i++) if (!g_c[i].port) {
        g_c[i].port = got + placed++;
        snprintf(g_c[i].owner, sizeof g_c[i].owner, "%s", owner); snprintf(g_c[i].name, sizeof g_c[i].name, "%s", name ? name : owner); snprintf(g_c[i].session, sizeof g_c[i].session, "%s", session ? session : "");
    }
    if (placed < n) { for (int i = 0; i < MAX_CLAIMS; i++) if (g_c[i].port >= got && g_c[i].port < got + n && !strcmp(g_c[i].owner, owner)) g_c[i].port = 0; aa_buf_printf(err, "too many ports claimed"); return -1; }
    return got;
}
void cmd_port_release(const char *owner) { for (int i = 0; i < MAX_CLAIMS; i++) if (g_c[i].port && !strcmp(g_c[i].owner, owner)) g_c[i].port = 0; }

/* an agent sees its own session's claims; a person those of sessions they can see (and claims made without a session) */
static bool mine(aa_host *h, const aa_caller *c, const claim_t *x) {
    if (c && c->session_id) return !strcmp(x->session, c->session_id);
    if (!*x->session) return true;
    aj *s = obj_get(h, AC_COLL_SESSIONS, x->session);
    return s && cmd_visible(h, c, s);
}
CMD(c_ports_list) {
    reset_if_new(h);
    jw_key(w, "ports"); jw_arr(w);
    for (int i = 0; i < MAX_CLAIMS; i++) if (g_c[i].port && mine(h, c, &g_c[i])) {
        jw_obj(w); jw_kint(w, "port", g_c[i].port); jw_kstr(w, "owner", g_c[i].owner); jw_kstr(w, "name", g_c[i].name);
        if (*g_c[i].session) jw_kstr(w, "session_id", g_c[i].session);
        jw_kbool(w, "listening", in_use(g_c[i].port)); jw_end_obj(w);
    }
    jw_end_arr(w); jw_kint(w, "range_low", RANGE_LO); jw_kint(w, "range_high", RANGE_HI);
    return 0;
}
/* F055 preview link: open a server aer started in the person's browser. Only a port aer holds and
 * that is listening; the URL is built from the number alone (loopback), so a request names no command or address */
CMD(c_open_preview) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer opens previews");
    reset_if_new(h);
    int port = AJ_INT(int, a, "port", 0);
    claim_t *x = port > 0 ? held(port) : NULL;
    if (x && !mine(h, c, x)) x = NULL; /* the same answer as no claim at all */
    if (!x) FAIL(E_NOT_FOUND, "no server started through aer holds port %d", port);
    if (!in_use(port)) FAIL(E_UNAVAILABLE, "nothing is listening on port %d yet", port);
    char url[64]; snprintf(url, sizeof url, "http://127.0.0.1:%d/", port);
    jw_kstr(w, "url", url);
    if (aj_bool(a, "dry_run", false)) return 0;
    const char *argv[3]; char exe[PATH_MAX];
#if defined(__APPLE__)
    argv[0] = "/usr/bin/open";
#else
    static const char *const fixed[] = { "/usr/bin/xdg-open", "/usr/local/bin/xdg-open", "/bin/xdg-open", NULL }; /* never searched on PATH */
    exe[0] = 0; for (int i = 0; fixed[i] && !exe[0]; i++) if (access(fixed[i], X_OK) == 0) snprintf(exe, sizeof exe, "%s", fixed[i]);
    if (!exe[0]) FAIL(E_UNAVAILABLE, "xdg-open not found in /usr/bin or /usr/local/bin");
    argv[0] = exe;
#endif
    (void)exe; argv[1] = url; argv[2] = NULL;
    aa_proc p; aa_spawn_opts o = { .argv = argv, .cwd = "/" };
    if (aa_proc_spawn(&p, &o)) FAIL(E_UNAVAILABLE, "could not start %s", argv[0]);
    if (p.in >= 0) { close(p.in); p.in = -1; }
    if (aa_proc_wait(&p, 3000) == 0) aa_proc_close_fds(&p); /* shortcut: as open.editor, a launcher still running after 3 s is left to the OS */
    jw_kbool(w, "opened", true);
    return 0;
}
CMD(c_ports_claim) {
    const char *sid = cmd_caller_session(c, a, "session_id");
    if (c && c->session_id && (!sid || !cmd_agent_controls(h, c, sid))) FAIL(E_DENIED, "an agent claims ports for its own session");
    if (sid) { aj *s = obj_get(h, AC_COLL_SESSIONS, sid); if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found"); }
    int want = AJ_INT(int, a, "port", 0), n = AJ_INT(int, a, "count", 1);
    if (want < 0 || want > 65535 || (want > 0 && want < 1024)) FAIL(E_INVALID, "port is 1024-65535 (or leave it out for any free port)");
    if (n < 1 || n > 20) FAIL(E_INVALID, "count is 1-20");
    const char *name = aj_str(a, "name", "server");
    char owner[48]; snprintf(owner, sizeof owner, "claim:%s:%.24s", sid ? sid : "person", name);
    int r = cmd_port_claim(h, owner, name, sid, want, n, aj_bool(a, "exact", false), err);
    if (r < 0) return want > 0 ? E_CONFLICT : E_UNAVAILABLE;
    jw_kint(w, "port", r); jw_kint(w, "count", n); jw_kstr(w, "owner", owner);
    if (want > 0 && r != want) { char why[200]; claim_t *x = held(want); snprintf(why, sizeof why, "port %d is %s; given %d instead", want, x ? "held by another server started through aer" : "in use by another program", r); jw_kstr(w, "note", why); }
    return 0;
}
bool cmd_port_ok(int port, bool listening, const char *device) {
    if (port <= 0 || !held(port) || (listening && !in_use(port))) return false;
    if (!device || !*device) return true;
    const aj *d = g_ph ? obj_get(g_ph, AC_COLL_DEVICES, device) : NULL; /* removed or narrowed devices lose their forwards */
    char sc[64]; snprintf(sc, sizeof sc, ",%s,", aj_str(d, "scopes", ""));
    return d && strstr(sc, ",work,") != NULL;
}
/* F055 to a phone: a person (at the computer or on a paired device) forwards a port aer holds that they can see;
 * the link works only with its token, on a port of its own beside the device listener (remote/forward.c) */
CMD(c_ports_forward) {
    if (c && c->session_id) FAIL(E_DENIED, "a person forwards ports; an agent cannot put a server on the network");
    reset_if_new(h);
    int port = AJ_INT(int, a, "port", 0);
    claim_t *x = port > 0 ? held(port) : NULL;
    if (x && !mine(h, c, x)) x = NULL;
    if (!x) FAIL(E_NOT_FOUND, "no server started through aer holds port %d", port);
    if (!in_use(port)) FAIL(E_UNAVAILABLE, "nothing is listening on port %d yet", port);
    char url[160];
    const char *dev = c && c->kind && (!strcmp(c->kind, "mobile") || !strcmp(c->kind, "web")) ? c->client_id : ""; /* bound to the device that asked */
    if (aa_fwd_open(port, dev, url, sizeof url, err) < 0) return E_UNAVAILABLE;
    jw_kstr(w, "url", url); jw_kint(w, "expires_in_s", 8 * 3600);
    return 0;
}
CMD(c_ports_release) {
    reset_if_new(h);
    int port = AJ_INT(int, a, "port", 0);
    claim_t *x = held(port);
    if (!x || !mine(h, c, x)) FAIL(E_NOT_FOUND, "no claim on port %d", port);
    if (strncmp(x->owner, "claim:", 6)) FAIL(E_CONFLICT, "port %d belongs to %s and is released when it ends", port, x->owner);
    char ow[48]; snprintf(ow, sizeof ow, "%s", x->owner); cmd_port_release(ow);
    jw_kbool(w, "released", true);
    return 0;
}
