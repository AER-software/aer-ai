/* L0 headless benchmarks (spec §6) against the deterministic C fixture agent.
 * Writes raw rows: build_id,baseline_id,platform_id,workload_id,fixture_hash,profile,block_id,
 * order,replicate,metric,unit,value,success,reason,trace_path
 * Workloads here: H00 harness validation, B01h CLI invocation → first successful command
 * (cold host start vs attach), B05 session fan-out / approval latency / time to stop,
 * B06 streaming throughput + integrity, B12 schedule core (10,000 specs).
 * No baseline exists on this machine (B-DIRI-BIN): baseline_id is "none" and no ratios are made.
 * Usage: bench_host --out DIR --build ID [--reps N] [--quick] */
#include "api/cmd.h"
#include "host/host.h"
#include "platform/proc.h"
#include "sched/cron.h"
#include "sched/sched.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static FILE *out;
static char build_id[64] = "dev", platform_id[128];
static int order_ctr;
static const char *only; /* --only B05: run one workload */
static bool want(const char *w) { return !only || !strcmp(only, w); }

static double now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3; }
static void row(const char *wl, const char *fx, const char *profile, int block, int rep, const char *metric, const char *unit, double v, bool ok, const char *reason) {
    fprintf(out, "%s,none,%s,%s,%s,%s,%d,%d,%d,%s,%s,%.6g,%d,%s,\n", build_id, platform_id, wl, fx, profile, block, order_ctr++, rep, metric, unit, v, ok, reason ? reason : "");
}
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void summary(const char *name, double *v, int n, const char *unit) {
    if (!n) return;
    qsort(v, (size_t)n, sizeof *v, cmpd);
    double med = v[n / 2], p95 = v[(int)((n - 1) * 0.95)];
    printf("  %-38s median %10.3f  p95 %10.3f  %s (n=%d)\n", name, med, p95, unit, n);
}

static aa_host *H;
static aa_caller CLI = { "cli", "cli", NULL, "local-user", "" };
static aj *call(const char *cmd, const char *json) {
    const char *e; aj *a = aj_parse(json, strlen(json), &e); aa_buf o = {0};
    aa_host_call(H, &CLI, cmd, a, &o); aj_free(a);
    aj *v = aj_parse(o.p, o.n, &e); aa_buf_free(&o); return v;
}
static const char *st(const char *sid) {
    static char b[32];
    aa_coll *c = aa_host_coll(H, AC_COLL_SESSIONS); aa_obj *o = aa_coll_get(c, sid);
    snprintf(b, sizeof b, "%s", o ? aj_str(o->v, "state", "?") : "?");
    return b;
}
static bool terminal(const char *s) { return !strcmp(s, "succeeded") || !strcmp(s, "failed") || !strcmp(s, "cancelled"); }
static void open_s(const char *json, char sid[48]) { aj *v = call("session.open", json); snprintf(sid, 48, "%s", aj_str(aj_get(v, "session"), "id", "")); aj_free(v); }

static char root[256], proj[512], state[512];
static void fresh_host(bool durable, unsigned cap) {
    if (H) { aa_host_shutdown(H); aa_host_close(H); }
    char c[1200]; snprintf(c, sizeof c, "rm -rf '%s' && mkdir -p '%s'", state, state); if (system(c)) {}
    aa_host_opts o = { .durable = durable, .capacity = cap, .fixture_only = true };
    const char *err; H = aa_host_open(state, &o, &err);
    if (!H) { fprintf(stderr, "host open failed: %s\n", err); exit(1); }
}

/* H00: the harness must see a known 10 ms delay as ~10 ms, and report its own timer overhead */
static void h00(int reps) {
    double v[256]; int n = 0;
    for (int i = 0; i < reps && n < 256; i++) { double t0 = now_us(); usleep(10000); double d = (now_us() - t0) / 1000.0; v[n++] = d; row("H00", "usleep10ms", "default", 0, i, "known_delay", "ms", d, d >= 10.0 && d < 20.0, NULL); }
    summary("H00 known 10 ms delay", v, n, "ms");
    n = 0;
    for (int i = 0; i < reps && n < 256; i++) { double t0 = now_us(); double t1 = now_us(); v[n++] = (t1 - t0) * 1000.0; row("H00", "empty", "default", 0, i, "timer_overhead", "ns", v[n - 1], true, NULL); }
    summary("H00 timer overhead", v, n, "ns");
}

