#include "host.h"
#include "git/git.h"
#include "platform/digest.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_RUNS 512
#define MAX_LINE (8u << 20)      /* longest single agent output line kept; longer is split + flagged */
#define READ_CHUNK 65536

typedef struct bgjob bgjob;
struct aa_host {
    char dir[PATH_MAX];
    aa_journal *j;
    aa_coll c[AC_COLL__COUNT];
    aa_transcript *tr; size_t ntr, trcap;
    aa_run *runs[MAX_RUNS]; size_t nruns;
    uint64_t term_keep; /* F037 bytes of terminal history kept per session (0: TERM_KEEP) */
    aa_sched *sched;
    char (*job_sid)[48]; size_t njob, jobcap;
    aa_timers timers;
    aa_host_listener listen; void *listen_ctx;
    aa_host_opts o;
    int64_t (*clock)(void);
    uint64_t idctr;
    bool replaying;
    char self_exe[PATH_MAX];
    aj **grave; size_t ngrave, gravecap; /* replaced values, freed between operations */
    int bg_r, bg_w; int bg_out;          /* background Git jobs: completion pipe, outstanding count */
};

static const char *const CN[AC_COLL__COUNT] = { "projects", "sessions", "decisions", "notes", "schedules", "routes",
    "sources", "evlog", "hosts", "devices", "grants", "mail", "tasks", "org", "settings" };
const char *aa_coll_name(aa_coll_id c) { return CN[c]; }
static int coll_parse(const char *s) { for (int i = 0; i < AC_COLL__COUNT; i++) if (!strcmp(CN[i], s)) return i; return -1; }

int64_t aa_host_now(aa_host *h) { return h->clock ? h->clock() : aa_now_ms(); }
void aa_host_set_clock(aa_host *h, int64_t (*now)(void)) { h->clock = now; }
const char *aa_host_dir(const aa_host *h) { return h->dir; }
aa_coll *aa_host_coll(aa_host *h, aa_coll_id c) { return &h->c[c]; }
void aa_host_listen(aa_host *h, aa_host_listener fn, void *ctx) { h->listen = fn; h->listen_ctx = ctx; }

aa_obj *aa_coll_get(aa_coll *c, const char *id) {
    for (size_t i = 0; i < c->n; i++) if (!strcmp(c->o[i].id, id)) return &c->o[i];
    return NULL;
}
/* Replaced and deleted values are not freed at once: handlers may still hold pointers obtained
 * before a put (borrowed reads). They are released by aa_host_gc between operations. */
static void bury(aa_host *h, aj *v) {
    if (!v) return;
    if (h->ngrave == h->gravecap) {
        size_t nc = h->gravecap ? h->gravecap * 2 : 64;
        aj **x = realloc(h->grave, nc * sizeof *x);
        if (!x) { aj_free(v); return; } /* shortcut: under OOM, frees immediately */
        h->grave = x; h->gravecap = nc;
    }
    h->grave[h->ngrave++] = v;
}
void aa_host_gc(aa_host *h) { for (size_t i = 0; i < h->ngrave; i++) aj_free(h->grave[i]); h->ngrave = 0; }
static void coll_put(aa_host *h, aa_coll *c, const char *id, aj *v) {
    aa_obj *o = aa_coll_get(c, id);
    if (o) { bury(h, o->v); o->v = v; return; }
    if (c->n == c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 32;
        aa_obj *x = realloc(c->o, nc * sizeof *x);
        if (!x) { aj_free(v); return; }
        c->o = x; c->cap = nc;
    }
    snprintf(c->o[c->n].id, sizeof c->o[c->n].id, "%s", id);
    c->o[c->n].v = v; c->n++;
}
static void coll_del(aa_host *h, aa_coll *c, const char *id) {
    for (size_t i = 0; i < c->n; i++) if (!strcmp(c->o[i].id, id)) {
        bury(h, c->o[i].v);
        memmove(&c->o[i], &c->o[i + 1], (c->n - i - 1) * sizeof *c->o); /* keeps creation order */
        c->n--; return;
    }
}
void aa_host_transcript_drop(aa_host *h, const char *sid) {
    aa_host_term_drop(h, sid); /* the persisted terminal history goes with the transcript */
    for (size_t i = 0; i < h->ntr; i++) if (!strcmp(h->tr[i].sid, sid)) {
        for (size_t k = 0; k < h->tr[i].n; k++) free(h->tr[i].e[k].json);
        free(h->tr[i].e);
        memmove(&h->tr[i], &h->tr[i + 1], (h->ntr - i - 1) * sizeof *h->tr);
        h->ntr--;
        return;
    }
}
aa_transcript *aa_host_transcript(aa_host *h, const char *sid) {
    for (size_t i = 0; i < h->ntr; i++) if (!strcmp(h->tr[i].sid, sid)) return &h->tr[i];
    if (h->ntr == h->trcap) {
        size_t nc = h->trcap ? h->trcap * 2 : 32;
        aa_transcript *t = realloc(h->tr, nc * sizeof *t);
        if (!t) return NULL;
        h->tr = t; h->trcap = nc;
    }
    aa_transcript *t = &h->tr[h->ntr++];
    memset(t, 0, sizeof *t);
    snprintf(t->sid, sizeof t->sid, "%s", sid);
    return t;
}

/* F037: terminal output in memory is a bounded hot window. Over HOT_HI bytes, the oldest pty chunks
 * are dropped from memory (down to HOT_LO), but never below HOT_MIN_LINES lines unless the window
 * exceeds HOT_MAX bytes. Everything stays in the journal and the per-session term log (terminal.search). */
#define HOT_HI (4u << 20)
#define HOT_LO (3u << 20)
#define HOT_MAX (16u << 20)
#define HOT_MIN_LINES 2000
static size_t count_nl(const char *p, size_t n) { size_t k = 0; for (size_t i = 0; i < n; i++) if (p[i] == '\n') k++; return k; }
static bool pty_ev(const char *json, size_t *bytes, size_t *lines) {
    if (strncmp(json, "{\"k\":\"pty\"", 10)) return false;
    const char *err; aj *v = aj_parse(json, strlen(json), &err); if (!v) return false;
    const aj *tx = aj_get(v, "t"); *bytes = tx && tx->t == AJ_STR ? tx->sn : 0; *lines = count_nl(tx && tx->t == AJ_STR ? tx->s : "", *bytes);
    aj_free(v); return true;
}
static void hot_trim(aa_transcript *t) {
    if (t->pty_bytes <= HOT_HI) return;
    size_t w = 0;
    for (size_t i = 0; i < t->n; i++) {
        size_t b = 0, l = 0;
        bool drop = i + 1 < t->n && t->pty_bytes > HOT_LO && pty_ev(t->e[i].json, &b, &l)
                    && (t->pty_lines - l >= HOT_MIN_LINES || t->pty_bytes > HOT_MAX);
        if (drop) { t->pty_bytes -= b; t->pty_lines -= l; t->evicted_to_seq = t->e[i].seq; t->evicted_events++; free(t->e[i].json); continue; }
        t->e[w++] = t->e[i];
    }
    t->n = w;
}

/* ---------- journal apply (same code for live and replay) ---------- */
static int apply(aa_host *h, int64_t seq, const char *p, size_t n) {
    const char *err;
    aj *v = aj_parse(p, n, &err);
    if (!v) return 0; /* CRC passed but JSON bad: skip the record (logged as gap by caller) */
    const char *op = aj_str(v, "op", "");
    if (!strcmp(op, "obj") || !strcmp(op, "del")) {
        int c = coll_parse(aj_str(v, "c", ""));
        const char *id = aj_str(v, "id", "");
        if (c >= 0 && *id) {
            if (op[0] == 'o') { aj *val = aj_get(v, "v"); coll_put(h, &h->c[c], id, aj_clone(val)); }
            else coll_del(h, &h->c[c], id);
        }
    } else if (!strcmp(op, "ev")) {
        aa_transcript *t = aa_host_transcript(h, aj_str(v, "s", ""));
        if (t) {
            if (t->n == t->cap) { size_t nc = t->cap ? t->cap * 2 : 64; aa_tev *e = realloc(t->e, nc * sizeof *e); if (!e) { aj_free(v); return -1; } t->e = e; t->cap = nc; }
            aj *e = aj_get(v, "e");
            if (e) aj_set_num(e, "seq", (double)seq);
            t->e[t->n].seq = seq; t->e[t->n].json = aj_dump(e); t->n++;
            if (e && !strcmp(aj_str(e, "k", ""), "pty")) { const aj *tx = aj_get(e, "t"); size_t L = tx && tx->t == AJ_STR ? tx->sn : 0; t->pty_bytes += L; t->pty_lines += count_nl(tx && tx->t == AJ_STR ? tx->s : "", L); hot_trim(t); }
        }
    }
    const char *idv = aj_str(v, "idctr", NULL);
    if (idv) { uint64_t x = strtoull(idv, NULL, 10); if (x > h->idctr) h->idctr = x; }
    aj_free(v);
    return 0;
}
static int snap_cb(void *ctx, uint64_t seq, const char *p, size_t n) {
    aa_host *h = ctx;
    const char *err;
    aj *arr = aj_parse(p, n, &err);
    if (!arr || arr->t != AJ_ARR) { aj_free(arr); return -3; }
    for (aj *r = arr->child; r; r = r->next) {
        char *s = aj_dump(r);
        int64_t es = AJ_INT(int64_t, aj_get(r, "e"), "seq", (double)seq);
        apply(h, es, s, strlen(s));
        free(s);
    }
    aj_free(arr);
    return 0;
}
static int rec_cb(void *ctx, uint64_t seq, const char *p, size_t n) { return apply(ctx, (int64_t)seq, p, n); }

