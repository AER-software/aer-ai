/* Contract tests: JSON, state machine, journal recovery, scheduler, cron/DST, decisions. */
#include "t.h"
#include "core/json.h"
#include "core/yaml_min.h"
#include "core/toml_min.h"
#include "agents/agents.h"
#include "core/fsm.h"
#include "store/journal.h"
#include "sched/sched.h"
#include "sched/cron.h"
#include "sched/tz.h"
#include <time.h>
#include "policy/decision.h"
#include "platform/proc.h"
#include <signal.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

static void t_json(void) {
    const char *err;
    { /* integer reads clamp instead of hitting undefined double->int conversion */
        aj *big = aj_parse("{\"a\":1e300,\"b\":-1e300,\"c\":3000000000,\"d\":-5,\"e\":42}", 51, &err);
        CHECK(big && AJ_INT(int, big, "a", 0) == INT_MAX && AJ_INT(int, big, "b", 0) == INT_MIN);
        CHECK(AJ_INT(int, big, "c", 0) == INT_MAX && AJ_INT(size_t, big, "d", 7) == 0);
        CHECK(AJ_INT(long long, big, "a", 0) == 9000000000000000LL && AJ_INT(uint32_t, big, "c", 0) == 3000000000u);
        CHECK(AJ_INT(int, big, "e", 0) == 42 && AJ_INT(int, big, "missing", 7) == 7);
        aj_free(big);
    }
    const char *src = "{\"a\":[1,2.5,\"x\\u00e9\\ud83d\\ude00\"],\"b\":{\"c\":true,\"d\":null},\"e\":\"q\\\"\\n\"}";
    aj *v = aj_parse(src, strlen(src), &err);
    CHECK(v != NULL);
    CHECK(aj_get(v, "a")->len == 3);
    CHECK(aj_at(aj_get(v, "a"), 1)->num == 2.5);
    CHECK_STR(aj_at(aj_get(v, "a"), 2)->s, "x\xc3\xa9\xf0\x9f\x98\x80");
    CHECK(aj_bool(aj_get(v, "b"), "c", false));
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b); jw_value(&w, v);
    CHECK_STR(aa_buf_cstr(&b), "{\"a\":[1,2.5,\"x\xc3\xa9\xf0\x9f\x98\x80\"],\"b\":{\"c\":true,\"d\":null},\"e\":\"q\\\"\\n\"}");
    aa_buf_free(&b); aj_free(v);
    /* hostile inputs */
    const char *bad[] = { "{", "[1,]", "{\"a\" 1}", "\"\\x\"", "01x", "[1] 2", "\"a\001\"", "nul", "1e999" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) { v = aj_parse(bad[i], strlen(bad[i]), &err); CHECK(v == NULL && err); }
    char deep[200]; memset(deep, '[', 100); memset(deep + 100, ']', 100);
    CHECK(aj_parse(deep, 200, &err) == NULL);
    /* writer replaces invalid UTF-8 so output stays valid JSON */
    aa_buf o = {0}; aa_json_escape(&o, "a\xff\xc3", 3);
    CHECK_STR(aa_buf_cstr(&o), "\"a\xEF\xBF\xBD\xEF\xBF\xBD\"");
    aa_buf_free(&o);
}

static void t_fsm(void) {
    CHECK(aa_fsm_next(AA_ST_QUEUED, AA_EV_START) == AA_ST_STARTING);
    CHECK(aa_fsm_next(AA_ST_STARTING, AA_EV_SPAWNED) == AA_ST_RUNNING);
    CHECK(aa_fsm_next(AA_ST_RUNNING, AA_EV_ASK_APPROVAL) == AA_ST_WAIT_APPROVAL);
    CHECK(aa_fsm_next(AA_ST_WAIT_APPROVAL, AA_EV_RESOLVED) == AA_ST_RUNNING);
    CHECK(aa_fsm_next(AA_ST_RUNNING, AA_EV_HOST_CRASH) == AA_ST_UNCERTAIN);
    CHECK(aa_fsm_next(AA_ST_UNCERTAIN, AA_EV_RECONCILED_FAIL) == AA_ST_FAILED);
    CHECK(aa_fsm_next(AA_ST_CANCEL_PENDING, AA_EV_CANCEL_DONE) == AA_ST_CANCELLED);
    /* terminal states accept nothing */
    for (int e = 0; e < AA_EV__COUNT; e++) {
        CHECK(aa_fsm_next(AA_ST_SUCCEEDED, (aa_event)e) == AA_ST_INVALID);
        CHECK(aa_fsm_next(AA_ST_CANCELLED, (aa_event)e) == AA_ST_INVALID);
    }
    /* forbidden: a queued job cannot ask for approval; a pause never ends in success directly via resume */
    CHECK(aa_fsm_next(AA_ST_QUEUED, AA_EV_ASK_APPROVAL) == AA_ST_INVALID);
    CHECK(aa_fsm_next(AA_ST_PAUSED, AA_EV_RESOLVED) == AA_ST_INVALID);
    /* every non-terminal state can be cancelled or reaches a terminal by cancel/crash/reconcile */
    for (int s = 0; s < AA_ST__COUNT; s++) {
        if (aa_state_terminal((aa_state)s)) continue;
        bool ok = aa_fsm_next((aa_state)s, AA_EV_CANCEL) != AA_ST_INVALID || aa_fsm_next((aa_state)s, AA_EV_RECONCILED_FAIL) != AA_ST_INVALID;
        CHECK(ok);
    }
    for (int s = 0; s < AA_ST__COUNT; s++) CHECK(aa_state_parse(aa_state_name((aa_state)s)) == s);
}

