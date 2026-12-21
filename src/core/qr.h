/* QR Code Model 2 encoder: byte mode, error correction level M, versions 1–6 (up to 106 bytes).
 * Enough for pairing links. Algorithm per ISO/IEC 18004; no third-party code. */
#ifndef AA_QR_H
#define AA_QR_H
#include <stdbool.h>
#include <stddef.h>
#define AA_QR_MAX 41 /* version 6: 17 + 4*6 */
typedef struct { int size; unsigned char m[AA_QR_MAX][AA_QR_MAX]; /* 1 = dark, [y][x] */ } aa_qr;
/* false if the text does not fit in version 6-M */
bool aa_qr_encode(const char *text, size_t n, aa_qr *out);
#endif
