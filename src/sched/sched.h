/* Capacity scheduler: dependency DAG, fixed worker capacity, priorities with linear aging,
 * fail-fast or independent dependents, and parents that release their slot while waiting for a
 * child. Pure (time is passed in). See docs/models/scheduler.md for the derivations. */
#ifndef AA_SCHED_H
#define AA_SCHED_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef enum { SJ_BLOCKED, SJ_READY, SJ_RUNNING, SJ_WAITING, SJ_DONE, SJ_FAILED, SJ_CANCELLED, SJ_SKIPPED } aa_sjob_state;

typedef struct aa_sched aa_sched;
/* age_ms: one priority level is gained per age_ms of waiting. */
aa_sched *aa_sched_new(unsigned capacity, int64_t age_ms);
void aa_sched_free(aa_sched *s);
void aa_sched_set_capacity(aa_sched *s, unsigned capacity);
/* Adds a job; deps are earlier job ids. fail_fast: a failed dependency skips this job (otherwise
 * it still runs). Returns id >= 0, or -1 (bad dep / OOM). Adding a node whose deps all exist
 * cannot create a cycle. */
int aa_sched_add(aa_sched *s, int priority, int64_t now_ms, const int *deps, size_t ndeps, bool fail_fast);
/* Adds edge job -> dep after the fact; rejected (-1) if it would create a cycle (O(V+E)). */
int aa_sched_add_dep(aa_sched *s, int job, int dep);
/* Moves up to free capacity of ready jobs to RUNNING; writes their ids; returns count. */
size_t aa_sched_dispatch(aa_sched *s, int *out, size_t max);
int aa_sched_finish(aa_sched *s, int job, bool ok);   /* RUNNING|WAITING -> DONE/FAILED */
int aa_sched_cancel(aa_sched *s, int job);            /* any non-terminal -> CANCELLED */
int aa_sched_wait(aa_sched *s, int job);              /* RUNNING -> WAITING, releases slot */
int aa_sched_unwait(aa_sched *s, int job, int64_t now_ms); /* WAITING -> READY (needs a slot again) */
aa_sjob_state aa_sched_state(const aa_sched *s, int job);
unsigned aa_sched_running(const aa_sched *s);
size_t aa_sched_count(const aa_sched *s, aa_sjob_state st);
/* invariant check for tests/explorer: running <= capacity, each running job counted once,
 * ready set == ready-heap contents. Returns NULL or a description of the violation. */
const char *aa_sched_check(const aa_sched *s);

/* Timer min-heap with O(log J) insert/pop and lazy cancellation via generation numbers. */
typedef struct { int64_t at; uint64_t id; uint32_t gen; } aa_timer;
typedef struct { aa_timer *h; size_t n, cap; } aa_timers;
int aa_timers_push(aa_timers *t, int64_t at, uint64_t id, uint32_t gen);
bool aa_timers_peek(const aa_timers *t, aa_timer *out);
bool aa_timers_pop(aa_timers *t, aa_timer *out);
void aa_timers_free(aa_timers *t);
#endif