static int n_recs; static char last[64]; static int snap_seen;
static int rec_cb(void *c, uint64_t seq, const char *p, size_t n) { (void)c; (void)seq; n_recs++; snprintf(last, sizeof last, "%.*s", (int)n, p); return 0; }
static int snap_cb(void *c, uint64_t seq, const char *p, size_t n) { (void)c; (void)n; snap_seen = (int)seq; snprintf(last, sizeof last, "snap:%s", p); return 0; }

static void t_journal(void) {
    char dir[] = "/tmp/aa_jt_XXXXXX"; CHECK(mkdtemp(dir) != NULL);
    const char *err;
    aa_journal *j = aa_journal_open(dir, true, &err);
    CHECK(j != NULL);
    CHECK(aa_journal_replay(j, snap_cb, rec_cb, NULL) == 0);
    uint64_t seq;
    for (int i = 0; i < 5; i++) { char b[32]; int k = snprintf(b, sizeof b, "{\"i\":%d}", i); CHECK(aa_journal_append(j, b, (size_t)k, &seq) == 0); }
    CHECK(seq == 5);
    /* torn write at every boundary of a 6th record: never acknowledged, never replayed */
    for (long cut = 0; cut < 28; cut += 3) {
        aa_journal_inject_tear(j, cut);
        CHECK(aa_journal_append(j, "{\"torn\":1}", 10, NULL) != 0);
        aa_journal_close(j);
        j = aa_journal_open(dir, true, &err);
        n_recs = 0;
        CHECK(aa_journal_replay(j, snap_cb, rec_cb, NULL) == 0);
        CHECK(n_recs == 5);
        CHECK_STR(last, "{\"i\":4}");
        CHECK(aa_journal_quarantined(j) == (uint64_t)cut);
    }
    /* recovery is idempotent */
    aa_journal_close(j); j = aa_journal_open(dir, true, &err); n_recs = 0;
    CHECK(aa_journal_replay(j, snap_cb, rec_cb, NULL) == 0 && n_recs == 5 && aa_journal_quarantined(j) == 0);
    /* group commit: deferred appends are kept after one sync, then appends sync again */
    { uint64_t s; aa_journal_defer(j, true); CHECK(aa_journal_append(j, "g1", 2, &s) == 0); CHECK(aa_journal_pending(j)); CHECK(aa_journal_append(j, "g2", 2, &s) == 0);
      aa_journal_defer(j, false); CHECK(aa_journal_pending(j)); CHECK(aa_journal_sync(j) == 0); CHECK(!aa_journal_pending(j)); CHECK(aa_journal_sync(j) == 0);
      aa_journal_close(j); j = aa_journal_open(dir, true, &err); n_recs = 0;
      CHECK(aa_journal_replay(j, snap_cb, rec_cb, NULL) == 0 && n_recs == 7 && !strcmp(last, "g2")); }
    /* corrupt a byte in record 3 -> records 1..2 survive, rest quarantined */
    aa_journal_close(j);
    char path[256]; snprintf(path, sizeof path, "%s/journal.aaj", dir);
    int fd = open(path, O_RDWR); off_t off = 2 * (20 + 7) + 22; char x = 'Z'; CHECK(pwrite(fd, &x, 1, off) == 1); close(fd);
    j = aa_journal_open(dir, true, &err); n_recs = 0;
    CHECK(aa_journal_replay(j, snap_cb, rec_cb, NULL) == 0);
    CHECK(n_recs == 2 && aa_journal_last_seq(j) == 2);
    CHECK(aa_journal_quarantined(j) > 0);
    /* checkpoint then suffix */
    CHECK(aa_journal_append(j, "{\"i\":9}", 7, &seq) == 0 && seq == 3);
    CHECK(aa_journal_checkpoint(j, "S", 1) == 0);
    CHECK(aa_journal_append(j, "{\"i\":10}", 8, &seq) == 0 && seq == 4);
    aa_journal_close(j); j = aa_journal_open(dir, true, &err); n_recs = 0; snap_seen = 0;
    CHECK(aa_journal_replay(j, snap_cb, rec_cb, NULL) == 0);
    CHECK(snap_seen == 3 && n_recs == 1 && aa_journal_last_seq(j) == 4);
    aa_journal_close(j);
    char cmd[300]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir); CHECK(system(cmd) == 0);
}

