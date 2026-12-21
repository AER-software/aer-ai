/* JSON parser: no crash/UB on any input; a parsed value re-serializes to JSON that parses to the same text. */
#include "core/json.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    const char *e; aj *v = aj_parse((const char *)d, n, &e);
    if (!v) return 0;
    aa_buf b = { 0 }; aa_jw w; jw_init(&w, &b); jw_value(&w, v);
    aj *v2 = aj_parse(b.p, b.n, &e);
    if (!v2) abort(); /* our own output must parse */
    aa_buf b2 = { 0 }; aa_jw w2; jw_init(&w2, &b2); jw_value(&w2, v2);
    if (b.n != b2.n || memcmp(b.p, b2.p, b.n)) abort(); /* serialization is a fixed point */
    aa_buf_free(&b); aa_buf_free(&b2); aj_free(v); aj_free(v2);
    return 0;
}
