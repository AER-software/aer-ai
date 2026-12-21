/* Child processes: prepared argv + env (never a shell string), own process group, pipes or a PTY,
 * interrupt -> grace -> terminate -> reap. POSIX (macOS, Linux). */
#ifndef AA_PROC_H
#define AA_PROC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    pid_t pid;          /* also the process group id */
    int in, out, err;   /* parent ends; -1 if closed. With pty: in == out == master, err = -1 */
    bool pty;
    bool exited; int status; /* raw wait status */
    int64_t started_ms;
} aa_proc;

typedef struct {
    const char *const *argv;  /* argv[0] must be an absolute path (resolved by the caller) */
    const char *const *env;   /* full environment, NULL = inherit */
    const char *cwd;
    bool pty; unsigned short rows, cols;
    bool merge_stderr;
} aa_spawn_opts;

int aa_proc_spawn(aa_proc *p, const aa_spawn_opts *o); /* 0 or -errno */
/* Graceful stop: SIGINT to the group, then SIGTERM after grace_ms, then SIGKILL after kill_ms.
 * Blocks at most grace_ms + kill_ms + 50 ms. Returns 0 when reaped. */
int aa_proc_stop(aa_proc *p, int grace_ms, int kill_ms);
bool aa_proc_poll_exit(aa_proc *p);   /* non-blocking reap */
int aa_proc_wait(aa_proc *p, int timeout_ms); /* 0 exited, 1 timeout */
void aa_proc_close_fds(aa_proc *p);
int aa_proc_exit_code(const aa_proc *p); /* exit code, or 128+signal */
int aa_proc_resize(aa_proc *p, unsigned short rows, unsigned short cols);
int64_t aa_now_ms(void);      /* wall clock */
int64_t aa_mono_ms(void);     /* monotonic */
int aa_set_nonblock(int fd);
/* Resolve a command name against trusted directories only: absolute PATH entries that are not
 * inside `exclude_root` (the checkout) and not the current directory. out gets an absolute path. */
int aa_which(const char *cmd, const char *exclude_root, char *out, size_t n);
/* Run argv to completion with a timeout, capturing up to cap bytes of stdout+stderr. */
int aa_run_capture(const char *const *argv, const char *cwd, int timeout_ms, char *out, size_t cap, int *exit_code);
#endif