/* B01h: external invocation of the CLI until its first successful command returns */
static void b01(const char *cli, int reps) {
    double cold[64], warm[64]; int nc = 0, nw = 0;
    char st2[600]; snprintf(st2, sizeof st2, "%s/b01", root);
    for (int i = 0; i < reps && i < 64; i++) {
        char c[2000];
        snprintf(c, sizeof c, "'%s' --state '%s' host stop >/dev/null 2>&1; sleep 0.2", cli, st2); if (system(c)) {}
        snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' --json call session.list >/dev/null", cli, st2);
        double t0 = now_us(); int r = system(c); double d = (now_us() - t0) / 1000.0;
        cold[nc++] = d; row("B01h", "empty-state", "cold-host", i, 0, "invoke_to_first_command", "ms", d, r == 0, r ? "nonzero exit" : NULL);
        t0 = now_us(); r = system(c); d = (now_us() - t0) / 1000.0;
        warm[nw++] = d; row("B01h", "empty-state", "attach", i, 1, "invoke_to_first_command", "ms", d, r == 0, r ? "nonzero exit" : NULL);
    }
    char c[1200]; snprintf(c, sizeof c, "'%s' --state '%s' host stop >/dev/null 2>&1", cli, st2); if (system(c)) {}
    summary("B01h cold host start → first command", cold, nc, "ms");
    summary("B01h attach → first command", warm, nw, "ms");
}

/* B05: N concurrent fixture sessions; approval latency; time to stop */
static void b05(int reps) {
    static const int Ns[] = { 1, 8, 32 };
    for (size_t k = 0; k < 3; k++) {
        double v[64]; int n = 0;
        for (int rep = 0; rep < reps && n < 64; rep++) {
            fresh_host(false, 8);
            char sids[32][48], q[1024];
            double t0 = now_us();
            for (int i = 0; i < Ns[k]; i++) { snprintf(q, sizeof q, "{\"cwd\":\"%s\",\"agent\":\"fixture\",\"prompt\":\"hi\",\"fixture_scenario\":\"echo\"}", proj); open_s(q, sids[i]); }
            int done = 0; double end = now_us() + 60e6;
            while (done < Ns[k] && now_us() < end) { aa_host_step(H, 10); done = 0; int fin = 0; for (int i = 0; i < Ns[k]; i++) { fin += terminal(st(sids[i])); done += !strcmp(st(sids[i]), "succeeded"); } if (fin == Ns[k]) break; }
            double d = (now_us() - t0) / 1000.0;
            v[n++] = d;
            if (getenv("AA_BENCH_DEBUG") && rep == 0) { /* per-session timeline from transcript timestamps */
                for (int i = 0; i < Ns[k] && i < 8; i++) {
                    aa_transcript *t = aa_host_transcript(H, sids[i]);
                    double t_open = 0, t_spawn = 0, t_exit = 0;
                    for (size_t e = 0; t && e < t->n; e++) {
                        const char *js = t->e[e].json; const char *ts = strstr(js, "\"ts\":"); double x = ts ? atof(ts + 5) : 0;
                        if (strstr(js, "\"k\":\"user\"")) t_open = x; else if (strstr(js, "\"k\":\"spawn\"")) t_spawn = x; else if (strstr(js, "\"k\":\"exit\"")) t_exit = x;
                    }
                    fprintf(stderr, "    n=%d s%d open→spawn %.0f ms, spawn→exit-recorded %.0f ms\n", Ns[k], i, t_spawn - t_open, t_exit - t_spawn);
                }
            }
            char fx[32]; snprintf(fx, sizeof fx, "echo-x%d-cap8", Ns[k]);
            row("B05", fx, "default", rep, (int)k, "all_sessions_complete", "ms", d, done == Ns[k], done == Ns[k] ? NULL : "timeout");
            row("B05", fx, "default", rep, (int)k, "per_session_slope", "ms/session", d / Ns[k], done == Ns[k], NULL);
        }
        char nm[64]; snprintf(nm, sizeof nm, "B05 %d sessions complete (capacity 8)", Ns[k]); summary(nm, v, n, "ms");
    }
    /* approval latency: resolve call → agent observed allow and finished its write */
    double ap[64], sp[64]; int na = 0, ns = 0;
    for (int rep = 0; rep < reps && rep < 64; rep++) {
        fresh_host(false, 4);
        char sid[48], q[1024];
        snprintf(q, sizeof q, "{\"cwd\":\"%s\",\"agent\":\"fixture\",\"prompt\":\"e\",\"fixture_scenario\":\"edit\",\"fixture_args\":[\"--file\",\"bench_%d.txt\",\"--content\",\"x\"]}", proj, rep);
        open_s(q, sid);
        double end = now_us() + 20e6;
        while (strcmp(st(sid), "waiting_approval") && now_us() < end) aa_host_step(H, 5);
        aa_coll *dc = aa_host_coll(H, AC_COLL_DECISIONS); char did[48] = "";
        for (size_t i = 0; i < dc->n; i++) if (!strcmp(aj_str(dc->o[i].v, "session", ""), sid)) snprintf(did, sizeof did, "%s", dc->o[i].id);
        snprintf(q, sizeof q, "{\"decision_id\":\"%s\",\"allow\":true}", did);
        double t0 = now_us(); aj_free(call("decision.resolve", q));
        while (!terminal(st(sid)) && now_us() < end) aa_host_step(H, 5);
        double d = (now_us() - t0) / 1000.0; ap[na++] = d;
        row("B05", "edit-approve", "default", rep, 10, "approve_to_turn_done", "ms", d, !strcmp(st(sid), "succeeded"), NULL);
        snprintf(q, sizeof q, "%s/bench_%d.txt", proj, rep); unlink(q);
        /* time to stop a hung agent */
        snprintf(q, sizeof q, "{\"cwd\":\"%s\",\"agent\":\"fixture\",\"prompt\":\"h\",\"fixture_scenario\":\"hang\"}", proj);
        open_s(q, sid);
        while (strcmp(st(sid), "running") && now_us() < end) aa_host_step(H, 5);
        snprintf(q, sizeof q, "{\"session_id\":\"%s\"}", sid);
        t0 = now_us(); aj_free(call("session.stop", q));
        while (!terminal(st(sid)) && now_us() < end + 10e6) aa_host_step(H, 5);
        d = (now_us() - t0) / 1000.0; sp[ns++] = d;
        row("B05", "hang-stop", "default", rep, 11, "stop_to_cancelled", "ms", d, !strcmp(st(sid), "cancelled"), NULL);
    }
    summary("B05 approve → turn done", ap, na, "ms");
    summary("B05 stop → cancelled", sp, ns, "ms");
}