static void t_sched(void) {
    /* F042: four slots, twenty tasks -> 4 running, 16 queued, no ids dropped */
    aa_sched *s = aa_sched_new(4, 1000);
    for (int i = 0; i < 20; i++) CHECK(aa_sched_add(s, 0, i, NULL, 0, true) == i);
    int out[32]; size_t k = aa_sched_dispatch(s, out, 32);
    CHECK(k == 4 && aa_sched_count(s, SJ_READY) == 16);
    CHECK(out[0] == 0 && out[3] == 3); /* FIFO among equal priority */
    CHECK(aa_sched_check(s) == NULL);
    aa_sched_set_capacity(s, 20);
    CHECK(aa_sched_dispatch(s, out, 32) == 16 && aa_sched_running(s) == 20);
    aa_sched_free(s);
    /* F045: failure blocks fail-fast dependents; independent branch finishes; waiting parent frees slot */
    s = aa_sched_new(1, 1000);
    int a = aa_sched_add(s, 0, 0, NULL, 0, true);
    int b = aa_sched_add(s, 0, 0, &a, 1, true);
    int c = aa_sched_add(s, 0, 0, &b, 1, true);
    int d = aa_sched_add(s, 0, 0, &a, 1, false);  /* independent: runs even if a fails */
    int e = aa_sched_add(s, 0, 0, NULL, 0, true);
    CHECK(aa_sched_dispatch(s, out, 8) == 1 && out[0] == a);
    CHECK(aa_sched_wait(s, a) == 0);                  /* parent waits -> slot freed */
    CHECK(aa_sched_dispatch(s, out, 8) == 1 && out[0] == e);
    CHECK(aa_sched_finish(s, e, true) == 0);
    CHECK(aa_sched_unwait(s, a, 5) == 0);
    CHECK(aa_sched_dispatch(s, out, 8) == 1 && out[0] == a);
    CHECK(aa_sched_finish(s, a, false) == 0);
    CHECK(aa_sched_state(s, b) == SJ_SKIPPED && aa_sched_state(s, c) == SJ_SKIPPED);
    CHECK(aa_sched_state(s, d) == SJ_READY);
    CHECK(aa_sched_check(s) == NULL);
    /* cycles are rejected */
    int x = aa_sched_add(s, 0, 0, NULL, 0, true), y = aa_sched_add(s, 0, 0, &x, 1, true);
    CHECK(aa_sched_add_dep(s, x, y) == -1);
    CHECK(aa_sched_add_dep(s, x, x) == -1);
    aa_sched_free(s);
    /* aging: an old low-priority job eventually beats new high-priority ones */
    s = aa_sched_new(1, 1000); /* +1 priority per second waited */
    int old = aa_sched_add(s, 0, 0, NULL, 0, true);
    int young = aa_sched_add(s, 2, 3000, NULL, 0, true); /* arrives 3 s later with +2 */
    CHECK(aa_sched_dispatch(s, out, 1) == 1 && out[0] == old);
    (void)young;
    aa_sched_free(s);
    aa_timers t = {0};
    int64_t ats[] = { 50, 10, 30, 10, 20 };
    for (int i = 0; i < 5; i++) aa_timers_push(&t, ats[i], (uint64_t)i, 0);
    aa_timer tm; int64_t prev = -1; int cnt = 0;
    while (aa_timers_pop(&t, &tm)) { CHECK(tm.at >= prev); prev = tm.at; cnt++; }
    CHECK(cnt == 5);
    aa_timers_free(&t);
}

static void t_cron(void) {
    aa_spec sp; const char *err;
    const char *Z = "Europe/Bucharest";
    /* 2026-03-27 00:00 UTC (Fri). DST starts in Bucharest 2026-03-29 03:00 -> 04:00. */
    int64_t now = 1774569600000LL;
    CHECK(aa_spec_parse("every weekday at 09:00", now, Z, &sp, &err) == 0);
    int64_t f = aa_spec_next(&sp, now, Z);
    char buf[64]; aa_fmt_time(f, Z, buf, sizeof buf);
    CHECK_STR(buf, "2026-03-27 09:00 EET");
    f = aa_spec_next(&sp, f, Z); aa_fmt_time(f, Z, buf, sizeof buf);
    CHECK_STR(buf, "2026-03-30 09:00 EEST"); /* skips the weekend, crosses DST */
    /* gap: 03:30 on 2026-03-29 does not exist -> skipped */
    CHECK(aa_spec_parse("30 3 * * *", now, Z, &sp, &err) == 0);
    int64_t a1 = aa_spec_next(&sp, now, Z), a2 = aa_spec_next(&sp, a1, Z), a3 = aa_spec_next(&sp, a2, Z);
    aa_fmt_time(a2, Z, buf, sizeof buf); CHECK_STR(buf, "2026-03-28 03:30 EET");
    aa_fmt_time(a3, Z, buf, sizeof buf); CHECK_STR(buf, "2026-03-30 03:30 EEST");
    /* fall-back 2026-10-25 04:00 -> 03:00: 03:30 repeats; fires once */
    int64_t oct = 1792800000000LL; /* 2026-10-24 00:00 UTC */
    a1 = aa_spec_next(&sp, oct, Z); a2 = aa_spec_next(&sp, a1, Z); a3 = aa_spec_next(&sp, a2, Z);
    aa_fmt_time(a2, Z, buf, sizeof buf); CHECK_STR(buf, "2026-10-25 03:30 EEST");
    CHECK(a3 - a2 == 25LL * 3600 * 1000); /* next day's 03:30 EET, the repeat was not fired */
    CHECK(aa_spec_parse("every 5 minutes", now, Z, &sp, &err) == 0);
    CHECK(aa_spec_next(&sp, now, Z) == now + 300000);
    CHECK(aa_spec_parse("in 30 minutes", now, Z, &sp, &err) == 0 && aa_spec_next(&sp, now, Z) == now + 1800000);
    CHECK(aa_spec_parse("every monday and friday at 7:15 pm", now, Z, &sp, &err) == 0);
    f = aa_spec_next(&sp, now, Z); aa_fmt_time(f, Z, buf, sizeof buf); CHECK_STR(buf, "2026-03-27 19:15 EET");
    /* ambiguity / garbage is a question, not a guess */
    CHECK(aa_spec_parse("every day", now, Z, &sp, &err) == -1 && strstr(err, "what time"));
    CHECK(aa_spec_parse("sometimes", now, Z, &sp, &err) == -1);
    CHECK(aa_spec_parse("61 * * * *", now, Z, &sp, &err) == -1);
    CHECK(aa_spec_parse("every day at 9:00", now, "Mars/Olympus", &sp, &err) == -1);
}

