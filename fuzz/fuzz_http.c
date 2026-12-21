/* Remote endpoint: request framing and the full handler (auth, routing, forms, JSON) against a real host. */
#include "remote/remote.h"
#include "host/host.h"
#include "core/json.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
static aa_host *H;
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    if (!H) {
        char t[] = "/tmp/aafz.XXXXXX"; const char *e;
        aa_host_opts o = { .durable = false, .fixture_only = true };
        H = aa_host_open(mkdtemp(t), &o, &e);
        if (!H) abort();
    }
    long L = aa_http_complete((const char *)d, n);
    if (L > (long)n) abort(); /* a complete request never claims more than it has */
    if (L <= 0) return 0;
    aa_buf resp = { 0 }; aa_remote_call rc; memset(&rc, 0, sizeof rc);
    int r = aa_remote_handle(H, (const char *)d, (size_t)L, &resp, &rc);
    if (r == 0 && (resp.n < 12 || memcmp(resp.p, "HTTP/1.1 ", 9))) abort(); /* always a framed response */
    aj_free(rc.args); aa_buf_free(&resp);
    return 0;
}
