/* Append-only journal + checkpoint. Each record is acknowledged only after it is durable
 * (fsync; F_FULLFSYNC on Darwin). Recovery = latest valid checkpoint + valid suffix; a torn or
 * corrupt tail is quarantined to journal.corrupt.<seq>, never silently deleted. */
#ifndef AA_JOURNAL_H
#define AA_JOURNAL_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define AA_JOURNAL_MAX_RECORD (16u << 20) /* 16 MiB per record */

typedef struct aa_journal aa_journal;
typedef int (*aa_journal_cb)(void *ctx, uint64_t seq, const char *payload, size_t n);

/* Opens or creates dir/journal.aaj. Returns NULL and sets *err on failure. durable=false skips
 * fsync (tests/benchmarks only; never the default). */
aa_journal *aa_journal_open(const char *dir, bool durable, const char **err);
void aa_journal_close(aa_journal *j);
/* Replays checkpoint (if any, delivered with seq = checkpoint seq and is_snapshot set via
 * snap_cb) then every valid record after it. Truncates and quarantines an invalid tail. */
int aa_journal_replay(aa_journal *j, aa_journal_cb snap_cb, aa_journal_cb rec_cb, void *ctx);
int aa_journal_append(aa_journal *j, const char *payload, size_t n, uint64_t *seq_out);
/* Atomically writes a checkpoint covering everything up to and including last seq, then
 * starts a fresh journal segment. */
int aa_journal_checkpoint(aa_journal *j, const char *snapshot, size_t n);
uint64_t aa_journal_last_seq(const aa_journal *j);
uint64_t aa_journal_quarantined(const aa_journal *j); /* bytes quarantined at last replay */
uint32_t aa_crc32(const void *p, size_t n);

/* Torn-write injection for recovery tests: stop the next append after `bytes` bytes. */
void aa_journal_inject_tear(aa_journal *j, long bytes);
/* Group commit: while deferred, appends are written but not synced; aa_journal_sync makes them
 * durable. Nothing appended while deferred may be acknowledged to a client before the sync. */
void aa_journal_defer(aa_journal *j, bool on);
int aa_journal_sync(aa_journal *j);
bool aa_journal_pending(const aa_journal *j); /* appended but not yet synced */
#endif
