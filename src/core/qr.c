#include "core/qr.h"
#include <stdlib.h>
#include <string.h>

static const int ecc_per_block[7] = { 0, 10, 16, 26, 18, 24, 16 }; /* level M */
static const int num_blocks[7] = { 0, 1, 1, 1, 2, 2, 4 };

static int raw_modules(int v) {
    int r = (16 * v + 128) * v + 64;
    if (v >= 2) { int na = v / 7 + 2; r -= (25 * na - 10) * na - 55; }
    return r;
}
static unsigned char gf_mul(unsigned char x, unsigned char y) {
    int z = 0;
    for (int i = 7; i >= 0; i--) { z = (z << 1) ^ ((z >> 7) * 0x11D); z ^= ((y >> i) & 1) * x; }
    return (unsigned char)z;
}
static void rs(const unsigned char *d, int n, int deg, unsigned char *out) {
    unsigned char div[32] = { 0 }, root = 1;
    div[deg - 1] = 1;
    for (int i = 0; i < deg; i++) {
        for (int j = 0; j < deg; j++) { div[j] = gf_mul(div[j], root); if (j + 1 < deg) div[j] ^= div[j + 1]; }
        root = gf_mul(root, 2);
    }
    memset(out, 0, (size_t)deg);
    for (int k = 0; k < n; k++) {
        unsigned char f = d[k] ^ out[0];
        memmove(out, out + 1, (size_t)deg - 1); out[deg - 1] = 0;
        for (int i = 0; i < deg; i++) out[i] ^= gf_mul(div[i], f);
    }
}

typedef struct { aa_qr *q; unsigned char fn[AA_QR_MAX][AA_QR_MAX]; } ctx;
static void setf(ctx *c, int x, int y, int dark) { c->q->m[y][x] = (unsigned char)dark; c->fn[y][x] = 1; }
static void finder(ctx *c, int cx, int cy) {
    for (int dy = -4; dy <= 4; dy++) for (int dx = -4; dx <= 4; dx++) {
        int x = cx + dx, y = cy + dy, d = dx < 0 ? -dx : dx, e = dy < 0 ? -dy : dy, m = d > e ? d : e;
        if (x >= 0 && y >= 0 && x < c->q->size && y < c->q->size) setf(c, x, y, m != 2 && m != 4);
    }
}
static void format(ctx *c, int mask) {
    int data = (0 << 3) | mask, rem = data; /* level M = 00 */
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = ((data << 10) | rem) ^ 0x5412, s = c->q->size;
#define B(i) ((bits >> (i)) & 1)
    for (int i = 0; i <= 5; i++) setf(c, 8, i, B(i));
    setf(c, 8, 7, B(6)); setf(c, 8, 8, B(7)); setf(c, 7, 8, B(8));
    for (int i = 9; i < 15; i++) setf(c, 14 - i, 8, B(i));
    for (int i = 0; i < 8; i++) setf(c, s - 1 - i, 8, B(i));
    for (int i = 8; i < 15; i++) setf(c, 8, s - 15 + i, B(i));
#undef B
    setf(c, 8, s - 8, 1);
}
static bool masked(int k, int x, int y) {
    switch (k) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}
/* shortcut: penalty rules 1, 2 and 4 only (no finder-lookalike rule 3); any mask decodes, this only picks a good one */
static long penalty(const aa_qr *q) {
    long p = 0; int s = q->size, dark = 0;
    for (int a = 0; a < s; a++) for (int dir = 0; dir < 2; dir++) {
        int run = 1;
        for (int b = 1; b < s; b++) {
            int cur = dir ? q->m[b][a] : q->m[a][b], prev = dir ? q->m[b - 1][a] : q->m[a][b - 1];
            if (cur == prev) { run++; if (run == 5) p += 3; else if (run > 5) p++; } else run = 1;
        }
    }
    for (int y = 0; y + 1 < s; y++) for (int x = 0; x + 1 < s; x++) {
        int v = q->m[y][x];
        if (v == q->m[y][x + 1] && v == q->m[y + 1][x] && v == q->m[y + 1][x + 1]) p += 3;
    }
    for (int y = 0; y < s; y++) for (int x = 0; x < s; x++) dark += q->m[y][x];
    int total = s * s, k = (abs(dark * 20 - total * 10) + total - 1) / total - 1;
    return p + (k > 0 ? k : 0) * 10;
}

