/* aer-ai command-line interface. Headless; human or stable JSON output (--json); exit codes:
 * 0 ok, 1 internal, 2 usage/invalid, 3 not found, 4 denied, 5 conflict, 6 unavailable,
 * 7 timeout, 8 host unreachable. version/help/completion never start the host. */
#include "data.h"
#include "update.h"
#include "aer_ai/aer_ai.h"
#include "api/cmd.h"
#include "core/json.h"
#include "core/qr.h"
#include "host/host.h"
#include "host/server.h"
#include "remote/remote.h"
#include "mcp/mcp.h"
#include "platform/proc.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int aa_default_state_dir(char *out, size_t n);

static char g_state[PATH_MAX];
static bool g_json;
static double g_timeout = 300;

static int usage(void) {
    fputs(
"aer-ai — native agent orchestrator (C17)\n\n"
"Usage: aer-ai [--state DIR] [--json] [--timeout S] COMMAND ...\n\n"
"Start\n"
"  open PATH [--task T] [--agent A] [--mode plan|ask|auto|full] [--isolate] [--wait]\n"
"  run --agents a,b --task T [--cwd DIR] [--isolate] [--compare]\n"
"  doctor                       setup check with a fix for each problem\n"
"  agents [--probe]             agent profiles and capabilities\n"
"Work\n"
"  list | inbox | inspect SID [--diff] | follow SID [--after SEQ]\n"
"  send SID TEXT [--steer] | wait SID | stop SID | revert SID [--dry-run] [--force]\n"
"  allow DECISION [--remember PREFIX] | deny DECISION [--reason R] | answer DECISION TEXT\n"
"Schedules and notes\n"
"  schedule preview WHEN [--zone Z] [--count N]\n"
"  schedule create --when W --prompt P [--cwd DIR] [--zone Z] | schedule list|run|pause|resume|delete ID\n"
"  notes list | notes read ID | notes create TITLE [--markdown M]\n"
"Host and integration\n"
"  host serve [--idle-exit MS] | host list | host stop | host status\n"
"  data backup DIR | data restore DIR [--yes] | data remove [--yes]   (host stopped; previews first)\n"
"  update check MANIFEST | update apply MANIFEST [--yes] [--trust-unsigned] | update rollback [--yes]   (local package, SHA-256 checked)\n"
"  uninstall [--yes] [--remove-data]   (host stopped; data kept unless asked; projects and sign-ins untouched)\n"
"  mcp serve --stdio            MCP server (Diri-compatible tool names)\n"
"  call COMMAND [JSON]          any command (see `aer-ai commands`)\n"
"  commands | completion bash|zsh | version | help\n"
"Offline deterministic mode: --agent fixture (built-in C fixture agent, no account).\n", stdout);
    return 0;
}

static int exit_of(aer_ai_status s) {
    switch (s) { case AER_AI_OK: return 0; case AER_AI_E_INVALID: return 2; case AER_AI_E_NOT_FOUND: return 3; case AER_AI_E_DENIED: return 4;
    case AER_AI_E_CONFLICT: return 5; case AER_AI_E_UNAVAILABLE: return 6; case AER_AI_E_TIMEOUT: return 7; case AER_AI_E_TRANSPORT: return 8; default: return 1; }
}

static aer_ai_client *g_cl;
static aer_ai_status call(const char *cmd, const char *args, aj **res) {
    if (!g_cl) {
        aer_ai_status s = aer_ai_connect(g_state, AER_AI_CONNECT_AUTOSTART, &g_cl);
        if (s) { fprintf(stderr, "aer-ai: cannot reach or start the host in %s (%s)\n", g_state, aer_ai_status_name(s)); return s; }
    }
    char *out = NULL;
    aer_ai_status s = aer_ai_call(g_cl, cmd, args, g_timeout, &out);
    const char *e;
    *res = out ? aj_parse(out, strlen(out), &e) : NULL;
    aer_ai_free(out);
    if (s && *res && !g_json) fprintf(stderr, "aer-ai: %s\n", aj_str(aj_get(*res, "error"), "message", aer_ai_status_name(s)));
    return s;
}
static void print_json(const aj *v) { char *s = aj_dump(v); puts(s); free(s); }

