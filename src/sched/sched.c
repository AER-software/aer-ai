#include "sched.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    aa_sjob_state st;
    int64_t key;         /* priority*age - enqueue_ms: larger runs first (see model) */
    uint64_t order;      /* FIFO tie-break */
    int *deps; size_t nd;
    int *rdeps; size_t nr, rcap; /* dependents */
    unsigned pending;    /* unfinished deps */
    bool fail_fast, dep_failed;
    long heap_pos;       /* index in ready heap, -1 if absent */
} job;

struct aa_sched {
    job *j; size_t n, cap;
    int *heap; size_t hn, hcap;
    unsigned capacity, running;
    int64_t age_ms;
    uint64_t order;
};

aa_sched *aa_sched_new(unsigned capacity, int64_t age_ms) {
    aa_sched *s = calloc(1, sizeof *s);
    if (s) { s->capacity = capacity; s->age_ms = age_ms > 0 ? age_ms : 1; }
    return s;
}
void aa_sched_free(aa_sched *s) {
    if (!s) return;
    for (size_t i = 0; i < s->n; i++) { free(s->j[i].deps); free(s->j[i].rdeps); }
    free(s->j); free(s->heap); free(s);
}
void aa_sched_set_capacity(aa_sched *s, unsigned c) { s->capacity = c; }

static bool before(const aa_sched *s, int a, int b) {
    const job *x = &s->j[a], *y = &s->j[b];
    return x->key != y->key ? x->key > y->key : x->order < y->order;
}
static void hswap(aa_sched *s, size_t a, size_t b) {
    int t = s->heap[a]; s->heap[a] = s->heap[b]; s->heap[b] = t;
    s->j[s->heap[a]].heap_pos = (long)a; s->j[s->heap[b]].heap_pos = (long)b;
}
static void hup(aa_sched *s, size_t i) { while (i && before(s, s->heap[i], s->heap[(i - 1) / 2])) { hswap(s, i, (i - 1) / 2); i = (i - 1) / 2; } }
static void hdown(aa_sched *s, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < s->hn && before(s, s->heap[l], s->heap[m])) m = l;
        if (r < s->hn && before(s, s->heap[r], s->heap[m])) m = r;
        if (m == i) return;
        hswap(s, i, m); i = m;
    }
}
static int hpush(aa_sched *s, int id) {
    if (s->hn == s->hcap) {
        size_t nc = s->hcap ? s->hcap * 2 : 16;
        int *h = realloc(s->heap, nc * sizeof *h); if (!h) return -1;
        s->heap = h; s->hcap = nc;
    }
    s->heap[s->hn] = id; s->j[id].heap_pos = (long)s->hn; s->hn++;
    hup(s, s->hn - 1); return 0;
}
static void hremove(aa_sched *s, int id) {
    long p = s->j[id].heap_pos;
    if (p < 0) return;
    s->hn--;
    if ((size_t)p != s->hn) { hswap(s, (size_t)p, s->hn); hdown(s, (size_t)p); hup(s, (size_t)p); }
    s->j[id].heap_pos = -1;
}
static int make_ready(aa_sched *s, int id) { s->j[id].st = SJ_READY; return hpush(s, id); }

int aa_sched_add(aa_sched *s, int prio, int64_t now, const int *deps, size_t nd, bool ff) {
    for (size_t i = 0; i < nd; i++) if (deps[i] < 0 || (size_t)deps[i] >= s->n) return -1;
    if (s->n == s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 16;
        job *j = realloc(s->j, nc * sizeof *j); if (!j) return -1;
        s->j = j; s->cap = nc;
    }
    int id = (int)s->n;
    job *x = &s->j[id];
    memset(x, 0, sizeof *x);
    x->heap_pos = -1; x->fail_fast = ff; x->order = s->order++;
    x->key = (int64_t)prio * s->age_ms - now;
    if (nd) { x->deps = malloc(nd * sizeof *x->deps); if (!x->deps) return -1; memcpy(x->deps, deps, nd * sizeof *deps); x->nd = nd; }
    s->n++;
    for (size_t i = 0; i < nd; i++) {
        job *d = &s->j[deps[i]];
        if (d->nr == d->rcap) { size_t nc = d->rcap ? d->rcap * 2 : 4; int *r = realloc(d->rdeps, nc * sizeof *r); if (!r) return -1; d->rdeps = r; d->rcap = nc; }
        d->rdeps[d->nr++] = id;
        if (d->st == SJ_FAILED || d->st == SJ_CANCELLED || d->st == SJ_SKIPPED) x->dep_failed = true;
        else if (d->st != SJ_DONE) x->pending++;
    }
    if (x->dep_failed && x->fail_fast) x->st = SJ_SKIPPED;
    else if (x->pending) x->st = SJ_BLOCKED;
    else if (make_ready(s, id)) return -1;
    return id;
}

