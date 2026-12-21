/* Bounded state-space explorer (spec §5). Configuration: 2 worker slots, 2 clients, 3 jobs,
 * 2 host generations, a reorderable client→host channel with duplicate delivery.
 * Actions: dispatch, spawn, ask approval, client send (allow/deny), deliver (in any order, with
 * duplication), use (execute the approved effect), revoke, timeout, stop, cancel-done, finish,
 * crash (generation bump), reconnect, reconcile.
 * The transition relation calls the production code (aa_fsm_next, aa_dec_*), so the check is of
 * the real FSM and decision logic, not a re-implementation. BFS gives shortest counterexamples.
 *
 * Invariants checked after every transition:
 *  I1 slots in use <= capacity, and a job holds a slot iff its state needs one
 *  I2 a decision leaves PENDING at most once and never returns to it
 *  I3 an approved effect runs at most once, only after ALLOW, only in the generation that asked
 *  I4 no job is RUNNING/waiting under an older host generation (no stale writer after crash)
 *  I5 SUCCEEDED only after a clean exit in the generation that ran it
 *  I6 every action the host must take (crash, stop, resolve) is a legal FSM edge
 *
 * Usage: verify_explore [--depth N] [--mutant none|no-fence|no-revision|double-use] [--quiet]
 * Bounded coverage is not an unbounded proof: results hold for this configuration and depth. */
#include "core/fsm.h"
#include "policy/decision.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NJ 3
#define NC 2
#define CAP 2
#define MAXGEN 2
#define CHAN 3

typedef struct {
    uint8_t st;       /* aa_state */
    uint8_t gen;      /* host generation of the current attempt */
    uint8_t slot;     /* holds a worker slot */
    uint8_t dst;      /* aa_dec_state; 0xff = no decision */
    uint8_t drev;     /* decision revision */
    uint8_t dgen;     /* generation the decision is bound to */
    uint8_t left_pending; /* times the decision left PENDING (I2) */
    uint8_t effects;  /* effects executed for the current decision (I3) */
    uint8_t exited_ok;/* clean exit observed in gen (I5) */
    uint8_t stale_effect; /* an effect executed while the host generation differed from the decision's */
} job_t;
typedef struct { uint8_t used, job, allow, rev, gen, dup; } msg_t;
typedef struct {
    job_t j[NJ];
    msg_t ch[CHAN];
    uint8_t gen, conn; /* conn: bit per client */
} state_t;

/* Mutants remove a whole guard chain (single guards are masked by defense in depth, which the
 * unmutated run demonstrates): 1 no-fence = no generation fence, no cancel on crash, use bound
 * to the old generation; 2 no-use-check = effect without aa_dec_use (ignores revocation);
 * 3 double-use = a consumed allow-once decision is used again. */
static int mutant;
static const char *MUT[] = { "none", "no-fence", "no-use-check", "double-use" };

static bool needs_slot(int st) {
    return st == AA_ST_STARTING || st == AA_ST_RUNNING || st == AA_ST_WAIT_APPROVAL || st == AA_ST_WAIT_REPLY ||
           st == AA_ST_CANCEL_PENDING || st == AA_ST_COMPLETING || st == AA_ST_PAUSED || st == AA_ST_RATE_LIMITED;
}

/* ---- decision bridge: rebuild a production aa_decision from the compact fields ---- */
static void mkdec(const job_t *j, aa_decision *d) {
    aa_dec_init(d, "d", "exec:make test", "local", "u", "/p", j->dgen, "dg", 0, 1000, false);
    d->st = (aa_dec_state)j->dst; d->revision = j->drev;
}
static void putdec(job_t *j, const aa_decision *d) {
    if (j->dst == AD_PENDING && d->st != AD_PENDING) j->left_pending++;
    j->dst = (uint8_t)d->st; j->drev = (uint8_t)d->revision;
}

/* ---- successor generation ---- */
typedef struct { state_t s; char label[48]; } succ_t;
static char viol[256];

static bool fsm(job_t *j, aa_event e) {
    aa_state n = aa_fsm_next((aa_state)j->st, e);
    if (n == AA_ST_INVALID) return false;
    j->st = (uint8_t)n; j->slot = needs_slot(n);
    return true;
}

