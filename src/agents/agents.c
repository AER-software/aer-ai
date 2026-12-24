#include "agents.h"
#include "platform/proc.h"
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>

#define FULLC (AC_MODEL | AC_EFFORT | AC_APPROVAL | AC_RESUME | AC_FORK | AC_STEER | AC_QUESTIONS | AC_USAGE | AC_REMOTE | AC_PLAN | AC_STATUS)
#define CHATC (AC_STATUS | AC_PLAN)
/* Starting map from the Diri agents page (docs/references/diri-mcp-tools.md) plus the wider
 * catalog in the spec. Capabilities are claims to be exercised per installed version; "inferred"
 * rows are not production claims until a live smoke test promotes them (docs/agents.csv). */
static const aa_profile P[] = {
    { "fixture", "aer fixture agent", "aer-ai-fake-agent", AL_FIXTURE, AP_FIXTURE, AC_APPROVAL | AC_RESUME | AC_STEER | AC_QUESTIONS | AC_USAGE | AC_STATUS | AC_PLAN | AC_MODEL, "--version", "built with aer ai", "none", "observed" },
    { "claude", "Claude Code", "claude", AL_FULL, AP_CLAUDE_STREAM, FULLC, "--version", "https://docs.anthropic.com/claude-code", "run `claude` once in a terminal and sign in", "documented" },
    { "codex", "Codex", "codex", AL_FULL, AP_CODEX_JSONL, AC_MODEL | AC_EFFORT | AC_RESUME | AC_USAGE | AC_STATUS | AC_PLAN, "--version", "https://github.com/openai/codex", "run `codex login`", "documented" },
    { "agy", "Gemini (Antigravity)", "agy", AL_FULL, AP_PTY, AC_STATUS, "--version", "install Antigravity", "sign in inside agy", "inferred" },
    { "cursor", "Cursor", "cursor-agent", AL_CHAT, AP_PTY, CHATC, "--version", "install Cursor CLI", "cursor-agent login", "inferred" },
    { "opencode", "OpenCode", "opencode", AL_CHAT, AP_PTY, CHATC, "--version", "install opencode", "opencode auth login", "inferred" },
    { "gemini", "Gemini CLI", "gemini", AL_CHAT, AP_PTY, CHATC, "--version", "install @google/gemini-cli", "run gemini and sign in", "inferred" },
    { "devin", "Devin", "devin", AL_CHAT, AP_PTY, CHATC, "--version", "install Devin CLI", "sign in", "inferred" },
    { "grok", "Grok", "grok", AL_CHAT, AP_PTY, CHATC, "--version", "install Grok CLI", "sign in", "inferred" },
    { "goose", "Goose", "goose", AL_CHAT, AP_PTY, CHATC, "--version", "install goose", "goose configure", "inferred" },
    { "copilot", "GitHub Copilot", "copilot", AL_CHAT, AP_PTY, CHATC, "--version", "install Copilot CLI", "copilot /login", "inferred" },
    { "kiro", "Kiro CLI", "kiro-cli", AL_CHAT, AP_PTY, CHATC, "--version", "install Kiro CLI", "kiro-cli login", "inferred" },
    { "qwen", "Qwen Code", "qwen", AL_CHAT, AP_PTY, CHATC, "--version", "install qwen-code", "sign in", "inferred" },
    { "amp", "Amp", "amp-acp", AL_CHAT, AP_ACP, CHATC, "--version", "install amp-acp", "amp login", "inferred" },
    { "hermes", "Hermes", "hermes", AL_CHAT, AP_PTY, CHATC, "--version", "install Hermes", "sign in", "inferred" },
    { "kimi", "Kimi Code", "kimi", AL_CHAT, AP_PTY, CHATC, "--version", "install Kimi Code", "sign in", "inferred" },
    { "auggie", "Auggie", "auggie", AL_CHAT, AP_PTY, CHATC, "--version", "install Auggie", "auggie login", "inferred" },
    { "droid", "Factory Droid", "droid", AL_CHAT, AP_PTY, CHATC, "--version", "install Droid", "sign in", "inferred" },
    { "vibe", "Mistral Vibe", "vibe-acp", AL_CHAT, AP_ACP, CHATC, "--version", "install vibe-acp", "sign in", "inferred" },
    { "kilo", "Kilo", "kilo", AL_CHAT, AP_PTY, CHATC, "--version", "install Kilo CLI", "sign in", "inferred" },
    { "pi", "Pi", "pi", AL_TERMINAL, AP_PTY, AC_STATUS, "--version", "install pi", "sign in", "inferred" },
    { "aider", "Aider", "aider", AL_TERMINAL, AP_PTY, AC_STATUS, "--version", "pipx install aider-chat", "set provider key in your environment", "inferred" },
    { "cline", "Cline", "cline", AL_TERMINAL, AP_PTY, AC_STATUS, "--version", "install Cline CLI", "sign in", "inferred" },
    { "maki", "Maki", "maki", AL_TERMINAL, AP_PTY, AC_STATUS, "--version", "install Maki", "sign in", "inferred" },
    { "qoder", "Qoder", "qodercli", AL_TERMINAL, AP_PTY, AC_STATUS, "--version", "install Qoder CLI", "sign in", "inferred" },
    /* wider catalog: discovery only (run as plain terminals; no status claims) */
    { "muse", "Muse Code", "muse", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "omp", "Oh My Pi", "omp", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "mastracode", "Mastracode", "mastracode", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "ufo", "UFO", "ufo", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "fx", "fx", "fx", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "polygraph", "Polygraph", "polygraph", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "deepseek", "DeepSeek Harness", "deepseek", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "zcode", "ZCode", "zcode", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "mimo", "MiMo Code", "mimo", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "openclaude", "OpenClaude", "openclaude", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "autohand", "Autohand Code", "autohand", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "crush", "Charm Crush", "crush", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "codebuddy", "CodeBuddy", "codebuddy", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "codebuff", "Codebuff", "codebuff", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "freebuff", "Freebuff", "freebuff", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "command-code", "Command Code", "cmd", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "continue", "Continue", "cn", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
    { "rovo", "Rovo Dev", "acli", AL_CATALOG, AP_PTY, 0, "--version", "", "", "inferred" },
};
static const struct { const char *alias, *id; } ALIAS[] = {
    { "@claude", "claude" }, { "@opus", "claude" }, { "@sonnet", "claude" }, { "@codex", "codex" },
    { "@gemini", "agy" }, { "cursor-agent", "cursor" }, { "amp-acp", "amp" }, { "vibe-acp", "vibe" },
    { "kiro-cli", "kiro" }, { "aer-ai-fake-agent", "fixture" }, { "@fixture", "fixture" },
};

/* a plain terminal: the person's own shell, typed into; not an agent, so not listed by aa_profiles */
static const aa_profile SHELL_P = { "shell", "Shell", "sh", AL_TERMINAL, AP_PTY, AC_STEER | AC_STATUS, "", "your login shell", "none", "documented" };
const aa_profile *aa_profiles(size_t *n) { *n = sizeof P / sizeof *P; return P; }
const aa_profile *aa_profile_find(const char *k) {
    if (!k) return NULL;
    if (!strcmp(k, "shell")) return &SHELL_P;
    for (size_t i = 0; i < sizeof ALIAS / sizeof *ALIAS; i++) if (!strcasecmp(ALIAS[i].alias, k)) k = ALIAS[i].id;
    for (size_t i = 0; i < sizeof P / sizeof *P; i++) if (!strcmp(P[i].id, k) || !strcmp(P[i].exe, k)) return &P[i];
    return NULL;
}
const char *aa_level_name(aa_level l) { static const char *n[] = { "full", "chat", "terminal", "catalog", "custom", "fixture" }; return n[l]; }
const char *aa_proto_name(aa_protocol p) { static const char *n[] = { "fixture-ndjson", "claude-stream-json", "codex-jsonl", "acp", "pty" }; return n[p]; }
const char *aa_probe_state_name(aa_probe_state s) { static const char *n[] = { "ready", "missing", "blocked_in_checkout", "version_failed", "stale" }; return n[s]; }
const char *aa_mode_name(aa_mode m) { static const char *n[] = { "plan", "ask", "auto", "full" }; return n[m]; }
int aa_mode_parse(const char *s) {
    if (!s) return -1;
    if (!strcmp(s, "plan")) return AM_PLAN;
    if (!strcmp(s, "ask") || !strcmp(s, "ask-first")) return AM_ASK;
    if (!strcmp(s, "auto")) return AM_AUTO;
    if (!strcmp(s, "full") || !strcmp(s, "full-access")) return AM_FULL;
    return -1;
}

#define PROBE_MAX 64
typedef struct { char path[1024], flag[32], version[128]; dev_t dev; ino_t ino; off_t size; time_t mtime, ctime; } probe_ent;
static probe_ent probe_cache[PROBE_MAX]; static int probe_n;
static pthread_mutex_t probe_mu = PTHREAD_MUTEX_INITIALIZER;
void aa_probe_flush(void) { pthread_mutex_lock(&probe_mu); probe_n = 0; pthread_mutex_unlock(&probe_mu); }

void aa_probe_profile(const aa_profile *p, const char *checkout, const char *override, aa_probe *o) {
    memset(o, 0, sizeof *o);
    int r;
    if (override && *override) r = aa_which(override, checkout, o->path, sizeof o->path);
    else if (p->proto == AP_FIXTURE && getenv("AA_FAKE_AGENT")) r = aa_which(getenv("AA_FAKE_AGENT"), checkout, o->path, sizeof o->path);
    else r = aa_which(p->exe, checkout, o->path, sizeof o->path);
    if (r == -2) { o->st = PS_BLOCKED_IN_CHECKOUT; snprintf(o->fix, sizeof o->fix, "`%s` was only found inside the project folder; aer ai never runs a binary from the checkout. Install it system-wide or choose an executable outside the project.", p->exe); return; }
    if (r) { o->st = PS_MISSING; snprintf(o->fix, sizeof o->fix, "Install %s (%s), then Rescan.", p->name, p->install_hint); return; }
    /* a successful version probe is reused while the binary is unchanged (identity + times), so a
     * spawn does not pay another process start (57 ms for Claude); a replaced binary re-probes */
    struct stat sb;
    bool have = stat(o->path, &sb) == 0;
    pthread_mutex_lock(&probe_mu);
    for (int i = 0; have && i < probe_n; i++) {
        probe_ent *e = &probe_cache[i];
        if (!strcmp(e->path, o->path) && !strcmp(e->flag, p->version_flag) && e->dev == sb.st_dev && e->ino == sb.st_ino && e->size == sb.st_size &&
            e->mtime == sb.st_mtime && e->ctime == sb.st_ctime) {
            snprintf(o->version, sizeof o->version, "%s", e->version);
            pthread_mutex_unlock(&probe_mu);
            o->st = PS_READY;
            snprintf(o->fix, sizeof o->fix, "%s", p->login_hint && *p->login_hint ? p->login_hint : "");
            return;
        }
    }
    pthread_mutex_unlock(&probe_mu);
    if (p == &SHELL_P) { snprintf(o->version, sizeof o->version, "shell"); o->st = PS_READY; return; } /* shells have no common version flag */
    const char *argv[] = { o->path, p->version_flag, NULL };
    char out[512]; int code = -1;
    r = aa_run_capture(argv, NULL, 5000, out, sizeof out, &code);
    if (r || code != 0) {
        o->st = PS_VERSION_FAILED;
        snprintf(o->fix, sizeof o->fix, "%s did not report a version (%s). It may need a missing dependency or be damaged: reinstall, then Rescan.", o->path, r ? "timed out or failed to start" : "nonzero exit");
        return;
    }
    out[strcspn(out, "\n")] = 0;
    snprintf(o->version, sizeof o->version, "%s", out);
    o->st = PS_READY;
    if (have) {
        pthread_mutex_lock(&probe_mu);
        probe_ent *e = &probe_cache[probe_n < PROBE_MAX ? probe_n++ : (int)(sb.st_ino % PROBE_MAX)];
        snprintf(e->path, sizeof e->path, "%s", o->path); snprintf(e->flag, sizeof e->flag, "%s", p->version_flag);
        snprintf(e->version, sizeof e->version, "%s", o->version);
        e->dev = sb.st_dev; e->ino = sb.st_ino; e->size = sb.st_size; e->mtime = sb.st_mtime; e->ctime = sb.st_ctime;
        pthread_mutex_unlock(&probe_mu);
    }
    snprintf(o->fix, sizeof o->fix, "%s", p->login_hint && *p->login_hint ? p->login_hint : "");
}

void aa_strv_push(aa_strv *s, const char *x) {
    if (s->n + 2 > s->cap) { size_t nc = s->cap ? s->cap * 2 : 16; char **v = realloc(s->v, nc * sizeof *v); if (!v) return; s->v = v; s->cap = nc; }
    s->v[s->n++] = strdup(x ? x : ""); s->v[s->n] = NULL;
}
void aa_strv_free(aa_strv *s) { for (size_t i = 0; i < s->n; i++) free(s->v[i]); free(s->v); *s = (aa_strv){0}; }

static bool resume_id_ok(const char *r) { /* a native id may come from another tool's files: never let it read as a flag */
    bool okid = r && *r && *r != '-' && strlen(r) <= 128;
    for (; okid && *r; r++) if (!(((*r | 32) >= 'a' && (*r | 32) <= 'z') || (*r >= '0' && *r <= '9') || *r == '-' || *r == '_' || *r == '.')) okid = false;
    return okid;
}
/* F017: the same conversation in the agent's own interactive terminal, resumed by its native id */
int aa_build_terminal_argv(const aa_profile *p, const char *exe, const aa_start *st, aa_strv *a, const char **why) {
    *why = NULL;
    if (p->proto == AP_PTY) return aa_build_argv(p, exe, st, a, why); /* already a terminal agent */
    if (!(p->caps & AC_RESUME) || !st->resume_id) { *why = "this agent cannot reopen its conversation in a terminal; use a transcript handoff"; return -1; }
    if (!resume_id_ok(st->resume_id)) { *why = "the session id to resume is not a valid id"; return -1; }
    aa_strv_push(a, exe);
    switch (p->proto) {
    case AP_FIXTURE: aa_strv_push(a, "--scenario"); aa_strv_push(a, "terminal"); aa_strv_push(a, "--resume"); aa_strv_push(a, st->resume_id); return 0;
    case AP_CLAUDE_STREAM: /* the same limits as the chat run; in the terminal the agent asks the person directly */
        aa_strv_push(a, "--resume"); aa_strv_push(a, st->resume_id);
        if (st->model) { aa_strv_push(a, "--model"); aa_strv_push(a, st->model); }
        if (!st->project_config) { aa_strv_push(a, "--setting-sources"); aa_strv_push(a, "user"); aa_strv_push(a, "--strict-mcp-config"); } /* F029 holds here too */
        if (st->deny_tools && *st->deny_tools) { aa_strv_push(a, "--disallowedTools"); aa_strv_push(a, st->deny_tools); }
        for (const char *const *d = st->add_dirs; d && *d; d++) { aa_strv_push(a, "--add-dir"); aa_strv_push(a, *d); }
        aa_strv_push(a, "--permission-mode");
        aa_strv_push(a, st->mode == AM_PLAN ? "plan" : st->mode == AM_AUTO ? "acceptEdits" : st->mode == AM_FULL ? "bypassPermissions" : "default");
        return 0;
    case AP_CODEX_JSONL:
        if (st->deny_tools && *st->deny_tools) { *why = "codex's terminal has no way to deny single tools; keep this session in chat"; return -1; }
        aa_strv_push(a, "resume"); aa_strv_push(a, st->resume_id);
        for (const char *const *d = st->add_dirs; d && *d; d++) { aa_strv_push(a, "--add-dir"); aa_strv_push(a, *d); }
        aa_strv_push(a, "--sandbox"); aa_strv_push(a, st->mode == AM_FULL ? "danger-full-access" : st->mode == AM_AUTO ? "workspace-write" : "read-only");
        aa_strv_push(a, "--ask-for-approval"); aa_strv_push(a, st->mode == AM_FULL ? "never" : "on-request");
        return 0;
    default: *why = "no terminal form is known for this agent; use a transcript handoff"; return -1;
    }
}
int aa_build_argv(const aa_profile *p, const char *exe, const aa_start *st, aa_strv *a, const char **why) {
    *why = NULL;
    if (st->resume_id && !resume_id_ok(st->resume_id)) { *why = "the session id to resume is not a valid id"; return -1; }
    if (st->deny_tools && *st->deny_tools && p->proto != AP_CLAUDE_STREAM && p->proto != AP_FIXTURE) { *why = "this agent has no way to deny single tools, and this session has tools denied"; return -1; } /* fail closed */
    if (st->add_dirs && *st->add_dirs && p->proto != AP_CLAUDE_STREAM && p->proto != AP_CODEX_JSONL && p->proto != AP_FIXTURE) { *why = "this agent has no way to reach linked folders, and this session has some"; return -1; }
    aa_strv_push(a, exe);
    switch (p->proto) {
    case AP_FIXTURE:
        for (const char *const *d = st->add_dirs; d && *d; d++) { aa_strv_push(a, "--add-dir"); aa_strv_push(a, *d); }
        aa_strv_push(a, "--scenario"); aa_strv_push(a, st->fixture_scenario ? st->fixture_scenario : "echo");
        if (st->model) { aa_strv_push(a, "--model"); aa_strv_push(a, st->model); }
        if (st->resume_id) { aa_strv_push(a, "--resume"); aa_strv_push(a, st->resume_id); }
        for (const char *const *x = st->fixture_extra; x && *x; x++) aa_strv_push(a, *x);
        aa_strv_push(a, "--"); aa_strv_push(a, st->task ? st->task : "");
        return 0;
    case AP_CLAUDE_STREAM:
        aa_strv_push(a, "-p");
        aa_strv_push(a, "--output-format"); aa_strv_push(a, "stream-json");
        aa_strv_push(a, "--input-format"); aa_strv_push(a, "stream-json");
        aa_strv_push(a, "--verbose");
        if (st->model) { aa_strv_push(a, "--model"); aa_strv_push(a, st->model); }
        if (st->resume_id) { aa_strv_push(a, "--resume"); aa_strv_push(a, st->resume_id); }
        if (!st->project_config) { /* F029: a fresh clone's .claude/settings.json hooks and .mcp.json servers stay off until trusted */
            aa_strv_push(a, "--setting-sources"); aa_strv_push(a, "user");
            aa_strv_push(a, "--strict-mcp-config");
        }
        if (st->deny_tools && *st->deny_tools) { aa_strv_push(a, "--disallowedTools"); aa_strv_push(a, st->deny_tools); }
        for (const char *const *d = st->add_dirs; d && *d; d++) { aa_strv_push(a, "--add-dir"); aa_strv_push(a, *d); }
        aa_strv_push(a, "--permission-mode");
        switch (st->mode) {
        case AM_PLAN: aa_strv_push(a, "plan"); break;
        case AM_ASK: aa_strv_push(a, "default"); break;
        case AM_AUTO: aa_strv_push(a, "acceptEdits"); break;
        case AM_FULL: aa_strv_push(a, "bypassPermissions"); break;
        }
        if (st->mode == AM_ASK || st->mode == AM_AUTO) {
            /* without an approval channel, a headless claude would deny or hang on prompts; the
             * MCP bridge routes them to the aer decision broker */
            if (!st->mcp_config) { *why = "ask-first needs the aer approval bridge (mcp config) for claude"; return -1; }
            aa_strv_push(a, "--mcp-config"); aa_strv_push(a, st->mcp_config);
            aa_strv_push(a, "--permission-prompt-tool"); aa_strv_push(a, "mcp__aer__approval_prompt");
        }
        return 0; /* the task is sent on stdin as a stream-json user message */
    case AP_CODEX_JSONL:
        aa_strv_push(a, "exec");
        if (st->resume_id) { aa_strv_push(a, "resume"); aa_strv_push(a, st->resume_id); }
        aa_strv_push(a, "--json");
        if (st->model) { aa_strv_push(a, "--model"); aa_strv_push(a, st->model); }
        if (st->effort) { aa_strv_push(a, "-c"); char b[96]; snprintf(b, sizeof b, "model_reasoning_effort=%s", st->effort); aa_strv_push(a, b); }
        aa_strv_push(a, "--sandbox");
        /* codex exec has no interactive approval channel: Ask first is enforced read-only (F019) */
        aa_strv_push(a, st->mode == AM_FULL ? "danger-full-access" : st->mode == AM_AUTO ? "workspace-write" : "read-only");
        for (const char *const *d = st->add_dirs; d && *d; d++) { aa_strv_push(a, "--add-dir"); aa_strv_push(a, *d); } /* codex exec --add-dir (from Codex docs; not run here) */
        aa_strv_push(a, st->task ? st->task : "");
        return 0;
    case AP_ACP: case AP_PTY:
        if (p == &SHELL_P) { aa_strv_push(a, "-i"); return 0; } /* the person's shell: messages are typed into it after it starts */
        if (st->mode == AM_ASK || st->mode == AM_PLAN) {
            if (!(p->caps & AC_APPROVAL)) {
                /* no approval hooks: cannot promise ask-first; refuse rather than silently escalate */
                *why = "this agent exposes no approval channel to aer ai; it can only run as a labelled terminal session in full-access mode";
                return -1;
            }
        }
        if (st->task && *st->task) aa_strv_push(a, st->task);
        return 0;
    }
    *why = "unknown protocol";
    return -1;
}

/* ---------- output parsers ---------- */
static void ev(aa_ev_sink s, void *c, aa_ev e) { s(c, &e); }

static const char *ci_find(const char *h, const char *n) {
    size_t L = strlen(n);
    for (; *h; h++) { size_t i = 0; while (i < L && h[i] && (h[i] | 32) == (n[i] | 32)) i++; if (i == L) return h; }
    return NULL;
}
int aa_limit_classify(const char *msg, int64_t now_ms, int64_t *reset_ms) {
    *reset_ms = 0;
    if (!msg || !*msg) return 0;
    static const char *const auth[] = { "oauth token has expired", "please run /login", "not logged in", "invalid api key", "authentication_error", "sign in again", "log in again", "login required", "unauthorized", NULL };
    for (int i = 0; auth[i]; i++) if (ci_find(msg, auth[i])) return 2;
    static const char *const lim[] = { "usage limit", "rate limit", "rate_limit", "quota", "too many requests", "limit reached", "overloaded", NULL };
    bool hit = false; for (int i = 0; lim[i] && !hit; i++) if (ci_find(msg, lim[i])) hit = true;
    if (!hit) return 0;
    const char *bar = strrchr(msg, '|'); /* "...limit reached|<unix seconds>" */
    if (bar) { char *e; long long t = strtoll(bar + 1, &e, 10); if (e > bar + 1 && t > 1000000000LL && t < 100000000000LL) { *reset_ms = t * 1000; return 1; } }
    static const char *const in[] = { "try again in ", "resets in ", "retry after ", "reset in ", NULL };
    for (int i = 0; in[i]; i++) {
        const char *q = ci_find(msg, in[i]); if (!q) continue;
        q += strlen(in[i]); int64_t total = 0; bool any = false;
        for (int part = 0; part < 3; part++) {
            char *e; double n = strtod(q, &e); if (e == q || n < 0) break;
            while (*e == ' ') e++;
            int64_t mul = 1000;
            if ((*e | 32) == 'h') mul = 3600000; else if ((*e | 32) == 'm' && (e[1] | 32) != 's') mul = 60000; else if ((*e | 32) == 'd') mul = 86400000;
            total += (int64_t)(n * (double)mul); any = true;
            while (*e && *e != ' ' && *e != ',') e++;
            while (*e == ' ' || *e == ',') e++;
            if (!strncmp(e, "and ", 4)) e += 4;
            q = e;
        }
        if (any && total > 0 && total < 8LL * 86400000) { *reset_ms = now_ms + total; return 1; }
    }
    return 1;
}
static void parse_fixture(const aj *v, aa_ev_sink s, void *c) {
    const char *t = aj_str(v, "type", "");
    if (!strcmp(t, "session")) ev(s, c, (aa_ev){ .kind = AE_SESSION, .id = aj_str(v, "id", ""), .model = aj_str(v, "model", NULL), .cost_usd = -1 });
    else if (!strcmp(t, "text")) ev(s, c, (aa_ev){ .kind = AE_TEXT, .text = aj_str(v, "text", ""), .cost_usd = -1 });
    else if (!strcmp(t, "tool")) ev(s, c, (aa_ev){ .kind = AE_TOOL, .op = aj_str(v, "name", ""), .detail = aj_str(v, "path", NULL), .ok = aj_bool(v, "ok", aj_num(v, "exit", 0) == 0), .cost_usd = -1 });
    else if (!strcmp(t, "permission")) ev(s, c, (aa_ev){ .kind = AE_PERMISSION, .id = aj_str(v, "id", ""), .op = aj_str(v, "op", ""), .detail = aj_str(v, "detail", ""), .argv = aj_get(v, "argv"), .cost_usd = -1 });
    else if (!strcmp(t, "question")) ev(s, c, (aa_ev){ .kind = AE_QUESTION, .id = aj_str(v, "id", ""), .text = aj_str(v, "text", ""), .choices = aj_get(v, "choices"), .cost_usd = -1 });
    else if (!strcmp(t, "usage")) ev(s, c, (aa_ev){ .kind = AE_USAGE, .in_tokens = AJ_INT(long long, v, "input_tokens", 0), .out_tokens = AJ_INT(long long, v, "output_tokens", 0), .cost_usd = -1 });
    else if (!strcmp(t, "result")) ev(s, c, (aa_ev){ .kind = AE_RESULT, .ok = aj_bool(v, "ok", false), .text = aj_str(v, "text", ""), .cost_usd = -1 });
    else if (!strcmp(t, "error")) ev(s, c, (aa_ev){ .kind = AE_ERROR, .text = aj_str(v, "text", ""), .cost_usd = -1 });
    else ev(s, c, (aa_ev){ .kind = AE_RAW, .text = t, .cost_usd = -1 });
}
static void parse_claude(const aj *v, aa_ev_sink s, void *c) {
    const char *t = aj_str(v, "type", "");
    if (!strcmp(t, "system") && !strcmp(aj_str(v, "subtype", ""), "init"))
        ev(s, c, (aa_ev){ .kind = AE_SESSION, .id = aj_str(v, "session_id", ""), .model = aj_str(v, "model", NULL), .cost_usd = -1 });
    else if (!strcmp(t, "assistant")) {
        const aj *content = aj_get(aj_get(v, "message"), "content");
        for (const aj *b = content ? content->child : NULL; b; b = b->next) {
            const char *bt = aj_str(b, "type", "");
            if (!strcmp(bt, "text")) ev(s, c, (aa_ev){ .kind = AE_TEXT, .text = aj_str(b, "text", ""), .cost_usd = -1 });
            else if (!strcmp(bt, "tool_use")) ev(s, c, (aa_ev){ .kind = AE_TOOL, .id = aj_str(b, "id", ""), .op = aj_str(b, "name", ""), .ok = true, .cost_usd = -1 });
        }
    } else if (!strcmp(t, "result")) {
        const aj *u = aj_get(v, "usage");
        ev(s, c, (aa_ev){ .kind = AE_USAGE, .in_tokens = AJ_INT(long long, u, "input_tokens", 0), .out_tokens = AJ_INT(long long, u, "output_tokens", 0),
                          .cached_tokens = AJ_INT(long long, u, "cache_read_input_tokens", 0), .cost_usd = aj_num(v, "total_cost_usd", -1) });
        bool err = aj_bool(v, "is_error", false) || strcmp(aj_str(v, "subtype", "success"), "success");
        ev(s, c, (aa_ev){ .kind = AE_RESULT, .ok = !err, .text = aj_str(v, "result", aj_str(v, "subtype", "")), .cost_usd = -1 });
    } else if (!strcmp(t, "user")) { /* tool results echoed back; recorded as raw step detail */
        ev(s, c, (aa_ev){ .kind = AE_RAW, .text = "tool_result", .cost_usd = -1 });
    } else ev(s, c, (aa_ev){ .kind = AE_RAW, .text = t, .cost_usd = -1 });
}
static void parse_codex(const aj *v, aa_ev_sink s, void *c) {
    const char *t = aj_str(v, "type", "");
    if (!strcmp(t, "thread.started")) ev(s, c, (aa_ev){ .kind = AE_SESSION, .id = aj_str(v, "thread_id", ""), .cost_usd = -1 });
    else if (!strcmp(t, "item.completed")) {
        const aj *it = aj_get(v, "item");
        const char *it_t = aj_str(it, "type", "");
        if (!strcmp(it_t, "agent_message")) ev(s, c, (aa_ev){ .kind = AE_TEXT, .text = aj_str(it, "text", ""), .cost_usd = -1 });
        else if (!strcmp(it_t, "command_execution")) ev(s, c, (aa_ev){ .kind = AE_TOOL, .op = "exec", .detail = aj_str(it, "command", ""), .ok = aj_num(it, "exit_code", 1) == 0, .cost_usd = -1 });
        else if (!strcmp(it_t, "file_change")) ev(s, c, (aa_ev){ .kind = AE_TOOL, .op = "edit", .ok = true, .cost_usd = -1 });
        else ev(s, c, (aa_ev){ .kind = AE_RAW, .text = it_t, .cost_usd = -1 });
    } else if (!strcmp(t, "turn.completed")) {
        const aj *u = aj_get(v, "usage");
        ev(s, c, (aa_ev){ .kind = AE_USAGE, .in_tokens = AJ_INT(long long, u, "input_tokens", 0), .out_tokens = AJ_INT(long long, u, "output_tokens", 0), .cached_tokens = AJ_INT(long long, u, "cached_input_tokens", 0), .cost_usd = -1 });
        ev(s, c, (aa_ev){ .kind = AE_RESULT, .ok = true, .text = "", .cost_usd = -1 });
    } else if (!strcmp(t, "turn.failed") || !strcmp(t, "error")) {
        const char *m = aj_str(aj_get(v, "error"), "message", aj_str(v, "message", "failed"));
        bool rl = strstr(m, "rate limit") || strstr(m, "usage limit");
        ev(s, c, (aa_ev){ .kind = rl ? AE_RATE_LIMIT : AE_ERROR, .text = m, .cost_usd = -1 });
        if (!strcmp(t, "turn.failed")) ev(s, c, (aa_ev){ .kind = AE_RESULT, .ok = false, .text = m, .cost_usd = -1 });
    } else ev(s, c, (aa_ev){ .kind = AE_RAW, .text = t, .cost_usd = -1 });
}

void aa_parse_line(aa_protocol proto, const char *line, size_t n, aa_ev_sink sink, void *ctx) {
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
    if (!n) return;
    if (proto == AP_PTY) { aa_ev e = { .kind = AE_RAW, .text = "pty", .cost_usd = -1 }; sink(ctx, &e); return; }
    const char *err;
    aj *v = aj_parse(line, n, &err);
    if (!v || v->t != AJ_OBJ) {
        /* non-JSON chatter (warnings on stdout): kept as raw text, never treated as status */
        aa_buf b = {0}; aa_buf_put(&b, line, n);
        aa_ev e = { .kind = AE_RAW, .text = aa_buf_cstr(&b), .cost_usd = -1 };
        sink(ctx, &e); aa_buf_free(&b); aj_free(v);
        return;
    }
    if (proto == AP_FIXTURE) parse_fixture(v, sink, ctx);
    else if (proto == AP_CLAUDE_STREAM) parse_claude(v, sink, ctx);
    else if (proto == AP_CODEX_JSONL) parse_codex(v, sink, ctx);
    else { aa_ev e = { .kind = AE_RAW, .text = aj_str(v, "type", "acp"), .cost_usd = -1 }; sink(ctx, &e); }
    aj_free(v);
}

int aa_encode_input(aa_protocol proto, const char *kind, const char *id, bool allow, const char *text, aa_buf *out) {
    aa_jw w; jw_init(&w, out);
    if (proto == AP_FIXTURE) {
        jw_obj(&w); jw_kstr(&w, "type", kind);
        if (id) jw_kstr(&w, "id", id);
        if (!strcmp(kind, "permission_response")) { jw_kbool(&w, "allow", allow); jw_kstr(&w, "reason", text ? text : ""); }
        else jw_kstr(&w, "text", text ? text : "");
        jw_end_obj(&w); aa_buf_putc(out, '\n');
        return 0;
    }
    if (proto == AP_CLAUDE_STREAM && !strcmp(kind, "user")) {
        jw_obj(&w); jw_kstr(&w, "type", "user"); jw_key(&w, "message"); jw_obj(&w); jw_kstr(&w, "role", "user");
        jw_key(&w, "content"); jw_arr(&w); jw_obj(&w); jw_kstr(&w, "type", "text"); jw_kstr(&w, "text", text ? text : ""); jw_end_obj(&w); jw_end_arr(&w);
        jw_end_obj(&w); jw_end_obj(&w); aa_buf_putc(out, '\n');
        return 0;
    }
    if (proto == AP_PTY && !strcmp(kind, "raw")) { aa_buf_puts(out, text ? text : ""); return 0; } /* already-encoded keystrokes/paste */
    if (proto == AP_PTY && !strcmp(kind, "user")) { aa_buf_puts(out, text ? text : ""); aa_buf_putc(out, '\r'); return 0; }
    return -1; /* not supported by this protocol: caller reports it, never fakes it */
}
