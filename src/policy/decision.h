/* Decisions and grants (spec §3 Security model, §5 Correctness). A decision moves from PENDING to
 * exactly one terminal outcome in one call. It is bound to the canonical operation, host,
 * principal, project, checkout generation and argument digest; aa_dec_use rechecks all of them
 * and consumes an allow-once decision exactly once locally. Pure: time is passed in. */
#ifndef AA_DECISION_H
#define AA_DECISION_H
#include <stdint.h>
#include <stdbool.h>
#include "core/json.h"

typedef enum { AD_PENDING, AD_ALLOWED, AD_DENIED, AD_EXPIRED, AD_CANCELLED, AD_REVOKED, AD_USED } aa_dec_state;
typedef enum {
    AD_OK = 0, AD_E_STALE = 1,      /* revision or generation no longer current */
    AD_E_RESOLVED = 2,              /* someone else already decided */
    AD_E_EXPIRED = 3, AD_E_MISMATCH = 4, AD_E_NOT_ALLOWED = 5, AD_E_ARG = 6,
    AD_E_PERSIST_DESTRUCTIVE = 7    /* a reusable grant was requested for a destructive action */
} aa_dec_err;

#define AA_DIGEST_HEX 65
typedef struct {
    char id[40];
    char op[128];          /* canonical operation, e.g. "exec:npm test" or "write:src/a.c" */
    char host[64], principal[64], project[256];
    uint64_t checkout_gen;
    char digest[AA_DIGEST_HEX]; /* SHA-256 hex of the canonical argument vector */
    int64_t created_ms, expires_ms;
    uint32_t revision;     /* bumped on every state change */
    aa_dec_state st;
    bool destructive;
    char resolver[64];     /* client that resolved it */
    char reason[256];
} aa_decision;

#define AA_DEFAULT_DECISION_TTL_MS (60LL * 60 * 1000) /* one hour, then deny (F020) */

void aa_dec_init(aa_decision *d, const char *id, const char *op, const char *host, const char *principal,
                 const char *project, uint64_t gen, const char *digest, int64_t now, int64_t ttl_ms, bool destructive);
/* Resolve a pending decision. expected_revision must equal d->revision (fencing). Outcome is
 * AD_ALLOWED or AD_DENIED. Expiry is evaluated first: a late answer gets AD_E_EXPIRED and the
 * decision becomes DENIED-by-expiry (AD_EXPIRED). */
aa_dec_err aa_dec_resolve(aa_decision *d, aa_dec_state outcome, uint32_t expected_revision,
                          const char *client, const char *reason, int64_t now);
aa_dec_err aa_dec_cancel(aa_decision *d, int64_t now);
/* Called right before executing. Verifies the binding and consumes the allow-once decision. */
aa_dec_err aa_dec_use(aa_decision *d, const char *op, const char *host, const char *principal,
                      const char *project, uint64_t gen, const char *digest, int64_t now);
/* Expire if due. Returns true if it changed state. */
bool aa_dec_tick(aa_decision *d, int64_t now);
const char *aa_dec_state_name(aa_dec_state s);
const char *aa_dec_err_name(aa_dec_err e);

/* Reusable grants: scope is the intersection of parent, task, host and org scopes. */
typedef struct {
    char op_prefix[128];  /* "" = none; prefix on the canonical op, ending at a token boundary */
    char host[64];        /* "" = any */
    char principal[64];   /* "" = any */
    char project[256];    /* "" = any */
    int64_t expires_ms;   /* 0 = never */
    bool revoked;
} aa_grant;
/* destructive: the caller's aa_op_destructive verdict for this exact argv; grants never cover it */
bool aa_grant_covers(const aa_grant *g, const char *op, const char *host, const char *principal,
                     const char *project, bool destructive, int64_t now);
/* Intersect a and b into out. Returns false if the intersection is empty. */
bool aa_grant_intersect(const aa_grant *a, const aa_grant *b, aa_grant *out);
/* Creates a reusable grant from an allowed decision; refuses destructive operations. */
aa_dec_err aa_grant_from(const aa_decision *d, const char *op_prefix, int64_t expires_ms, aa_grant *out);
/* Fail-closed: true unless argv is on a small allowlist of known non-destructive commands
 * (test runners, builds, read-only git). Only allowlisted operations may get reusable grants. */
bool aa_op_destructive(const char *const *argv);

/* What a person must see before allowing a pending decision (an inbox entry): the exact argv,
 * shell-quoted so argument boundaries are visible, else the canonical op target. Writes
 * "kind\ttarget". Returns false if that is not the complete request (the host truncated the op),
 * in which case no one-click allow may be offered. The agent's free-text detail is never used. */
bool aa_dec_shown_request(const aj *inbox_entry, aa_buf *out);
#endif