/* simple builder for argument objects */
typedef struct { aj *o; } A;
static A args_new(void) { return (A){ aj_new(AJ_OBJ) }; }
static char *args_take(A *a) { char *s = aj_dump(a->o); aj_free(a->o); a->o = NULL; return s; }

/* QR in the terminal: two modules per character cell with explicit black/white colours, so it scans
 * on dark and light terminal themes alike; 4-module quiet zone. */
static void print_qr(const char *text) {
    aa_qr q;
    if (!isatty(1) || !aa_qr_encode(text, strlen(text), &q)) return;
    int s = q.size, z = 4;
    for (int y = -z; y < s + z; y += 2) {
        printf("  ");
        for (int x = -z; x < s + z; x++) {
            int t = y >= 0 && y < s && x >= 0 && x < s && q.m[y][x], b = y + 1 >= 0 && y + 1 < s && x >= 0 && x < s && q.m[y + 1][x];
            printf("\033[%d;%dm\xE2\x96\x80", t ? 30 : 97, b ? 40 : 107);
        }
        printf("\033[0m\n");
    }
}
static void h_pair(const aj *r) {
    if (*aj_str(r, "pair_link", "")) { print_qr(aj_str(r, "pair_link", "")); printf("Scan with the phone's camera to open aer ai, or type the code.\n"); }
    printf("Pairing code: %s  (works once, for 10 minutes)\n", aj_str(r, "code", ""));
    const char *url = aj_str(r, "url", "");
    if (*url) printf("On the phone or tablet, open %s or the aer ai app, and enter the code.\n", url);
    else printf("This host is not listening for devices. Restart it with: aer-ai host stop && aer-ai host serve --listen 127.0.0.1:8765\n"
                "(use your Tailscale address instead of 127.0.0.1 to reach it from a phone)\n");
}
static void h_search(const aj *r) {
    for (aj *x = aj_get(r, "results") ? aj_get(r, "results")->child : NULL; x; x = x->next)
        printf("%-24s %-10s %s\n", aj_str(x, "session_id", ""), aj_str(x, "where", ""), aj_str(x, "snippet", ""));
}
static void h_export(const aj *r) { fputs(aj_str(r, "content", ""), stdout); }
static void h_note(const aj *r) { printf("Done. %s\n", aj_str(r, "note", "")); }
static int run_simple(const char *cmd, A *a, void (*human)(const aj *)) {
    char *js = args_take(a);
    aj *res = NULL;
    aer_ai_status s = call(cmd, js, &res);
    free(js);
    if (res && (g_json || !human || s)) { if (g_json || !human) print_json(res); }
    else if (res) human(res);
    aj_free(res);
    return exit_of(s);
}