static int successors(const state_t *s, succ_t *out) {
    int n = 0;
    int used = 0; for (int i = 0; i < NJ; i++) used += s->j[i].slot;
#define EMIT(fmt, ...) do { snprintf(out[n].label, sizeof out[n].label, fmt, __VA_ARGS__); n++; } while (0)
    for (int i = 0; i < NJ; i++) {
        const job_t *jj = &s->j[i];
        /* dispatch (capacity-limited) */
        if (jj->st == AA_ST_QUEUED && used < CAP) { out[n].s = *s; job_t *j = &out[n].s.j[i]; j->gen = s->gen; j->exited_ok = 0; if (fsm(j, AA_EV_START)) EMIT("dispatch j%d", i); }
        if (jj->st == AA_ST_STARTING) { out[n].s = *s; if (fsm(&out[n].s.j[i], AA_EV_SPAWNED)) EMIT("spawned j%d", i); }
        /* ask approval: a fresh decision bound to this generation */
        if (jj->st == AA_ST_RUNNING && jj->dst == 0xff) {
            out[n].s = *s; job_t *j = &out[n].s.j[i];
            if (fsm(j, AA_EV_ASK_APPROVAL)) { j->dst = AD_PENDING; j->drev = 1; j->dgen = s->gen; j->left_pending = 0; j->effects = 0; EMIT("ask j%d", i); }
        }
        /* finish */
        if (jj->st == AA_ST_RUNNING) { out[n].s = *s; job_t *j = &out[n].s.j[i]; if (fsm(j, AA_EV_FINISHING)) EMIT("finishing j%d", i); }
        if (jj->st == AA_ST_COMPLETING) {
            out[n].s = *s; job_t *j = &out[n].s.j[i]; if (fsm(j, AA_EV_EXIT_OK)) { j->exited_ok = 1; EMIT("exit-ok j%d", i); }
            out[n].s = *s; j = &out[n].s.j[i]; if (fsm(j, AA_EV_EXIT_FAIL)) EMIT("exit-fail j%d", i);
        }
        /* approved effect executes (aa_dec_use right before the side effect) */
        if (jj->dst == AD_ALLOWED || (mutant == 3 && jj->dst == AD_USED) || (mutant == 2 && jj->dst == AD_REVOKED)) {
            out[n].s = *s; job_t *j = &out[n].s.j[i];
            aa_decision d; mkdec(j, &d);
            aa_dec_err e = (mutant == 3 && j->dst == AD_USED) || mutant == 2 ? AD_OK : aa_dec_use(&d, "exec:make test", "local", "u", "/p", mutant == 1 ? j->dgen : s->gen, "dg", 0);
            if (e == AD_OK) { if (!(mutant == 3 && j->dst == AD_USED) && mutant != 2) putdec(j, &d); j->effects++; if (s->gen != j->dgen) j->stale_effect = 1; EMIT("use j%d", i); }
        }
        /* revoke between decision and use */
        if (jj->dst == AD_ALLOWED) { out[n].s = *s; out[n].s.j[i].dst = AD_REVOKED; EMIT("revoke j%d", i); }
        /* timeout: expiry denies a pending decision */
        if (jj->dst == AD_PENDING) {
            out[n].s = *s; job_t *j = &out[n].s.j[i];
            aa_decision d; mkdec(j, &d);
            if (aa_dec_tick(&d, 5000)) { putdec(j, &d); if (j->st == AA_ST_WAIT_APPROVAL && !fsm(j, AA_EV_RESOLVED)) { snprintf(viol, sizeof viol, "I6 expiry has no legal FSM edge"); } EMIT("timeout j%d", i); }
        }
        /* stop */
        if (!aa_state_terminal((aa_state)jj->st) && jj->st != AA_ST_UNCERTAIN && jj->st != AA_ST_INTERRUPTED && jj->st != AA_ST_CANCEL_PENDING) {
            out[n].s = *s; job_t *j = &out[n].s.j[i];
            if (fsm(j, AA_EV_CANCEL)) {
                if (j->dst == AD_PENDING) { aa_decision d; mkdec(j, &d); aa_dec_cancel(&d, 0); putdec(j, &d); }
                EMIT("stop j%d", i);
            } else if (jj->st != AA_ST_QUEUED) snprintf(viol, sizeof viol, "I6 stop has no legal edge from %s", aa_state_name((aa_state)jj->st));
        }
        if (jj->st == AA_ST_CANCEL_PENDING) { out[n].s = *s; if (fsm(&out[n].s.j[i], AA_EV_CANCEL_DONE)) EMIT("cancel-done j%d", i); }
        /* reconcile an uncertain outcome */
        if (jj->st == AA_ST_UNCERTAIN) {
            out[n].s = *s; if (fsm(&out[n].s.j[i], AA_EV_RECONCILED_FAIL)) EMIT("reconcile-fail j%d", i);
        }
    }
    /* clients observe pending decisions and send answers */
    for (int c = 0; c < NC; c++) {
        if (!(s->conn & (1 << c))) {
            out[n].s = *s; out[n].s.conn |= (uint8_t)(1 << c); EMIT("reconnect c%d", c);
            continue;
        }
        for (int i = 0; i < NJ; i++) {
            if (s->j[i].dst != AD_PENDING) continue;
            for (int k = 0; k < CHAN; k++) if (!s->ch[k].used) {
                for (int al = 0; al < 2; al++) {
                    out[n].s = *s;
                    out[n].s.ch[k] = (msg_t){ 1, (uint8_t)i, (uint8_t)al, s->j[i].drev, s->j[i].dgen, 0 };
                    EMIT("c%d sends %s j%d", c, al ? "allow" : "deny", i);
                }
                break;
            }
        }
    }
    /* deliver any message (reordering); optionally keep it for one duplicate delivery */
    for (int k = 0; k < CHAN; k++) {
        if (!s->ch[k].used) continue;
        for (int keep = 0; keep < 2; keep++) {
            if (keep && s->ch[k].dup) continue;
            out[n].s = *s;
            msg_t m = s->ch[k];
            if (keep) out[n].s.ch[k].dup = 1; else out[n].s.ch[k] = (msg_t){ 0 };
            job_t *j = &out[n].s.j[m.job];
            /* host-side fencing exactly as in resolve_common: generation, then revision */
            bool gen_ok = mutant == 1 || m.gen == out[n].s.gen;
            if (gen_ok && j->dst != 0xff && m.gen == j->dgen) {
                aa_decision d; mkdec(j, &d);
                uint32_t rev = mutant == 2 ? d.revision : m.rev;
                if (aa_dec_resolve(&d, m.allow ? AD_ALLOWED : AD_DENIED, rev, "c", "", 0) == AD_OK) {
                    putdec(j, &d);
                    if (j->st == AA_ST_WAIT_APPROVAL && !fsm(j, AA_EV_RESOLVED)) snprintf(viol, sizeof viol, "I6 resolve has no legal edge");
                }
            }
            EMIT("deliver%s m%d", keep ? "(dup)" : "", k);
        }
    }
    /* host crash: next generation; reconcile per recover() */
    if (s->gen + 1 < MAXGEN) {
        out[n].s = *s; state_t *t = &out[n].s;
        t->gen++; t->conn = 0;
        for (int i = 0; i < NJ; i++) {
            job_t *j = &t->j[i];
            if (!aa_state_terminal((aa_state)j->st) && j->st != AA_ST_QUEUED && j->st != AA_ST_UNCERTAIN && j->st != AA_ST_INTERRUPTED) {
                if (!fsm(j, AA_EV_HOST_CRASH)) snprintf(viol, sizeof viol, "I6 crash has no legal edge from %s", aa_state_name((aa_state)j->st));
            }
            j->slot = needs_slot(j->st); /* the new host owns no children */
            if (j->dst == AD_PENDING && mutant != 1) { aa_decision d; mkdec(j, &d); aa_dec_cancel(&d, 0); putdec(j, &d); }
        }
        EMIT("crash -> gen%d", t->gen);
    }
#undef EMIT
    return n;
}

