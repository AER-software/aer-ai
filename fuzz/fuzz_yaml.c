/* orca.yaml subset parser (repository-controlled input): no crash/UB; a result is an object whose
 * serialization parses as JSON; an error always comes with a message. */
#include "core/yaml_min.h"
#include <stdint.h>
#include <stdlib.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    char err[200];
    aj *v = aa_yaml_parse((const char *)d, n, err, sizeof err);
    if (!v) { if (n <= AA_YAML_MAX && !err[0]) abort(); return 0; }
    if (v->t != AJ_OBJ) abort();
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b); jw_value(&w, v);
    const char *e; aj *v2 = aj_parse(b.p, b.n, &e); if (!v2) abort();
    aj_free(v2); aa_buf_free(&b); aj_free(v);
    return 0;
}