static void h_session_line(const aj *s) {
    printf("%-24s %-16s %-10s %-6s %s\n", aj_str(s, "id", ""), aj_str(s, "state", ""), aj_str(s, "agent", ""), aj_bool(s, "needs_you", false) ? "NEEDS" : "", aj_str(s, "title", ""));
}
static void h_list(const aj *r) { for (aj *s = aj_get(r, "sessions") ? aj_get(r, "sessions")->child : NULL; s; s = s->next) h_session_line(s); }
static void h_open(const aj *r) { aj *s = aj_get(r, "session"); printf("Session %s · %s · %s · %s\n", aj_str(s, "id", ""), aj_str(s, "agent", ""), aj_str(s, "mode", ""), aj_str(s, "cwd", "")); }
static void h_doctor(const aj *r) {
    printf("aer ai %s · state %s (%s) · git %s\n", aj_str(r, "version", ""), aj_str(r, "state_dir", ""), aj_bool(r, "state_writable", false) ? "writable" : "NOT writable", aj_bool(r, "git", false) ? "found" : "missing");
    for (aj *a = aj_get(r, "agents") ? aj_get(r, "agents")->child : NULL; a; a = a->next) {
        if (!strcmp(aj_str(a, "status", ""), "ready")) printf("  ✓ %-10s %s\n", aj_str(a, "id", ""), aj_str(a, "version", ""));
        else if (!strcmp(aj_str(a, "status", ""), "missing")) continue;
        else printf("  ✗ %-10s %s — %s\n", aj_str(a, "id", ""), aj_str(a, "status", ""), aj_str(a, "fix", ""));
    }
    printf("%d agent(s) ready. Missing agents are hidden; `aer-ai agents --probe` shows all.\n", AJ_INT(int, r, "agents_ready", 0));
}
static void h_inbox(const aj *r) {
    int k = 0;
    for (aj *d = aj_get(r, "decisions") ? aj_get(r, "decisions")->child : NULL; d; d = d->next, k++) {
        if (!strcmp(aj_str(d, "kind", ""), "question")) printf("? %s  %s\n    %s\n", aj_str(d, "id", ""), aj_str(d, "session_title", ""), aj_str(d, "text", ""));
        else { char opk[64]; snprintf(opk, sizeof opk, "%s", aj_str(d, "op", "")); char *cl = strchr(opk, ':'); if (cl) *cl = 0;
            printf("! %s  %s wants to %s\n    %s\n    in %s on %s · requested by %s%s\n    aer-ai allow %s   |   aer-ai deny %s --reason \"...\"\n",
                    aj_str(d, "id", ""), aj_str(d, "session_title", ""), opk, aj_str(d, "detail", aj_str(d, "op", "")),
                    aj_str(d, "cwd", ""), aj_str(d, "host", ""), aj_str(d, "requested_by", ""), aj_bool(d, "destructive", false) ? " · cannot be remembered" : "",
                    aj_str(d, "id", ""), aj_str(d, "id", "")); }
    }
    for (aj *s = aj_get(r, "sessions") ? aj_get(r, "sessions")->child : NULL; s; s = s->next, k++) h_session_line(s);
    if (!k) puts("Nothing needs you.");
}
static void h_event(const aj *e) {
    const char *k = aj_str(e, "k", "");
    if (!strcmp(k, "user")) printf("you: %s\n", aj_str(e, "t", ""));
    else if (!strcmp(k, "text")) printf("%s\n", aj_str(e, "t", ""));
    else if (!strcmp(k, "tool")) printf("  · %s %s%s\n", aj_str(e, "op", ""), aj_str(e, "detail", ""), aj_bool(e, "ok", true) ? "" : " (failed)");
    else if (!strcmp(k, "approval")) printf("  ! approval %s: %s [%s]\n", aj_str(e, "decision", ""), aj_str(e, "op", ""), aj_str(e, "state", ""));
    else if (!strcmp(k, "question")) printf("  ? %s (%s)\n", aj_str(e, "t", ""), aj_str(e, "decision", ""));
    else if (!strcmp(k, "decision") || !strcmp(k, "answer")) printf("  → %s %s%s%s\n", aj_str(e, "decision", ""), aj_str(e, "outcome", ""), *aj_str(e, "t", "") ? ": " : "", aj_str(e, "t", ""));
    else if (!strcmp(k, "result")) printf("== %s: %s\n", aj_bool(e, "ok", false) ? "done" : "failed", aj_str(e, "t", ""));
    else if (!strcmp(k, "pty")) fputs(aj_str(e, "t", ""), stdout);
    else if (!strcmp(k, "status") || !strcmp(k, "setup") || !strcmp(k, "refused") || !strcmp(k, "error") || !strcmp(k, "gap")) printf("  [%s] %s\n", k, aj_str(e, "t", ""));
    else if (!strcmp(k, "child_result")) printf("  ↳ %s (%s): %s\n", aj_str(e, "agent", ""), aj_str(e, "state", ""), aj_str(e, "t", ""));
    else if (!strcmp(k, "exit")) printf("  exit %d\n", AJ_INT(int, e, "code", 0));
}
static void h_read(const aj *r) {
    aj *s = aj_get(r, "session");
    printf("%s · %s · %s · attempt %d\n", aj_str(s, "title", ""), aj_str(s, "agent", ""), aj_str(s, "state", ""), AJ_INT(int, s, "attempt", 0));
    for (aj *e = aj_get(r, "events") ? aj_get(r, "events")->child : NULL; e; e = e->next) h_event(e);
    if (aj_bool(r, "truncated", false)) puts("  (older output not shown; use --json with last_n/max_chars)");
}
static int follow_cb(void *ctx, long long seq, const char *json) {
    (void)ctx; (void)seq;
    if (g_json) { puts(json); fflush(stdout); return 0; }
    const char *e; aj *v = aj_parse(json, strlen(json), &e);
    if (v) h_event(v);
    fflush(stdout);
    aj_free(v);
    return 0;
}
static int do_follow(const char *sid, long long after) {
    if (!g_cl && aer_ai_connect(g_state, AER_AI_CONNECT_AUTOSTART, &g_cl)) return 8;
    long long cur;
    aer_ai_status s = aer_ai_follow(g_cl, sid, after, g_timeout, follow_cb, NULL, &cur);
    return exit_of(s);
}

