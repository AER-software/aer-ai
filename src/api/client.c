/* Host client + public SDK implementation. */
#include "aer_ai/aer_ai.h"
#include "core/json.h"
#include "host/server.h"
#include "platform/proc.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

extern char **environ;

struct aer_ai_client { int fd; long long next_id; aa_buf in; char dir[PATH_MAX]; };

int aer_ai_abi_version(void) { return AER_AI_ABI_VERSION; }
const char *aer_ai_status_name(aer_ai_status s) {
    static const char *n[] = { "ok", "invalid_argument", "not_found", "permission_denied", "conflict", "unavailable", "internal", "timeout", "transport", "out_of_memory" };
    return (unsigned)s < 10 ? n[s] : "unknown";
}
void aer_ai_free(void *p) { free(p); }

int aa_default_state_dir(char *out, size_t n);
int aa_default_state_dir(char *out, size_t n) {
    const char *e = getenv("AER_AI_STATE");
    if (e && *e) { snprintf(out, n, "%s", e); return 0; }
    const char *home = getenv("HOME");
    if (!home) return -1;
#ifdef __APPLE__
    snprintf(out, n, "%s/Library/Application Support/aer-ai", home);
#else
    const char *x = getenv("XDG_STATE_HOME");
    if (x && *x) snprintf(out, n, "%s/aer-ai", x); else snprintf(out, n, "%s/.local/state/aer-ai", home);
#endif
    return 0;
}

static int try_connect(const char *dir) {
    char sp[PATH_MAX];
    if (aa_sock_path(dir, sp, sizeof sp)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un su = { .sun_family = AF_UNIX };
    snprintf(su.sun_path, sizeof su.sun_path, "%s", sp);
    if (connect(fd, (struct sockaddr *)&su, sizeof su)) { close(fd); return -1; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return fd;
}

static int own_exe(char *out, size_t n) {
#ifdef __APPLE__
    extern int _NSGetExecutablePath(char *, unsigned *);
    (void)n; unsigned sz = PATH_MAX; char tmp[PATH_MAX]; /* out must hold PATH_MAX (checked by caller) */
    return _NSGetExecutablePath(tmp, &sz) == 0 && realpath(tmp, out) ? 0 : -1;
#else
    ssize_t k = readlink("/proc/self/exe", out, n - 1);
    if (k <= 0) return -1;
    out[k] = 0; return 0;
#endif
}
/* The host binary: AER_AI_EXE, else this program if it is aer-ai, else the aer-ai next to it
 * (an app bundle or a package ships both side by side). Never searched in PATH or the cwd. */
static int self_exe(char *out, size_t n) {
    const char *e = getenv("AER_AI_EXE");
    if (e && e[0] == '/') { snprintf(out, n, "%s", e); return 0; }
    if (n < PATH_MAX || own_exe(out, n)) return -1;
    char *slash = strrchr(out, '/');
    if (!slash || !strcmp(slash + 1, "aer-ai")) return slash ? 0 : -1;
    if ((size_t)(slash + 1 - out) + sizeof "aer-ai" > n) return -1;
    memcpy(slash + 1, "aer-ai", sizeof "aer-ai");
    return access(out, X_OK) ? -1 : 0;
}

aer_ai_status aer_ai_connect(const char *state_dir, unsigned flags, aer_ai_client **out) {
    aer_ai_client *c = calloc(1, sizeof *c);
    if (!c) return AER_AI_E_NOMEM;
    if (state_dir) snprintf(c->dir, sizeof c->dir, "%s", state_dir);
    else if (aa_default_state_dir(c->dir, sizeof c->dir)) { free(c); return AER_AI_E_INVALID; }
    c->fd = try_connect(c->dir);
    if (c->fd < 0 && (flags & AER_AI_CONNECT_AUTOSTART)) {
        /* lazy host: started on demand, exits when idle; no boot daemon */
        char exe[PATH_MAX];
        if (self_exe(exe, sizeof exe)) { free(c); return AER_AI_E_TRANSPORT; }
        mkdir(c->dir, 0700);
        char log[PATH_MAX + 16]; snprintf(log, sizeof log, "%s/host.log", c->dir);
        const char *argv[] = { exe, "--state", c->dir, "host", "serve", NULL };
        posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 1, log, O_WRONLY | O_CREAT | O_APPEND, 0600);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        posix_spawnattr_t at; posix_spawnattr_init(&at);
#ifdef POSIX_SPAWN_SETSID
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID); /* outlives the client's terminal */
#else
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
#endif
        pid_t pid;
        int r = posix_spawn(&pid, exe, &fa, &at, (char *const *)argv, environ);
        posix_spawn_file_actions_destroy(&fa); posix_spawnattr_destroy(&at);
        if (r) { free(c); return AER_AI_E_TRANSPORT; }
        for (int i = 0; i < 300 && c->fd < 0; i++) { usleep(10000); c->fd = try_connect(c->dir); }
    }
    if (c->fd < 0) { free(c); return AER_AI_E_TRANSPORT; }
    *out = c;
    return AER_AI_OK;
}
void aer_ai_disconnect(aer_ai_client *c) { if (!c) return; close(c->fd); aa_buf_free(&c->in); free(c); }