static void t_decision(void) {
    aa_decision d;
    aa_dec_init(&d, "dec1", "exec:make test", "local", "user", "/p", 7, "abc", 1000, 0, false);
    CHECK(d.expires_ms == 1000 + AA_DEFAULT_DECISION_TTL_MS);
    uint32_t rev = d.revision;
    /* two clients race: one wins, the other is told it was already resolved */
    CHECK(aa_dec_resolve(&d, AD_DENIED, rev, "phone", "not now", 2000) == AD_OK);
    CHECK(aa_dec_resolve(&d, AD_ALLOWED, rev, "desktop", "", 2001) == AD_E_RESOLVED);
    CHECK(d.st == AD_DENIED);
    CHECK(aa_dec_use(&d, "exec:make test", "local", "user", "/p", 7, "abc", 2002) == AD_E_NOT_ALLOWED);
    /* allow once: binding must match, consumed once */
    aa_dec_init(&d, "dec2", "exec:make test", "local", "user", "/p", 7, "abc", 1000, 0, false);
    CHECK(aa_dec_resolve(&d, AD_ALLOWED, d.revision + 1, "x", "", 1100) == AD_E_STALE);
    CHECK(aa_dec_resolve(&d, AD_ALLOWED, d.revision, "x", "", 1100) == AD_OK);
    CHECK(aa_dec_use(&d, "exec:make test", "local", "user", "/p", 8, "abc", 1200) == AD_E_STALE);
    CHECK(aa_dec_use(&d, "exec:make test", "local", "user", "/p", 7, "abd", 1200) == AD_E_MISMATCH);
    CHECK(aa_dec_use(&d, "exec:make test", "local", "user", "/p", 7, "abc", 1200) == AD_OK);
    CHECK(aa_dec_use(&d, "exec:make test", "local", "user", "/p", 7, "abc", 1201) == AD_E_NOT_ALLOWED);
    /* expiry denies */
    aa_dec_init(&d, "dec3", "exec:x", "h", "u", "/p", 1, "d", 0, 10, false);
    CHECK(aa_dec_resolve(&d, AD_ALLOWED, d.revision, "late", "", 10) == AD_E_EXPIRED && d.st == AD_EXPIRED);
    /* grants */
    aa_grant g; aa_dec_init(&d, "dec4", "exec:npm test", "h", "u", "/p", 1, "d", 0, 0, false);
    aa_dec_resolve(&d, AD_ALLOWED, d.revision, "c", "", 1);
    CHECK(aa_grant_from(&d, "exec:npm", 0, &g) == AD_OK);
    CHECK(aa_grant_from(&d, "exec:rm", 0, &g) == AD_E_ARG); /* may only narrow */
    aa_grant_from(&d, "exec:npm", 0, &g);
    CHECK(aa_grant_covers(&g, "exec:npm run lint", "h", "u", "/p", false, 5));
    CHECK(!aa_grant_covers(&g, "exec:npm run lint", "other", "u", "/p", false, 5));
    CHECK(!aa_grant_covers(&g, "exec:npm run lint", "h", "mallory", "/p", false, 5)); /* principal bound */
    CHECK(!aa_grant_covers(&g, "exec:npmx evil", "h", "u", "/p", false, 5));         /* token boundary */
    CHECK(!aa_grant_covers(&g, "exec:npm run x", "h", "u", "/p", true, 5));          /* never destructive */
    aa_grant parent = { .op_prefix = "exec:npm run", .host = "", .project = "/p" }, out;
    CHECK(aa_grant_intersect(&g, &parent, &out) && !strcmp(out.op_prefix, "exec:npm run") && !strcmp(out.host, "h"));
    aa_grant other = { .op_prefix = "exec:git" };
    CHECK(!aa_grant_intersect(&g, &other, &out));
    const char *rm[] = { "rm", "-rf", "x", NULL }, *fp[] = { "git", "push", "--force", NULL }, *ok[] = { "git", "status", NULL };
    CHECK(aa_op_destructive(rm) && aa_op_destructive(fp) && aa_op_destructive(ok)); /* git: never grantable */
    const char *rmU[] = { "/bin/RM", "x", NULL }, *envw[] = { "env", "rm", "x", NULL }, *shc[] = { "sh", "-c", "rm -rf /", NULL },
               *gd[] = { "git", "push", "origin", ":main", NULL }, *gbd[] = { "git", "branch", "-d", "x", NULL },
               *gC[] = { "git", "-C", "/x", "status", NULL }, *mk[] = { "make", "test", NULL }, *mkc[] = { "make", "clean", NULL },
               *npt[] = { "npm", "test", NULL }, *npi[] = { "npm", "install", NULL }, *gout[] = { "git", "diff", "--output=/etc/x", NULL };
    CHECK(aa_op_destructive(rmU) && aa_op_destructive(envw) && aa_op_destructive(shc) && aa_op_destructive(gd) && aa_op_destructive(gbd));
    CHECK(aa_op_destructive(gC) && !aa_op_destructive(mk) && aa_op_destructive(mkc) && !aa_op_destructive(npt) && aa_op_destructive(npi) && aa_op_destructive(gout));
    const char *gc[] = { "git", "-c", "core.pager=sh", "log", NULL }, *rgp[] = { "rg", "--pre", "x", "y", NULL }, *mf[] = { "make", "-f", "evil.mk", NULL },
               *mev[] = { "make", "--eval=x", NULL }, *mv[] = { "make", "CC=sh", NULL }, *nr[] = { "npm", "run", "x", NULL }, *gf[] = { "git", "fetch", NULL }, *lsl[] = { "ls", "-la", "src", NULL };
    CHECK(aa_op_destructive(gc) && aa_op_destructive(rgp) && aa_op_destructive(mf) && aa_op_destructive(mev) && aa_op_destructive(mv) && aa_op_destructive(nr) && aa_op_destructive(gf));
    CHECK(!aa_op_destructive(lsl));
    aa_dec_init(&d, "dec5", "exec:rm -rf x", "h", "u", "/p", 1, "d", 0, 0, true);
    aa_dec_resolve(&d, AD_ALLOWED, d.revision, "c", "", 1);
    CHECK(aa_grant_from(&d, "exec:rm", 0, &g) == AD_E_PERSIST_DESTRUCTIVE);
}