/* B06: stream N MiB of JSON text events through the host; integrity = bytes retained */
static void b06(int reps, bool quick) {
    static const long sizes[] = { 1, 32, 256 };
    for (int durable = 0; durable < 2; durable++)
        for (size_t k = 0; k < 3; k++) {
            if (quick && sizes[k] > 32) continue;
            if (durable && sizes[k] > 32) continue; /* shortcut: durable 256 MiB takes minutes per rep; run manually when needed */
            double v[32]; int n = 0;
            for (int rep = 0; rep < reps && rep < 32; rep++) {
                fresh_host(durable, 4);
                char sid[48], q[1024];
                long bytes = sizes[k] << 20;
                snprintf(q, sizeof q, "{\"cwd\":\"%s\",\"agent\":\"fixture\",\"prompt\":\"s\",\"fixture_scenario\":\"stream\",\"fixture_args\":[\"--bytes\",\"%ld\"]}", proj, bytes);
                double t0 = now_us();
                open_s(q, sid);
                double end = now_us() + 600e6;
                while (!terminal(st(sid)) && now_us() < end) aa_host_step(H, 10);
                double d = (now_us() - t0) / 1e6;
                aa_transcript *t = aa_host_transcript(H, sid);
                size_t got = 0; for (size_t i = 0; t && i < t->n; i++) if (strstr(t->e[i].json, "\"k\":\"text\"")) got += 1023;
                long frames = bytes / 1023 + 1;
                bool ok = got == (size_t)frames * 1023 && !strcmp(st(sid), "succeeded");
                if (!ok && getenv("AA_BENCH_DEBUG")) fprintf(stderr, "  B06 debug: state=%s events=%zu first=%.200s\n", st(sid), t ? t->n : 0, t && t->n ? t->e[t->n - 1].json : "");
                v[n++] = (double)sizes[k] / d;
                char fx[32]; snprintf(fx, sizeof fx, "json-text-%ldMiB-1KiB", sizes[k]);
                row("B06", fx, durable ? "durable" : "no-fsync", rep, (int)k, "throughput", "MiB/s", (double)sizes[k] / d, ok, ok ? NULL : "integrity");
                row("B06", fx, durable ? "durable" : "no-fsync", rep, (int)k, "integrity_bytes_missing", "bytes", (double)((size_t)frames * 1023 - got), ok, NULL);
            }
            char nm[64]; snprintf(nm, sizeof nm, "B06 %ld MiB %s", sizes[k], durable ? "durable" : "no-fsync"); summary(nm, v, n, "MiB/s");
        }
}

