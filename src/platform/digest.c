#include "digest.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
void aa_sha256_hex(const void *p, size_t n, char out[65]) {
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(p, (CC_LONG)n, d);
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}
int aa_random(void *p, size_t n) { arc4random_buf(p, n); return 0; }
void aa_hmac_sha256_hex(const void *k, size_t kn, const void *m, size_t mn, char out[65]) {
    unsigned char d[32]; CCHmac(kCCHmacAlgSHA256, k, kn, m, mn, d);
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}
#else
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <sys/random.h>
void aa_sha256_hex(const void *p, size_t n, char out[65]) {
    unsigned char d[32]; unsigned int len = 0;
    EVP_Digest(p, n, d, &len, EVP_sha256(), NULL);
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}
void aa_hmac_sha256_hex(const void *k, size_t kn, const void *m, size_t mn, char out[65]) {
    unsigned char d[32]; unsigned int len = 0;
    HMAC(EVP_sha256(), k, (int)kn, m, mn, d, &len);
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}
int aa_random(void *p, size_t n) {
    unsigned char *c = p;
    while (n) { ssize_t k = getrandom(c, n, 0); if (k <= 0) return -1; c += k; n -= (size_t)k; }
    return 0;
}
#endif
#include <string.h>
int aa_ct_equal(const char *a, const char *b) {
    size_t n = strlen(a);
    if (n != strlen(b)) return 0;
    unsigned char d = 0;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}