static int commit(aa_host *h, aj *rec) {
    char ctr[32]; snprintf(ctr, sizeof ctr, "%llu", (unsigned long long)h->idctr);
    aj_set_str(rec, "idctr", ctr);
    char *s = aj_dump(rec);
    uint64_t seq;
    int r = aa_journal_append(h->j, s, strlen(s), &seq); /* durable before we acknowledge */
    if (!r) apply(h, (int64_t)seq, s, strlen(s));
    free(s);
    return r ? r : (int)0;
}
int aa_host_put(aa_host *h, aa_coll_id c, const char *id, aj *v) {
    aj *rec = aj_new(AJ_OBJ);
    aj_set_str(rec, "op", "obj"); aj_set_str(rec, "c", CN[c]); aj_set_str(rec, "id", id); aj_set(rec, "v", v);
    int r = commit(h, rec);
    aj_free(rec);
    if (!r && h->listen && !h->replaying) {
        aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
        jw_obj(&w); jw_kstr(&w, "type", "update"); jw_kstr(&w, "coll", CN[c]); jw_kstr(&w, "id", id); jw_end_obj(&w);
        h->listen(h->listen_ctx, (int64_t)aa_journal_last_seq(h->j), c == AC_COLL_SESSIONS ? id : "", aa_buf_cstr(&b));
        aa_buf_free(&b);
    }
    return r;
}
int aa_host_del(aa_host *h, aa_coll_id c, const char *id) {
    aj *rec = aj_new(AJ_OBJ);
    aj_set_str(rec, "op", "del"); aj_set_str(rec, "c", CN[c]); aj_set_str(rec, "id", id);
    int r = commit(h, rec);
    aj_free(rec);
    return r;
}
/* F037 persisted terminal history: <state>/term/<sid>.log, at most TERM_KEEP bytes in two files
 * (the current one and one rotated); what falls off the end is counted in <sid>.dropped. */
#define TERM_KEEP (256u << 20)
static bool sid_safe(const char *sid) { if (!*sid || strlen(sid) > 40) return false; for (const char *p = sid; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) return false; return true; }
void aa_host_term_path(aa_host *h, const char *sid, int which, char *out, size_t n) {
    snprintf(out, n, "%s/term/%s.%s", h->dir, sid, which == 0 ? "log" : which == 1 ? "log.1" : "dropped");
}
void aa_host_term_set_keep(aa_host *h, uint64_t bytes) { h->term_keep = bytes; }
uint64_t aa_host_term_keep(const aa_host *h) { return h->term_keep ? h->term_keep : TERM_KEEP; }
static void term_count_dropped(aa_host *h, const char *sid, unsigned long long add) {
    char dp[PATH_MAX]; aa_host_term_path(h, sid, 2, dp, sizeof dp); unsigned long long dropped = 0;
    FILE *f = fopen(dp, "r"); if (f) { if (fscanf(f, "%llu", &dropped) != 1) dropped = 0; fclose(f); }
    dropped += add; f = fopen(dp, "w"); if (f) { fprintf(f, "%llu\n", dropped); fclose(f); }
}
/* output older than max_age seconds goes, a whole file at a time (current or rotated, by its last write).
 * shortcut: file granularity, so up to half the size limit can outlive the age by one rotation; split by line time if exact dates matter */