static bool reaches(const aa_sched *s, int from, int to, unsigned char *seen) {
    /* iterative DFS: O(V+E), explicit stack bounded by V (each node pushed once) */
    int *st = malloc(s->n * sizeof *st);
    if (!st) return true; /* fail closed: treat as cycle */
    size_t sp = 0; st[sp++] = from; seen[from] = 1;
    bool hit = false;
    while (sp && !hit) {
        int v = st[--sp];
        if (v == to) { hit = true; break; }
        for (size_t i = 0; i < s->j[v].nd; i++) { int d = s->j[v].deps[i]; if (!seen[d]) { seen[d] = 1; st[sp++] = d; } }
    }
    free(st);
    return hit;
}
int aa_sched_add_dep(aa_sched *s, int job_, int dep) {
    if (job_ < 0 || dep < 0 || (size_t)job_ >= s->n || (size_t)dep >= s->n) return -1;
    job *x = &s->j[job_];
    if (x->st != SJ_BLOCKED && x->st != SJ_READY) return -1; /* too late to gate it */
    unsigned char *seen = calloc(s->n, 1);
    if (!seen) return -1;
    bool cyc = reaches(s, dep, job_, seen); /* edge job->dep closes a cycle iff dep already reaches job */
    free(seen);
    if (cyc) return -1;
    int *nd = realloc(x->deps, (x->nd + 1) * sizeof *nd); if (!nd) return -1;
    x->deps = nd; x->deps[x->nd++] = dep;
    job *d = &s->j[dep];
    if (d->nr == d->rcap) { size_t nc = d->rcap ? d->rcap * 2 : 4; int *r = realloc(d->rdeps, nc * sizeof *r); if (!r) return -1; d->rdeps = r; d->rcap = nc; }
    d->rdeps[d->nr++] = job_;
    if (d->st == SJ_DONE) return 0;
    if (d->st == SJ_FAILED || d->st == SJ_CANCELLED || d->st == SJ_SKIPPED) {
        x->dep_failed = true;
        if (x->fail_fast) { hremove(s, job_); x->st = SJ_SKIPPED; }
        return 0;
    }
    if (x->st == SJ_READY) { hremove(s, job_); x->st = SJ_BLOCKED; }
    x->pending++;
    return 0;
}

static void settle(aa_sched *s, int id, bool ok);
static void release_dependents(aa_sched *s, int id, bool ok) {
    job *x = &s->j[id];
    for (size_t i = 0; i < x->nr; i++) {
        job *d = &s->j[x->rdeps[i]];
        if (d->st != SJ_BLOCKED) continue;
        if (!ok) d->dep_failed = true;
        if (d->pending) d->pending--;
        if (!ok && d->fail_fast) settle(s, x->rdeps[i], false); /* skip and propagate */
        else if (!d->pending) make_ready(s, x->rdeps[i]);
    }
}
static void settle(aa_sched *s, int id, bool ok) {
    /* only called on BLOCKED dependents: they become SKIPPED; recursion depth <= chain length */
    s->j[id].st = SJ_SKIPPED;
    release_dependents(s, id, ok);
}