/* B12 core: parse + next-fire for 10,000 specs across zones; timer heap with lazy cancel */
static void b12(int reps) {
    static const char *specs[] = { "every weekday at 9am", "*/5 * * * *", "every 15 minutes", "every monday and friday at 7:15 pm", "0 3 * * *" };
    static const char *zones[] = { "", "Europe/Bucharest", "America/New_York", "Asia/Tokyo" };
    double v[64], w[64]; int n = 0;
    for (int rep = 0; rep < reps && rep < 64; rep++) {
        int64_t now = 1774569600000LL; int bad = 0;
        double t0 = now_us();
        for (int i = 0; i < 10000; i++) {
            aa_spec sp; const char *e;
            const char *z = zones[i % 4];
            if (aa_spec_parse(specs[i % 5], now, z, &sp, &e)) { bad++; continue; }
            if (aa_spec_next(&sp, now, z) <= now) bad++;
        }
        double d = (now_us() - t0) / 1000.0; v[n] = d;
        row("B12", "10k-specs-4-zones", "default", rep, 0, "parse_and_next_10k", "ms", d, bad == 0, bad ? "bad next time" : NULL);
        aa_timers tm = {0};
        t0 = now_us();
        for (uint64_t i = 0; i < 10000; i++) aa_timers_push(&tm, now + (int64_t)((i * 7919) % 86400000), i + 1, 1);
        aa_timer t; int popped = 0; int64_t last = 0; bool ordered = true;
        while (aa_timers_pop(&tm, &t)) { if (t.at < last) ordered = false; last = t.at; popped++; }
        d = (now_us() - t0) / 1000.0; w[n++] = d;
        row("B12", "10k-timers", "default", rep, 1, "heap_push_pop_10k", "ms", d, ordered && popped == 10000, ordered ? NULL : "order");
        aa_timers_free(&tm);
    }
    summary("B12 parse+next 10k schedules", v, n, "ms");
    summary("B12 timer heap 10k push+pop", w, n, "ms");
}

int main(int argc, char **argv) {
    const char *dir = "bench/raw"; int reps = 15; bool quick = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--build") && i + 1 < argc) snprintf(build_id, sizeof build_id, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--reps") && i + 1 < argc) reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quick")) { quick = true; reps = 5; }
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
    }
    const char *fa = getenv("AA_FAKE_AGENT"), *cli = getenv("AA_CLI");
    char self[1024]; if (!realpath(argv[0], self)) snprintf(self, sizeof self, "%s", argv[0]); char *sl = strrchr(self, '/'); /* agent paths must be absolute */
    static char fa_buf[1100], cli_buf[1100];
    if (!fa && sl) { *sl = 0; snprintf(fa_buf, sizeof fa_buf, "%s/aer-ai-fake-agent", self); fa = fa_buf; setenv("AA_FAKE_AGENT", fa, 1); }
    if (!cli && sl) { snprintf(cli_buf, sizeof cli_buf, "%s/aer-ai", self); cli = cli_buf; }
    char hw[64] = "unknown"; FILE *p = popen("sysctl -n machdep.cpu.brand_string 2>/dev/null || uname -m", "r"); if (p) { if (fgets(hw, sizeof hw, p)) hw[strcspn(hw, "\n")] = 0; pclose(p); }
    char os[64] = ""; p = popen("sw_vers -productVersion 2>/dev/null || uname -r", "r"); if (p) { if (fgets(os, sizeof os, p)) os[strcspn(os, "\n")] = 0; pclose(p); }
    snprintf(platform_id, sizeof platform_id, "%s/%s", hw, os);
    for (char *c = platform_id; *c; c++) if (*c == ',' || *c == ' ') *c = '_';
    setvbuf(stdout, NULL, _IOLBF, 0); /* progress is visible when piped */
    mkdir(dir, 0755);
    char path[1200]; snprintf(path, sizeof path, "%s/%s-l0%s%s.csv", dir, build_id, only ? "-" : "", only ? only : "");
    out = fopen(path, "w");
    if (!out) { perror(path); return 1; }
    fputs("build_id,baseline_id,platform_id,workload_id,fixture_hash,profile,block_id,order,replicate,metric,unit,value,success,reason,trace_path\n", out);
    snprintf(root, sizeof root, "/tmp/aa_bench_%d", (int)getpid());
    snprintf(proj, sizeof proj, "%s/proj", root); snprintf(state, sizeof state, "%s/state", root);
    char c[1400]; snprintf(c, sizeof c, "mkdir -p '%s' && cd '%s' && git init -q -b main && echo hi > a.txt && git add . && git -c user.email=b@b -c user.name=b commit -qm init", proj, proj);
    if (system(c)) { fputs("fixture repo setup failed\n", stderr); return 1; }
    printf("bench_host build=%s platform=%s reps=%d → %s\n", build_id, platform_id, reps, path);
    if (want("H00")) h00(reps);
    if (want("B12")) b12(reps);
    if (want("B01h")) b01(cli, reps);
    if (want("B05")) b05(reps < 10 ? reps : 10);
    if (want("B06")) b06(reps < 5 ? reps : 5, quick);
    if (H) { aa_host_shutdown(H); aa_host_close(H); }
    struct rusage ru; getrusage(RUSAGE_SELF, &ru);
    row("H00", "process", "default", 0, 0, "bench_peak_rss", "bytes", (double)ru.ru_maxrss, true, "macOS reports bytes; Linux KiB");
    fclose(out);
    snprintf(c, sizeof c, "rm -rf '%s'", root); if (system(c)) {}
    return 0;
}