static aer_ai_status status_of(const aj *res) {
    if (!res) return AER_AI_E_TRANSPORT;
    if (aj_bool(res, "ok", false)) return AER_AI_OK;
    const char *code = aj_str(aj_get(res, "error"), "code", "internal");
    static const char *n[] = { "ok", "invalid_argument", "not_found", "permission_denied", "conflict", "unavailable", "internal", "timeout" };
    for (int i = 0; i < 8; i++) if (!strcmp(n[i], code)) return (aer_ai_status)i;
    return AER_AI_E_INTERNAL;
}

/* Sends one request and reads its response line. */
static aer_ai_status roundtrip(aer_ai_client *c, const char *cmd, const char *args_json, double timeout_s, aj **res) {
    *res = NULL;
    long long id = ++c->next_id;
    aa_buf req = {0};
    aa_buf_printf(&req, "{\"id\":%lld,\"cmd\":", id);
    aa_json_escape(&req, cmd, strlen(cmd));
    const char *tok = getenv("AER_AI_TOKEN"), *kind = getenv("AER_AI_CLIENT_KIND");
    aa_buf_puts(&req, ",\"client\":"); aa_json_escape(&req, kind ? kind : "sdk", strlen(kind ? kind : "sdk"));
    if (tok && *tok) { aa_buf_puts(&req, ",\"session_token\":"); aa_json_escape(&req, tok, strlen(tok)); }
    aa_buf_printf(&req, ",\"timeout_s\":%.3f,\"args\":%s}\n", timeout_s, args_json && *args_json ? args_json : "{}");
    const char *p = req.p; size_t left = req.n;
    while (left) {
        ssize_t k = write(c->fd, p, left);
        if (k < 0) { if (errno == EINTR) continue; aa_buf_free(&req); return AER_AI_E_TRANSPORT; }
        p += k; left -= (size_t)k;
    }
    aa_buf_free(&req);
    int64_t end = aa_mono_ms() + (int64_t)(timeout_s * 1000) + 5000; /* host enforces the deadline; this is a safety margin */
    for (;;) {
        char *nl = c->in.n ? memchr(c->in.p, '\n', c->in.n) : NULL;
        if (nl) {
            size_t ln = (size_t)(nl - c->in.p);
            const char *e;
            aj *frame = aj_parse(c->in.p, ln, &e);
            memmove(c->in.p, nl + 1, c->in.n - ln - 1); c->in.n -= ln + 1;
            if (frame && (long long)aj_num(frame, "id", 0) == id) { *res = aj_clone(aj_get(frame, "result")); aj_free(frame); return *res ? AER_AI_OK : AER_AI_E_TRANSPORT; }
            aj_free(frame);
            continue;
        }
        int64_t rem = end - aa_mono_ms();
        if (rem <= 0) return AER_AI_E_TIMEOUT;
        struct pollfd pf = { c->fd, POLLIN, 0 };
        int r = poll(&pf, 1, (int)(rem > 60000 ? 60000 : rem));
        if (r < 0 && errno != EINTR) return AER_AI_E_TRANSPORT;
        if (r <= 0) continue;
        char b[65536];
        ssize_t k = read(c->fd, b, sizeof b);
        if (k <= 0) return AER_AI_E_TRANSPORT;
        aa_buf_put(&c->in, b, (size_t)k);
    }
}

aer_ai_status aer_ai_call(aer_ai_client *c, const char *command, const char *args_json, double timeout_s, char **result_json) {
    if (!c || !command) return AER_AI_E_INVALID;
    if (result_json) *result_json = NULL;
    aj *res;
    aer_ai_status s = roundtrip(c, command, args_json, timeout_s > 0 ? timeout_s : 300, &res);
    if (s) return s;
    if (result_json) *result_json = aj_dump(res);
    s = status_of(res);
    aj_free(res);
    return s;
}

aer_ai_status aer_ai_follow(aer_ai_client *c, const char *sid, long long after, double timeout_s, aer_ai_event_cb cb, void *ctx, long long *cursor) {
    int64_t end = aa_mono_ms() + (int64_t)(timeout_s * 1000);
    long long cur = after;
    for (;;) {
        double rem = (double)(end - aa_mono_ms()) / 1000.0;
        if (rem <= 0) { if (cursor) *cursor = cur; return AER_AI_E_TIMEOUT; }
        aa_buf a = {0};
        aa_buf_puts(&a, "{\"session_id\":"); aa_json_escape(&a, sid, strlen(sid));
        aa_buf_printf(&a, ",\"after\":%lld,\"wait\":true,\"timeout_s\":%.3f}", cur, rem);
        aj *res; aer_ai_status s = roundtrip(c, "session.follow", a.p, rem, &res);
        aa_buf_free(&a);
        if (s) { if (cursor) *cursor = cur; return s; }
        s = status_of(res);
        if (s) { aj_free(res); if (cursor) *cursor = cur; return s; }
        aj *evs = aj_get(res, "events");
        int stop = 0;
        for (aj *e = evs ? evs->child : NULL; e && !stop; e = e->next) {
            char *js = aj_dump(e);
            long long seq = (long long)aj_num(e, "seq", 0);
            stop = cb ? cb(ctx, seq, js) : 0;
            free(js);
            cur = seq;
        }
        const char *st = aj_str(res, "state", "");
        bool over = !strcmp(st, "succeeded") || !strcmp(st, "failed") || !strcmp(st, "cancelled") || !strcmp(st, "uncertain") || !strcmp(st, "interrupted") || !strncmp(st, "waiting_", 8);
        bool none = !evs || !evs->len;
        aj_free(res);
        if (stop || (over && none)) { if (cursor) *cursor = cur; return AER_AI_OK; }
    }
}
