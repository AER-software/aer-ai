#include "json.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

void aa_buf_free(aa_buf *b) { free(b->p); *b = (aa_buf){0}; }

static bool buf_reserve(aa_buf *b, size_t add) {
    if (b->oom) return false;
    if (add > SIZE_MAX - b->n - 1) { b->oom = true; return false; }
    size_t need = b->n + add + 1;
    if (need <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) { if (cap > SIZE_MAX / 2) { cap = need; break; } cap *= 2; } /* geometric: amortized O(1) */
    char *p = realloc(b->p, cap);
    if (!p) { b->oom = true; return false; }
    b->p = p; b->cap = cap; return true;
}
void aa_buf_put(aa_buf *b, const void *s, size_t n) {
    if (!n || !buf_reserve(b, n)) return;
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
void aa_buf_puts(aa_buf *b, const char *s) { aa_buf_put(b, s, strlen(s)); }
void aa_buf_putc(aa_buf *b, char c) { aa_buf_put(b, &c, 1); }
void aa_buf_printf(aa_buf *b, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    va_list ap2; va_copy(ap2, ap);
    int k = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (k > 0 && buf_reserve(b, (size_t)k)) { vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap2); b->n += (size_t)k; }
    va_end(ap2);
}
const char *aa_buf_cstr(aa_buf *b) { return b->p ? b->p : ""; }
char *aa_buf_take(aa_buf *b) {
    char *p = b->p ? b->p : strdup("");
    *b = (aa_buf){0}; return p;
}

/* ---------------- parser ---------------- */
typedef struct { const char *s, *e; const char *err; int depth; } P;

static void ws(P *p) { while (p->s < p->e && (*p->s == ' ' || *p->s == '\t' || *p->s == '\n' || *p->s == '\r')) p->s++; }
static aj *mk(aj_type t) { aj *v = calloc(1, sizeof *v); if (v) v->t = t; return v; }