int aa_host_term_expire(aa_host *h, const char *sid, int64_t max_age_s, int64_t now_s) {
    if (!sid_safe(sid) || max_age_s <= 0) return 0;
    int gone = 0;
    for (int which = 1; which >= 0; which--) {
        char lp[PATH_MAX]; aa_host_term_path(h, sid, which, lp, sizeof lp); struct stat st;
        if (lstat(lp, &st) || !S_ISREG(st.st_mode) || now_s - (int64_t)st.st_mtime < max_age_s) continue;
        if (!unlink(lp)) { term_count_dropped(h, sid, (unsigned long long)st.st_size); gone++; }
    }
    return gone;
}
static void term_append(aa_host *h, const char *sid, const char *p, size_t n) {
    if (!sid_safe(sid) || !n) return;
    char d[PATH_MAX]; snprintf(d, sizeof d, "%s/term", h->dir); mkdir(d, 0700);
    char lp[PATH_MAX]; aa_host_term_path(h, sid, 0, lp, sizeof lp);
    struct stat st;
    if (!stat(lp, &st) && (uint64_t)st.st_size + n > aa_host_term_keep(h) / 2) { /* rotate: the older half goes */
        char old[PATH_MAX]; aa_host_term_path(h, sid, 1, old, sizeof old);
        struct stat so;
        if (!stat(old, &so)) term_count_dropped(h, sid, (unsigned long long)so.st_size);
        rename(lp, old);
    }
    int fd = open(lp, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) { ssize_t k = write(fd, p, n); (void)k; close(fd); }
}
void aa_host_term_drop(aa_host *h, const char *sid) {
    if (!sid_safe(sid)) return;
    for (int which = 0; which < 3; which++) { char p[PATH_MAX]; aa_host_term_path(h, sid, which, p, sizeof p); unlink(p); }
}
/* replace needle in the term log files, streaming (constant memory), via a temp file + rename */
int aa_host_term_redact(aa_host *h, const char *sid, const char *needle, const char *with) {
    if (!sid_safe(sid)) return 0;
    size_t nl = strlen(needle), wl = strlen(with); int total = 0;
    if (!nl) return 0;
    if (nl > (1u << 20)) return -1; /* fail closed: the caller reports that nothing was changed */
    for (int which = 0; which < 2; which++) {
        char lp[PATH_MAX], tp[PATH_MAX]; aa_host_term_path(h, sid, which, lp, sizeof lp); snprintf(tp, sizeof tp, "%s.redact", lp);
        FILE *in = fopen(lp, "rb"); if (!in) continue;
        int fd = open(tp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        FILE *out = fd >= 0 ? fdopen(fd, "wb") : NULL;
        if (!out) { if (fd >= 0) close(fd); fclose(in); return -1; }
        enum { CH = 65536 }; char *buf = malloc(CH + nl); size_t have = 0, k; int n = 0; bool bad = !buf; /* carry-over < nl */
        while (!bad && (k = fread(buf + have, 1, CH, in)) > 0) {
            have += k;
            size_t i = 0, safe = have >= nl ? have - (nl - 1) : 0; /* bytes that cannot start a match spanning into the next read */
            while (i < safe) {
                const char *q = memchr(buf + i, needle[0], safe - i);
                size_t j = q ? (size_t)(q - buf) : safe;
                if (fwrite(buf + i, 1, j - i, out) != j - i) bad = true;
                if (!q) { i = safe; break; }
                if (j + nl <= have && !memcmp(buf + j, needle, nl)) { if (fwrite(with, 1, wl, out) != wl) bad = true; n++; i = j + nl; }
                else { if (fputc(buf[j], out) == EOF) bad = true; i = j + 1; }
            }
            memmove(buf, buf + i, have - i); have -= i;
        }
        if (!bad && have && fwrite(buf, 1, have, out) != have) bad = true;
        free(buf); fclose(in);
        if (fflush(out) || fsync(fileno(out))) bad = true;
        fclose(out);
        if (bad || rename(tp, lp)) { unlink(tp); return -1; }
        total += n;
    }
    return total;
}
int64_t aa_host_event(aa_host *h, const char *sid, aj *ev) {
    if (!aj_get(ev, "ts")) aj_set_num(ev, "ts", (double)aa_host_now(h));
    if (!strcmp(aj_str(ev, "k", ""), "pty")) { const aj *tx = aj_get(ev, "t"); if (tx && tx->t == AJ_STR) term_append(h, sid, tx->s, tx->sn); }
    aj *rec = aj_new(AJ_OBJ);
    aj_set_str(rec, "op", "ev"); aj_set_str(rec, "s", sid); aj_set(rec, "e", ev);
    int r = commit(h, rec);
    aj_free(rec);
    if (r) return -1;
    int64_t seq = (int64_t)aa_journal_last_seq(h->j);
    if (h->listen) {
        aa_transcript *t = aa_host_transcript(h, sid);
        if (t && t->n) h->listen(h->listen_ctx, seq, sid, t->e[t->n - 1].json);
    }
    return seq;
}
void aa_host_new_id(aa_host *h, const char *prefix, char out[48]) {
    unsigned char r[6]; aa_random(r, sizeof r);
    h->idctr++;
    snprintf(out, 48, "%s_%llx%02x%02x%02x%02x%02x%02x", prefix, (unsigned long long)h->idctr, r[0], r[1], r[2], r[3], r[4], r[5]);
}

int aa_host_checkpoint(aa_host *h) {
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_arr(&w);
    for (int c = 0; c < AC_COLL__COUNT; c++)
        for (size_t i = 0; i < h->c[c].n; i++) {
            jw_obj(&w); jw_kstr(&w, "op", "obj"); jw_kstr(&w, "c", CN[c]); jw_kstr(&w, "id", h->c[c].o[i].id);
            jw_key(&w, "v"); jw_value(&w, h->c[c].o[i].v); jw_end_obj(&w);
        }
    for (size_t t = 0; t < h->ntr; t++)
        for (size_t i = 0; i < h->tr[t].n; i++) {
            jw_obj(&w); jw_kstr(&w, "op", "ev"); jw_kstr(&w, "s", h->tr[t].sid); jw_key(&w, "e"); jw_raw(&w, h->tr[t].e[i].json); jw_end_obj(&w);
        }
    char ctr[32]; snprintf(ctr, sizeof ctr, "%llu", (unsigned long long)h->idctr);
    jw_obj(&w); jw_kstr(&w, "op", "meta"); jw_kstr(&w, "idctr", ctr); jw_end_obj(&w);
    jw_end_arr(&w);
    int r = b.oom ? -1 : aa_journal_checkpoint(h->j, b.p, b.n);
    aa_buf_free(&b);
    return r;
}

/* ---------- session helpers ---------- */
static aj *sess(aa_host *h, const char *sid) { aa_obj *o = aa_coll_get(&h->c[AC_COLL_SESSIONS], sid); return o ? o->v : NULL; }
static aj *sess_copy(aa_host *h, const char *sid) { aj *s = sess(h, sid); return s ? aj_clone(s) : NULL; }
static void sess_save(aa_host *h, const char *sid, aj *s) { aj_set_num(s, "updated", (double)aa_host_now(h)); aa_host_put(h, AC_COLL_SESSIONS, sid, s); }

int aa_host_transition(aa_host *h, const char *sid, aa_event e) {
    aj *s = sess_copy(h, sid);
    if (!s) return -1;
    int cur = aa_state_parse(aj_str(s, "state", "queued"));
    aa_state nx = aa_fsm_next((aa_state)cur, e);
    if (nx == AA_ST_INVALID) { aj_free(s); return -1; } /* forbidden edge: ignored and reported */
    aj_set_str(s, "state", aa_state_name(nx));
    if (aa_state_terminal(nx) || nx == AA_ST_UNCERTAIN || nx == AA_ST_INTERRUPTED) aj_set_bool(s, "unread", true);
    sess_save(h, sid, s);
    return 0;
}

aa_run *aa_host_find_run(aa_host *h, const char *sid) {
    for (size_t i = 0; i < h->nruns; i++) if (!h->runs[i]->done && !strcmp(h->runs[i]->sid, sid)) return h->runs[i];
    return NULL;
}

/* ---------- open / recovery ---------- */
static void recover(aa_host *h) {
    /* No child survives a host crash (stdin pipes closed, process group signalled by the old
     * host's death is not guaranteed, so we never assume success). Every non-terminal attempt is
     * reconciled explicitly: queued work stays queued; in-flight work becomes interrupted or
     * uncertain; pending decisions are cancelled as stale. */
    aa_coll *ss = &h->c[AC_COLL_SESSIONS];
    for (size_t i = 0; i < ss->n; i++) {
        const char *st = aj_str(ss->o[i].v, "state", "");
        int s = aa_state_parse(st);
        if (s < 0 || aa_state_terminal((aa_state)s) || s == AA_ST_QUEUED || s == AA_ST_UNCERTAIN || s == AA_ST_INTERRUPTED) continue;
        char sid[48]; snprintf(sid, sizeof sid, "%s", ss->o[i].id);
        bool in_flight = s == AA_ST_RUNNING || s == AA_ST_COMPLETING || s == AA_ST_CANCEL_PENDING;
        aa_host_transition(h, sid, AA_EV_HOST_CRASH);
        aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status");
        aj_set_str(ev, "t", in_flight ? "The host stopped while this task was running. Its outcome is unknown: inspect the changes, then mark it or retry."
                                      : "The host stopped while this task was waiting. It can be resumed.");
        aa_host_event(h, sid, ev);
    }
    aa_coll *ds = &h->c[AC_COLL_DECISIONS];
    for (size_t i = 0; i < ds->n; i++) {
        if (strcmp(aj_str(ds->o[i].v, "state", ""), "pending")) continue;
        aj *d = aj_clone(ds->o[i].v);
        aj_set_str(d, "state", "cancelled"); aj_set_str(d, "reason", "host restarted; the request is stale");
        aj_set_num(d, "revision", aj_num(d, "revision", 1) + 1);
        char id[48]; snprintf(id, sizeof id, "%s", ds->o[i].id);
        aa_host_put(h, AC_COLL_DECISIONS, id, d);
    }
}

/* F015 state format: FORMAT holds the number this state was last written as. A newer number is
 * refused before anything is touched (an older aer ai, e.g. after `aer-ai update rollback`, must not
 * rewrite what it does not understand); an older one is brought forward step by step after the
 * replay, then FORMAT is rewritten whole. A missing FORMAT is format 1 (states made before the marker). */
#define AA_STATE_FORMAT 1
static int read_format(const char *dir) {
    char fp[PATH_MAX]; snprintf(fp, sizeof fp, "%s/FORMAT", dir);
    int fd = open(fp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW); if (fd < 0) return errno == ENOENT ? 1 : -1;
    char b[16] = { 0 }; ssize_t n = read(fd, b, sizeof b - 1); close(fd);
    if (n <= 0) return -1;
    char *e; long v = strtol(b, &e, 10);
    if (e == b || (*e && *e != '\n') || v < 1 || v > 1000) return -1;
    return (int)v;
}
static int write_format(const char *dir, int v) {
    char fp[PATH_MAX], tp[PATH_MAX], b[16]; snprintf(fp, sizeof fp, "%s/FORMAT", dir); snprintf(tp, sizeof tp, "%s/FORMAT.tmp", dir);
    int n = snprintf(b, sizeof b, "%d\n", v);
    int fd = open(tp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600); if (fd < 0) return -1;
    bool ok = write(fd, b, (size_t)n) == n && fsync(fd) == 0; close(fd);
    if (!ok || rename(tp, fp)) { unlink(tp); return -1; }
    return 0;
}
/* steps[k] brings format k+1 to k+2 on the loaded collections (writes go through the journal like any other change) */
typedef void (*migrate_fn)(aa_host *h);
static const migrate_fn MIGRATIONS[AA_STATE_FORMAT] = { NULL };

aa_host *aa_host_open(const char *dir, const aa_host_opts *o, const char **err) {
    aa_host *h = calloc(1, sizeof *h);
    if (!h) { *err = "out of memory"; return NULL; }
    snprintf(h->dir, sizeof h->dir, "%s", dir);
    h->o = o ? *o : (aa_host_opts){ .durable = true };
    if (!h->o.capacity) h->o.capacity = 4;
    if (h->o.self_exe) snprintf(h->self_exe, sizeof h->self_exe, "%s", h->o.self_exe);
    h->sched = aa_sched_new(h->o.capacity, 60000);
    if (mkdir(dir, 0700) && errno != EEXIST) { *err = "cannot create state directory"; free(h); return NULL; }
    chmod(dir, 0700);
    { char mk[PATH_MAX]; struct stat ms; snprintf(mk, sizeof mk, "%s/RESTORING", dir); /* `aer-ai data restore` stopped part way: its files are mixed */
      if (!lstat(mk, &ms)) { *err = "a restore did not finish here; run `aer-ai data restore` again (the folder it names in RESTORING holds the state from before)"; aa_sched_free(h->sched); free(h); return NULL; } }
    int fmt = read_format(dir);
    if (fmt < 0) { *err = "the FORMAT file here is unreadable; refusing to guess (restore a backup, or put the number back)"; aa_sched_free(h->sched); free(h); return NULL; }
    if (fmt > AA_STATE_FORMAT) { *err = "this state was written by a newer aer ai; update aer ai to open it (nothing here was changed)"; aa_sched_free(h->sched); free(h); return NULL; }
    h->j = aa_journal_open(dir, h->o.durable, err);
    if (!h->j) { aa_sched_free(h->sched); free(h); return NULL; }
    h->replaying = true;
    int r = aa_journal_replay(h->j, snap_cb, rec_cb, h);
    h->replaying = false;
    if (r) { *err = r == -2 ? "checkpoint is corrupt; refusing to guess (move checkpoint.aas aside to recover from the journal)" : "journal replay failed"; aa_host_close(h); return NULL; }
    for (int k = fmt; k < AA_STATE_FORMAT; k++) if (MIGRATIONS[k - 1]) MIGRATIONS[k - 1](h); /* in order, each once */
    { char fp[PATH_MAX]; struct stat fs; snprintf(fp, sizeof fp, "%s/FORMAT", dir);
      if ((fmt < AA_STATE_FORMAT || lstat(fp, &fs)) && write_format(dir, AA_STATE_FORMAT)) { *err = "cannot record the state format"; aa_host_close(h); return NULL; } }
    if (aa_journal_quarantined(h->j)) {
        aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status");
        char m[160]; snprintf(m, sizeof m, "Recovered after an interrupted write; %llu bytes of unacknowledged data were set aside in journal.aaj.corrupt.*", (unsigned long long)aa_journal_quarantined(h->j));
        aj_set_str(ev, "t", m);
        aa_host_event(h, "_host", ev);
    }
    int pp[2];
    if (pipe(pp)) { aa_host_close(h); *err = "cannot create the completion pipe"; return NULL; }
    h->bg_r = pp[0]; h->bg_w = pp[1];
    fcntl(h->bg_r, F_SETFD, FD_CLOEXEC); fcntl(h->bg_w, F_SETFD, FD_CLOEXEC); aa_set_nonblock(h->bg_r);
    aa_git_prepare(); /* resolve the git path before any worker thread can race on it */
    recover(h);
    return h;
}

void aa_host_close(aa_host *h) {
    if (!h) return;
    /* wait for background checkpoints (bounded by git timeouts); their results are discarded and
     * the next open reconciles the affected sessions like any interrupted turn */
    while (h->bg_out > 0 && h->bg_r > 0) {
        struct pollfd q = { h->bg_r, POLLIN, 0 };
        if (poll(&q, 1, 1000) < 0 && errno != EINTR) break;
        bgjob *j; while (read(h->bg_r, &j, sizeof j) == (ssize_t)sizeof j) { free(j); h->bg_out--; }
    }
    if (h->bg_r > 0) { close(h->bg_r); close(h->bg_w); }
    for (size_t i = 0; i < h->nruns; i++) { aa_proc_close_fds(&h->runs[i]->proc); aa_buf_free(&h->runs[i]->line); free(h->runs[i]); }
    for (int c = 0; c < AC_COLL__COUNT; c++) { for (size_t i = 0; i < h->c[c].n; i++) aj_free(h->c[c].o[i].v); free(h->c[c].o); }
    aa_host_gc(h); free(h->grave);
    for (size_t t = 0; t < h->ntr; t++) { for (size_t i = 0; i < h->tr[t].n; i++) free(h->tr[t].e[i].json); free(h->tr[t].e); }
    free(h->tr); free(h->job_sid);
    aa_timers_free(&h->timers);
    aa_sched_free(h->sched);
    aa_journal_close(h->j);
    free(h);
}
void aa_host_shutdown(aa_host *h) {
    for (size_t i = 0; i < h->nruns; i++) if (!h->runs[i]->done) aa_host_stop_run(h, h->runs[i]->sid);
    for (int k = 0; k < 100 && aa_host_busy(h); k++) aa_host_step(h, 50);
}

/* ---------- runs ---------- */
/* F031: a usage limit or an expired sign-in, once per run. The decision to resume is taken when the
 * run ends (finish_tail), from what was noted here. */
static void note_limit(aa_host *h, aa_run *r, int kind, const char *text) {
    aj *s = sess_copy(h, r->sid); if (!s) return;
    if (aj_num(s, "limit_hit", 0) != 0) { aj_free(s); return; }
    int64_t reset = 0; aa_limit_classify(text, aa_now_ms(), &reset);
    aj_set_num(s, "limit_hit", kind); aj_set_num(s, "limit_reset_at", (double)reset); aj_set_str(s, "limit_text", text ? text : "");
    sess_save(h, r->sid, s);
    aj *ev = aj_new(AJ_OBJ);
    if (kind == 1) { aj_set_str(ev, "k", "rate_limit"); aj_set_str(ev, "t", text ? text : "usage limit"); if (reset) aj_set_num(ev, "reset_at", (double)reset); aa_host_event(h, r->sid, ev); aa_host_transition(h, r->sid, AA_EV_RATE_LIMIT); }
    else {
        char t[400]; snprintf(t, sizeof t, "Sign-in expired or missing for %s%s%s. Not retried: sign in, then send again.", r->prof->name, *r->prof->login_hint ? ": " : "", r->prof->login_hint);
        aj_set_str(ev, "k", "error"); aj_set_str(ev, "t", t); aj_set_bool(ev, "sign_in", true); aa_host_event(h, r->sid, ev);
    }
}
/* after a limited run: when to resume, or why not. Only the agent's own session is continued, with a
 * continuation prompt; aer never re-sends the original request, so no side effect runs twice. */
static void plan_resume(aa_host *h, const char *sid, aj *s) {
    int kind = (int)aj_num(s, "limit_hit", 0);
    int64_t reset = (int64_t)aj_num(s, "limit_reset_at", 0), now = aa_now_ms();
    aj_set_num(s, "limit_hit", 0);
    char t[300];
    if (kind == 2) { aj_set_bool(s, "sign_in_needed", true); return; }
    int probes = (int)aj_num(s, "limit_probes", 0);
    const aa_profile *p = aa_profile_find(aj_str(s, "agent", ""));
    bool resumable = p && (p->caps & AC_RESUME) && *aj_str(s, "native_id", "");
    if (!resumable) snprintf(t, sizeof t, "Usage limit. aer will not repeat the request on its own (this agent cannot continue its session); send again after it resets.");
    else if (!reset && probes >= 6) snprintf(t, sizeof t, "Usage limit, reset time unknown: stopped checking after %d tries. Send again when it resets.", probes);
    else {
        int64_t until = reset ? reset + 30000 : now + (int64_t)(probes < 4 ? 300000LL << probes : 3600000LL); /* 5, 10, 20, 40, 60, 60 min */
        if (until < now + 30000) until = now + 30000;
        aj_set_num(s, "limit_until", (double)until); aj_set_bool(s, "limit_reset_known", reset != 0);
        snprintf(t, sizeof t, "Usage limit: aer continues this session in %lld min%s (Stop cancels).", (long long)((until - now + 59999) / 60000), reset ? "" : ", reset time unknown");
    }
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status"); aj_set_str(ev, "t", t); aa_host_event(h, sid, ev);
}
static void ev_sink(void *ctx, const aa_ev *e);
typedef struct { aa_host *h; aa_run *r; } sink_ctx;

static void canonical_op(const aa_ev *e, char *op, size_t n, aa_buf *argv_json) {
    aa_jw w; jw_init(&w, argv_json);
    if (e->argv && e->argv->t == AJ_ARR) {
        jw_value(&w, e->argv);
        aa_buf b = {0};
        for (const aj *a = e->argv->child; a; a = a->next) { if (b.n) aa_buf_putc(&b, ' '); aa_buf_puts(&b, a->s ? a->s : ""); }
        snprintf(op, n, "%s:%s", e->op ? e->op : "", aa_buf_cstr(&b));
        aa_buf_free(&b);
    } else {
        jw_arr(&w); jw_str(&w, e->detail ? e->detail : ""); jw_end_arr(&w);
        snprintf(op, n, "%s:%s", e->op ? e->op : "", e->detail ? e->detail : "");
    }
}

int aa_host_request_permission(aa_host *h, const char *sid, const char *op_kind, const char *detail,
                               const aj *argv, const char *agent_req, bool bridge, char out_id[48]) {
    aj *s = sess(h, sid);
    if (!s) return -1;
    aa_run *r = aa_host_find_run(h, sid);
    uint64_t gen = r ? r->gen : AJ_INT(uint64_t, s, "gen", 0);
    aa_ev e0 = { .kind = AE_PERMISSION, .op = op_kind, .detail = detail, .argv = argv, .id = agent_req };
    const aa_ev *e = &e0;
    int mode = aa_mode_parse(aj_str(s, "mode", "ask"));
    char op[128]; aa_buf argvj = {0};
    canonical_op(e, op, sizeof op, &argvj);
    char digest[65]; aa_sha256_hex(argvj.p ? argvj.p : "", argvj.n, digest);
    const char *argvv[64]; size_t na = 0;
    if (e->argv) for (const aj *a = e->argv->child; a && na < 63; a = a->next) argvv[na++] = a->s;
    argvv[na] = NULL;
    bool destructive = !strcmp(e->op ? e->op : "", "exec") ? aa_op_destructive(argvv) : false;
    const char *project = aj_str(s, "cwd", "");
    const char *principal = aj_str(s, "principal", "local-user");
    char did[48]; aa_host_new_id(h, "dec", did);
    snprintf(out_id, 48, "%s", did);
    aa_decision d;
    aa_dec_init(&d, did, op, aj_str(s, "host", "local"), principal, project, gen, digest, aa_host_now(h), 0, destructive);
    /* automatic outcomes: plan refuses; scoped grants may allow (never destructive) */
    const char *auto_reason = NULL; aa_dec_state auto_out = AD_PENDING;
    if (mode == AM_PLAN) { auto_out = AD_DENIED; auto_reason = "plan mode: no changes or commands"; }
    else {
        aa_coll *gs = &h->c[AC_COLL_GRANTS];
        for (size_t i = 0; i < gs->n && auto_out == AD_PENDING; i++) {
            aj *g = gs->o[i].v;
            aa_grant gr = { 0 };
            snprintf(gr.op_prefix, sizeof gr.op_prefix, "%s", aj_str(g, "op_prefix", ""));
            snprintf(gr.host, sizeof gr.host, "%s", aj_str(g, "host", ""));
            snprintf(gr.principal, sizeof gr.principal, "%s", aj_str(g, "principal", ""));
            snprintf(gr.project, sizeof gr.project, "%s", aj_str(g, "project", ""));
            gr.expires_ms = AJ_INT(int64_t, g, "expires_ms", 0); gr.revoked = aj_bool(g, "revoked", false);
            if (aa_grant_covers(&gr, op, d.host, principal, project, destructive, aa_host_now(h))) { auto_out = AD_ALLOWED; auto_reason = "covered by a reusable grant"; }
        }
    }
    aj *dj = aj_new(AJ_OBJ);
    aj_set_str(dj, "id", did); aj_set_str(dj, "kind", "permission"); aj_set_str(dj, "session", sid); if (bridge) aj_set_bool(dj, "bridge", true);
    aj_set_str(dj, "agent_req", e->id ? e->id : ""); aj_set_str(dj, "op", op); aj_set_str(dj, "detail", e->detail ? e->detail : "");
    aj_set_str(dj, "host", d.host); aj_set_str(dj, "principal", principal); aj_set_str(dj, "project", project);
    aj_set_str(dj, "cwd", aj_str(s, "cwd", "")); aj_set_str(dj, "requested_by", aj_str(s, "agent", ""));
    aj_set_num(dj, "gen", (double)gen); aj_set_str(dj, "digest", digest); aj_set_bool(dj, "destructive", destructive);
    aj_set_num(dj, "created", (double)d.created_ms); aj_set_num(dj, "expires", (double)d.expires_ms);
    const char *ej; aj_set(dj, "argv", aj_parse(argvj.p ? argvj.p : "[]", argvj.n ? argvj.n : 2, &ej));
    aj_set_str(dj, "state", auto_out == AD_PENDING ? "pending" : aa_dec_state_name(auto_out));
    aj_set_num(dj, "revision", auto_out == AD_PENDING ? 1 : 2);
    if (auto_reason) { aj_set_str(dj, "reason", auto_reason); aj_set_str(dj, "resolver", "policy"); }
    aa_host_put(h, AC_COLL_DECISIONS, did, dj);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "approval"); aj_set_str(ev, "decision", did); aj_set_str(ev, "op", op);
    aj_set_str(ev, "state", auto_out == AD_PENDING ? "pending" : aa_dec_state_name(auto_out));
    aa_host_event(h, sid, ev);
    aa_buf_free(&argvj);
    if (auto_out == AD_PENDING) { aa_host_transition(h, sid, AA_EV_ASK_APPROVAL); return 0; }
    return auto_out == AD_ALLOWED ? 1 : 2;
}
static void on_permission(aa_host *h, aa_run *r, const aa_ev *e) {
    char id[48];
    int x = aa_host_request_permission(h, r->sid, e->op ? e->op : "", e->detail, e->argv, e->id, false, id);
    if (x == 1 || x == 2) aa_host_send_input(h, r->sid, "permission_response", e->id, x == 1, x == 1 ? "covered by a reusable grant" : "plan mode: no changes or commands");
}

