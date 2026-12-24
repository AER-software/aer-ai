#include "proc.h"
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

extern char **environ;

int64_t aa_now_ms(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
int64_t aa_mono_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
int aa_set_nonblock(int fd) { int f = fcntl(fd, F_GETFL); return f < 0 ? -1 : fcntl(fd, F_SETFL, f | O_NONBLOCK); }

static int cloexec_pipe(int p[2]) {
    if (pipe(p)) return -1;
    fcntl(p[0], F_SETFD, FD_CLOEXEC); fcntl(p[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

static int spawn_pty(aa_proc *p, const aa_spawn_opts *o) {
    struct winsize ws = { .ws_row = o->rows ? o->rows : 24, .ws_col = o->cols ? o->cols : 80 };
    int master;
    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0) return -errno;
    if (pid == 0) {
        /* child: only async-signal-safe calls until exec */
        if (o->cwd && chdir(o->cwd)) _exit(127);
        signal(SIGPIPE, SIG_DFL); signal(SIGINT, SIG_DFL);
        if (o->env) execve(o->argv[0], (char *const *)o->argv, (char *const *)o->env);
        else execv(o->argv[0], (char *const *)o->argv);
        _exit(127);
    }
    fcntl(master, F_SETFD, FD_CLOEXEC);
    p->pid = pid; p->in = p->out = master; p->err = -1; p->pty = true; /* forkpty: setsid => own group */
    return 0;
}

int aa_proc_spawn(aa_proc *p, const aa_spawn_opts *o) {
    memset(p, 0, sizeof *p);
    p->in = p->out = p->err = -1;
    p->started_ms = aa_mono_ms();
    if (!o->argv || !o->argv[0] || o->argv[0][0] != '/') return -EINVAL;
    if (o->pty) return spawn_pty(p, o);
    int pi[2] = {-1, -1}, po[2] = {-1, -1}, pe[2] = {-1, -1};
    if (cloexec_pipe(pi) || cloexec_pipe(po) || (!o->merge_stderr && cloexec_pipe(pe))) {
        int e = errno;
        for (int i = 0; i < 2; i++) { if (pi[i] >= 0) close(pi[i]); if (po[i] >= 0) close(po[i]); if (pe[i] >= 0) close(pe[i]); }
        return -e;
    }
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pi[0], 0);
    posix_spawn_file_actions_adddup2(&fa, po[1], 1);
    posix_spawn_file_actions_adddup2(&fa, o->merge_stderr ? po[1] : pe[1], 2);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || (defined(__ANDROID__) && __ANDROID_API__ < 34)
    if (o->cwd) { posix_spawn_file_actions_destroy(&fa); for (int i = 0; i < 2; i++) { close(pi[i]); close(po[i]); if (pe[i] >= 0) close(pe[i]); } return -ENOTSUP; } /* companions never run agents */
#else
    if (o->cwd) posix_spawn_file_actions_addchdir_np(&fa, o->cwd); /* _np form: available back to macOS 10.15 / glibc 2.29 */
#endif
#pragma GCC diagnostic pop
    posix_spawnattr_t at; posix_spawnattr_init(&at);
    sigset_t def; sigemptyset(&def); sigaddset(&def, SIGPIPE); sigaddset(&def, SIGINT); sigaddset(&def, SIGTERM);
    sigset_t none; sigemptyset(&none);
    posix_spawnattr_setsigdefault(&at, &def);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setpgroup(&at, 0); /* own process group: stop signals reach the whole tree */
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    pid_t pid;
    int r = posix_spawn(&pid, o->argv[0], &fa, &at, (char *const *)o->argv, o->env ? (char *const *)o->env : environ);
    posix_spawn_file_actions_destroy(&fa); posix_spawnattr_destroy(&at);
    close(pi[0]); close(po[1]); if (pe[1] >= 0) close(pe[1]);
    if (r) { close(pi[1]); close(po[0]); if (pe[0] >= 0) close(pe[0]); return -r; }
    p->pid = pid; p->in = pi[1]; p->out = po[0]; p->err = pe[0];
    return 0;
}

bool aa_proc_poll_exit(aa_proc *p) {
    if (p->exited) return true;
    if (p->pid <= 0) return true;
    int st;
    pid_t r = waitpid(p->pid, &st, WNOHANG);
    if (r == p->pid) { p->exited = true; p->status = st; }
    else if (r < 0 && errno == ECHILD) { p->exited = true; p->status = 0x7f00; } /* reaped elsewhere: unknown */
    return p->exited;
}
int aa_proc_wait(aa_proc *p, int timeout_ms) {
    int64_t end = aa_mono_ms() + timeout_ms;
    while (!aa_proc_poll_exit(p)) {
        if (aa_mono_ms() >= end) return 1;
        struct timespec ts = { 0, 2 * 1000 * 1000 }; nanosleep(&ts, NULL);
    }
    return 0;
}
/* exited but not reaped: the zombie keeps its pid, and so its process group id, from being reused */
static bool zombie(const aa_proc *p) {
    siginfo_t si; memset(&si, 0, sizeof si);
    return waitid(P_PID, (id_t)p->pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == p->pid;
}
static int wait_zombie(const aa_proc *p, int timeout_ms) {
    int64_t end = aa_mono_ms() + timeout_ms;
    while (!zombie(p)) { if (aa_mono_ms() >= end) return 1; struct timespec ts = { 0, 2 * 1000 * 1000 }; nanosleep(&ts, NULL); }
    return 0;
}
int aa_proc_stop(aa_proc *p, int grace_ms, int kill_ms) {
    if (p->exited || p->pid <= 0) return 0; /* reaped: its pid may belong to someone else now, never signal it */
    /* every signal goes while the leader is unreaped (running or a zombie), so the group id is still ours */
    int sigs[3] = { SIGINT, SIGTERM, SIGKILL }, waits[3] = { grace_ms, kill_ms, 1000 };
    for (int i = 0; i < 3; i++) { if (zombie(p)) break; killpg(p->pid, sigs[i]); if (!wait_zombie(p, waits[i])) break; }
    if (!zombie(p)) return -1;
    killpg(p->pid, SIGKILL); /* stragglers that outlived the leader */
    aa_proc_poll_exit(p);
    return 0;
}
void aa_proc_close_fds(aa_proc *p) {
    if (p->in >= 0) close(p->in);
    if (p->out >= 0 && p->out != p->in) close(p->out);
    if (p->err >= 0) close(p->err);
    p->in = p->out = p->err = -1;
}
int aa_proc_exit_code(const aa_proc *p) {
    if (WIFEXITED(p->status)) return WEXITSTATUS(p->status);
    if (WIFSIGNALED(p->status)) return 128 + WTERMSIG(p->status);
    return -1;
}
int aa_proc_resize(aa_proc *p, unsigned short rows, unsigned short cols) {
    if (!p->pty) return -1;
    struct winsize ws = { .ws_row = rows, .ws_col = cols };
    return ioctl(p->in, TIOCSWINSZ, &ws);
}

static bool inside(const char *dir, const char *root) {
    if (!root || !*root) return false;
    char a[PATH_MAX], b[PATH_MAX];
    if (!realpath(dir, a) || !realpath(root, b)) return false;
    size_t n = strlen(b);
    return !strncmp(a, b, n) && (a[n] == '/' || a[n] == 0);
}
int aa_which(const char *cmd, const char *exclude_root, char *out, size_t n) {
    if (!cmd || !*cmd) return -1;
    if (strchr(cmd, '/')) {
        if (cmd[0] != '/') return -1;       /* relative paths could resolve into the checkout */
        char d[PATH_MAX]; snprintf(d, sizeof d, "%s", cmd);
        char *sl = strrchr(d, '/'); *sl = 0;
        if (inside(*d ? d : "/", exclude_root)) return -2;
        if (access(cmd, X_OK)) return -1;
        snprintf(out, n, "%s", cmd); return 0;
    }
    const char *home = getenv("HOME");
    char extra[PATH_MAX * 2];
    snprintf(extra, sizeof extra, "%s:/opt/homebrew/bin:/usr/local/bin:%s/.local/bin", getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin", home ? home : "/nonexistent");
    char *save = NULL; int blocked = 0;
    for (char *d = strtok_r(extra, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        if (d[0] != '/') continue;                  /* "" or "." in PATH: never trusted */
        if (inside(d, exclude_root)) { blocked = 1; continue; } /* never run a binary from the checkout */
        char p[PATH_MAX];
        if (snprintf(p, sizeof p, "%s/%s", d, cmd) >= (int)sizeof p) continue;
        struct stat st;
        if (!stat(p, &st) && S_ISREG(st.st_mode) && !access(p, X_OK)) { snprintf(out, n, "%s", p); return 0; }
    }
    return blocked ? -2 : -1;
}

int aa_run_capture(const char *const *argv, const char *cwd, int timeout_ms, char *out, size_t cap, int *code) {
    aa_proc p;
    aa_spawn_opts o = { .argv = argv, .cwd = cwd, .merge_stderr = true };
    int r = aa_proc_spawn(&p, &o);
    if (r) return r;
    close(p.in); p.in = -1;
    size_t n = 0;
    int64_t end = aa_mono_ms() + timeout_ms;
    for (;;) {
        int64_t left = end - aa_mono_ms();
        if (left <= 0) { aa_proc_stop(&p, 200, 200); aa_proc_close_fds(&p); if (cap) out[n < cap ? n : cap - 1] = 0; return -ETIMEDOUT; }
        struct pollfd pf = { p.out, POLLIN, 0 };
        int k = poll(&pf, 1, (int)(left > 100 ? 100 : left));
        if (k < 0 && errno != EINTR) break;
        if (k > 0) {
            char buf[4096];
            ssize_t m = read(p.out, buf, sizeof buf);
            if (m <= 0) break;
            if (cap && n < cap - 1) { size_t c = (size_t)m < cap - 1 - n ? (size_t)m : cap - 1 - n; memcpy(out + n, buf, c); n += c; }
        }
    }
    if (cap) out[n] = 0;
    int64_t left = end - aa_mono_ms();
    if (aa_proc_wait(&p, (int)(left > 0 ? left : 1))) { aa_proc_stop(&p, 200, 200); aa_proc_close_fds(&p); return -ETIMEDOUT; }
    aa_proc_close_fds(&p);
    if (code) *code = aa_proc_exit_code(&p);
    return 0;
}