static int hex4(const char *s, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i]; v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v; return 0;
}
static void utf8(aa_buf *b, unsigned cp) {
    char t[4]; size_t n;
    if (cp < 0x80) { t[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) { t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[2] = (char)(0x80 | (cp & 0x3F)); n = 3; }
    else { t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F)); n = 4; }
    aa_buf_put(b, t, n);
}
static char *pstr(P *p, size_t *outn) {
    if (p->s >= p->e || *p->s != '"') { p->err = "expected string"; return NULL; }
    p->s++;
    aa_buf b = {0};
    while (p->s < p->e && *p->s != '"') {
        unsigned char c = (unsigned char)*p->s;
        if (c < 0x20) { p->err = "control char in string"; aa_buf_free(&b); return NULL; }
        if (c == '\\') {
            if (p->e - p->s < 2) break;
            char x = p->s[1]; p->s += 2;
            switch (x) {
            case '"': aa_buf_putc(&b, '"'); break; case '\\': aa_buf_putc(&b, '\\'); break;
            case '/': aa_buf_putc(&b, '/'); break; case 'b': aa_buf_putc(&b, '\b'); break;
            case 'f': aa_buf_putc(&b, '\f'); break; case 'n': aa_buf_putc(&b, '\n'); break;
            case 'r': aa_buf_putc(&b, '\r'); break; case 't': aa_buf_putc(&b, '\t'); break;
            case 'u': {
                unsigned cp;
                if (p->e - p->s < 4 || hex4(p->s, &cp)) { p->err = "bad \\u escape"; aa_buf_free(&b); return NULL; }
                p->s += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && p->e - p->s >= 6 && p->s[0] == '\\' && p->s[1] == 'u') {
                    unsigned lo;
                    if (!hex4(p->s + 2, &lo) && lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p->s += 6; }
                    else cp = 0xFFFD;
                } else if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD; /* lone surrogate */
                utf8(&b, cp); break;
            }
            default: p->err = "bad escape"; aa_buf_free(&b); return NULL;
            }
        } else { aa_buf_putc(&b, (char)c); p->s++; }
    }
    if (p->s >= p->e) { p->err = "unterminated string"; aa_buf_free(&b); return NULL; }
    p->s++;
    if (b.oom) { p->err = "out of memory"; aa_buf_free(&b); return NULL; }
    *outn = b.n;
    return aa_buf_take(&b);
}
static aj *pval(P *p);
static aj *pval(P *p) {
    ws(p);
    if (p->s >= p->e) { p->err = "unexpected end"; return NULL; }
    if (++p->depth > AJ_MAX_DEPTH) { p->err = "nesting too deep"; return NULL; }
    aj *v = NULL;
    char c = *p->s;
    if (c == '{' || c == '[') {
        bool obj = c == '{';
        v = mk(obj ? AJ_OBJ : AJ_ARR); if (!v) { p->err = "out of memory"; goto out; }
        p->s++; ws(p);
        aj **tail = &v->child;
        if (p->s < p->e && *p->s == (obj ? '}' : ']')) { p->s++; goto out; }
        for (;;) {
            char *key = NULL; size_t kn = 0;
            if (obj) {
                ws(p); key = pstr(p, &kn); if (!key) goto fail;
                ws(p); if (p->s >= p->e || *p->s != ':') { free(key); p->err = "expected ':'"; goto fail; }
                p->s++;
            }
            aj *ch = pval(p);
            if (!ch) { free(key); goto fail; }
            ch->key = key; *tail = ch; tail = &ch->next; v->len++;
            ws(p);
            if (p->s < p->e && *p->s == ',') { p->s++; continue; }
            if (p->s < p->e && *p->s == (obj ? '}' : ']')) { p->s++; break; }
            p->err = "expected ',' or close"; goto fail;
        }
    } else if (c == '"') {
        v = mk(AJ_STR); if (!v) { p->err = "out of memory"; goto out; }
        v->s = pstr(p, &v->sn); if (!v->s) goto fail;
    } else if (c == 't' && p->e - p->s >= 4 && !memcmp(p->s, "true", 4)) { v = mk(AJ_TRUE); p->s += 4; }
    else if (c == 'f' && p->e - p->s >= 5 && !memcmp(p->s, "false", 5)) { v = mk(AJ_FALSE); p->s += 5; }
    else if (c == 'n' && p->e - p->s >= 4 && !memcmp(p->s, "null", 4)) { v = mk(AJ_NULL); p->s += 4; }
    else if (c == '-' || (c >= '0' && c <= '9')) {
        char tmp[64]; size_t k = 0;
        while (p->s < p->e && k < sizeof tmp - 1 && strchr("+-0123456789.eE", *p->s)) tmp[k++] = *p->s++;
        tmp[k] = 0;
        char *end; double d = strtod(tmp, &end);
        if (*end || !isfinite(d)) { p->err = "bad number"; goto out; }
        v = mk(AJ_NUM); if (v) v->num = d;
    } else p->err = "unexpected character";
    if (!v && !p->err) p->err = "out of memory";
out:
    p->depth--;
    return v;
fail:
    aj_free(v); p->depth--; return NULL;
}
aj *aj_parse(const char *s, size_t n, const char **err) {
    P p = { s, s + n, NULL, 0 };
    aj *v = pval(&p);
    if (v) { ws(&p); if (p.s != p.e) { aj_free(v); v = NULL; p.err = "trailing data"; } }
    if (err) *err = p.err;
    return v;
}
void aj_free(aj *v) {
    while (v) { /* iterate siblings, recurse children (depth bounded at parse) */
        aj *n = v->next;
        aj_free(v->child); free(v->key); free(v->s); free(v);
        v = n;
    }
}
aj *aj_get(const aj *o, const char *key) {
    if (!o || o->t != AJ_OBJ) return NULL;
    for (aj *c = o->child; c; c = c->next) if (!strcmp(c->key, key)) return c;
    return NULL;
}
const char *aj_str(const aj *o, const char *k, const char *d) { aj *v = aj_get(o, k); return v && v->t == AJ_STR ? v->s : d; }
double aj_num(const aj *o, const char *k, double d) { aj *v = aj_get(o, k); return v && v->t == AJ_NUM ? v->num : d; }
bool aj_bool(const aj *o, const char *k, bool d) { aj *v = aj_get(o, k); return v ? (v->t == AJ_TRUE ? true : v->t == AJ_FALSE ? false : d) : d; }
aj *aj_at(const aj *a, size_t i) {
    if (!a || a->t != AJ_ARR) return NULL;
    aj *c = a->child; while (c && i--) c = c->next; return c;
}