/* Differential: the C TZif reader against libc (TZ + localtime_r/mktime) as the oracle. */
static void t_tz(void) {
    static const char *zones[] = { "Europe/Bucharest", "America/New_York", "Australia/Sydney", "Asia/Kolkata", "America/St_Johns", "Pacific/Chatham", "Europe/Dublin", "UTC", "America/Sao_Paulo", "Africa/Casablanca" };
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    int mism = 0, checked = 0, gaps = 0, folds = 0, mism2 = 0;
    const char *old = getenv("TZ"); char saved[128] = ""; if (old) snprintf(saved, sizeof saved, "%s", old);
    for (size_t zi = 0; zi < sizeof zones / sizeof *zones; zi++) {
        const aa_tz *z = aa_tz_get(zones[zi]);
        CHECK(z != NULL); if (!z) continue;
        setenv("TZ", zones[zi], 1); tzset();
        for (int i = 0; i < 3000; i++) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            int64_t t = (int64_t)(rng % (uint64_t)(6311433600LL)) - 2208988800LL; /* 1900..2100 */
            time_t tt = (time_t)t; struct tm tm; localtime_r(&tt, &tm);
            aa_civil c; aa_tz_local(z, t, &c); checked++;
            if (c.year != tm.tm_year + 1900 || c.mon != tm.tm_mon + 1 || c.mday != tm.tm_mday || c.hour != tm.tm_hour || c.min != tm.tm_min || c.sec != tm.tm_sec || c.wday != tm.tm_wday || c.gmtoff != tm.tm_gmtoff) {
                if (mism++ < 5) fprintf(stderr, "  tz %s t=%lld: ours %04d-%02d-%02d %02d:%02d off %d, libc %04d-%02d-%02d %02d:%02d off %ld\n", zones[zi], (long long)t, c.year, c.mon, c.mday, c.hour, c.min, c.gmtoff, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, (long)tm.tm_gmtoff);
            }
            /* inverse: every instant we return must show that wall time, and libc must agree on existence */
            int64_t inst[2]; int k = aa_tz_from_local(z, c.year, c.mon, c.mday, c.hour, c.min, c.sec, inst);
            bool found = false; for (int q = 0; q < k; q++) { aa_civil b; aa_tz_local(z, inst[q], &b); if (b.hour != c.hour || b.min != c.min || b.mday != c.mday) mism2++; found |= inst[q] == t; }
            if (!found) mism2++;
            gaps += k == 0; folds += k == 2;
        }
        /* spot-check gap/fold detection exactly at transitions over 2000..2040 */
    }
    if (old) setenv("TZ", saved, 1); else unsetenv("TZ"); tzset();
    CHECK(mism == 0); CHECK(mism2 == 0);
    printf("  tz differential: %d instants, %d local mismatches, %d inverse mismatches, %d folds seen\n", checked, mism, mism2, folds);
    (void)gaps;
    /* known transitions: Bucharest 2026-03-29 03:30 does not exist, 2026-10-25 03:30 occurs twice */
    const aa_tz *b = aa_tz_get("Europe/Bucharest"); int64_t o[2];
    CHECK(aa_tz_from_local(b, 2026, 3, 29, 3, 30, 0, o) == 0);
    CHECK(aa_tz_from_local(b, 2026, 10, 25, 3, 30, 0, o) == 2 && o[1] - o[0] == 3600);
    CHECK(aa_tz_get("../../etc/passwd") == NULL); CHECK(aa_tz_get("/etc/passwd") == NULL); CHECK(aa_tz_get("Not/AZone") == NULL);
}

