/* QR encoder: structure checks everywhere; on Apple, every output is decoded by CoreImage's
 * CIDetector (an independent implementation) and must round-trip exactly. */
#include "core/qr.h"
#include <stdio.h>
#include <string.h>
static int pass, fail;
#define CHECK(c) do { if (c) pass++; else { fail++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#ifdef AA_QR_DECODE_COREIMAGE
#include <CoreGraphics/CoreGraphics.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#define MSG(T, ...) ((T(*)(__VA_ARGS__))objc_msgSend)
static int decode(const aa_qr *q, char *out, size_t cap) {
    int sc = 8, quiet = 4, W = (q->size + 2 * quiet) * sc;
    unsigned char *px = malloc((size_t)W * (size_t)W);
    if (!px) return -1;
    for (int y = 0; y < W; y++) for (int x = 0; x < W; x++) {
        int mx = x / sc - quiet, my = y / sc - quiet;
        px[y * W + x] = (mx >= 0 && my >= 0 && mx < q->size && my < q->size && q->m[my][mx]) ? 0 : 255;
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(px, (size_t)W, (size_t)W, 8, (size_t)W, cs, (CGBitmapInfo)kCGImageAlphaNone);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    id pool = MSG(id, id, SEL)((id)objc_getClass("NSAutoreleasePool"), sel_getUid("new"));
    id ci = MSG(id, id, SEL, CGImageRef)((id)objc_getClass("CIImage"), sel_getUid("imageWithCGImage:"), img);
    id det = MSG(id, id, SEL, id, id, id)((id)objc_getClass("CIDetector"), sel_getUid("detectorOfType:context:options:"), (id)CFSTR("CIDetectorTypeQRCode"), NULL, NULL);
    id feats = MSG(id, id, SEL, id)(det, sel_getUid("featuresInImage:"), ci);
    int r = -1;
    if (MSG(unsigned long, id, SEL)(feats, sel_getUid("count")) == 1) {
        id f = MSG(id, id, SEL, unsigned long)(feats, sel_getUid("objectAtIndex:"), 0);
        id s = MSG(id, id, SEL)(f, sel_getUid("messageString"));
        const char *u = s ? MSG(const char *, id, SEL)(s, sel_getUid("UTF8String")) : NULL;
        if (u) { snprintf(out, cap, "%s", u); r = 0; }
    }
    MSG(void, id, SEL)(pool, sel_getUid("drain"));
    CGImageRelease(img); CGContextRelease(ctx); CGColorSpaceRelease(cs); free(px);
    return r;
}
#endif

int main(void) {
    static const char *cases[] = {
        "A", "HELLO WORLD", "aerai://pair?u=http%3A%2F%2F127.0.0.1%3A8765&c=ABCDE-FGHJK",
        "aerai://pair?u=http%3A%2F%2F100.101.102.103%3A8765&c=ABCDE-FGHJK",
        "aerai://pair?u=http%3A%2F%2F%5Bfd7a%3A115c%3Aa1e0%3A%3A1234%3A5678%5D%3A8765&c=ABCDE-FGHJK",
    };
    char big[120]; memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = 0;
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        aa_qr q; CHECK(aa_qr_encode(cases[k], strlen(cases[k]), &q));
        CHECK(q.size >= 21 && q.size <= AA_QR_MAX && (q.size - 17) % 4 == 0);
        CHECK(q.m[0][0] && q.m[0][q.size - 1] && q.m[q.size - 1][0] && !q.m[1][1]); /* finder rings */
        CHECK(q.m[q.size - 8][8]); /* dark module */
#ifdef AA_QR_DECODE_COREIMAGE
        char got[256] = ""; CHECK(decode(&q, got, sizeof got) == 0);
        CHECK(!strcmp(got, cases[k]));
        if (strcmp(got, cases[k])) fprintf(stderr, "  case %zu decoded as \"%s\"\n", k, got);
#endif
    }
    { aa_qr q; CHECK(aa_qr_encode(big, 106, &q) && q.size == 41); CHECK(!aa_qr_encode(big, 107, &q)); }
    printf("%s: %d passed, %d failed\n", __FILE__, pass, fail);
    return fail ? 1 : 0;
}