static bool check(const state_t *s, char *why, size_t n) {
    int used = 0;
    for (int i = 0; i < NJ; i++) {
        const job_t *j = &s->j[i];
        used += j->slot;
        if (j->slot != needs_slot(j->st)) { snprintf(why, n, "I1 j%d slot=%d in %s", i, j->slot, aa_state_name((aa_state)j->st)); return false; }
        if (j->left_pending > 1) { snprintf(why, n, "I2 j%d decision left PENDING twice", i); return false; }
        if (j->effects > 1) { snprintf(why, n, "I3 j%d effect ran %d times", i, j->effects); return false; }
        if (j->stale_effect) { snprintf(why, n, "I3 j%d effect ran after a host restart (stale generation)", i); return false; }
        if (j->effects && j->dgen != j->gen) { snprintf(why, n, "I3 j%d effect ran for a stale generation", i); return false; }
        if (j->effects && j->dst != AD_USED && !(mutant == 2)) { snprintf(why, n, "I3 j%d effect without consuming the decision", i); return false; }
        if (j->effects && j->dst == AD_REVOKED) { snprintf(why, n, "I3 j%d effect after revocation", i); return false; }
        if ((j->st == AA_ST_RUNNING || aa_state_waiting((aa_state)j->st) || j->st == AA_ST_STARTING) && j->gen != s->gen) { snprintf(why, n, "I4 j%d %s under old generation", i, aa_state_name((aa_state)j->st)); return false; }
        if (j->st == AA_ST_SUCCEEDED && !j->exited_ok) { snprintf(why, n, "I5 j%d succeeded without a clean exit", i); return false; }
    }
    if (used > CAP) { snprintf(why, n, "I1 %d slots used > capacity %d", used, CAP); return false; }
    if (viol[0]) { snprintf(why, n, "%s", viol); return false; }
    return true;
}