static void ev_sink(void *ctx, const aa_ev *e) {
    sink_ctx *k = ctx; aa_host *h = k->h; aa_run *r = k->r;
    aj *ev = aj_new(AJ_OBJ);
    aj_set_num(ev, "attempt", r->attempt);
    switch (e->kind) {
    case AE_SESSION: {
        aj *s = sess_copy(h, r->sid);
        if (s) { aj_set_str(s, "native_id", e->id ? e->id : ""); if (e->model) aj_set_str(s, "model_reported", e->model); sess_save(h, r->sid, s); }
        aj_free(ev); return;
    }
    case AE_TEXT: aj_set_str(ev, "k", "text"); aj_set_str(ev, "t", e->text); break;
    case AE_TOOL: aj_set_str(ev, "k", "tool"); aj_set_str(ev, "op", e->op ? e->op : ""); aj_set_bool(ev, "ok", e->ok); if (e->detail) aj_set_str(ev, "detail", e->detail); break;
    case AE_PERMISSION: aj_free(ev); on_permission(h, r, e); return;
    case AE_QUESTION: {
        char did[48]; aa_host_new_id(h, "q", did);
        aj *dj = aj_new(AJ_OBJ);
        aj_set_str(dj, "id", did); aj_set_str(dj, "kind", "question"); aj_set_str(dj, "session", r->sid);
        aj_set_str(dj, "agent_req", e->id ? e->id : ""); aj_set_str(dj, "text", e->text ? e->text : "");
        if (e->choices) aj_set(dj, "choices", aj_clone(e->choices));
        aj_set_str(dj, "state", "pending"); aj_set_num(dj, "revision", 1); aj_set_num(dj, "gen", (double)r->gen);
        aj_set_num(dj, "created", (double)aa_host_now(h));
        aa_host_put(h, AC_COLL_DECISIONS, did, dj);
        aj_set_str(ev, "k", "question"); aj_set_str(ev, "decision", did); aj_set_str(ev, "t", e->text ? e->text : "");
        if (e->choices) aj_set(ev, "choices", aj_clone(e->choices));
        aa_host_event(h, r->sid, ev);
        aa_host_transition(h, r->sid, AA_EV_ASK_QUESTION);
        return;
    }
    case AE_USAGE: {
        aj *s = sess_copy(h, r->sid);
        if (s) {
            aj *u = aj_clone(aj_get(s, "usage")); if (!u || u->t != AJ_OBJ) { aj_free(u); u = aj_new(AJ_OBJ); }
            aj_set_num(u, "input_tokens", aj_num(u, "input_tokens", 0) + (double)e->in_tokens);
            aj_set_num(u, "output_tokens", aj_num(u, "output_tokens", 0) + (double)e->out_tokens);
            aj_set_num(u, "cached_tokens", aj_num(u, "cached_tokens", 0) + (double)e->cached_tokens);
            if (e->cost_usd >= 0) aj_set_num(u, "cost_usd", aj_num(u, "cost_usd", 0) + e->cost_usd);
            else if (!aj_get(u, "cost_usd")) aj_set(u, "cost_usd", aj_new(AJ_NULL)); /* unknown, not zero */
            aj_set(s, "usage", u); sess_save(h, r->sid, s);
        }
        aj_free(ev); return;
    }
    case AE_RESULT: {
        if (!e->ok) { int64_t rs; int lk = aa_limit_classify(e->text, aa_now_ms(), &rs); if (lk) note_limit(h, r, lk, e->text); }
        aj_set_str(ev, "k", "result"); aj_set_bool(ev, "ok", e->ok); aj_set_str(ev, "t", e->text ? e->text : "");
        aa_host_event(h, r->sid, ev);
        aj *s = sess_copy(h, r->sid);
        if (s) { aj_set_str(s, "last_result", e->text ? e->text : ""); aj_set_bool(s, "result_ok", e->ok); sess_save(h, r->sid, s); }
        aa_host_transition(h, r->sid, AA_EV_FINISHING);
        if (r->prof->proto == AP_CLAUDE_STREAM && r->proc.in >= 0) { close(r->proc.in); r->proc.in = -1; } /* end of turn */
        return;
    }
    case AE_RATE_LIMIT: aj_free(ev); note_limit(h, r, 1, e->text); return;
    case AE_ERROR: {
        int64_t rs; int lk = aa_limit_classify(e->text, aa_now_ms(), &rs);
        if (lk) { aj_free(ev); note_limit(h, r, lk, e->text); return; }
        aj_set_str(ev, "k", "error"); aj_set_str(ev, "t", e->text ? e->text : ""); break;
    }
    case AE_RAW: aj_set_str(ev, "k", "raw"); aj_set_str(ev, "t", e->text ? e->text : ""); break;
    }
    aa_host_event(h, r->sid, ev);
}

