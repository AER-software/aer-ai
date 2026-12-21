/* Remote companion endpoint (F098, F099, F102): HTTP/1.1 inside the host's server loop.
 * Transport: loopback by default. A non-loopback listener is accepted only on a Tailscale
 * address (WireGuard-encrypted) unless the user passes --allow-lan explicitly. aer ai adds no
 * cryptography of its own: tokens are random bytes from the OS, stored only as SHA-256 digests.
 * Authorization: every call runs through aa_host_call with a device principal; device scopes
 * (read, respond, work) gate which commands a device may run; host and device management stay local. */
#ifndef AA_REMOTE_H
#define AA_REMOTE_H
#include "host/host.h"
#include "core/json.h"
#include <stdbool.h>
#include <stddef.h>

/* Opens a TCP listener for "ADDR:PORT" (IPv4 or [IPv6]:PORT). <0 with a reason in err. */
int aa_remote_listen(const char *addr, bool allow_lan, char *err, size_t n);
/* 0 = need more bytes, >0 = length of one complete request, <0 = malformed or too large */
long aa_http_complete(const char *p, size_t n);

/* A call deferred by the host (long-poll): the server retries it like a socket call. */
typedef struct { char cmd[64]; aj *args; char device[48], kind[8]; } aa_remote_call;
/* Handles one complete request. Returns 0 with a full HTTP response in resp, or AA_RC_PENDING
 * with *call filled (the server replies later through aa_http_json). */
int aa_remote_handle(aa_host *h, const char *req, size_t n, aa_buf *resp, aa_remote_call *call);
void aa_http_json(aa_buf *resp, int status, const char *json, size_t n);

/* Pairing codes (in memory, single use, 10 minutes). scopes: comma list of read,respond,work. */
int aa_remote_new_code(aa_host *h, const char *name, const char *scopes, char code[16]);
bool aa_remote_scopes_valid(const char *scopes);
const char *aa_remote_addr(void); /* "" when not listening */
/* The transport policy shared by host and clients: loopback or Tailscale (encrypted) only. */
struct sockaddr;
bool aa_remote_private_addr(const struct sockaddr *sa, bool *loopback);
#endif