/* ---------------- writer ---------------- */
void aa_json_escape(aa_buf *b, const char *s, size_t n) {
    aa_buf_putc(b, '"');
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { aa_buf_putc(b, '\\'); aa_buf_putc(b, (char)c); i++; }
        else if (c < 0x20) {
            const char *e = c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\t' ? "\\t" : NULL;
            if (e) aa_buf_puts(b, e); else aa_buf_printf(b, "\\u%04x", c);
            i++;
        } else if (c < 0x80) { aa_buf_putc(b, (char)c); i++; }
        else { /* validate UTF-8; replace invalid bytes so output is always valid JSON */
            size_t len = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
            bool ok = len && i + len <= n;
            for (size_t k = 1; ok && k < len; k++) ok = ((unsigned char)s[i + k] & 0xC0) == 0x80;
            if (ok && len == 3) { unsigned char d = (unsigned char)s[i + 1]; ok = !(c == 0xE0 && d < 0xA0) && !(c == 0xED && d >= 0xA0); }
            if (ok && len == 4) { unsigned char d = (unsigned char)s[i + 1]; ok = !(c == 0xF0 && d < 0x90) && !(c == 0xF4 && d >= 0x90); }
            if (ok) { aa_buf_put(b, s + i, len); i += len; }
            else { aa_buf_puts(b, "\xEF\xBF\xBD"); i++; } /* U+FFFD as UTF-8, so serialization is a fixed point */
        }
    }
    aa_buf_putc(b, '"');
}
void jw_init(aa_jw *w, aa_buf *b) { w->b = b; w->depth = 0; w->keyed = false; w->first[0] = true; }
static void sep(aa_jw *w) {
    if (w->depth > 0 && !w->first[w->depth]) aa_buf_putc(w->b, ',');
    w->first[w->depth] = false;
}
static void pre(aa_jw *w) { if (w->keyed) w->keyed = false; else sep(w); }
static void open_(aa_jw *w, char c) { pre(w); aa_buf_putc(w->b, c); if (w->depth < AJ_MAX_DEPTH - 1) w->depth++; w->first[w->depth] = true; }
static void close_(aa_jw *w, char c) { aa_buf_putc(w->b, c); if (w->depth > 0) w->depth--; }
void jw_obj(aa_jw *w) { open_(w, '{'); }
void jw_end_obj(aa_jw *w) { close_(w, '}'); }
void jw_arr(aa_jw *w) { open_(w, '['); }
void jw_end_arr(aa_jw *w) { close_(w, ']'); }
void jw_key(aa_jw *w, const char *k) { sep(w); aa_json_escape(w->b, k, strlen(k)); aa_buf_putc(w->b, ':'); w->keyed = true; }
void jw_str(aa_jw *w, const char *s) { pre(w); if (s) aa_json_escape(w->b, s, strlen(s)); else aa_buf_puts(w->b, "null"); }
void jw_strn(aa_jw *w, const char *s, size_t n) { pre(w); aa_json_escape(w->b, s, n); }
void jw_int(aa_jw *w, long long v) { pre(w); aa_buf_printf(w->b, "%lld", v); }
void jw_num(aa_jw *w, double v) {
    pre(w);
    if (!isfinite(v)) aa_buf_puts(w->b, "null");
    else if (fabs(v) < 9e15 && v == (double)(long long)v) aa_buf_printf(w->b, "%lld", (long long)v);
    else aa_buf_printf(w->b, "%.17g", v);
}
void jw_bool(aa_jw *w, bool v) { pre(w); aa_buf_puts(w->b, v ? "true" : "false"); }
void jw_null(aa_jw *w) { pre(w); aa_buf_puts(w->b, "null"); }
void jw_raw(aa_jw *w, const char *json) { pre(w); aa_buf_puts(w->b, json); }
void jw_value(aa_jw *w, const aj *v) {
    if (!v) { jw_null(w); return; }
    switch (v->t) {
    case AJ_NULL: jw_null(w); break;
    case AJ_TRUE: jw_bool(w, true); break;
    case AJ_FALSE: jw_bool(w, false); break;
    case AJ_NUM: jw_num(w, v->num); break;
    case AJ_STR: jw_strn(w, v->s, v->sn); break;
    case AJ_ARR: jw_arr(w); for (aj *c = v->child; c; c = c->next) jw_value(w, c); jw_end_arr(w); break;
    case AJ_OBJ: jw_obj(w); for (aj *c = v->child; c; c = c->next) { jw_key(w, c->key); jw_value(w, c); } jw_end_obj(w); break;
    }
}
void jw_kstr(aa_jw *w, const char *k, const char *s) { jw_key(w, k); jw_str(w, s); }
void jw_kint(aa_jw *w, const char *k, long long v) { jw_key(w, k); jw_int(w, v); }
void jw_kbool(aa_jw *w, const char *k, bool v) { jw_key(w, k); jw_bool(w, v); }

