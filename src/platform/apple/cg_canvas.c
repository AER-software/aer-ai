#include "cg_canvas.h"
#include <CoreText/CoreText.h>
#include <ImageIO/ImageIO.h>
#include <stdlib.h>
#include <string.h>

struct aa_cg { CTFontRef f[3]; CGContextRef ctx; double size; };

aa_cg *aa_cg_new(double size) {
    aa_cg *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->size = size;
    g->f[AA_FONT_UI] = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, NULL);
    g->f[AA_FONT_MONO] = CTFontCreateUIFontForLanguage(kCTFontUIFontUserFixedPitch, size - 1, NULL);
    g->f[AA_FONT_BOLD] = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, size + 1, NULL);
    return g;
}
void aa_cg_free(aa_cg *g) { if (!g) return; for (int i = 0; i < 3; i++) if (g->f[i]) CFRelease(g->f[i]); free(g); }

static void path_rr(CGContextRef c, double x, double y, double w, double h, double r) {
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    CGPathRef p = CGPathCreateWithRoundedRect(CGRectMake(x, y, w, h), r, r, NULL);
    CGContextAddPath(c, p);
    CGPathRelease(p);
}
static void cg_fill(void *ctx, double x, double y, double w, double h, double r, aa_rgba k) {
    aa_cg *g = ctx; if (w <= 0 || h <= 0) return;
    CGContextSetRGBFillColor(g->ctx, k.r, k.g, k.b, k.a);
    if (r <= 0) { CGContextFillRect(g->ctx, CGRectMake(x, y, w, h)); return; }
    path_rr(g->ctx, x, y, w, h, r); CGContextFillPath(g->ctx);
}
static void cg_stroke(void *ctx, double x, double y, double w, double h, double r, double lw, aa_rgba k) {
    aa_cg *g = ctx; if (w <= 0 || h <= 0) return;
    CGContextSetRGBStrokeColor(g->ctx, k.r, k.g, k.b, k.a); CGContextSetLineWidth(g->ctx, lw);
    path_rr(g->ctx, x, y, w, h, r); CGContextStrokePath(g->ctx);
}
static void cg_line(void *ctx, double x0, double y0, double x1, double y1, double lw, aa_rgba k) {
    aa_cg *g = ctx;
    CGContextSetRGBStrokeColor(g->ctx, k.r, k.g, k.b, k.a); CGContextSetLineWidth(g->ctx, lw);
    CGContextSetLineCap(g->ctx, kCGLineCapRound);
    CGContextMoveToPoint(g->ctx, x0, y0); CGContextAddLineToPoint(g->ctx, x1, y1); CGContextStrokePath(g->ctx);
}
/* shortcut: a CTLine is built per call (no cache); add a line cache if B-UI frame time demands it */
static CTLineRef mkline(aa_cg *g, const char *s, size_t n, int font) {
    CFStringRef str = CFStringCreateWithBytes(NULL, (const UInt8 *)s, (CFIndex)n, kCFStringEncodingUTF8, false);
    if (!str) str = CFStringCreateWithBytes(NULL, (const UInt8 *)s, (CFIndex)n, kCFStringEncodingISOLatin1, false); /* invalid UTF-8: show bytes */
    if (!str) return NULL;
    const void *keys[] = { kCTFontAttributeName, kCTForegroundColorFromContextAttributeName };
    const void *vals[] = { g->f[font < 0 || font > 2 ? 0 : font], kCFBooleanTrue };
    CFDictionaryRef at = CFDictionaryCreate(NULL, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(NULL, str, at);
    CTLineRef l = CTLineCreateWithAttributedString(as);
    CFRelease(as); CFRelease(at); CFRelease(str);
    return l;
}
static double cg_measure(void *ctx, const char *s, size_t n, int font) {
    aa_cg *g = ctx; if (!n) return 0;
    CTLineRef l = mkline(g, s, n, font); if (!l) return 0;
    double w = CTLineGetTypographicBounds(l, NULL, NULL, NULL);
    CFRelease(l);
    return w;
}
static double cg_text(void *ctx, double x, double y, const char *s, size_t n, int font, aa_rgba k) {
    aa_cg *g = ctx; if (!n) return 0;
    CTLineRef l = mkline(g, s, n, font); if (!l) return 0;
    CGContextSetRGBFillColor(g->ctx, k.r, k.g, k.b, k.a);
    CGContextSetTextMatrix(g->ctx, CGAffineTransformMakeScale(1, -1)); /* flipped user space */
    CGContextSetTextPosition(g->ctx, x, y);
    CTLineDraw(l, g->ctx);
    double w = CTLineGetTypographicBounds(l, NULL, NULL, NULL);
    CFRelease(l);
    return w;
}
static void cg_clip(void *ctx, double x, double y, double w, double h) { aa_cg *g = ctx; CGContextSaveGState(g->ctx); CGContextClipToRect(g->ctx, CGRectMake(x, y, w, h)); }
static void cg_unclip(void *ctx) { aa_cg *g = ctx; CGContextRestoreGState(g->ctx); }

void aa_cg_begin(aa_cg *g, CGContextRef ctx, aa_canvas *cv) {
    g->ctx = ctx;
    CGContextSetShouldSmoothFonts(ctx, false);
    *cv = (aa_canvas){ g, cg_fill, cg_stroke, cg_line, cg_text, cg_measure, cg_clip, cg_unclip, g->size, 0, 0 };
    double asc = CTFontGetAscent(g->f[0]), desc = CTFontGetDescent(g->f[0]), lead = CTFontGetLeading(g->f[0]);
    cv->ascent = asc + 2;
    cv->line = asc + desc + lead + 5; /* ~1.45 line height at 13 px: readable transcript */
}

int aa_cg_snapshot(aa_ui *u, double w, double h, double scale, const char *png) {
    size_t pw = (size_t)(w * scale), ph = (size_t)(h * scale);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, pw, ph, 8, 0, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    if (!c) { CGColorSpaceRelease(cs); return -1; }
    CGContextTranslateCTM(c, 0, (double)ph); CGContextScaleCTM(c, scale, -scale); /* top-left origin */
    aa_cg *g = aa_cg_new(13);
    aa_canvas cv; aa_cg_begin(g, c, &cv);
    aa_ui_draw(u, &cv, w, h);
    CGImageRef img = CGBitmapContextCreateImage(c);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)png, (CFIndex)strlen(png), false);
    CGImageDestinationRef d = url ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    int r = -1;
    if (d) { CGImageDestinationAddImage(d, img, NULL); r = CGImageDestinationFinalize(d) ? 0 : -1; CFRelease(d); }
    if (url) CFRelease(url);
    CGImageRelease(img); CGContextRelease(c); CGColorSpaceRelease(cs); aa_cg_free(g);
    return r;
}