static const char *opt(int argc, char **argv, const char *name) {
    for (int i = 0; i + 1 < argc; i++) if (!strcmp(argv[i], name)) return argv[i + 1];
    return NULL;
}
static bool flag(int argc, char **argv, const char *name) { for (int i = 0; i < argc; i++) if (!strcmp(argv[i], name)) return true; return false; }

static void self_path(char *out, size_t n) {
#ifdef __APPLE__
    extern int _NSGetExecutablePath(char *, unsigned *);
    char tmp[PATH_MAX]; unsigned sz = sizeof tmp;
    if (_NSGetExecutablePath(tmp, &sz) || !realpath(tmp, out)) out[0] = 0;
#else
    ssize_t k = readlink("/proc/self/exe", out, n - 1); out[k > 0 ? k : 0] = 0;
#endif
    (void)n;
}

static int host_cmd(int argc, char **argv) {
    const char *sub = argc > 0 ? argv[0] : "status";
    if (!strcmp(sub, "serve")) {
        aa_host_opts o = { .durable = getenv("AER_AI_NO_FSYNC") == NULL, .capacity = 0, .fixture_only = getenv("AER_AI_OFFLINE") != NULL };
        const char *cap = getenv("AER_AI_CAPACITY"); if (cap) o.capacity = (unsigned)atoi(cap);
        char self[PATH_MAX]; self_path(self, sizeof self); o.self_exe = self;
        const char *err;
        int lk = aa_host_lock(g_state); /* before the state is read: a host or `aer-ai data` holding it may be changing it */
        if (lk == -17 /* EEXIST */) { fprintf(stderr, "aer-ai host: another host already serves %s\n", g_state); return 5; }
        if (lk < 0) { fprintf(stderr, "aer-ai host: cannot lock %s\n", g_state); return 1; }
        aa_host *h = aa_host_open(g_state, &o, &err);
        if (!h) { close(lk); fprintf(stderr, "aer-ai host: %s\n", err); return 1; }
        const char *ie = opt(argc, argv, "--idle-exit"), *la = opt(argc, argv, "--listen");
        int tcp = -1;
        if (la) {
            bool lan = false; for (int i = 0; i < argc; i++) if (!strcmp(argv[i], "--allow-lan")) lan = true;
            char why[300];
            if ((tcp = aa_remote_listen(la, lan, why, sizeof why)) < 0) { fprintf(stderr, "aer-ai host: %s\n", why); aa_host_close(h); close(lk); return 2; }
            fprintf(stderr, "aer-ai host: devices can connect at http://%s/ (pair with `aer-ai devices pair`)\n", la);
        }
        int r = aa_host_serve(h, g_state, ie ? atoi(ie) : 30000, tcp, lk);
        aa_host_close(h);
        if (r == -17 /* EEXIST */) { fprintf(stderr, "aer-ai host: another host already serves %s\n", g_state); return 5; }
        return r ? 1 : 0;
    }
    if (!strcmp(sub, "list")) { A a = args_new(); return run_simple("hosts.list", &a, NULL); }
    if (!strcmp(sub, "stop")) {
        aer_ai_client *c;
        if (aer_ai_connect(g_state, 0, &c)) { puts("host is not running"); return 0; }
        char *out = NULL; aer_ai_call(c, "host.stop", "{}", 5, &out); aer_ai_free(out); aer_ai_disconnect(c);
        puts("host stopping (owned jobs are stopped)");
        return 0;
    }
    aer_ai_client *c;
    if (aer_ai_connect(g_state, 0, &c)) { if (g_json) puts("{\"running\":false}"); else puts("host: not running (starts on demand)"); return 0; }
    aer_ai_disconnect(c);
    if (g_json) puts("{\"running\":true}"); else puts("host: running");
    return 0;
}