static void feed(aa_host *h, aa_run *r, const char *buf, size_t n) {
    sink_ctx k = { h, r };
    if (r->prof->proto == AP_PTY) { /* terminal stream: stored as raw chunks (UTF-8 boundaries kept) */
        aa_buf_put(&r->line, buf, n);
        size_t keep = 0; /* hold back an incomplete UTF-8 tail */
        for (size_t i = r->line.n; i > 0 && i + 4 > r->line.n; i--) {
            unsigned char c = (unsigned char)r->line.p[i - 1];
            if ((c & 0xC0) == 0x80) continue;
            size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            if (r->line.n - (i - 1) < need) keep = r->line.n - (i - 1);
            break;
        }
        size_t emit = r->line.n - keep;
        if (emit) {
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "pty");
            aj *t = aj_new(AJ_STR); t->s = malloc(emit + 1); memcpy(t->s, r->line.p, emit); t->s[emit] = 0; t->sn = emit;
            aj_set(ev, "t", t);
            aa_host_event(h, r->sid, ev);
            memmove(r->line.p, r->line.p + emit, keep); r->line.n = keep;
        }
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            aa_parse_line(r->prof->proto, aa_buf_cstr(&r->line), r->line.n, ev_sink, &k);
            r->line.n = 0;
        } else if (r->line.n < MAX_LINE) aa_buf_putc(&r->line, buf[i]);
        else if (r->line.n == MAX_LINE) { /* bound memory: report the gap explicitly */
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "gap"); aj_set_str(ev, "t", "an output line exceeded 8 MiB; the rest of that line was not kept");
            aa_host_event(h, r->sid, ev); aa_buf_putc(&r->line, 0);
        }
    }
}

static int add_job(aa_host *h, const char *sid) {
    int j = aa_sched_add(h->sched, 0, aa_host_now(h), NULL, 0, false);
    if (j < 0) return -1;
    if ((size_t)j >= h->jobcap) {
        size_t nc = h->jobcap ? h->jobcap * 2 : 64;
        while (nc <= (size_t)j) nc *= 2;
        char (*x)[48] = realloc(h->job_sid, nc * sizeof *x);
        if (!x) return -1;
        h->job_sid = x; h->jobcap = nc;
    }
    snprintf(h->job_sid[j], 48, "%s", sid);
    if ((size_t)j >= h->njob) h->njob = (size_t)j + 1;
    return j;
}

int aa_host_start_run(aa_host *h, const char *sid, const char *prompt, aa_buf *err) {
    aj *s = sess_copy(h, sid);
    if (!s) { aa_buf_puts(err, "no such session"); return -1; }
    if (aa_host_find_run(h, sid)) { aj_free(s); aa_buf_puts(err, "session already has a running turn; queue or steer instead"); return -1; }
    if (*aj_str(s, "migrating", "") || aj_get(s, "moved_to")) { aj_free(s); aa_buf_puts(err, "this session is moving or has moved to another machine; it runs only there"); return -1; } /* F096 one writer */
    const aa_profile *p = aa_profile_find(aj_str(s, "agent", "fixture"));
    if (!p) { aj_free(s); aa_buf_puts(err, "unknown agent profile"); return -1; }
    if (!strcmp(p->id, "shell") && (strcmp(aj_str(s, "kind", ""), "terminal") || !aj_bool(s, "shell_by_person", false))) { aj_free(s); aa_buf_puts(err, "a shell runs only in a plain terminal a person opened"); return -1; } /* defence in depth */
    if (h->o.fixture_only && p->proto != AP_FIXTURE && strcmp(p->id, "shell")) { aj_free(s); aa_buf_puts(err, "offline test mode: only the fixture agent can run"); return -1; }
    int st = aa_state_parse(aj_str(s, "state", "queued"));
    if (st >= 0 && st != AA_ST_QUEUED && !aa_state_terminal((aa_state)st) && st != AA_ST_INTERRUPTED && st != AA_ST_UNCERTAIN) {
        aj_free(s); aa_buf_puts(err, "session is busy"); return -1;
    }
    /* a new turn = a new attempt; state restarts at queued (retry creates a new attempt) */
    aj_set_str(s, "state", "queued");
    aj_set_num(s, "attempt", aj_num(s, "attempt", 0) + 1);
    aj_set_num(s, "gen", aj_num(s, "gen", 0) + 1);
    aj_set_str(s, "pending_prompt", prompt ? prompt : "");
    aj_set_num(s, "limit_until", 0); aj_set_bool(s, "sign_in_needed", false); aj_set_num(s, "limit_hit", 0);
    sess_save(h, sid, s);
    if (prompt && *prompt) { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "user"); aj_set_str(ev, "t", prompt); aa_host_event(h, sid, ev); }
    if (add_job(h, sid) < 0) { aa_buf_puts(err, "scheduler full"); return -1; }
    return 0;
}

/* ---------- background Git checkpoints ----------
 * Checkpoints spawn several git processes (~150 ms); running them on the loop thread stalled every
 * session and client (B05). A detached worker runs aa_git_checkpoint (reentrant: own buffers,
 * posix_spawn) and posts the finished job through a pipe; the loop runs the continuation. */
enum { BG_BEFORE, BG_AFTER };
struct bgjob {
    int kind; char sid[48]; char cwd[PATH_MAX]; int job; int rc; char sha[64];
    aa_probe pr;                                   /* BG_BEFORE: probe result for the spawn */
    int code; bool cancelled; bool pty;            /* BG_AFTER: how the agent ended */
};
static void *bg_main(void *arg) {
    bgjob *j = arg;
    j->rc = aa_git_checkpoint(j->cwd, j->sha);
    return NULL;
}
static void *bg_thread(void *arg) { /* arg = {job, write fd} */
    void **a = arg; bgjob *j = a[0]; int fd = (int)(intptr_t)a[1]; free(a);
    bg_main(j);
    ssize_t w; do w = write(fd, &j, sizeof j); while (w < 0 && errno == EINTR); /* pointer-sized: atomic */
    return NULL;
}
static int bg_submit(aa_host *h, bgjob *j) {
    void **a = malloc(2 * sizeof *a);
    if (!a) return -1;
    a[0] = j; a[1] = (void *)(intptr_t)h->bg_w;
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&t, &at, bg_thread, a);
    pthread_attr_destroy(&at);
    if (r) { free(a); return -1; }
    h->bg_out++;
    return 0;
}
static int spawn_agent(aa_host *h, const char *sid, int job, aj *s, const aa_probe *prp);
static void finish_tail(aa_host *h, const bgjob *j);

static int spawn_run(aa_host *h, const char *sid, int job) {
    aj *s = sess_copy(h, sid);
    if (!s) return -1;
    const aa_profile *p = aa_profile_find(aj_str(s, "agent", "fixture"));
    const char *cwd = aj_str(s, "cwd", NULL);
    aa_probe pr;
    aa_probe_profile(p, aj_bool(s, "worktree_managed", false) ? NULL : cwd, aj_str(s, "exe", NULL), &pr);
    aa_host_transition(h, sid, AA_EV_START);
    if (pr.st != PS_READY) {
        aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "setup"); aj_set_str(ev, "t", pr.fix); aj_set_str(ev, "probe", aa_probe_state_name(pr.st));
        aa_host_event(h, sid, ev);
        aa_host_transition(h, sid, AA_EV_SPAWN_FAILED);
        aa_sched_finish(h->sched, job, false);
        aj_free(s); return -1;
    }
    /* checkpoint before the turn (git only): enables revert-to-turn without touching history.
     * Runs in the background; the agent starts when it completes (spawn_agent). */
    if (aj_bool(s, "git", false) && cwd) {
        bgjob *j = calloc(1, sizeof *j);
        if (j) {
            j->kind = BG_BEFORE; j->job = job; j->pr = pr;
            snprintf(j->sid, sizeof j->sid, "%s", sid); snprintf(j->cwd, sizeof j->cwd, "%s", cwd);
            if (bg_submit(h, j) == 0) { aj_free(s); return 0; }
            free(j);
        }
    }
    return spawn_agent(h, sid, job, s, &pr);
}

