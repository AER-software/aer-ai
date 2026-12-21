#include "decision.h"
#include "core/json.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

static const char *nz(const char *s) { return s ? s : ""; }
#define CPY(dst, src) snprintf((dst), sizeof(dst), "%s", nz(src))

void aa_dec_init(aa_decision *d, const char *id, const char *op, const char *host, const char *principal,
                 const char *project, uint64_t gen, const char *digest, int64_t now, int64_t ttl, bool destructive) {
    memset(d, 0, sizeof *d);
    CPY(d->id, id); CPY(d->op, op); CPY(d->host, host); CPY(d->principal, principal);
    CPY(d->project, project); CPY(d->digest, digest);
    d->checkout_gen = gen; d->created_ms = now;
    d->expires_ms = now + (ttl > 0 ? ttl : AA_DEFAULT_DECISION_TTL_MS);
    d->st = AD_PENDING; d->revision = 1; d->destructive = destructive;
}
bool aa_dec_tick(aa_decision *d, int64_t now) {
    if (d->st == AD_PENDING && now >= d->expires_ms) {
        d->st = AD_EXPIRED; d->revision++; CPY(d->reason, "timed out: denied"); return true;
    }
    return false;
}
aa_dec_err aa_dec_resolve(aa_decision *d, aa_dec_state outcome, uint32_t rev, const char *client, const char *reason, int64_t now) {
    if (outcome != AD_ALLOWED && outcome != AD_DENIED) return AD_E_ARG;
    if (aa_dec_tick(d, now)) return AD_E_EXPIRED;
    if (d->st == AD_EXPIRED) return AD_E_EXPIRED;
    if (d->st != AD_PENDING) return AD_E_RESOLVED;
    if (rev != d->revision) return AD_E_STALE;
    d->st = outcome; d->revision++;
    CPY(d->resolver, client); CPY(d->reason, reason);
    return AD_OK;
}
aa_dec_err aa_dec_cancel(aa_decision *d, int64_t now) {
    (void)now;
    if (d->st != AD_PENDING && d->st != AD_ALLOWED) return AD_E_RESOLVED;
    d->st = AD_CANCELLED; d->revision++;
    return AD_OK;
}
aa_dec_err aa_dec_use(aa_decision *d, const char *op, const char *host, const char *principal,
                      const char *project, uint64_t gen, const char *digest, int64_t now) {
    if (d->st != AD_ALLOWED) return d->st == AD_PENDING && now >= d->expires_ms ? AD_E_EXPIRED : AD_E_NOT_ALLOWED;
    if (strcmp(d->op, op) || strcmp(d->host, host) || strcmp(d->principal, principal) ||
        strcmp(d->project, project) || strcmp(d->digest, digest)) return AD_E_MISMATCH;
    if (gen != d->checkout_gen) return AD_E_STALE;
    d->st = AD_USED; d->revision++;
    return AD_OK;
}
const char *aa_dec_state_name(aa_dec_state s) {
    static const char *n[] = { "pending", "allowed", "denied", "expired", "cancelled", "revoked", "used" };
    return (unsigned)s < 7 ? n[s] : "invalid";
}
const char *aa_dec_err_name(aa_dec_err e) {
    static const char *n[] = { "ok", "stale", "already_resolved", "expired", "binding_mismatch", "not_allowed", "invalid_argument", "persistent_grant_refused_destructive" };
    return (unsigned)e < 8 ? n[e] : "invalid";
}

static bool prefix_at_boundary(const char *op, const char *prefix) {
    size_t n = strlen(prefix);
    if (strncmp(op, prefix, n)) return false;
    /* "exec:npm" covers "exec:npm test" but not "exec:npmx" */
    return op[n] == 0 || op[n] == ' ' || op[n] == ':' || prefix[n - 1] == ' ' || prefix[n - 1] == ':';
}
bool aa_grant_covers(const aa_grant *g, const char *op, const char *host, const char *principal,
                     const char *project, bool destructive, int64_t now) {
    if (destructive || g->revoked || !g->op_prefix[0]) return false;
    if (g->expires_ms && now >= g->expires_ms) return false;
    if (!prefix_at_boundary(op, g->op_prefix)) return false;
    if (g->host[0] && strcmp(g->host, host)) return false;
    if (g->principal[0] && strcmp(g->principal, principal)) return false;
    if (g->project[0] && strcmp(g->project, project)) return false;
    return true;
}
static bool meet(const char *a, const char *b, char *out, size_t n) { /* "" = any */
    if (!a[0]) { snprintf(out, n, "%s", b); return true; }
    if (!b[0] || !strcmp(a, b)) { snprintf(out, n, "%s", a); return true; }
    return false;
}
bool aa_grant_intersect(const aa_grant *a, const aa_grant *b, aa_grant *o) {
    memset(o, 0, sizeof *o);
    if (a->revoked || b->revoked) return false;
    /* op prefixes: the longer one must extend the shorter one */
    const char *la = a->op_prefix, *lb = b->op_prefix;
    if (!la[0] || !lb[0]) return false;
    if (prefix_at_boundary(la, lb)) CPY(o->op_prefix, la);
    else if (prefix_at_boundary(lb, la)) CPY(o->op_prefix, lb);
    else return false;
    if (!meet(a->host, b->host, o->host, sizeof o->host)) return false;
    if (!meet(a->principal, b->principal, o->principal, sizeof o->principal)) return false;
    if (!meet(a->project, b->project, o->project, sizeof o->project)) return false;
    o->expires_ms = !a->expires_ms ? b->expires_ms : !b->expires_ms ? a->expires_ms : a->expires_ms < b->expires_ms ? a->expires_ms : b->expires_ms;
    return true;
}
aa_dec_err aa_grant_from(const aa_decision *d, const char *prefix, int64_t exp, aa_grant *out) {
    if (d->destructive) return AD_E_PERSIST_DESTRUCTIVE;
    if (d->st != AD_ALLOWED && d->st != AD_USED) return AD_E_NOT_ALLOWED;
    if (!prefix || !prefix[0] || !prefix_at_boundary(d->op, prefix)) return AD_E_ARG; /* may only narrow */
    memset(out, 0, sizeof *out);
    CPY(out->op_prefix, prefix); CPY(out->host, d->host); CPY(out->principal, d->principal); CPY(out->project, d->project);
    out->expires_ms = exp;
    return AD_OK;
}