/* ---- visited set: full states (no hash compaction), open addressing ---- */
typedef struct { state_t s; int32_t parent; char label[48]; uint8_t depth; } node_t;
static node_t *nodes; static size_t nn, ncap;
static int32_t *tab; static size_t tcap;
static uint64_t hs(const state_t *s) { const uint8_t *p = (const uint8_t *)s; uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < sizeof *s; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }
static int32_t find_or_add(const state_t *s, int32_t parent, const char *label, int depth, bool *added) {
    if (nn * 2 >= tcap) {
        size_t nc = tcap ? tcap * 2 : 1 << 16;
        int32_t *t = malloc(nc * sizeof *t); if (!t) { fputs("out of memory\n", stderr); exit(2); }
        for (size_t i = 0; i < nc; i++) t[i] = -1;
        for (size_t i = 0; i < nn; i++) { size_t k = hs(&nodes[i].s) & (nc - 1); while (t[k] >= 0) k = (k + 1) & (nc - 1); t[k] = (int32_t)i; }
        free(tab); tab = t; tcap = nc;
    }
    size_t k = hs(s) & (tcap - 1);
    while (tab[k] >= 0) { if (!memcmp(&nodes[tab[k]].s, s, sizeof *s)) { *added = false; return tab[k]; } k = (k + 1) & (tcap - 1); }
    if (nn == ncap) { ncap = ncap ? ncap * 2 : 1 << 16; nodes = realloc(nodes, ncap * sizeof *nodes); if (!nodes) { fputs("out of memory\n", stderr); exit(2); } }
    nodes[nn] = (node_t){ .s = *s, .parent = parent, .depth = (uint8_t)depth };
    snprintf(nodes[nn].label, sizeof nodes[nn].label, "%s", label);
    tab[k] = (int32_t)nn; *added = true;
    return (int32_t)nn++;
}

static void trace(int32_t i) {
    int32_t path[64]; int n = 0;
    for (; i > 0 && n < 64; i = nodes[i].parent) path[n++] = i;
    for (int k = n - 1; k >= 0; k--) printf("    %2d. %s\n", n - k, nodes[path[k]].label);
}

int main(int argc, char **argv) {
    int depth = 12; bool quiet = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--depth") && i + 1 < argc) depth = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quiet")) quiet = true;
        else if (!strcmp(argv[i], "--mutant") && i + 1 < argc) { const char *m = argv[++i]; for (int k = 0; k < 4; k++) if (!strcmp(m, MUT[k])) mutant = k; }
    }
    state_t s0; memset(&s0, 0, sizeof s0);
    for (int i = 0; i < NJ; i++) { s0.j[i].st = AA_ST_QUEUED; s0.j[i].dst = 0xff; }
    s0.conn = (1 << NC) - 1;
    memset(&s0.ch, 0, sizeof s0.ch);
    bool added;
    find_or_add(&s0, -1, "init", 0, &added);
    static succ_t succ[256];
    size_t head = 0, edges = 0; int32_t bad = -1; char why[256] = "";
    int maxd = 0;
    while (head < nn && bad < 0) {
        int32_t cur = (int32_t)head++;
        if (nodes[cur].depth >= depth) continue;
        state_t cs = nodes[cur].s;
        viol[0] = 0;
        int k = successors(&cs, succ);
        for (int x = 0; x < k && bad < 0; x++) {
            edges++;
            int32_t id = find_or_add(&succ[x].s, cur, succ[x].label, nodes[cur].depth + 1, &added);
            if (!added) continue;
            if (nodes[id].depth > maxd) maxd = nodes[id].depth;
            if (!check(&nodes[id].s, why, sizeof why)) bad = id;
        }
    }
    printf("explore: mutant=%s depth<=%d jobs=%d clients=%d capacity=%d generations=%d channel=%d\n", MUT[mutant], depth, NJ, NC, CAP, MAXGEN, CHAN);
    printf("explore: %zu distinct states, %zu transitions, max depth reached %d\n", nn, edges, maxd);
    if (bad >= 0) {
        printf("explore: VIOLATION %s\n  shortest counterexample (%d steps):\n", why, nodes[bad].depth);
        trace(bad);
        return mutant ? 0 : 1; /* a mutant must be caught; the real code must not be */
    }
    if (mutant) { printf("explore: mutant %s NOT detected — the checker is too weak\n", MUT[mutant]); return 1; }
    if (!quiet) printf("explore: all invariants I1-I6 hold for every reachable state within the bound\n");
    return 0;
}
