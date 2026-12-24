#include "sw_canvas.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#ifdef __ANDROID__
#include FT_MULTIPLE_MASTERS_H
#include <android/font.h>
#include <android/font_matcher.h>
#else
#include <fontconfig/fontconfig.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef struct { uint32_t cp; int font; int w, h, left, top; double adv; unsigned char *bm; } glyph;
#define GC 1024
struct aa_sw {
    FT_Library ft; FT_Face face[3]; double size, scale;
    uint32_t *px; int w, h, stride;
    int cx0, cy0, cx1, cy1;            /* clip, device px */
    int sx0[8], sy0[8], sx1[8], sy1[8], ns;
    glyph cache[GC];
};

#ifdef __ANDROID__
/* the system's own font for the family (API 29), with its variation axes (Roboto is one variable file) */
static FT_Face open_face(FT_Library ft, const char *pattern) {
    bool bold = strstr(pattern, "bold") != NULL;
    AFontMatcher *m = AFontMatcher_create();
    if (!m) return NULL;
    AFontMatcher_setStyle(m, bold ? AFONT_WEIGHT_BOLD : AFONT_WEIGHT_NORMAL, false);
    const uint16_t txt[1] = { 'A' }; uint32_t run = 0;
    AFont *af = AFontMatcher_match(m, strncmp(pattern, "monospace", 9) ? "sans-serif" : "monospace", txt, 1, &run);
    FT_Face f = NULL;
    if (af && FT_New_Face(ft, AFont_getFontFilePath(af), (FT_Long)AFont_getCollectionIndex(af), &f)) f = NULL;
    FT_MM_Var *mv = NULL;
    if (f && af && AFont_getAxisCount(af) && !FT_Get_MM_Var(f, &mv)) {
        FT_Fixed co[16];
        FT_UInt na = mv->num_axis < 16 ? mv->num_axis : 16;
        for (FT_UInt i = 0; i < na; i++) {
            co[i] = mv->axis[i].def;
            for (uint32_t k = 0; k < AFont_getAxisCount(af); k++)
                if ((FT_ULong)AFont_getAxisTag(af, k) == mv->axis[i].tag) co[i] = (FT_Fixed)(AFont_getAxisValue(af, k) * 65536.0f);
        }
        FT_Set_Var_Design_Coordinates(f, na, co);
        FT_Done_MM_Var(ft, mv);
    }
    if (af) AFont_close(af);
    AFontMatcher_destroy(m);
    return f;
}
#define FcInit() ((void)0)
#define FcFini() ((void)0)
#else
static FT_Face open_face(FT_Library ft, const char *pattern) {
    FcPattern *p = FcNameParse((const FcChar8 *)pattern);
    FcConfigSubstitute(NULL, p, FcMatchPattern); FcDefaultSubstitute(p);
    FcResult r; FcPattern *m = FcFontMatch(NULL, p, &r);
    FT_Face f = NULL; FcChar8 *file = NULL; int idx = 0;
    if (m && FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch) {
        FcPatternGetInteger(m, FC_INDEX, 0, &idx);
        if (FT_New_Face(ft, (const char *)file, idx, &f)) f = NULL;
    }
    if (m) FcPatternDestroy(m);
    FcPatternDestroy(p);
    return f;
}
#endif
aa_sw *aa_sw_new(double size, double scale) {
    aa_sw *g = calloc(1, sizeof *g);
    if (!g || FT_Init_FreeType(&g->ft)) { free(g); return NULL; }
    FcInit();
    g->size = size; g->scale = scale;
    g->face[AA_FONT_UI] = open_face(g->ft, "sans-serif");
    g->face[AA_FONT_MONO] = open_face(g->ft, "monospace");
    g->face[AA_FONT_BOLD] = open_face(g->ft, "sans-serif:bold");
    if (!g->face[0]) { aa_sw_free(g); return NULL; } /* no font at all: caller reports it */
    for (int i = 1; i < 3; i++) if (!g->face[i]) g->face[i] = g->face[0];
    FT_Set_Char_Size(g->face[0], 0, (FT_F26Dot6)(size * scale * 64), 72, 72);
    if (g->face[1] != g->face[0]) FT_Set_Char_Size(g->face[1], 0, (FT_F26Dot6)((size - 1) * scale * 64), 72, 72);
    if (g->face[2] != g->face[0]) FT_Set_Char_Size(g->face[2], 0, (FT_F26Dot6)((size + 1) * scale * 64), 72, 72);
    return g;
}
void aa_sw_free(aa_sw *g) {
    if (!g) return;
    for (int i = 0; i < GC; i++) free(g->cache[i].bm);
    for (int i = 0; i < 3; i++) if (g->face[i] && (i == 0 || g->face[i] != g->face[0])) FT_Done_Face(g->face[i]);
    FT_Done_FreeType(g->ft);
    FcFini(); /* one canvas per process at a time; releases fontconfig's config */
    free(g);
}

