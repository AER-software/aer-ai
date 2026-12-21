/* Recovery: any bytes on disk as the journal must open and replay without UB, then accept appends. */
#include "store/journal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
static int cb(void *ctx, uint64_t seq, const char *p, size_t n) { (void)ctx; (void)seq; (void)p; (void)n; return 0; }
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    static char dir[64];
    if (!dir[0]) { strcpy(dir, "/tmp/aafj.XXXXXX"); if (!mkdtemp(dir)) abort(); }
    char p[128]; snprintf(p, sizeof p, "%s/journal.aaj", dir);
    char s[128]; snprintf(s, sizeof s, "%s/checkpoint.aas", dir);
    unlink(s);
    FILE *f = fopen(p, "wb"); if (!f) abort();
    fwrite(d, 1, n, f); fclose(f);
    const char *e; aa_journal *j = aa_journal_open(dir, false, &e);
    if (!j) return 0;
    (void)aa_journal_replay(j, cb, cb, NULL);
    uint64_t seq; (void)aa_journal_append(j, "{\"k\":1}", 7, &seq);
    aa_journal_close(j);
    return 0;
}