/* Allowlist (fail closed). Launchers (env, sudo, sh -c, xargs, ...) are not on it, so wrapped
 * commands are always treated as destructive. Names compare case-insensitively (APFS default). */
static bool in(const char *s, const char *const *list) { for (; *list; list++) if (!strcasecmp(s, *list)) return true; return false; }
/* Only exact, vetted forms qualify. Anything with options that can load code (git -c, rg --pre,
 * make -f/--eval/VAR=, npm run ...) is "destructive" for grant purposes: it can still be allowed
 * once, but never by a reusable grant. */
static bool plain_word(const char *a) { /* target/path-like, not an option or assignment */
    if (!*a || *a == '-') return false;
    for (const char *p = a; *p; p++) if (!(isalnum((unsigned char)*p) || strchr("_./+@", *p))) return false;
    return true;
}
static bool short_flags(const char *a, const char *ok) { /* "-la" style with letters from ok */
    if (a[0] != '-' || a[1] == '-' || !a[1]) return false;
    for (const char *p = a + 1; *p; p++) if (!strchr(ok, *p)) return false;
    return true;
}
bool aa_op_destructive(const char *const *argv) {
    if (!argv || !argv[0]) return true;
    const char *p = strrchr(argv[0], '/');
    const char *cmd = p ? p + 1 : argv[0];
    static const struct { const char *cmd, *flags; } ro[] = {
        { "ls", "1aAlhRtSr" }, { "cat", "n" }, { "pwd", "" }, { "echo", "n" }, { "head", "n" }, { "tail", "n" },
        { "wc", "lwc" }, { "grep", "inrlvwcE" }, { "true", "" }, { "false", "" }, { "stat", "" }, { "diff", "uq" },
    };
    for (size_t k = 0; k < sizeof ro / sizeof *ro; k++) {
        if (strcmp(cmd, ro[k].cmd)) continue;
        for (int i = 1; argv[i]; i++) if (argv[i][0] == '-' && !short_flags(argv[i], ro[k].flags)) return true;
        return false;
    }
    if (!strcmp(cmd, "make") || !strcmp(cmd, "ctest")) { /* targets only */
        for (int i = 1; argv[i]; i++) {
            if (!plain_word(argv[i])) return true;
            if (!strcmp(argv[i], "clean") || !strcmp(argv[i], "install") || !strcmp(argv[i], "uninstall") || !strcmp(argv[i], "distclean")) return true;
        }
        return false;
    }
    static const char *const pm[] = { "npm", "pnpm", "yarn", "bun", "cargo", "go", NULL };
    static const char *const pm_sub[] = { "test", "build", "check", "lint", "vet", NULL };
    for (int k = 0; pm[k]; k++) {
        if (strcmp(cmd, pm[k])) continue;
        if (!argv[1] || !in(argv[1], pm_sub)) return true;
        for (int i = 2; argv[i]; i++) if (!plain_word(argv[i])) return true;
        return false;
    }
    /* git is never grantable: repository config and attributes (written by agents) can make any
     * subcommand run code via pagers, textconv, filters or fsmonitor. Approve git per use. */
    return true;
}

static void shq(aa_buf *b, const char *a) {
    bool plain = *a != 0;
    for (const char *p = a; *p; p++) if (!(isalnum((unsigned char)*p) || strchr("-_./=:,+@%", *p))) plain = false;
    if (plain) { aa_buf_puts(b, a); return; }
    aa_buf_putc(b, '\'');
    for (const char *p = a; *p; p++) { if (*p == '\'') aa_buf_puts(b, "'\\''"); else aa_buf_putc(b, *p); }
    aa_buf_putc(b, '\'');
}
bool aa_dec_shown_request(const aj *d, aa_buf *out) {
    const char *op = aj_str(d, "op", ""), *c = strchr(op, ':');
    aa_buf_put(out, op, c ? (size_t)(c - op) : strlen(op));
    aa_buf_putc(out, '\t');
    const aj *argv = aj_get(d, "argv");
    if (argv && argv->t == AJ_ARR && argv->len) {
        bool first = true;
        for (const aj *a = argv->child; a; a = a->next) {
            if (a->t != AJ_STR || strlen(a->s) != a->sn) return false; /* non-string or embedded NUL: cannot be shown faithfully */
            if (!first) aa_buf_putc(out, ' ');
            shq(out, a->s); first = false;
        }
        return true;
    }
    if (!c) return strlen(op) < sizeof ((aa_decision *)0)->op - 1;
    aa_buf_puts(out, c + 1);
    return strlen(op) < sizeof ((aa_decision *)0)->op - 1; /* at the cap the host may have cut it */
}