/* ---- pixels ---- */
static inline void blend(aa_sw *g, int x, int y, aa_rgba c, double cov) {
    if (x < g->cx0 || y < g->cy0 || x >= g->cx1 || y >= g->cy1 || cov <= 0) return;
    double a = c.a * (cov > 1 ? 1 : cov);
    uint32_t *p = &g->px[(size_t)y * (size_t)(g->stride / 4) + (size_t)x], d = *p;
    double dr = ((d >> 16) & 255) / 255.0, dg = ((d >> 8) & 255) / 255.0, db = (d & 255) / 255.0, da = (d >> 24) / 255.0;
    double r = c.r * a + dr * (1 - a), gg = c.g * a + dg * (1 - a), b = c.b * a + db * (1 - a), oa = a + da * (1 - a);
    *p = (uint32_t)(oa * 255 + .5) << 24 | (uint32_t)(r * 255 + .5) << 16 | (uint32_t)(gg * 255 + .5) << 8 | (uint32_t)(b * 255 + .5);
}
/* signed distance to a rounded rectangle (device px) */
static double sd_rrect(double px, double py, double x, double y, double w, double h, double r) {
    double cx = x + w / 2, cy = y + h / 2, qx = fabs(px - cx) - (w / 2 - r), qy = fabs(py - cy) - (h / 2 - r);
    double ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    return sqrt(ox * ox + oy * oy) + fmin(fmax(qx, qy), 0.0) - r;
}
static void sw_fill(void *ctx, double x, double y, double w, double h, double r, aa_rgba c) {
    aa_sw *g = ctx; double s = g->scale;
    x *= s; y *= s; w *= s; h *= s; r *= s;
    if (w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int x0 = (int)floor(x), y0 = (int)floor(y), x1 = (int)ceil(x + w), y1 = (int)ceil(y + h);
    for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) {
        double cov;
        if (r < 0.5) { /* axis-aligned: exact area coverage */
            double ox = fmin(xx + 1, x + w) - fmax(xx, x), oy = fmin(yy + 1, y + h) - fmax(yy, y);
            cov = (ox > 0 ? ox : 0) * (oy > 0 ? oy : 0);
        } else cov = 0.5 - sd_rrect(xx + .5, yy + .5, x, y, w, h, r);
        blend(g, xx, yy, c, cov);
    }
}
static void sw_stroke(void *ctx, double x, double y, double w, double h, double r, double lw, aa_rgba c) {
    aa_sw *g = ctx; double s = g->scale;
    x *= s; y *= s; w *= s; h *= s; r *= s; lw *= s;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int x0 = (int)floor(x - lw), y0 = (int)floor(y - lw), x1 = (int)ceil(x + w + lw), y1 = (int)ceil(y + h + lw);
    for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) {
        double d = fabs(sd_rrect(xx + .5, yy + .5, x, y, w, h, r));
        blend(g, xx, yy, c, lw / 2 + 0.5 - d);
    }
}
static void sw_seg(void *ctx, double ax, double ay, double bx, double by, double lw, aa_rgba c) {
    aa_sw *g = ctx; double s = g->scale;
    ax *= s; ay *= s; bx *= s; by *= s; lw *= s;
    int x0 = (int)floor(fmin(ax, bx) - lw), x1 = (int)ceil(fmax(ax, bx) + lw), y0 = (int)floor(fmin(ay, by) - lw), y1 = (int)ceil(fmax(ay, by) + lw);
    double dx = bx - ax, dy = by - ay, L2 = dx * dx + dy * dy;
    for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) {
        double px = xx + .5 - ax, py = yy + .5 - ay, t = L2 > 0 ? (px * dx + py * dy) / L2 : 0;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        double ex = px - t * dx, ey = py - t * dy;
        blend(g, xx, yy, c, lw / 2 + 0.5 - sqrt(ex * ex + ey * ey));
    }
}