size_t aa_sched_dispatch(aa_sched *s, int *out, size_t max) {
    size_t k = 0;
    while (k < max && s->running < s->capacity && s->hn) {
        int id = s->heap[0];
        hremove(s, id);
        s->j[id].st = SJ_RUNNING; s->running++;
        out[k++] = id;
    }
    return k;
}
int aa_sched_finish(aa_sched *s, int id, bool ok) {
    if (id < 0 || (size_t)id >= s->n) return -1;
    job *x = &s->j[id];
    if (x->st == SJ_RUNNING) s->running--;
    else if (x->st != SJ_WAITING) return -1;
    x->st = ok ? SJ_DONE : SJ_FAILED;
    release_dependents(s, id, ok);
    return 0;
}
int aa_sched_cancel(aa_sched *s, int id) {
    if (id < 0 || (size_t)id >= s->n) return -1;
    job *x = &s->j[id];
    switch (x->st) {
    case SJ_RUNNING: s->running--; break;
    case SJ_READY: hremove(s, id); break;
    case SJ_BLOCKED: case SJ_WAITING: break;
    default: return -1;
    }
    x->st = SJ_CANCELLED;
    release_dependents(s, id, false);
    return 0;
}
int aa_sched_wait(aa_sched *s, int id) {
    if (id < 0 || (size_t)id >= s->n || s->j[id].st != SJ_RUNNING) return -1;
    s->j[id].st = SJ_WAITING; s->running--;
    return 0;
}
int aa_sched_unwait(aa_sched *s, int id, int64_t now) {
    (void)now; /* keeps its original key: waiting counts as age, so a resumed parent is not starved */
    if (id < 0 || (size_t)id >= s->n || s->j[id].st != SJ_WAITING) return -1;
    return make_ready(s, id);
}
aa_sjob_state aa_sched_state(const aa_sched *s, int id) { return s->j[id].st; }
unsigned aa_sched_running(const aa_sched *s) { return s->running; }
size_t aa_sched_count(const aa_sched *s, aa_sjob_state st) {
    size_t c = 0; for (size_t i = 0; i < s->n; i++) c += s->j[i].st == st; return c;
}
const char *aa_sched_check(const aa_sched *s) {
    unsigned run = 0; size_t ready = 0;
    for (size_t i = 0; i < s->n; i++) {
        const job *x = &s->j[i];
        run += x->st == SJ_RUNNING;
        if (x->st == SJ_READY) { ready++; if (x->heap_pos < 0 || s->heap[x->heap_pos] != (int)i) return "ready job not in heap"; }
        else if (x->heap_pos >= 0) return "non-ready job in heap";
        if (x->st == SJ_BLOCKED && !x->pending) return "blocked job with no pending deps";
    }
    if (run != s->running) return "running count mismatch";
    if (run > s->capacity) return "capacity exceeded";
    if (ready != s->hn) return "heap size mismatch";
    for (size_t i = 1; i < s->hn; i++) if (before(s, s->heap[i], s->heap[(i - 1) / 2])) return "heap order";
    return NULL;
}

/* ---- timers ---- */
static bool tl(const aa_timer *a, const aa_timer *b) { return a->at != b->at ? a->at < b->at : a->id < b->id; }
int aa_timers_push(aa_timers *t, int64_t at, uint64_t id, uint32_t gen) {
    if (t->n == t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 16;
        aa_timer *h = realloc(t->h, nc * sizeof *h); if (!h) return -1;
        t->h = h; t->cap = nc;
    }
    size_t i = t->n++;
    t->h[i] = (aa_timer){ at, id, gen };
    while (i && tl(&t->h[i], &t->h[(i - 1) / 2])) { aa_timer x = t->h[i]; t->h[i] = t->h[(i - 1) / 2]; t->h[(i - 1) / 2] = x; i = (i - 1) / 2; }
    return 0;
}
bool aa_timers_peek(const aa_timers *t, aa_timer *out) { if (!t->n) return false; *out = t->h[0]; return true; }
bool aa_timers_pop(aa_timers *t, aa_timer *out) {
    if (!t->n) return false;
    *out = t->h[0];
    t->h[0] = t->h[--t->n];
    size_t i = 0;
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < t->n && tl(&t->h[l], &t->h[m])) m = l;
        if (r < t->n && tl(&t->h[r], &t->h[m])) m = r;
        if (m == i) break;
        aa_timer x = t->h[i]; t->h[i] = t->h[m]; t->h[m] = x; i = m;
    }
    return true;
}
void aa_timers_free(aa_timers *t) { free(t->h); *t = (aa_timers){0}; }
