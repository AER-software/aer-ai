/* Schedule specs: five-field cron, "every N minutes|hours|days", "in N minutes", "at HH:MM",
 * "every day|weekday|weekend|monday.. at HH:MM[, HH:MM]", "tomorrow at HH:MM", epoch ms.
 * Next-fire computation in a named IANA zone. DST policy (documented in docs/scheduling.md):
 * a wall time that does not exist (spring-forward gap) is skipped; a repeated wall time
 * (fall-back) fires once, at its first occurrence. Ambiguous phrases are rejected with a
 * question rather than guessed. */
#ifndef AA_CRON_H
#define AA_CRON_H
#include <stdint.h>
#include <stdbool.h>

typedef enum { AA_SPEC_CRON, AA_SPEC_INTERVAL, AA_SPEC_ONCE } aa_spec_kind;
typedef struct {
    aa_spec_kind kind;
    uint64_t min;    /* bit m: minute m allowed (0..59) */
    uint32_t hour;   /* bits 0..23 */
    uint32_t dom;    /* bits 1..31 */
    uint16_t mon;    /* bits 1..12 */
    uint8_t dow;     /* bits 0..6, Sunday = 0 */
    bool dom_star, dow_star;
    int64_t interval_ms, anchor_ms; /* INTERVAL: fires at anchor + k*interval */
    int64_t once_ms;                /* ONCE */
    char text[96];                  /* canonical description */
} aa_spec;

/* now_ms anchors relative phrases. Returns 0, or -1 with *err (a user-facing question). */
int aa_spec_parse(const char *in, int64_t now_ms, const char *zone, aa_spec *out, const char **err);
/* Next fire strictly after after_ms; returns -1 when none (one-shot past, or no match in 5y). */
int64_t aa_spec_next(const aa_spec *sp, int64_t after_ms, const char *zone);
/* Formats ms as "YYYY-MM-DD HH:MM TZ" in zone. */
void aa_fmt_time(int64_t ms, const char *zone, char *out, int n);
bool aa_zone_valid(const char *zone);
#endif