/* ---- text ---- */
static uint32_t utf8(const char **p, const char *e) {
    const unsigned char *s = (const unsigned char *)*p;
    uint32_t c = *s; int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if ((const char *)s + n > e) { *p = e; return 0xFFFD; }
    if (n == 2) c = (c & 0x1F) << 6 | (s[1] & 0x3F);
    else if (n == 3) c = (c & 0x0F) << 12 | (s[1] & 0x3F) << 6 | (s[2] & 0x3F);
    else if (n == 4) c = (c & 0x07) << 18 | (s[1] & 0x3F) << 12 | (s[2] & 0x3F) << 6 | (s[3] & 0x3F);
    *p += n;
    return c;
}
static glyph *get(aa_sw *g, uint32_t cp, int font) {
    if (font < 0 || font > 2) font = 0;
    glyph *e = &g->cache[(cp * 3u + (uint32_t)font) % GC];
    if (e->bm && e->cp == cp && e->font == font) return e;
    FT_Face f = g->face[font];
    if (FT_Load_Char(f, cp, FT_LOAD_RENDER) && FT_Load_Char(f, '?', FT_LOAD_RENDER)) return NULL;
    FT_Bitmap *b = &f->glyph->bitmap;
    free(e->bm);
    e->cp = cp; e->font = font; e->w = (int)b->width; e->h = (int)b->rows; e->left = f->glyph->bitmap_left; e->top = f->glyph->bitmap_top;
    e->adv = (double)f->glyph->advance.x / 64.0;
    e->bm = malloc((size_t)(e->w * e->h) + 1);
    if (!e->bm) return NULL;
    for (int y = 0; y < e->h; y++) memcpy(e->bm + y * e->w, b->buffer + y * b->pitch, (size_t)e->w);
    return e;
}
static double sw_measure(void *ctx, const char *s, size_t n, int font) {
    aa_sw *g = ctx; double a = 0;
    for (const char *p = s, *e = s + n; p < e; ) { glyph *gl = get(g, utf8(&p, e), font); if (gl) a += gl->adv; }
    return a / g->scale;
}
static double sw_text(void *ctx, double x, double y, const char *s, size_t n, int font, aa_rgba c) {
    aa_sw *g = ctx; double pen = x * g->scale; int base = (int)lround(y * g->scale);
    for (const char *p = s, *e = s + n; p < e; ) {
        glyph *gl = get(g, utf8(&p, e), font); if (!gl) continue;
        int ox = (int)lround(pen) + gl->left, oy = base - gl->top;
        for (int yy = 0; yy < gl->h; yy++) for (int xx = 0; xx < gl->w; xx++) {
            unsigned char v = gl->bm[yy * gl->w + xx];
            if (v) blend(g, ox + xx, oy + yy, c, v / 255.0);
        }
        pen += gl->adv;
    }
    return (pen / g->scale) - x;
}
static void sw_clip(void *ctx, double x, double y, double w, double h) {
    aa_sw *g = ctx;
    if (g->ns < 8) { g->sx0[g->ns] = g->cx0; g->sy0[g->ns] = g->cy0; g->sx1[g->ns] = g->cx1; g->sy1[g->ns] = g->cy1; g->ns++; }
    int x0 = (int)floor(x * g->scale), y0 = (int)floor(y * g->scale), x1 = (int)ceil((x + w) * g->scale), y1 = (int)ceil((y + h) * g->scale);
    if (x0 > g->cx0) g->cx0 = x0;
    if (y0 > g->cy0) g->cy0 = y0;
    if (x1 < g->cx1) g->cx1 = x1;
    if (y1 < g->cy1) g->cy1 = y1;
}
static void sw_unclip(void *ctx) {
    aa_sw *g = ctx;
    if (g->ns > 0) { g->ns--; g->cx0 = g->sx0[g->ns]; g->cy0 = g->sy0[g->ns]; g->cx1 = g->sx1[g->ns]; g->cy1 = g->sy1[g->ns]; }
}
void aa_sw_begin(aa_sw *g, uint32_t *px, int w, int h, int stride, aa_canvas *cv) {
    g->px = px; g->w = w; g->h = h; g->stride = stride; g->cx0 = g->cy0 = 0; g->cx1 = w; g->cy1 = h; g->ns = 0;
    *cv = (aa_canvas){ g, sw_fill, sw_stroke, sw_seg, sw_text, sw_measure, sw_clip, sw_unclip, g->size, 0, 0 };
    FT_Face f = g->face[0];
    double asc = (double)f->size->metrics.ascender / 64.0 / g->scale, desc = -(double)f->size->metrics.descender / 64.0 / g->scale;
    cv->ascent = asc + 2;
    cv->line = asc + desc + 5;
}

