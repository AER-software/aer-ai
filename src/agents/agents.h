/* Agent profiles and adapters (spec §3 adapters, §4 adapter baseline, F002/F016/F019).
 * An adapter turns a start request into an argv (no shell) and translates the agent's output
 * stream into normalized events. Capabilities are declared per profile; a capability that is not
 * declared is never faked (unknown CLI: no status, pricing, approval or resume claims). */
#ifndef AA_AGENTS_H
#define AA_AGENTS_H
#include "core/json.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum { AL_FULL, AL_CHAT, AL_TERMINAL, AL_CATALOG, AL_CUSTOM, AL_FIXTURE } aa_level;
typedef enum { AP_FIXTURE, AP_CLAUDE_STREAM, AP_CODEX_JSONL, AP_ACP, AP_PTY } aa_protocol;

enum { /* capability bits */
    AC_MODEL = 1, AC_EFFORT = 2, AC_APPROVAL = 4, AC_RESUME = 8, AC_FORK = 16, AC_STEER = 32,
    AC_QUESTIONS = 64, AC_USAGE = 128, AC_REMOTE = 256, AC_PLAN = 512, AC_STATUS = 1024,
};

typedef struct {
    const char *id, *name, *exe;   /* exe: command name looked up in trusted dirs */
    aa_level level;
    aa_protocol proto;
    unsigned caps;
    const char *version_flag;
    const char *install_hint, *login_hint;
    const char *evidence;          /* "documented" | "observed" | "inferred" */
} aa_profile;

const aa_profile *aa_profiles(size_t *n);
const aa_profile *aa_profile_find(const char *id_or_exe_or_alias);
const char *aa_level_name(aa_level l);
const char *aa_proto_name(aa_protocol p);

typedef enum { PS_READY, PS_MISSING, PS_BLOCKED_IN_CHECKOUT, PS_VERSION_FAILED, PS_STALE } aa_probe_state;
typedef struct {
    aa_probe_state st;
    char path[1024];
    char version[128];
    char fix[256];      /* distinct next step per failure (F002) */
} aa_probe;
/* Probes a profile: trusted-path lookup (never inside `checkout`), then `exe --version` with a
 * timeout. exe_override: user-chosen executable (absolute path). */
/* Forget cached version probes (explicit Rescan). */
void aa_probe_flush(void);
void aa_probe_profile(const aa_profile *p, const char *checkout, const char *exe_override, aa_probe *out);
const char *aa_probe_state_name(aa_probe_state s);

/* Permission modes (F019). */
typedef enum { AM_PLAN, AM_ASK, AM_AUTO, AM_FULL } aa_mode;
const char *aa_mode_name(aa_mode m);
int aa_mode_parse(const char *s);

typedef struct {
    const char *task;
    const char *model, *effort;
    aa_mode mode;
    const char *resume_id;     /* native resume */
    const char *fixture_scenario; /* fixture only */
    const char *const *fixture_extra; /* extra argv for fixture */
    const char *mcp_config;    /* path to MCP config for the approval bridge (claude) */
    bool project_config;       /* F029: the person trusted this project's agent config (hooks, MCP servers, settings) */
    const char *const *add_dirs; /* F050 linked folders: extra directories the agent may reach (NULL-terminated) */
    const char *deny_tools;    /* F029: comma list of tools this session may not use (claude) */
} aa_start;

typedef struct { char **v; size_t n, cap; } aa_strv;
void aa_strv_push(aa_strv *s, const char *x);
void aa_strv_free(aa_strv *s);

/* Builds argv (argv[0] = resolved exe). Returns 0, or -1 with *why when the mode cannot be
 * honoured safely (fail closed, F019). */
int aa_build_argv(const aa_profile *p, const char *exe, const aa_start *st, aa_strv *argv, const char **why);
int aa_build_terminal_argv(const aa_profile *p, const char *exe, const aa_start *st, aa_strv *a, const char **why); /* F017 */

/* Normalized agent events. */
typedef enum { AE_SESSION, AE_TEXT, AE_TOOL, AE_PERMISSION, AE_QUESTION, AE_USAGE, AE_RESULT, AE_ERROR, AE_RATE_LIMIT, AE_RAW } aa_ev_kind;
typedef struct {
    aa_ev_kind kind;
    const char *id, *text, *op, *detail, *model;
    const aj *argv, *choices;  /* borrowed from the parsed line */
    bool ok;
    long long in_tokens, out_tokens, cached_tokens;
    double cost_usd;           /* < 0 unknown */
} aa_ev;
typedef void (*aa_ev_sink)(void *ctx, const aa_ev *e);
/* F031: an agent error that is a usage/rate limit (1, *reset_ms = when it lifts, 0 if not said)
 * or an expired/missing sign-in (2); 0 otherwise. Message patterns are inferred, not documented. */
int aa_limit_classify(const char *msg, int64_t now_ms, int64_t *reset_ms);
/* Feeds one complete output line. Unknown lines become AE_RAW (never dropped silently). */
void aa_parse_line(aa_protocol proto, const char *line, size_t n, aa_ev_sink sink, void *ctx);
/* Encodes host->agent control into stdin bytes. kind: "user" | "permission_response" | "answer". */
int aa_encode_input(aa_protocol proto, const char *kind, const char *id, bool allow, const char *text, aa_buf *out);
#endif