bool aa_qr_encode(const char *text, size_t n, aa_qr *out) {
    int v = 1;
    for (; v <= 6; v++) {
        int cap = raw_modules(v) / 8 - ecc_per_block[v] * num_blocks[v];
        if ((int)n + 2 <= cap) break; /* 4 mode + 8 count bits + data, rounded up */
    }
    if (v > 6) return false;
    int raw = raw_modules(v) / 8, nb = num_blocks[v], ecl = ecc_per_block[v], cap = raw - ecl * nb;
    unsigned char data[160] = { 0 }; int bit = 0;
#define PUT(val, len) for (int _i = (len) - 1; _i >= 0; _i--, bit++) data[bit >> 3] |= (unsigned char)((((val) >> _i) & 1) << (7 - (bit & 7)))
    PUT(4, 4); PUT((int)n, 8);
    for (size_t i = 0; i < n; i++) PUT((unsigned char)text[i], 8);
    int term = cap * 8 - bit; if (term > 4) term = 4;
    bit += term; bit = (bit + 7) & ~7;
    for (int pad = 0xEC; bit < cap * 8; pad ^= 0xEC ^ 0x11) PUT(pad, 8);
#undef PUT
    /* blocks + interleave */
    unsigned char all[200]; int na = 0;
    int nshort = nb - raw % nb, slen = raw / nb;
    unsigned char blk[8][120]; int off = 0;
    for (int i = 0; i < nb; i++) {
        int dl = slen - ecl + (i < nshort ? 0 : 1);
        memset(blk[i], 0, sizeof blk[i]);
        memcpy(blk[i], data + off, (size_t)dl); off += dl;
        rs(blk[i], dl, ecl, blk[i] + slen + 1 - ecl);
    }
    for (int i = 0; i <= slen; i++) for (int j = 0; j < nb; j++)
        if (i != slen - ecl || j >= nshort) all[na++] = blk[j][i];

    ctx c; memset(&c, 0, sizeof c); memset(out, 0, sizeof *out);
    c.q = out; out->size = 17 + 4 * v;
    int s = out->size;
    for (int i = 0; i < s; i++) { setf(&c, 6, i, i % 2 == 0); setf(&c, i, 6, i % 2 == 0); }
    finder(&c, 3, 3); finder(&c, s - 4, 3); finder(&c, 3, s - 4);
    if (v >= 2) for (int dy = -2; dy <= 2; dy++) for (int dx = -2; dx <= 2; dx++) {
        int m = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy);
        setf(&c, s - 7 + dx, s - 7 + dy, m != 1);
    }
    format(&c, 0); /* reserve */
    int i = 0;
    for (int right = s - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < s; vert++) for (int j = 0; j < 2; j++) {
            int x = right - j, y = ((right + 1) & 2) == 0 ? s - 1 - vert : vert;
            if (!c.fn[y][x] && i < na * 8) { out->m[y][x] = (all[i >> 3] >> (7 - (i & 7))) & 1; i++; }
        }
    }
    aa_qr best; long bp = -1; int bm = 0;
    for (int k = 0; k < 8; k++) {
        aa_qr t = *out; ctx tc = c; tc.q = &t;
        for (int y = 0; y < s; y++) for (int x = 0; x < s; x++) if (!c.fn[y][x] && masked(k, x, y)) t.m[y][x] ^= 1;
        format(&tc, k);
        long p = penalty(&t);
        if (bp < 0 || p < bp) { bp = p; bm = k; best = t; }
    }
    (void)bm;
    *out = best;
    return true;
}