/* ---- PNG (zlib) ---- */
static void be32(unsigned char *p, uint32_t v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }
static int chunk(FILE *f, const char *type, const unsigned char *d, uint32_t n) {
    unsigned char h[8]; be32(h, n); memcpy(h + 4, type, 4);
    uLong crc = crc32(0, (const Bytef *)type, 4); if (n) crc = crc32(crc, d, n);
    unsigned char c[4]; be32(c, (uint32_t)crc);
    return fwrite(h, 1, 8, f) == 8 && (n == 0 || fwrite(d, 1, n, f) == n) && fwrite(c, 1, 4, f) == 4 ? 0 : -1;
}
int aa_sw_write_png(const uint32_t *px, int w, int h, int stride, const char *path) {
    size_t raw_n = (size_t)h * ((size_t)w * 3 + 1);
    unsigned char *raw = malloc(raw_n); if (!raw) return -1;
    for (int y = 0; y < h; y++) {
        unsigned char *r = raw + (size_t)y * ((size_t)w * 3 + 1); *r++ = 0;
        const uint32_t *s = px + (size_t)y * (size_t)(stride / 4);
        for (int x = 0; x < w; x++) { *r++ = (unsigned char)(s[x] >> 16); *r++ = (unsigned char)(s[x] >> 8); *r++ = (unsigned char)s[x]; }
    }
    uLongf zn = compressBound((uLong)raw_n); unsigned char *z = malloc(zn);
    if (!z || compress2(z, &zn, raw, (uLong)raw_n, 6) != Z_OK) { free(raw); free(z); return -1; }
    free(raw);
    FILE *f = fopen(path, "wb"); if (!f) { free(z); return -1; }
    static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    unsigned char ih[13]; be32(ih, (uint32_t)w); be32(ih + 4, (uint32_t)h); ih[8] = 8; ih[9] = 2; ih[10] = ih[11] = ih[12] = 0;
    int r = fwrite(sig, 1, 8, f) == 8 && !chunk(f, "IHDR", ih, 13) && !chunk(f, "IDAT", z, (uint32_t)zn) && !chunk(f, "IEND", NULL, 0) ? 0 : -1;
    free(z);
    return fclose(f) || r ? -1 : 0;
}
int aa_sw_snapshot(aa_ui *u, double w, double h, double scale, const char *path) {
    int pw = (int)(w * scale), ph = (int)(h * scale);
    uint32_t *px = calloc((size_t)pw * (size_t)ph, 4);
    aa_sw *g = aa_sw_new(13, scale);
    if (!px || !g) { free(px); aa_sw_free(g); return -1; }
    aa_canvas cv; aa_sw_begin(g, px, pw, ph, pw * 4, &cv);
    aa_ui_draw(u, &cv, w, h);
    int r = aa_sw_write_png(px, pw, ph, pw * 4, path);
    free(px); aa_sw_free(g);
    return r;
}
