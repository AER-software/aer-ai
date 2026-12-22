/* The aer ai host: one per user and trust domain. Owns the durable model (journal-backed
 * collections), agent processes, decisions, timers and schedules. Every surface (native UI, CLI,
 * MCP, SDK, mobile, web companion) calls the same command registry, aa_host_call. */
#ifndef AA_HOST_H
#define AA_HOST_H
#include "core/json.h"
#include "store/journal.h"
#include "core/fsm.h"
#include "sched/sched.h"
#include "policy/decision.h"
#include "platform/proc.h"
#include "agents/agents.h"
#include <stdbool.h>
#include <stdint.h>

typedef enum { AC_COLL_PROJECTS, AC_COLL_SESSIONS, AC_COLL_DECISIONS, AC_COLL_NOTES, AC_COLL_SCHEDULES,
               AC_COLL_ROUTES, AC_COLL_SOURCES, AC_COLL_EVLOG, AC_COLL_HOSTS, AC_COLL_DEVICES, AC_COLL_GRANTS,
               AC_COLL_MAIL, AC_COLL_TASKS, AC_COLL_ORG, AC_COLL_SETTINGS, AC_COLL__COUNT } aa_coll_id;

typedef struct { char id[48]; aj *v; } aa_obj;
typedef struct { aa_obj *o; size_t n, cap; } aa_coll;

typedef struct { int64_t seq; char *json; } aa_tev;              /* transcript event */
/* pty_* : the hot window of terminal output kept in memory (F037); older chunks live in the term log */
typedef struct { char sid[48]; aa_tev *e; size_t n, cap; size_t pty_bytes, pty_lines; int64_t evicted_to_seq; size_t evicted_events; } aa_transcript;

typedef struct aa_run {
    char sid[48];
    aa_proc proc;
    const aa_profile *prof;
    aa_profile term_prof;  /* F017: the agent's profile as a terminal (raw pty), when the session's surface is terminal */
    aa_buf line;          /* partial output line (never rendered as complete text) */
    int attempt;
    uint64_t gen;         /* fencing generation for this attempt */
    bool cancel_requested;
    int64_t cancel_at;
    int sched_job;
    bool done;
} aa_run;

typedef struct {
    const char *kind;      /* "ui" "cli" "mcp" "sdk" "mobile" "web" "agent" */
    const char *client_id;
    const char *session_id;/* calling agent's session (MCP from inside an agent), or NULL */
    const char *principal; /* authenticated principal */
    const char *org;       /* organization scope ("" = personal) */
} aa_caller;

typedef struct aa_host aa_host;
typedef void (*aa_host_listener)(void *ctx, int64_t seq, const char *sid, const char *json);

typedef struct {
    bool durable;          /* fsync journal (default true) */
    unsigned capacity;     /* concurrent agent runs (default 4) */
    bool fixture_only;     /* offline deterministic mode: only the fixture agent may start */
    const char *self_exe;  /* path to aer-ai (for the MCP approval bridge) */
} aa_host_opts;

aa_host *aa_host_open(const char *state_dir, const aa_host_opts *o, const char **err);
void aa_host_close(aa_host *h);       /* detaches: running children keep running only under serve */
void aa_host_shutdown(aa_host *h);    /* stops all owned children (explicit termination) */
/* Executes a command; writes a JSON object to out ({"ok":true,...} or {"ok":false,"error":{...}}).
 * Returns 0 on success, or a positive error class. */
int aa_host_call(aa_host *h, const aa_caller *c, const char *cmd, const aj *args, aa_buf *out);
/* One loop iteration: read agent output, reap, fire timers, expire decisions, dispatch queued
 * work. Blocks at most timeout_ms (sleeps on OS readiness; no busy polling). */
int aa_host_step(aa_host *h, int timeout_ms);
/* For an external event loop: collect fds (timeout_ms: in/out, -1 = infinite) then process. */
struct pollfd;
int aa_host_pollfds(aa_host *h, struct pollfd *pf, int max, int *timeout_ms);
void aa_host_process(aa_host *h, struct pollfd *pf, int n);
/* Creates a permission decision for a session (agent protocol or MCP approval bridge). Returns 0
 * pending, 1 auto-allowed, 2 auto-denied (plan mode); id gets the decision id. */
int aa_host_request_permission(aa_host *h, const char *sid, const char *op_kind, const char *detail,
                               const aj *argv, const char *agent_req, bool bridge, char id[48]);
bool aa_host_busy(const aa_host *h);  /* any running/queued/waiting work or pending timers */
void aa_host_listen(aa_host *h, aa_host_listener fn, void *ctx);
int64_t aa_host_now(aa_host *h);
void aa_host_set_clock(aa_host *h, int64_t (*now)(void)); /* deterministic tests */
const char *aa_host_dir(const aa_host *h);
/* Model access for the command layer. */
aa_coll *aa_host_coll(aa_host *h, aa_coll_id c);
aa_obj *aa_coll_get(aa_coll *c, const char *id);
aa_transcript *aa_host_transcript(aa_host *h, const char *sid);
/* Removes a session's transcript from memory (purge). Call aa_host_checkpoint after, so the text
 * also leaves the journal (the checkpoint truncates it). */
void aa_host_transcript_drop(aa_host *h, const char *sid);
/* Durable mutation: journal first, then apply. Takes ownership of v. */
int aa_host_put(aa_host *h, aa_coll_id c, const char *id, aj *v);
void aa_host_gc(aa_host *h);
int aa_host_sync(aa_host *h); /* 0 when everything written so far is durable */
int64_t aa_host_seq(const aa_host *h); /* last committed change */
#include <sys/types.h>
const char *aa_host_session_for_pgid(aa_host *h, pid_t pgid); /* frees values replaced since the last call; call between operations */
int aa_host_del(aa_host *h, aa_coll_id c, const char *id);
int64_t aa_host_event(aa_host *h, const char *sid, aj *ev); /* append transcript event; returns seq */
void aa_host_term_set_keep(aa_host *h, uint64_t bytes); /* F037 retention size per session */
uint64_t aa_host_term_keep(const aa_host *h);
int aa_host_term_expire(aa_host *h, const char *sid, int64_t max_age_s, int64_t now_s); /* drops files last written before the age; returns how many */
void aa_host_term_path(aa_host *h, const char *sid, int which, char *out, size_t n); /* 0 log, 1 rotated, 2 dropped count */
int aa_host_term_redact(aa_host *h, const char *sid, const char *needle, const char *with); /* replacements, or -1 */
void aa_host_term_drop(aa_host *h, const char *sid);
void aa_host_new_id(aa_host *h, const char *prefix, char out[48]);
/* agent runtime */
int aa_host_start_run(aa_host *h, const char *sid, const char *prompt, aa_buf *err);
int aa_host_send_input(aa_host *h, const char *sid, const char *kind, const char *id, bool allow, const char *text);
int aa_host_stop_run(aa_host *h, const char *sid);
aa_run *aa_host_find_run(aa_host *h, const char *sid);
int aa_host_transition(aa_host *h, const char *sid, aa_event e); /* FSM-checked state change */
const char *aa_coll_name(aa_coll_id c);
int aa_host_checkpoint(aa_host *h);
/* Hook used by the command layer to (re)compute schedule timers. */
void aa_host_arm_timer(aa_host *h, int64_t at, const char *sched_id);
#endif
