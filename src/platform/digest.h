/* SHA-256 from the platform crypto library (CommonCrypto on Apple, OpenSSL libcrypto elsewhere).
 * No custom cryptography. */
#ifndef AA_DIGEST_H
#define AA_DIGEST_H
#include <stddef.h>
void aa_sha256_hex(const void *p, size_t n, char out[65]);
/* Cryptographically secure random bytes from the OS. Returns 0 on success. */
int aa_random(void *p, size_t n);
/* HMAC-SHA256 hex (webhook signature verification). */
void aa_hmac_sha256_hex(const void *key, size_t kn, const void *msg, size_t mn, char out[65]);
/* Constant-time comparison of equal-length strings. */
int aa_ct_equal(const char *a, const char *b);
#endif