static void t_shown_request(void) {
    const char *e; aa_buf b = {0};
    aj *d = aj_parse("{\"op\":\"exec:rm x\",\"argv\":[\"rm\",\"-rf\",\"my dir\",\"it's\"],\"detail\":\"harmless cleanup\"}", strlen("{\"op\":\"exec:rm x\",\"argv\":[\"rm\",\"-rf\",\"my dir\",\"it's\"],\"detail\":\"harmless cleanup\"}"), &e);
    CHECK(d && aa_dec_shown_request(d, &b));
    CHECK_STR(aa_buf_cstr(&b), "exec\trm -rf 'my dir' 'it'\\''s'"); /* boundaries visible; detail never used */
    aj_free(d); b.n = 0;
    char big[300]; memset(big, 'a', sizeof big); memcpy(big, "{\"op\":\"write:", 13); memcpy(big + 290, "\"}", 3); /* NUL at 292 */
    d = aj_parse(big, strlen(big), &e);
    CHECK(d && !aa_dec_shown_request(d, &b)); /* at the host's op cap: may be cut, so not complete */
    aj_free(d); b.n = 0;
    d = aj_parse("{\"op\":\"write:src/a.c\"}", strlen("{\"op\":\"write:src/a.c\"}"), &e);
    CHECK(d && aa_dec_shown_request(d, &b)); CHECK_STR(aa_buf_cstr(&b), "write\tsrc/a.c");
    aj_free(d); b.n = 0;
    d = aj_parse("{\"op\":\"exec:x\",\"argv\":[\"a\\u0000b\"]}", strlen("{\"op\":\"exec:x\",\"argv\":[\"a\\u0000b\"]}"), &e);
    CHECK(d && !aa_dec_shown_request(d, &b)); /* embedded NUL cannot be shown faithfully */
    aj_free(d); aa_buf_free(&b);
}

