/* What a person approves: the canonical request text from an (agent-influenced) inbox entry. */
#include "policy/decision.h"
#include "core/json.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    const char *e; aj *v = aj_parse((const char *)d, n, &e);
    if (!v) return 0;
    aa_buf b = { 0 };
    bool whole = aa_dec_shown_request(v, &b);
    if (whole && b.p && memchr(b.p, 0, b.n)) abort(); /* a NUL could hide the rest of the command */
    aa_buf_free(&b); aj_free(v);
    return 0;
}
