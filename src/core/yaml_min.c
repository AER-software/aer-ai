#include "core/yaml_min.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *p; size_t n; int ind; } line_t; /* content without indentation; n excludes newline */
typedef struct { line_t *l; int nl, i; char *err; size_t en; int depth; } ys;

static int fail(ys *y, const char *m) { if (y->err && !y->err[0]) snprintf(y->err, y->en, "line %d: %s", y->i + 1, m); return -1; }
static bool blank_or_comment(const line_t *l) { return l->n == 0 || l->p[0] == '#'; }

/* strip a trailing " #comment" outside quotes and trailing spaces */
static size_t scalar_len(const char *p, size_t n) {
    char q = 0;
    for (size_t i = 0; i < n; i++) {
        if (q) { if (p[i] == q) q = 0; continue; }
        if (p[i] == '"' || p[i] == '\'') { if (i == 0) q = p[i]; continue; }
        if (p[i] == '#' && i > 0 && (p[i - 1] == ' ' || p[i - 1] == '\t')) { n = i; break; }
    }
    while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
    return n;
}
static aj *scalar(ys *y, const char *p, size_t n) {
    n = scalar_len(p, n);
    if (n && (p[0] == '&' || p[0] == '*' || p[0] == '!')) { fail(y, "anchors, aliases and tags are not supported"); return NULL; }
    if (n && (p[0] == '[' || p[0] == '{')) {
        if (n == 2 && (p[1] == ']' || p[1] == '}')) return aj_new(p[0] == '[' ? AJ_ARR : AJ_OBJ);
        fail(y, "flow collections are not supported"); return NULL;
    }
    aa_buf b = {0};
    if (n >= 2 && p[0] == '"' && p[n - 1] == '"') {
        for (size_t i = 1; i + 1 < n; i++) {
            char c = p[i];
            if (c == '\\' && i + 2 < n) { char e = p[++i]; c = e == 'n' ? '\n' : e == 't' ? '\t' : e == '"' ? '"' : e == '\\' ? '\\' : e; }
            aa_buf_putc(&b, c);
        }
    } else if (n >= 2 && p[0] == '\'' && p[n - 1] == '\'') {
        for (size_t i = 1; i + 1 < n; i++) { aa_buf_putc(&b, p[i]); if (p[i] == '\'' && i + 2 < n && p[i + 1] == '\'') i++; }
    } else if (n && (p[0] == '"' || p[0] == '\'')) { fail(y, "unterminated quoted string"); return NULL; }
    else aa_buf_put(&b, p, n);
    aj *v = aj_new_str(aa_buf_cstr(&b)); aa_buf_free(&b);
    return v;
}
/* `|` or `>` (with optional -/+): lines more indented than `ind` */
static aj *block_scalar(ys *y, int ind, char style, char chomp) {
    aa_buf b = {0}; int bi = -1;
    while (y->i < y->nl) {
        line_t *l = &y->l[y->i];
        if (l->n == 0) { aa_buf_putc(&b, '\n'); y->i++; continue; }
        if (l->ind <= ind) break;
        if (bi < 0) bi = l->ind;
        if (l->ind < bi) break;
        for (int k = bi; k < l->ind; k++) aa_buf_putc(&b, ' ');
        aa_buf_put(&b, l->p, l->n);
        aa_buf_putc(&b, style == '>' ? ' ' : '\n');
        y->i++;
    }
    while (b.n && (b.p[b.n - 1] == '\n' || b.p[b.n - 1] == ' ')) b.n--; /* clip/strip */
    if (b.p) b.p[b.n] = 0; /* aa_buf_cstr relies on the terminator */
    if (chomp != '-' && b.n) aa_buf_putc(&b, '\n');
    aj *v = aj_new_str(aa_buf_cstr(&b)); aa_buf_free(&b);
    return v;
}
static aj *node(ys *y, int ind);
/* value after "key:" or "- " on the same line (p,n), or the nested block below */
static aj *value(ys *y, const char *p, size_t n, int ind) {
    n = scalar_len(p, n);
    if (n && (p[0] == '|' || p[0] == '>')) {
        char chomp = n > 1 ? p[1] : 0;
        if (n > 2 || (n == 2 && chomp != '-' && chomp != '+')) { fail(y, "block scalar indicators beyond |- |+ are not supported"); return NULL; }
        return block_scalar(y, ind, p[0], chomp);
    }
    if (n) return scalar(y, p, n);
    /* nested block, or empty (null -> empty string) */
    while (y->i < y->nl && blank_or_comment(&y->l[y->i])) y->i++;
    if (y->i < y->nl && (y->l[y->i].ind > ind || (y->l[y->i].ind == ind && y->l[y->i].p[0] == '-' && (y->l[y->i].n == 1 || y->l[y->i].p[1] == ' ')))) return node(y, y->l[y->i].ind);
    return aj_new_str("");
}
/* the colon that ends a mapping key (outside quotes, followed by space or end) */
static const char *key_colon(const char *p, size_t n) {
    char q = 0;
    for (size_t i = 0; i < n; i++) {
        if (q) { if (p[i] == q) q = 0; continue; }
        if (i == 0 && (p[i] == '"' || p[i] == '\'')) { q = p[i]; continue; }
        if (p[i] == '#' && i > 0 && p[i - 1] == ' ') return NULL;
        if (p[i] == ':' && (i + 1 == n || p[i + 1] == ' ')) return p + i;
    }
    return NULL;
}
static aj *mapping(ys *y, int ind, const char *first, size_t fn) {
    aj *m = aj_new(AJ_OBJ);
    bool use_first = first != NULL;
    for (;;) {
        const char *p; size_t n;
        if (use_first) { p = first; n = fn; use_first = false; }
        else {
            while (y->i < y->nl && blank_or_comment(&y->l[y->i])) y->i++;
            if (y->i >= y->nl || y->l[y->i].ind < ind) break;
            if (y->l[y->i].ind > ind) { aj_free(m); fail(y, "unexpected indentation"); return NULL; }
            p = y->l[y->i].p; n = y->l[y->i].n;
            if (p[0] == '-' && (n == 1 || p[1] == ' ')) break; /* a sequence at this level ends the mapping */
            y->i++;
        }
        const char *c = key_colon(p, n);
        if (!c) { aj_free(m); fail(y, "expected key: value"); return NULL; }
        aj *k = scalar(y, p, (size_t)(c - p)); if (!k) { aj_free(m); return NULL; }
        if (aj_get(m, k->s)) { aj_free(k); aj_free(m); fail(y, "duplicate key"); return NULL; }
        const char *v = c + 1; size_t vn = n - (size_t)(v - p); while (vn && *v == ' ') { v++; vn--; }
        aj *val = value(y, v, vn, ind);
        if (!val) { aj_free(k); aj_free(m); return NULL; }
        aj_set(m, k->s, val); aj_free(k);
    }
    return m;
}
static aj *sequence(ys *y, int ind) {
    aj *a = aj_new(AJ_ARR);
    for (;;) {
        while (y->i < y->nl && blank_or_comment(&y->l[y->i])) y->i++;
        if (y->i >= y->nl || y->l[y->i].ind != ind) break;
        line_t *l = &y->l[y->i];
        if (!(l->p[0] == '-' && (l->n == 1 || l->p[1] == ' '))) break;
        y->i++;
        const char *p = l->p + 1; size_t n = l->n - 1; int off = 1;
        while (n && *p == ' ') { p++; n--; off++; }
        aj *item;
        if (n && key_colon(p, n)) { /* "- key: v" starts a mapping indented to the key */
            if (++y->depth > 16) { aj_free(a); fail(y, "too deep"); return NULL; }
            item = mapping(y, ind + off, p, n); y->depth--;
        }
        else item = value(y, p, n, ind);
        if (!item) { aj_free(a); return NULL; }
        aj_push(a, item);
    }
    return a;
}
static aj *node(ys *y, int ind) {
    if (++y->depth > 16) { fail(y, "too deep"); return NULL; }
    line_t *l = &y->l[y->i];
    aj *r = (l->p[0] == '-' && (l->n == 1 || l->p[1] == ' ')) ? sequence(y, ind) : mapping(y, ind, NULL, 0);
    y->depth--;
    return r;
}
aj *aa_yaml_parse(const char *s, size_t n, char *err, size_t en) {
    if (err && en) err[0] = 0;
    if (n > AA_YAML_MAX) { if (err) snprintf(err, en, "file over 256 KiB"); return NULL; }
    ys y = { .err = err, .en = en };
    size_t cap = 64; y.l = malloc(cap * sizeof *y.l); if (!y.l) return NULL;
    for (size_t i = 0; i < n; ) {
        size_t e = i; while (e < n && s[e] != '\n') e++;
        size_t L = e - i; if (L && s[i + L - 1] == '\r') L--;
        int ind = 0; size_t k = 0; while (k < L && s[i + k] == ' ') { k++; ind++; }
        if (k < L && s[i + k] == '\t') { if (err) snprintf(err, en, "line %d: tabs are not allowed for indentation", y.nl + 1); free(y.l); return NULL; }
        if ((size_t)y.nl == cap) { cap *= 2; line_t *nl2 = realloc(y.l, cap * sizeof *y.l); if (!nl2) { free(y.l); return NULL; } y.l = nl2; }
        y.l[y.nl++] = (line_t){ s + i + k, L - k, ind };
        if (L - k >= 3 && !strncmp(s + i + k, "---", 3) && y.nl > 1) { if (err) snprintf(err, en, "line %d: multiple documents are not supported", y.nl); free(y.l); return NULL; }
        if (L - k >= 3 && !strncmp(s + i + k, "---", 3)) y.l[y.nl - 1].n = 0; /* leading document marker */
        i = e + 1;
    }
    while (y.i < y.nl && blank_or_comment(&y.l[y.i])) y.i++;
    aj *r = y.i < y.nl ? node(&y, y.l[y.i].ind) : aj_new(AJ_OBJ);
    while (r && y.i < y.nl && blank_or_comment(&y.l[y.i])) y.i++;
    if (r && y.i < y.nl) { fail(&y, "unexpected content"); aj_free(r); r = NULL; }
    if (r && r->t != AJ_OBJ) { if (err && !err[0]) snprintf(err, en, "the top level must be a mapping"); aj_free(r); r = NULL; }
    free(y.l);
    return r;
}