/* ---------------- mutation ---------------- */
aj *aj_new(aj_type t) { return mk(t); }
aj *aj_new_str(const char *s) { aj *v = mk(AJ_STR); if (v) { v->s = strdup(s ? s : ""); v->sn = strlen(v->s); } return v; }
aj *aj_new_num(double d) { aj *v = mk(AJ_NUM); if (v) v->num = d; return v; }
aj *aj_clone(const aj *v) {
    if (!v) return NULL;
    aj *c = mk(v->t);
    if (!c) return NULL;
    c->num = v->num; c->len = v->len;
    if (v->s) { c->s = malloc(v->sn + 1); if (c->s) { memcpy(c->s, v->s, v->sn + 1); c->sn = v->sn; } }
    aj **tail = &c->child;
    for (const aj *ch = v->child; ch; ch = ch->next) {
        aj *k = aj_clone(ch);
        if (!k) break;
        if (ch->key) k->key = strdup(ch->key);
        *tail = k; tail = &k->next;
    }
    return c;
}
void aj_del(aj *o, const char *key) {
    if (!o || o->t != AJ_OBJ) return;
    for (aj **pp = &o->child; *pp; pp = &(*pp)->next)
        if (!strcmp((*pp)->key, key)) { aj *x = *pp; *pp = x->next; x->next = NULL; aj_free(x); o->len--; return; }
}
void aj_set(aj *o, const char *key, aj *val) {
    if (!o || o->t != AJ_OBJ || !val) { aj_free(val); return; }
    free(val->key); val->key = strdup(key);
    for (aj **pp = &o->child; *pp; pp = &(*pp)->next)
        if (!strcmp((*pp)->key, key)) { aj *x = *pp; val->next = x->next; *pp = val; x->next = NULL; aj_free(x); return; }
    aj **tail = &o->child; while (*tail) tail = &(*tail)->next;
    *tail = val; val->next = NULL; o->len++;
}
void aj_set_str(aj *o, const char *k, const char *s) { aj_set(o, k, aj_new_str(s)); }
void aj_set_num(aj *o, const char *k, double d) { aj_set(o, k, aj_new_num(d)); }
void aj_set_bool(aj *o, const char *k, bool b) { aj_set(o, k, mk(b ? AJ_TRUE : AJ_FALSE)); }
void aj_push(aj *a, aj *val) {
    if (!a || a->t != AJ_ARR || !val) { aj_free(val); return; }
    aj **tail = &a->child; while (*tail) tail = &(*tail)->next;
    *tail = val; val->next = NULL; a->len++;
}
aj *aj_detach_at(aj *a, size_t i) {
    if (!a || a->t != AJ_ARR) return NULL;
    for (aj **pp = &a->child; *pp; pp = &(*pp)->next, i--)
        if (!i) { aj *x = *pp; *pp = x->next; x->next = NULL; a->len--; return x; }
    return NULL;
}
void aj_insert_at(aj *a, size_t i, aj *val) {
    if (!a || a->t != AJ_ARR || !val) { aj_free(val); return; }
    aj **pp = &a->child;
    while (*pp && i--) pp = &(*pp)->next;
    val->next = *pp; *pp = val; a->len++;
}
char *aj_dump(const aj *v) { aa_buf b = {0}; aa_jw w; jw_init(&w, &b); jw_value(&w, v); return aa_buf_take(&b); }
double aj_numr(const aj *obj, const char *key, double dflt, double lo, double hi) {
    double v = aj_num(obj, key, dflt);
    if (!(v >= lo)) v = lo;
    if (v > hi) v = hi;
    return v;
}