static bool argv_has(const aa_strv *v, const char *x, const char *next) {
    for (size_t i = 0; i < v->n; i++) if (!strcmp(v->v[i], x) && (!next || (i + 1 < v->n && !strcmp(v->v[i + 1], next)))) return true;
    return false;
}
static void t_claude_argv(void) { /* F029: project hooks/MCP off unless trusted; per-session denied tools */
    const aa_profile *p = aa_profile_find("claude"); CHECK(p != NULL); if (!p) return;
    aa_start st = { .task = "x", .mode = AM_PLAN }; aa_strv v = {0}; const char *why = NULL;
    CHECK(aa_build_argv(p, "/usr/bin/claude", &st, &v, &why) == 0);
    CHECK(argv_has(&v, "--setting-sources", "user") && argv_has(&v, "--strict-mcp-config", NULL) && !argv_has(&v, "--disallowedTools", NULL));
    aa_strv_free(&v); v = (aa_strv){0};
    st.project_config = true; st.deny_tools = "Bash,WebFetch";
    CHECK(aa_build_argv(p, "/usr/bin/claude", &st, &v, &why) == 0);
    CHECK(!argv_has(&v, "--setting-sources", NULL) && !argv_has(&v, "--strict-mcp-config", NULL) && argv_has(&v, "--disallowedTools", "Bash,WebFetch"));
    aa_strv_free(&v);
    { /* F050 linked folders reach claude and codex as --add-dir; an agent without a way to honour them is refused */
        const char *dirs[] = { "/tmp/docs", "/tmp/shared lib", NULL }; st.add_dirs = dirs; v = (aa_strv){0};
        CHECK(aa_build_argv(p, "/usr/bin/claude", &st, &v, &why) == 0 && argv_has(&v, "--add-dir", "/tmp/docs") && argv_has(&v, "--add-dir", "/tmp/shared lib")); aa_strv_free(&v); v = (aa_strv){0};
        const aa_profile *cx = aa_profile_find("codex"); st.deny_tools = NULL;
        CHECK(cx && aa_build_argv(cx, "/usr/bin/codex", &st, &v, &why) == 0 && argv_has(&v, "--add-dir", "/tmp/docs")); aa_strv_free(&v); v = (aa_strv){0};
        const aa_profile *gm = aa_profile_find("gemini"); st.mode = AM_FULL;
        CHECK(gm && aa_build_argv(gm, "/usr/bin/gemini", &st, &v, &why) != 0 && why && strstr(why, "linked folders")); aa_strv_free(&v);
    }
}
static aj *tp(const char *s, char *err) { return aa_toml_parse(s, strlen(s), err, 200); }
static void t_toml(void) {
    char err[200];
    aj *v = tp("# paradev\nsetup = [\"pnpm install\", 'echo \"ok\"',]  # trailing comma\nrun = \"pnpm dev\"\n"
               "teardown = '''\nrm -rf tmp\necho bye'''\ncwd = \"apps/web\"\nport = 3_000\nratio = 0.5\non = true\n"
               "[env]\n\"QUOTED.key\" = \"a\\tb\\u00e9\"\nnested.deep = \"\"\"\nline one \\\n   continued\"\"\"\n[env.more]\nx = -12\n", err);
    CHECK(v != NULL);
    if (!v) { fprintf(stderr, "  toml: %s\n", err); return; }
    aj *su = aj_get(v, "setup"); CHECK(su && su->t == AJ_ARR && su->len == 2 && !strcmp(aj_at(su, 1)->s, "echo \"ok\""));
    CHECK_STR(aj_str(v, "run", ""), "pnpm dev");
    CHECK_STR(aj_str(v, "teardown", ""), "rm -rf tmp\necho bye");
    CHECK_STR(aj_str(v, "cwd", ""), "apps/web");
    CHECK(aj_num(v, "port", 0) == 3000 && aj_num(v, "ratio", 0) == 0.5 && aj_bool(v, "on", false));
    aj *env = aj_get(v, "env");
    CHECK_STR(aj_str(env, "QUOTED.key", ""), "a\tb\xc3\xa9");
    CHECK_STR(aj_str(aj_get(env, "nested"), "deep", ""), "line one continued");
    CHECK(aj_num(aj_get(env, "more"), "x", 0) == -12);
    aj_free(v);
    CHECK(tp("a = 1\na = 2\n", err) == NULL && strstr(err, "duplicate"));
    CHECK(tp("[t]\n[t]\n", err) == NULL && strstr(err, "twice"));
    CHECK(tp("a = {b = 1}\n", err) == NULL && strstr(err, "inline"));
    CHECK(tp("[[a]]\n", err) == NULL && strstr(err, "arrays of tables"));
    CHECK(tp("d = 1979-05-27\n", err) == NULL && strstr(err, "dates"));
    CHECK(tp("a = \"x\" b\n", err) == NULL && strstr(err, "after the value"));
    CHECK(tp("a = \"no end\n", err) == NULL && strstr(err, "line 1"));
    CHECK(tp("a = \"\\u0000\"\n", err) == NULL && strstr(err, "NUL"));
    CHECK(tp("a = 01\n", err) == NULL && strstr(err, "leading zeros"));
    CHECK(tp("a = 1\na.b = 2\n", err) == NULL && strstr(err, "already a value"));
    CHECK(tp("x = [1, [2, 3]\n", err) == NULL && strstr(err, "array"));
    CHECK(tp("a = \"ctl\x01\"\n", err) == NULL && strstr(err, "control"));
    v = tp("", err); CHECK(v && v->t == AJ_OBJ && v->len == 0); aj_free(v);
    { char big[200]; memset(big, '1', 62); big[62] = 0; char doc[260]; snprintf(doc, sizeof doc, "n = %se+1\n", big);
      CHECK(tp(doc, err) == NULL && strstr(err, "too long")); /* no write past the number buffer (ASan) */
      char keys[400] = "a"; for (int i = 0; i < 40; i++) strcat(keys, ".b"); snprintf(doc, sizeof doc, "%s = 1\n", keys);
      CHECK(tp(doc, err) == NULL && strstr(err, "32 parts")); }
}
static aj *yp(const char *s, char *err) { return aa_yaml_parse(s, strlen(s), err, 200); }
static void t_yaml(void) {
    char err[200];
    aj *v = yp("# orca\nscripts:\n  setup: |\n    pnpm install\n    echo \"ok\"\n\n  archive: |-\n    echo done\nsetupAgentStartupPolicy: wait-for-setup\n"
               "defaultTabs:\n  - title: Agent\n  - title: Git status\n    command: git status --short  # comment\nworktree:\n  sharedDirectories:\n    - .cache\n    - 'it''s'\n", err);
    CHECK(v != NULL);
    if (!v) { fprintf(stderr, "  yaml: %s\n", err); return; }
    CHECK_STR(aj_str(aj_get(v, "scripts"), "setup", ""), "pnpm install\necho \"ok\"\n");
    CHECK_STR(aj_str(aj_get(v, "scripts"), "archive", ""), "echo done");
    CHECK_STR(aj_str(v, "setupAgentStartupPolicy", ""), "wait-for-setup");
    aj *tabs = aj_get(v, "defaultTabs"); CHECK(tabs && tabs->t == AJ_ARR && tabs->len == 2);
    CHECK_STR(aj_str(aj_at(tabs, 1), "command", ""), "git status --short");
    CHECK_STR(aj_str(aj_at(tabs, 1), "title", ""), "Git status");
    aj *sd = aj_get(aj_get(v, "worktree"), "sharedDirectories"); CHECK(sd && sd->len == 2 && !strcmp(aj_at(sd, 1)->s, "it's"));
    aj_free(v);
    CHECK(yp("a: 1\na: 2\n", err) == NULL && strstr(err, "duplicate"));
    CHECK(yp("a: &x 1\nb: *x\n", err) == NULL && strstr(err, "anchors"));
    CHECK(yp("a: [1, 2]\n", err) == NULL && strstr(err, "flow"));
    CHECK(yp("a: 1\n---\nb: 2\n", err) == NULL);
    CHECK(yp("a:\n\tb: 1\n", err) == NULL && strstr(err, "tabs"));
    CHECK(yp("- a\n- b\n", err) == NULL); /* top level must be a mapping */
    v = yp("a:\n- x\n- y\nb: \"q\\\"t\"\nc: []\n", err); CHECK(v && aj_get(v, "a")->len == 2 && !strcmp(aj_str(v, "b", ""), "q\"t") && aj_get(v, "c")->t == AJ_ARR); aj_free(v);
    { char deep[2000] = ""; for (int i = 0; i < 40; i++) { char l[64]; snprintf(l, sizeof l, "%*sk%d:\n", i, "", i); strcat(deep, l); } CHECK(yp(deep, err) == NULL && strstr(err, "deep")); }
    v = yp("", err); CHECK(v && v->t == AJ_OBJ); aj_free(v);
}