void cmd_agent_config_hash(const char *dir, char out[65]); /* api/cmd_instr.c */
const char *cmd_linked_check(aa_host *h, const char *path, char rp[PATH_MAX]); /* api/cmd_session.c */
int cmd_provider_env(aa_host *h, const char *agent, const char *id, aa_strv *env, char *ep, size_t epn, aa_buf *err); /* api/providers.c */
extern const char *const cmd_provider_vars[];
int cmd_account_env(aa_host *h, const char *agent, const char *name, aa_strv *env, aa_buf *err); /* api/accounts.c */
/* an inherited variable that one of ours replaces */
static bool replaced_var(const char *kv, const aa_strv *pe) {
    for (size_t i = 0; i < pe->n; i++) { const char *eq = strchr(pe->v[i], '='); size_t L = eq ? (size_t)(eq - pe->v[i]) : 0; if (L && !strncmp(kv, pe->v[i], L) && kv[L] == '=') return true; }
    return false;
}
static bool provider_var(const char *kv) {
    for (int i = 0; cmd_provider_vars[i]; i++) { size_t L = strlen(cmd_provider_vars[i]); if (!strncmp(kv, cmd_provider_vars[i], L) && kv[L] == '=') return true; }
    return false;
}
static int spawn_agent(aa_host *h, const char *sid, int job, aj *s, const aa_probe *prp) {
    aa_probe pr = *prp;
    const aa_profile *p = aa_profile_find(aj_str(s, "agent", "fixture"));
    const char *cwd = aj_str(s, "cwd", NULL);
    const char *prompt = aj_str(s, "pending_prompt", "");
    static aa_buf withreplay; /* F027: a fork's summarized replay goes before its first prompt, once */
    if (*aj_str(s, "replay_prefix", "")) { withreplay.n = 0; aa_buf_printf(&withreplay, "%s\n\n%s", aj_str(s, "replay_prefix", ""), prompt); prompt = aa_buf_cstr(&withreplay); }
    aa_start stt = { .task = prompt, .model = aj_str(s, "model", NULL), .effort = aj_str(s, "effort", NULL),
                     .mode = (aa_mode)(aa_mode_parse(aj_str(s, "mode", "ask")) < 0 ? AM_ASK : aa_mode_parse(aj_str(s, "mode", "ask"))),
                     .resume_id = aj_bool(s, "resume_native", false) ? aj_str(s, "native_id", NULL) : NULL,
                     .fixture_scenario = aj_str(s, "fixture_scenario", "echo") };
    { /* F029: project agent config only when a person trusted that project */
        aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS); const char *proot = aj_str(s, "repo_root", aj_str(s, "project", ""));
        for (size_t i = 0; i < ps->n; i++) if (!strcmp(aj_str(ps->o[i].v, "path", ""), proot) && aj_bool(ps->o[i].v, "agent_config_trusted", false)) {
            char hx[65], hc[65]; const char *want = aj_str(ps->o[i].v, "agent_config_hash", "");
            cmd_agent_config_hash(proot, hx); cmd_agent_config_hash(cwd ? cwd : proot, hc); /* the trusted folder and the one Claude starts in */
            if (*want && !strcmp(want, hx) && !strcmp(want, hc)) stt.project_config = true;
        }
        stt.deny_tools = aj_str(s, "deny_tools", NULL);
    }
    const char *extra[32]; size_t ne = 0;
    for (const aj *x = aj_get(s, "fixture_args") ? aj_get(s, "fixture_args")->child : NULL; x && ne < 31; x = x->next) extra[ne++] = x->s;
    extra[ne] = NULL; stt.fixture_extra = extra;
    const char *dirs[9]; size_t nd = 0; static char lwhy[PATH_MAX + 120]; const char *lbad = NULL;
    for (const aj *x = aj_get(s, "linked_folders") ? aj_get(s, "linked_folders")->child : NULL; x && nd < 8 && !lbad; x = x->next) {
        char rp[PATH_MAX]; const char *b = x->t == AJ_STR ? cmd_linked_check(h, x->s, rp) : "a linked folder is not a path";
        if (!b && strcmp(rp, x->s)) b = "it now resolves somewhere else (a link was put in its place)"; /* re-checked before every start */
        if (b) { snprintf(lwhy, sizeof lwhy, "linked folder %s refused: %s", x->t == AJ_STR ? x->s : "?", b); lbad = lwhy; }
        else dirs[nd++] = x->s;
    }
    dirs[nd] = NULL; if (nd) stt.add_dirs = dirs;
    char mcp[PATH_MAX];
    if (p->proto == AP_CLAUDE_STREAM && h->self_exe[0]) {
        snprintf(mcp, sizeof mcp, "%s/mcp-%s.json", h->dir, sid);
        FILE *f = fopen(mcp, "w");
        if (f) {
            aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
            jw_obj(&w); jw_key(&w, "mcpServers"); jw_obj(&w); jw_key(&w, "aer"); jw_obj(&w);
            jw_kstr(&w, "command", h->self_exe); jw_key(&w, "args"); jw_arr(&w);
            jw_str(&w, "--state"); jw_str(&w, h->dir); jw_str(&w, "mcp"); jw_str(&w, "serve"); jw_str(&w, "--stdio"); jw_str(&w, "--session"); jw_str(&w, sid);
            jw_end_arr(&w); jw_end_obj(&w); jw_end_obj(&w); jw_end_obj(&w);
            fputs(aa_buf_cstr(&b), f); fclose(f); aa_buf_free(&b);
            chmod(mcp, 0600);
            stt.mcp_config = mcp;
        }
    }
    aa_strv penv = {0}; char endp[300] = ""; /* F033: provider gateway, chosen by the person */
    if (*aj_str(s, "provider", "")) {
        aa_buf pe = {0};
        if (cmd_provider_env(h, p->id, aj_str(s, "provider", ""), &penv, endp, sizeof endp, &pe)) {
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "refused"); aj_set_str(ev, "t", aa_buf_cstr(&pe)); aa_buf_free(&pe);
            aa_host_event(h, sid, ev); aa_host_transition(h, sid, AA_EV_SPAWN_FAILED); aa_sched_finish(h->sched, job, false);
            aa_strv_free(&penv); aj_free(s); return -1;
        }
        aa_buf_free(&pe);
    }
    if (*aj_str(s, "account", "")) { /* F030: the session's own account folder */
        aa_buf pe = {0};
        if (cmd_account_env(h, p->id, aj_str(s, "account", ""), &penv, &pe)) {
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "refused"); aj_set_str(ev, "t", aa_buf_cstr(&pe)); aa_buf_free(&pe);
            aa_host_event(h, sid, ev); aa_host_transition(h, sid, AA_EV_SPAWN_FAILED); aa_sched_finish(h->sched, job, false);
            aa_strv_free(&penv); aj_free(s); return -1;
        }
        aa_buf_free(&pe);
    }
    aa_strv argv = {0}; const char *why;
    bool term = !strcmp(aj_str(s, "surface", "chat"), "terminal") && p->proto != AP_PTY;
    if (term) stt.resume_id = aj_str(s, "native_id", NULL);
    if ((lbad && (why = lbad)) || (term ? aa_build_terminal_argv : aa_build_argv)(p, pr.path, &stt, &argv, &why)) { aa_strv_free(&penv);
        aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "refused"); aj_set_str(ev, "t", why);
        aa_host_event(h, sid, ev);
        aa_host_transition(h, sid, AA_EV_SPAWN_FAILED);
        aa_sched_finish(h->sched, job, false);
        aa_strv_free(&argv); aj_free(s); return -1;
    }
    aa_run *r = calloc(1, sizeof *r);
    if (!r || h->nruns == MAX_RUNS) { free(r); aa_strv_free(&argv); aa_strv_free(&penv); aj_free(s); aa_host_transition(h, sid, AA_EV_SPAWN_FAILED); aa_sched_finish(h->sched, job, false); return -1; }
    snprintf(r->sid, sizeof r->sid, "%s", sid);
    r->prof = p; if (term) { r->term_prof = *p; r->term_prof.proto = AP_PTY; r->term_prof.caps &= ~(unsigned)(AC_STEER | AC_QUESTIONS); r->prof = &r->term_prof; } r->attempt = AJ_INT(int, s, "attempt", 1); r->gen = AJ_INT(uint64_t, s, "gen", 1); r->sched_job = job;
    /* environment: inherited, minus aer's own secrets; plus the session identity for MCP tools */
    char e1[96]; snprintf(e1, sizeof e1, "AER_AI_SESSION=%s", sid);
    char e2[PATH_MAX + 16]; snprintf(e2, sizeof e2, "AER_AI_STATE=%s", h->dir);
    unsigned char rnd[24]; aa_random(rnd, sizeof rnd);
    char tok[49]; for (int i = 0; i < 24; i++) snprintf(tok + 2 * i, 3, "%02x", rnd[i]);
    char e3[80]; snprintf(e3, sizeof e3, "AER_AI_TOKEN=%s", tok);
    char tokdg[65]; aa_sha256_hex(tok, strlen(tok), tokdg); /* only the digest is persisted */
    extern char **environ;
    size_t ne2 = 0; for (char **x = environ; *x; x++) ne2++;
    const char **env = calloc(ne2 + penv.n + 5, sizeof *env);
    size_t k = 0;
    for (char **x = environ; *x; x++) if (strncmp(*x, "AER_AI_", 7) && !(*aj_str(s, "provider", "") && provider_var(*x)) && !replaced_var(*x, &penv)) env[k++] = *x; /* a provider's own variables replace inherited ones */
    for (size_t i = 0; i < penv.n; i++) env[k++] = penv.v[i];
    env[k++] = e1; env[k++] = e2; env[k++] = e3; env[k] = NULL;
    aa_spawn_opts so = { .argv = (const char *const *)argv.v, .env = env, .cwd = cwd, .pty = r->prof->proto == AP_PTY, .rows = 40, .cols = 120 };
    int rr = aa_proc_spawn(&r->proc, &so);
    free(env); aa_strv_free(&penv);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "spawn");
    aa_buf cmd = {0}; for (size_t i = 0; i < argv.n; i++) { if (i) aa_buf_putc(&cmd, ' '); aa_buf_puts(&cmd, argv.v[i]); }
    aj_set_str(ev, "endpoint", endp[0] ? endp : "the agent's own sign-in");
    aj_set_str(ev, "argv", aa_buf_cstr(&cmd)); aj_set_str(ev, "version", pr.version); aj_set_str(ev, "protocol", aa_proto_name(r->prof->proto)); if (term) aj_set_str(ev, "surface", "terminal");
    if (rr) aj_set_str(ev, "error", strerror(-rr));
    aa_buf_free(&cmd); aa_strv_free(&argv);
    aa_host_event(h, sid, ev);
    if (rr) { free(r); aa_host_transition(h, sid, AA_EV_SPAWN_FAILED); aa_sched_finish(h->sched, job, false); aj_free(s); return -1; }
    aa_set_nonblock(r->proc.out); if (r->proc.err >= 0) aa_set_nonblock(r->proc.err);
    h->runs[h->nruns++] = r;
    aj_set_num(s, "pid", r->proc.pid);
    aj_set_str(s, "token_digest", tokdg);
    if (aj_get(s, "replay_prefix")) aj_set_str(s, "replay_prefix", "");
    aj_set_str(s, "state", "starting");
    bool type_in = r->prof->proto == AP_CLAUDE_STREAM || (!strcmp(p->id, "shell") && *prompt);
    char *first = type_in ? strdup(prompt) : NULL; /* prompt may point into s, which the store owns (and frees) after sess_save */
    sess_save(h, sid, s);
    aa_host_transition(h, sid, AA_EV_SPAWNED);
    if (first) { aa_host_send_input(h, sid, "user", NULL, false, first); free(first); }
    return 0;
}