int main(int argc, char **argv) {
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--state") && i + 1 < argc) snprintf(g_state, sizeof g_state, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--json")) g_json = true;
        else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) g_timeout = atof(argv[++i]);
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) return usage();
        else if (!strcmp(argv[i], "--version")) { puts(AA_VERSION); return 0; }
        else { fprintf(stderr, "aer-ai: unknown option %s\n", argv[i]); return 2; }
    }
    if (i >= argc) return usage();
    const char *cmd = argv[i++];
    int ac = argc - i; char **av = argv + i;
    if (!strcmp(cmd, "help")) return usage();
    if (!strcmp(cmd, "version")) { if (g_json) printf("{\"version\":\"%s\",\"api\":1,\"abi\":%d}\n", AA_VERSION, aer_ai_abi_version()); else printf("aer-ai %s (C17, API 1, ABI %d)\n", AA_VERSION, aer_ai_abi_version()); return 0; }
    if (!strcmp(cmd, "commands") || !strcmp(cmd, "completion")) {
        size_t n; const aa_cmd *t = aa_cmds(&n);
        if (!strcmp(cmd, "completion")) {
            const char *sh = ac ? av[0] : "bash";
            printf(!strcmp(sh, "zsh") ? "#compdef aer-ai\n_arguments '1: :(%s)'\n" : "complete -W \"%s\" aer-ai\n",
                   "open run doctor agents list inbox inspect follow send wait stop revert allow deny answer schedule notes host devices mcp call commands completion version help");
            return 0;
        }
        if (g_json) { putchar('['); for (size_t k = 0; k < n; k++) printf("%s{\"name\":\"%s\",\"mcp\":%s%s%s,\"sdk\":%s%s%s,\"args\":\"%s\"}", k ? "," : "", t[k].name, t[k].mcp ? "\"" : "", t[k].mcp ? t[k].mcp : "null", t[k].mcp ? "\"" : "", t[k].sdk ? "\"" : "", t[k].sdk ? t[k].sdk : "null", t[k].sdk ? "\"" : "", t[k].schema); puts("]"); }
        else for (size_t k = 0; k < n; k++) printf("%-24s %-26s %s\n", t[k].name, t[k].mcp ? t[k].mcp : t[k].sdk ? t[k].sdk : "", t[k].summary);
        return 0;
    }
    if (!g_state[0] && aa_default_state_dir(g_state, sizeof g_state)) { fputs("aer-ai: cannot determine a state directory (set AER_AI_STATE)\n", stderr); return 2; }
    if (!strcmp(cmd, "host")) return host_cmd(ac, av);
    if (!strcmp(cmd, "update")) return aa_update_cmd(ac, av); /* F015: never starts the host */
    if (!strcmp(cmd, "uninstall")) return aa_uninstall_cmd(g_state, ac, av); /* F015: host stopped; projects and sign-ins untouched */
    if (!strcmp(cmd, "data")) return aa_data_cmd(g_state, ac, av); /* F015: host stopped; holds its lock */
    if (!strcmp(cmd, "mcp")) {
        if (!ac || strcmp(av[0], "serve")) { fputs("usage: aer-ai mcp serve --stdio\n", stderr); return 2; }
        return aa_mcp_serve_stdio(g_state);
    }
    if (!strcmp(cmd, "devices")) {
        const char *sub = ac ? av[0] : "list";
        A a = args_new();
        if (!strcmp(sub, "pair")) {
            const char *nm = opt(ac, av, "--name"), *sc = opt(ac, av, "--scopes");
            if (nm) aj_set_str(a.o, "name", nm);
            if (sc) aj_set_str(a.o, "scopes", sc);
            return run_simple("device.pair_code", &a, h_pair);
        }
        if (!strcmp(sub, "list")) return run_simple("device.list", &a, NULL);
        if (!strcmp(sub, "revoke") && ac > 1) { aj_set_str(a.o, "device_id", av[1]); return run_simple("device.revoke", &a, NULL); }
        aj_free(a.o); fputs("usage: aer-ai devices pair [--name N] [--scopes read,respond,work] | list | revoke ID\n", stderr); return 2;
    }
    if (!strcmp(cmd, "doctor")) { A a = args_new(); return run_simple("doctor", &a, h_doctor); }
    if (!strcmp(cmd, "agents")) { A a = args_new(); aj_set_bool(a.o, "probe", flag(ac, av, "--probe")); aj_set_bool(a.o, "include_catalog", flag(ac, av, "--all")); return run_simple("agents.list", &a, NULL); }
    if (!strcmp(cmd, "list")) { A a = args_new(); aj_set_bool(a.o, "include_archived", flag(ac, av, "--all")); return run_simple("session.list", &a, h_list); }
    if (!strcmp(cmd, "inbox")) { A a = args_new(); return run_simple("inbox", &a, h_inbox); }
    if (!strcmp(cmd, "search") && ac > 0) { A a = args_new(); aj_set_str(a.o, "query", av[0]); aj_set_bool(a.o, "include_archived", flag(ac, av, "--all")); aj_set_bool(a.o, "prefix", flag(ac, av, "--prefix")); return run_simple("history.search", &a, h_search); }
    if (!strcmp(cmd, "export") && ac > 0) { A a = args_new(); aj_set_str(a.o, "session_id", av[0]); aj_set_str(a.o, "format", flag(ac, av, "--json") ? "json" : "markdown"); return run_simple("session.export", &a, h_export); }
    if (!strcmp(cmd, "purge") && ac > 0) { A a = args_new(); aj_set_str(a.o, "session_id", av[0]); return run_simple("session.purge", &a, h_note); }
    if (!strcmp(cmd, "open")) {
        if (!ac || av[0][0] == '-') { fputs("usage: aer-ai open PATH [--task T] [--agent A] ...\n", stderr); return 2; }
        A p = args_new(); aj_set_str(p.o, "path", av[0]);
        aj *pr = NULL; char *pj = args_take(&p); aer_ai_status s = call("project.open", pj, &pr); free(pj);
        if (s) { aj_free(pr); return exit_of(s); }
        if (!g_json) { printf("Opened %s%s\n", aj_str(pr, "path", ""), aj_bool(pr, "git", false) ? "" : ""); if (aj_get(pr, "note")) printf("  %s\n", aj_str(pr, "note", "")); }
        aj_free(pr);
        const char *task = opt(ac, av, "--task");
        if (!task) return 0;
        A a = args_new();
        aj_set_str(a.o, "cwd", av[0]); aj_set_str(a.o, "prompt", task);
        aj_set_str(a.o, "agent", opt(ac, av, "--agent") ? opt(ac, av, "--agent") : "claude");
        if (opt(ac, av, "--mode")) aj_set_str(a.o, "mode", opt(ac, av, "--mode"));
        if (opt(ac, av, "--model")) aj_set_str(a.o, "model", opt(ac, av, "--model"));
        if (opt(ac, av, "--fixture")) aj_set_str(a.o, "fixture_scenario", opt(ac, av, "--fixture"));
        if (flag(ac, av, "--isolate")) aj_set_bool(a.o, "worktree", true);
        aj *fa = aj_new(AJ_ARR);
        for (int k = 0; k + 1 < ac; k++) if (!strcmp(av[k], "--fixture-arg")) aj_push(fa, aj_new_str(av[k + 1]));
        if (fa->len) aj_set(a.o, "fixture_args", fa); else aj_free(fa);
        char *js = args_take(&a);
        aj *res = NULL; s = call("session.open", js, &res); free(js);
        if (s) { aj_free(res); return exit_of(s); }
        char sid[64]; snprintf(sid, sizeof sid, "%s", aj_str(aj_get(res, "session"), "id", ""));
        if (g_json) print_json(res); else h_open(res);
        aj_free(res);
        if (flag(ac, av, "--wait") || flag(ac, av, "--follow")) return do_follow(sid, 0);
        return 0;
    }
    if (!strcmp(cmd, "run")) {
        const char *agents = opt(ac, av, "--agents"), *task = opt(ac, av, "--task");
        if (!agents || !task) { fputs("usage: aer-ai run --agents a,b --task T [--cwd DIR] [--isolate] [--compare]\n", stderr); return 2; }
        A a = args_new(); aj *list = aj_new(AJ_ARR);
        char tmp[512]; snprintf(tmp, sizeof tmp, "%s", agents); char *save = NULL;
        for (char *ag = strtok_r(tmp, ",", &save); ag; ag = strtok_r(NULL, ",", &save)) {
            aj *o = aj_new(AJ_OBJ); aj_set_str(o, "agent", ag); char t[160]; snprintf(t, sizeof t, "%s: %.120s", ag, task); aj_set_str(o, "title", t); aj_push(list, o);
        }
        aj_set(a.o, "sessions", list); aj_set_str(a.o, "prompt", task);
        aj_set_str(a.o, "cwd", opt(ac, av, "--cwd") ? opt(ac, av, "--cwd") : ".");
        if (flag(ac, av, "--isolate") || flag(ac, av, "--compare")) aj_set_bool(a.o, "worktree", true);
        if (opt(ac, av, "--mode")) aj_set_str(a.o, "mode", opt(ac, av, "--mode"));
        if (opt(ac, av, "--fixture")) aj_set_str(a.o, "fixture_scenario", opt(ac, av, "--fixture"));
        char *js = args_take(&a); aj *res = NULL;
        aer_ai_status s = call("session.open_many", js, &res); free(js);
        if (s || !flag(ac, av, "--compare")) { if (res) { if (g_json) print_json(res); else h_list(res); } aj_free(res); return exit_of(s); }
        /* compare: wait for each, then show outcome and diff stat side by side */
        for (aj *x = aj_get(res, "sessions")->child; x; x = x->next) {
            if (!aj_get(x, "id")) continue;
            char wa[128]; snprintf(wa, sizeof wa, "{\"session_id\":\"%s\",\"timeout_s\":%g}", aj_str(x, "id", ""), g_timeout);
            aj *wr = NULL; call("session.wait", wa, &wr); aj_free(wr);
            char da[96]; snprintf(da, sizeof da, "{\"session_id\":\"%s\",\"stat\":true}", aj_str(x, "id", ""));
            aj *dr = NULL; call("session.diff", da, &dr);
            char ra[96]; snprintf(ra, sizeof ra, "{\"session_id\":\"%s\",\"last_n\":1}", aj_str(x, "id", ""));
            aj *rr = NULL; call("session.read", ra, &rr);
            aj *ss = aj_get(rr, "session"), *u = aj_get(ss, "usage");
            printf("== %s [%s] %s · %d file(s) · tokens in %d out %d · branch %s\n%s\n", aj_str(x, "agent", ""), aj_str(x, "id", ""), aj_str(ss, "state", "?"),
                   AJ_INT(int, dr, "files_changed", 0), AJ_INT(int, u, "input_tokens", 0), AJ_INT(int, u, "output_tokens", 0), aj_str(ss, "branch", ""), aj_str(dr, "stat", ""));
            aj_free(dr); aj_free(rr);
        }
        aj_free(res);
        return 0;
    }
    if (!ac && (!strcmp(cmd, "inspect") || !strcmp(cmd, "follow") || !strcmp(cmd, "stop") || !strcmp(cmd, "send") || !strcmp(cmd, "wait") || !strcmp(cmd, "revert") || !strcmp(cmd, "allow") || !strcmp(cmd, "deny") || !strcmp(cmd, "answer"))) { fprintf(stderr, "usage: aer-ai %s ID ...\n", cmd); return 2; }
    if (!strcmp(cmd, "inspect")) {
        A a = args_new(); aj_set_str(a.o, "session_id", av[0]); aj_set_num(a.o, "last_n", 200); aj_set_bool(a.o, "include_steps", flag(ac, av, "--steps"));
        int r = run_simple("session.read", &a, h_read);
        if (flag(ac, av, "--diff")) { A d = args_new(); aj_set_str(d.o, "session_id", av[0]); r = run_simple("session.diff", &d, NULL); }
        return r;
    }
    if (!strcmp(cmd, "follow")) return do_follow(av[0], opt(ac, av, "--after") ? atoll(opt(ac, av, "--after")) : 0);
    if (!strcmp(cmd, "stop")) { A a = args_new(); aj_set_str(a.o, "session_id", av[0]); return run_simple("session.stop", &a, NULL); }
    if (!strcmp(cmd, "wait")) { A a = args_new(); aj_set_str(a.o, "session_id", av[0]); aj_set_num(a.o, "timeout_s", g_timeout); return run_simple("session.wait", &a, NULL); }
    if (!strcmp(cmd, "send")) {
        if (ac < 2) { fputs("usage: aer-ai send SID TEXT\n", stderr); return 2; }
        A a = args_new(); aj_set_str(a.o, "session_id", av[0]); aj_set_str(a.o, "prompt", av[1]); if (flag(ac, av, "--steer")) aj_set_bool(a.o, "steer", true);
        return run_simple("session.send", &a, NULL);
    }
    if (!strcmp(cmd, "revert")) { A a = args_new(); aj_set_str(a.o, "session_id", av[0]); aj_set_bool(a.o, "dry_run", flag(ac, av, "--dry-run")); aj_set_bool(a.o, "force", flag(ac, av, "--force")); return run_simple("session.revert", &a, NULL); }
    if (!strcmp(cmd, "allow") || !strcmp(cmd, "deny")) {
        A a = args_new(); aj_set_str(a.o, "decision_id", av[0]); aj_set_bool(a.o, "allow", cmd[0] == 'a');
        if (opt(ac, av, "--reason")) aj_set_str(a.o, "reason", opt(ac, av, "--reason"));
        if (opt(ac, av, "--remember")) aj_set_str(a.o, "remember_prefix", opt(ac, av, "--remember"));
        return run_simple("decision.resolve", &a, NULL);
    }
    if (!strcmp(cmd, "answer")) {
        if (ac < 2) { fputs("usage: aer-ai answer DECISION TEXT\n", stderr); return 2; }
        A a = args_new(); aj_set_str(a.o, "decision_id", av[0]); aj_set_str(a.o, "text", av[1]); return run_simple("question.answer", &a, NULL);
    }
    if (!strcmp(cmd, "schedule")) {
        const char *sub = ac ? av[0] : "list";
        A a = args_new();
        if (!strcmp(sub, "preview")) {
            if (ac < 2) { fputs("usage: aer-ai schedule preview WHEN [--zone Z]\n", stderr); return 2; }
            aj_set_str(a.o, "when", av[1]); if (opt(ac, av, "--zone")) aj_set_str(a.o, "zone", opt(ac, av, "--zone"));
            if (opt(ac, av, "--count")) aj_set_num(a.o, "count", atof(opt(ac, av, "--count")));
            return run_simple("schedule.preview", &a, NULL);
        }
        if (!strcmp(sub, "create")) {
            static const char *const m[][2] = { { "--when", "when" }, { "--prompt", "prompt" }, { "--cwd", "cwd" }, { "--zone", "zone" }, { "--agent", "agent" }, { "--name", "name" }, { "--cron", "cron" }, { "--fixture", "fixture_scenario" } };
            for (size_t k = 0; k < sizeof m / sizeof *m; k++) if (opt(ac, av, m[k][0])) aj_set_str(a.o, m[k][1], opt(ac, av, m[k][0]));
            if (!aj_get(a.o, "cwd")) { char cwd[PATH_MAX]; if (getcwd(cwd, sizeof cwd)) aj_set_str(a.o, "cwd", cwd); }
            return run_simple("schedule.create", &a, NULL);
        }
        if (!strcmp(sub, "list")) return run_simple("schedule.list", &a, NULL);
        if (ac < 2) { fputs("usage: aer-ai schedule run|pause|resume|delete|logs ID\n", stderr); aj_free(a.o); return 2; }
        aj_set_str(a.o, "schedule_id", av[1]);
        char c2[48]; snprintf(c2, sizeof c2, "schedule.%s", sub);
        return run_simple(c2, &a, NULL);
    }
    if (!strcmp(cmd, "notes")) {
        const char *sub = ac ? av[0] : "list";
        A a = args_new();
        if (!strcmp(sub, "read") && ac > 1) { aj_set_str(a.o, "note_id", av[1]); return run_simple("notes.read", &a, NULL); }
        if (!strcmp(sub, "create") && ac > 1) { aj_set_str(a.o, "title", av[1]); if (opt(ac, av, "--markdown")) aj_set_str(a.o, "markdown", opt(ac, av, "--markdown")); return run_simple("notes.create", &a, NULL); }
        return run_simple("notes.list", &a, NULL);
    }
    if (!strcmp(cmd, "call")) {
        if (!ac) { fputs("usage: aer-ai call COMMAND [JSON]\n", stderr); return 2; }
        aj *res = NULL;
        aer_ai_status s = call(av[0], ac > 1 ? av[1] : "{}", &res);
        if (res) print_json(res);
        aj_free(res);
        return exit_of(s);
    }
    fprintf(stderr, "aer-ai: unknown command '%s' (try `aer-ai help`)\n", cmd);
    return 2;
}