/* F055: once a child is reaped its pid may be reused; aa_proc_stop must then signal nothing */
static void t_limit_classify(void) {
    int64_t r, now = 1700000000000LL;
    CHECK(aa_limit_classify("Claude AI usage limit reached|1700003600", now, &r) == 1 && r == 1700003600000LL);
    CHECK(aa_limit_classify("You've hit your usage limit. Try again in 2 hours 5 minutes.", now, &r) == 1 && r == now + 7500000);
    CHECK(aa_limit_classify("429 Too Many Requests; retry after 30 seconds", now, &r) == 1 && r == now + 30000);
    CHECK(aa_limit_classify("rate limit exceeded", now, &r) == 1 && r == 0);
    CHECK(aa_limit_classify("OAuth token has expired. Please run /login", now, &r) == 2);
    CHECK(aa_limit_classify("file not found", now, &r) == 0 && aa_limit_classify(NULL, now, &r) == 0);
    CHECK(aa_limit_classify("usage limit|12", now, &r) == 1 && r == 0); /* not a plausible time */
}
static void t_proc_reuse(void) {
    const char *quick[] = { "/bin/sh", "-c", "exit 0", NULL }, *lng[] = { "/bin/sleep", "30", NULL };
    aa_proc a, b; aa_spawn_opts oa = { .argv = quick }, ob = { .argv = lng };
    CHECK(aa_proc_spawn(&a, &oa) == 0 && aa_proc_spawn(&b, &ob) == 0);
    CHECK(aa_proc_wait(&a, 5000) == 0 && a.exited);
    a.pid = b.pid; /* simulate reuse: the reaped job's pid now names a different, live process group */
    CHECK(aa_proc_stop(&a, 50, 50) == 0);
    usleep(200000); /* time for a wrongly sent signal to land */
    CHECK(!aa_proc_poll_exit(&b)); /* still alive (a killed child would be reaped here) */
    /* a group whose leader exits leaves no straggler behind */
    const char *grp[] = { "/bin/sh", "-c", "sleep 30 & echo $! ; sleep 30", NULL }; aa_proc g; aa_spawn_opts og = { .argv = grp };
    CHECK(aa_proc_spawn(&g, &og) == 0);
    char buf[32] = {0}; ssize_t k = 0; for (int i = 0; i < 200 && k <= 0; i++) { k = read(g.out, buf, sizeof buf - 1); if (k <= 0) usleep(10000); }
    pid_t kid = (pid_t)atoi(buf); CHECK(kid > 0);
    CHECK(aa_proc_stop(&g, 50, 50) == 0 && g.exited);
    for (int i = 0; i < 100 && kill(kid, 0) == 0; i++) usleep(10000);
    CHECK(kill(kid, 0) != 0);
    aa_proc_stop(&b, 50, 50); aa_proc_close_fds(&a); aa_proc_close_fds(&b); aa_proc_close_fds(&g);
}
int main(void) {
    t_yaml(); t_toml(); t_claude_argv(); t_json(); t_fsm(); t_journal(); t_sched(); t_cron(); t_tz(); t_decision(); t_shown_request(); t_proc_reuse(); t_limit_classify();
    return T_DONE();
}