int aa_host_send_input(aa_host *h, const char *sid, const char *kind, const char *id, bool allow, const char *text) {
    aa_run *r = aa_host_find_run(h, sid);
    if (!r || r->proc.in < 0) return -1;
    aa_buf b = {0};
    if (aa_encode_input(r->prof->proto, kind, id, allow, text, &b)) { aa_buf_free(&b); return -2; }
    /* control frames are small; a blocking write here is bounded by the pipe buffer (64 KiB) */
    ssize_t w = write(r->proc.in, b.p, b.n);
    aa_buf_free(&b);
    return w < 0 ? -1 : 0;
}

int aa_host_stop_run(aa_host *h, const char *sid) {
    aa_run *r = aa_host_find_run(h, sid);
    if (!r) {
        /* a queued turn that never started is cancelled directly */
        aj *s = sess(h, sid);
        /* starting: the before-turn checkpoint is still running; the continuation sees the cancel */
        if (s && !strcmp(aj_str(s, "state", ""), "starting")) return aa_host_transition(h, sid, AA_EV_CANCEL);
        if (s && !strcmp(aj_str(s, "state", ""), "queued")) {
            for (size_t j = 0; j < h->njob; j++) if (!strcmp(h->job_sid[j], sid) && aa_sched_state(h->sched, (int)j) == SJ_READY) aa_sched_cancel(h->sched, (int)j);
            return aa_host_transition(h, sid, AA_EV_CANCEL);
        }
        return -1;
    }
    if (r->cancel_requested) return 0;
    r->cancel_requested = true;
    r->cancel_at = aa_mono_ms();
    aa_host_transition(h, sid, AA_EV_CANCEL);
    /* cancel pending decisions for this session: a late allow must not run anything */
    aa_coll *ds = &h->c[AC_COLL_DECISIONS];
    for (size_t i = 0; i < ds->n; i++) {
        if (strcmp(aj_str(ds->o[i].v, "session", ""), sid) || strcmp(aj_str(ds->o[i].v, "state", ""), "pending")) continue;
        aj *d = aj_clone(ds->o[i].v); aj_set_str(d, "state", "cancelled"); aj_set_str(d, "reason", "stopped");
        aj_set_num(d, "revision", aj_num(d, "revision", 1) + 1);
        char id[48]; snprintf(id, sizeof id, "%s", ds->o[i].id);
        aa_host_put(h, AC_COLL_DECISIONS, id, d);
    }
    if (!r->proc.exited) killpg(r->proc.pid, SIGINT);
    return 0;
}

static void finish_run(aa_host *h, aa_run *r) {
    /* flush a final unterminated line */
    if (r->line.n && r->prof->proto != AP_PTY) { sink_ctx k = { h, r }; aa_parse_line(r->prof->proto, r->line.p, r->line.n, ev_sink, &k); r->line.n = 0; }
    else if (r->line.n) feed(h, r, "", 0);
    bgjob *j = calloc(1, sizeof *j);
    bgjob local = { 0 };
    bgjob *jj = j ? j : &local;
    jj->kind = BG_AFTER; jj->job = r->sched_job; jj->code = aa_proc_exit_code(&r->proc);
    jj->cancelled = r->cancel_requested; jj->pty = r->prof->proto == AP_PTY; jj->rc = -1;
    snprintf(jj->sid, sizeof jj->sid, "%s", r->sid);
    aa_proc_close_fds(&r->proc);
    r->done = true; /* no longer polled; the outcome is applied once the after-turn checkpoint exists */
    aj *sc = sess(h, r->sid);
    aj *cps = sc ? aj_get(sc, "checkpoints") : NULL;
    aj *last = cps && cps->len ? aj_at(cps, cps->len - 1) : NULL;
    if (j && sc && aj_bool(sc, "git", false) && last && !aj_get(last, "after")) {
        snprintf(j->cwd, sizeof j->cwd, "%s", aj_str(sc, "cwd", "."));
        if (bg_submit(h, j) == 0) return;
    }
    finish_tail(h, jj);
    if (j) free(j);
}

static void finish_tail(aa_host *h, const bgjob *j) {
    const char *sid = j->sid;
    if (j->rc == 0) { /* record the after-turn checkpoint */
        aj *sc = sess_copy(h, sid);
        aj *cps = sc ? aj_get(sc, "checkpoints") : NULL;
        aj *last = cps && cps->len ? aj_at(cps, cps->len - 1) : NULL;
        if (last && !aj_get(last, "after")) { aj_set_str(last, "after", j->sha); sess_save(h, sid, sc); sc = NULL; }
        aj_free(sc);
    }
    aj *s = sess(h, sid);
    bool result_ok = s && aj_bool(s, "result_ok", false) && !strcmp(aj_str(s, "state", ""), "completing");
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "exit"); aj_set_num(ev, "code", j->code);
    aa_host_event(h, sid, ev);
    aa_event e = j->cancelled ? (result_ok ? AA_EV_EXIT_OK : AA_EV_CANCEL_DONE)
               : (j->code == 0 && (result_ok || j->pty)) ? AA_EV_EXIT_OK : AA_EV_EXIT_FAIL;
    if (aa_host_transition(h, sid, e) && j->cancelled) aa_host_transition(h, sid, AA_EV_CANCEL_DONE);
    aa_sched_finish(h->sched, j->job, e == AA_EV_EXIT_OK);
    /* deliver the next queued follow-up, unless the user stopped (Stop pauses the queue, F023) */
    aj *s2 = sess_copy(h, sid);
    bool limited = false;
    if (s2 && aj_num(s2, "limit_hit", 0) != 0) { limited = !j->cancelled; if (limited) plan_resume(h, sid, s2); else aj_set_num(s2, "limit_hit", 0); }
    else if (s2 && result_ok) aj_set_num(s2, "limit_probes", 0);
    if (s2) {
        aj *q = aj_get(s2, "queue");
        if (q && q->len && !j->cancelled && !limited && !aj_bool(s2, "queue_paused", false)) { /* a limited session holds its queue until it resumes */
            aj *first = aj_detach_at(q, 0);
            char *txt = strdup(first && first->s ? first->s : "");
            aj_free(first); sess_save(h, sid, s2);
            aa_buf err = {0}; aj *s3 = sess_copy(h, sid);
            if (s3) { aj_set_bool(s3, "resume_native", true); sess_save(h, sid, s3); }
            aa_host_start_run(h, sid, txt, &err); aa_buf_free(&err); free(txt);
        } else {
            if (j->cancelled && q && q->len) aj_set_bool(s2, "queue_paused", true);
            bool sw = aj_bool(s2, "surface_pending", false) && !strcmp(aj_str(s2, "surface", ""), "terminal") && !aj_bool(s2, "archived", false) && !aj_bool(s2, "lease_expired", false) && !aj_bool(s2, "read_only", false);
            if (aj_bool(s2, "surface_pending", false) && !sw) aj_set_bool(s2, "surface_pending", false);
            if (sw) { aj_set_bool(s2, "surface_pending", false); aj_set_bool(s2, "resume_native", true); }
            sess_save(h, sid, s2);
            if (sw) { /* F017: the stream's process has exited; only now does the terminal start (one process per session) */
                aa_buf err = {0};
                if (aa_host_start_run(h, sid, "", &err)) { aj *ev2 = aj_new(AJ_OBJ); aj_set_str(ev2, "k", "refused"); aj_set_str(ev2, "t", aa_buf_cstr(&err)); aa_host_event(h, sid, ev2); }
                aa_buf_free(&err);
            }
        }
    }
}

/* continuation of a background job, on the loop thread */
static void bg_done(aa_host *h, bgjob *j) {
    h->bg_out--;
    if (j->kind == BG_AFTER) { finish_tail(h, j); free(j); return; }
    aj *s = sess_copy(h, j->sid);
    if (!s) { aa_sched_finish(h->sched, j->job, false); free(j); return; }
    if (!strcmp(aj_str(s, "state", ""), "cancel_pending") || !strcmp(aj_str(s, "state", ""), "cancelled")) {
        aj_free(s); /* stopped while the checkpoint ran: never start the agent */
        aa_host_transition(h, j->sid, AA_EV_CANCEL_DONE);
        aa_sched_finish(h->sched, j->job, false);
        free(j); return;
    }
    if (j->rc == 0) {
        aj *cps = aj_clone(aj_get(s, "checkpoints")); if (!cps || cps->t != AJ_ARR) { aj_free(cps); cps = aj_new(AJ_ARR); }
        aj *cp = aj_new(AJ_OBJ); aj_set_num(cp, "attempt", aj_num(s, "attempt", 1)); aj_set_str(cp, "before", j->sha);
        aj_push(cps, cp); aj_set(s, "checkpoints", cps);
    }
    spawn_agent(h, j->sid, j->job, s, &j->pr);
    free(j);
}

bool aa_host_busy(const aa_host *h) {
    if (h->bg_out) return true;
    for (size_t i = 0; i < h->nruns; i++) if (!h->runs[i]->done) return true;
    return aa_sched_count(h->sched, SJ_READY) > 0 || aa_sched_running(h->sched) > 0;
}

static uint64_t fnv64(const char *s) { uint64_t x = 1469598103934665603ull; for (; *s; s++) { x ^= (unsigned char)*s; x *= 1099511628211ull; } return x ? x : 1; }
void aa_host_arm_timer(aa_host *h, int64_t at, const char *sched_id) {
    aj *s = NULL; aa_obj *o = aa_coll_get(&h->c[AC_COLL_SCHEDULES], sched_id); if (o) s = o->v;
    if (s) aa_timers_push(&h->timers, at, fnv64(sched_id), AJ_INT(uint32_t, s, "gen", 0));
}
extern void aa_cmd_fire_schedule(aa_host *h, const char *sched_id, int64_t now, int64_t due); /* api/cmd.c */
extern void aa_cmd_tick(aa_host *h, int64_t now);
static void limits_tick(aa_host *h);
extern bool cmd_triggers_active(aa_host *h); /* api/triggers.c */
extern bool cmd_jobs_active(void); /* api/projcfg.c */

static struct pollfd g_pf[2 * MAX_RUNS]; static aa_run *g_who[2 * MAX_RUNS];
int aa_host_pollfds(aa_host *h, struct pollfd *pf, int max, int *timeout_ms) {
    /* dispatch queued work into free capacity */
    int out[32];
    size_t k = aa_sched_dispatch(h->sched, out, 32);
    for (size_t i = 0; i < k; i++) spawn_run(h, h->job_sid[out[i]], out[i]);
    /* compact finished runs */
    size_t w = 0;
    for (size_t i = 0; i < h->nruns; i++) { if (h->runs[i]->done) { aa_buf_free(&h->runs[i]->line); free(h->runs[i]); } else h->runs[w++] = h->runs[i]; }
    h->nruns = w;
    /* timer deadline */
    aa_timer t; int64_t now = aa_host_now(h);
    if (aa_timers_peek(&h->timers, &t)) { int64_t d = t.at - now; if (*timeout_ms < 0 || d < *timeout_ms) *timeout_ms = d < 0 ? 0 : (int)(d > 86400000 ? 86400000 : d); }
    for (size_t i = 0; i < h->nruns; i++) if (h->runs[i]->cancel_requested) { if (*timeout_ms < 0 || *timeout_ms > 50) *timeout_ms = 50; }
    if (cmd_jobs_active() && (*timeout_ms < 0 || *timeout_ms > 200)) *timeout_ms = 200; /* F052 jobs: reap and drain output */
    if (cmd_triggers_active(h) && (*timeout_ms < 0 || *timeout_ms > 1000)) *timeout_ms = 1000; /* F085 polling */
    if (*timeout_ms < 0 || *timeout_ms > 1000) { aa_coll *ss = &h->c[AC_COLL_SESSIONS]; for (size_t i = 0; i < ss->n; i++) if (aj_num(ss->o[i].v, "limit_until", 0) > 0 || aj_num(ss->o[i].v, "lease_until", 0) > 0) { *timeout_ms = 1000; break; } } /* F031 resume timers, F047 leases */
    int n = 0;
    if (h->bg_out && n < max) { pf[n] = (struct pollfd){ h->bg_r, POLLIN, 0 }; g_who[n++] = NULL; }
    for (size_t i = 0; i < h->nruns && n + 2 <= max; i++) {
        aa_run *r = h->runs[i];
        if (r->proc.out >= 0) { pf[n] = (struct pollfd){ r->proc.out, POLLIN, 0 }; g_who[n++] = r; }
        if (r->proc.err >= 0) { pf[n] = (struct pollfd){ r->proc.err, POLLIN, 0 }; g_who[n++] = r; }
    }
    /* children whose pipes closed but that are not yet reaped: SIGCHLD is not wired, so re-check soon */
    for (size_t i = 0; i < h->nruns; i++) if (h->runs[i]->proc.out < 0 && h->runs[i]->proc.err < 0 && !h->runs[i]->done) { if (*timeout_ms < 0 || *timeout_ms > 10) *timeout_ms = 10; }
    return n;
}
void aa_host_process(aa_host *h, struct pollfd *pf, int n) {
    aa_run **who = g_who;
    aa_timer t; int64_t now;
    aa_journal_defer(h->j, true); /* agent output in this step shares one sync, done before any reply */
    {
        char buf[READ_CHUNK];
        for (int i = 0; i < n; i++) {
            if (!(pf[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            aa_run *r = who[i];
            if (!r) { bgjob *j; while (read(pf[i].fd, &j, sizeof j) == (ssize_t)sizeof j) bg_done(h, j); continue; }
            /* fairness: at most one chunk per fd per step, so one flooding agent cannot starve others */
            ssize_t m = read(pf[i].fd, buf, sizeof buf);
            if (m > 0) {
                if (pf[i].fd == r->proc.out) feed(h, r, buf, (size_t)m);
                else { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "stderr"); aj *t2 = aj_new(AJ_STR); t2->s = malloc((size_t)m + 1); memcpy(t2->s, buf, (size_t)m); t2->s[m] = 0; t2->sn = (size_t)m; aj_set(ev, "t", t2); aa_host_event(h, r->sid, ev); }
            } else if (m == 0 || (errno != EAGAIN && errno != EINTR)) {
                if (pf[i].fd == r->proc.out) { if (r->proc.in == r->proc.out) r->proc.in = -1; close(r->proc.out); r->proc.out = -1; }
                else { close(r->proc.err); r->proc.err = -1; }
            }
        }
    }
    /* reap and escalate cancellations */
    for (size_t i = 0; i < h->nruns; i++) {
        aa_run *r = h->runs[i];
        if (r->done) continue;
        if (r->cancel_requested && !r->proc.exited) {
            int64_t el = aa_mono_ms() - r->cancel_at;
            if (el > 6000) killpg(r->proc.pid, SIGKILL);
            else if (el > 3000) killpg(r->proc.pid, SIGTERM);
        }
        if (aa_proc_poll_exit(&r->proc) && r->proc.out < 0 && r->proc.err < 0) finish_run(h, r);
        else if (r->proc.exited && r->proc.pty && r->proc.out >= 0) { /* pty master may never EOF on macOS */
            char b2[READ_CHUNK]; ssize_t m;
            while ((m = read(r->proc.out, b2, sizeof b2)) > 0) feed(h, r, b2, (size_t)m);
            close(r->proc.out); r->proc.out = r->proc.in = -1; finish_run(h, r);
        }
    }
    /* timers */
    now = aa_host_now(h);
    while (aa_timers_peek(&h->timers, &t) && t.at <= now) {
        aa_timers_pop(&h->timers, &t);
        aa_coll *c = &h->c[AC_COLL_SCHEDULES];
        for (size_t i = 0; i < c->n; i++) {
            if (fnv64(c->o[i].id) != t.id || AJ_INT(uint32_t, c->o[i].v, "gen", 0) != t.gen) continue; /* stale timers are dropped */
            char id[48]; snprintf(id, sizeof id, "%s", c->o[i].id);
            aa_cmd_fire_schedule(h, id, now, t.at);
            break;
        }
    }
    aa_cmd_tick(h, now);
    limits_tick(h);
    aa_journal_defer(h->j, false);
    if (aa_journal_sync(h->j)) { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "error"); aj_set_str(ev, "t", "could not make the journal durable; recent output may be lost on power failure"); aa_host_event(h, "_host", ev); }
    aa_host_gc(h);
}
/* F031: continue sessions whose usage limit has reset. Runs in the host, so it goes on after the UI quits. */
static int64_t g_limit_next;
static void limits_tick(aa_host *h) {
    int64_t now = aa_now_ms(); if (now < g_limit_next) return;
    g_limit_next = now + 1000;
    aa_coll *ss = &h->c[AC_COLL_SESSIONS];
    for (size_t i = 0; i < ss->n; i++) { /* F047: an unrenewed worker lease stops the run (the placing host may already run it elsewhere) */
        int64_t lu = (int64_t)aj_num(ss->o[i].v, "lease_until", 0);
        if (!lu || lu > now || !aa_host_find_run(h, ss->o[i].id)) continue;
        char sid[48]; snprintf(sid, sizeof sid, "%s", ss->o[i].id);
        aj *s = sess_copy(h, sid); if (!s) continue;
        aj_set_num(s, "lease_until", 0); aj_set_bool(s, "lease_expired", true); sess_save(h, sid, s);
        aa_host_stop_run(h, sid);
        aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "error"); aj_set_str(ev, "t", "Stopped: the host that placed this worker stopped renewing its lease (it may run elsewhere now)"); aa_host_event(h, sid, ev);
        ss = &h->c[AC_COLL_SESSIONS];
    }
    for (size_t i = 0; i < ss->n; i++) {
        int64_t until = (int64_t)aj_num(ss->o[i].v, "limit_until", 0);
        if (!until || until > now || aj_bool(ss->o[i].v, "archived", false)) continue;
        char sid[48]; snprintf(sid, sizeof sid, "%s", ss->o[i].id);
        if (aa_host_find_run(h, sid)) continue;
        aj *s = sess_copy(h, sid); if (!s) continue;
        aj_set_num(s, "limit_until", 0); aj_set_num(s, "limit_probes", aj_num(s, "limit_probes", 0) + 1); aj_set_bool(s, "resume_native", true);
        sess_save(h, sid, s);
        aa_buf err = {0};
        if (aa_host_start_run(h, sid, "Continue the task from where you stopped. Do not repeat steps that already completed.", &err)) {
            aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "error"); char t[300]; snprintf(t, sizeof t, "Could not continue after the usage limit: %s", aa_buf_cstr(&err)); aj_set_str(ev, "t", t); aa_host_event(h, sid, ev);
        }
        aa_buf_free(&err);
        ss = &h->c[AC_COLL_SESSIONS];
    }
}
int aa_host_step(aa_host *h, int timeout_ms) {
    int n = aa_host_pollfds(h, g_pf, 2 * MAX_RUNS, &timeout_ms);
    int pr = poll(g_pf, (nfds_t)n, timeout_ms);
    if (pr < 0) for (int i = 0; i < n; i++) g_pf[i].revents = 0;
    aa_host_process(h, g_pf, n);
    return 0;
}
/* Maps a process group to the agent run that owns it (agents are spawned as group leaders). */
const char *aa_host_session_for_pgid(aa_host *h, pid_t pgid) {
    if (pgid <= 0) return NULL;
    for (size_t i = 0; i < h->nruns; i++) if (!h->runs[i]->done && h->runs[i]->proc.pid == pgid) return h->runs[i]->sid;
    return NULL;
}
/* Nothing is acknowledged while earlier writes are not durable: retries the pending sync. */
int aa_host_sync(aa_host *h) { return aa_journal_sync(h->j); }
int64_t aa_host_seq(const aa_host *h) { return (int64_t)aa_journal_last_seq(h->j); }
