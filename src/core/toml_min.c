#include "core/toml_min.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *p, *e; int line; char *err; size_t en; aa_buf declared; } tp;

static bool fail(tp *t, const char *m) { if (!*t->err) snprintf(t->err, t->en, "line %d: %s", t->line, m); return false; }
static void ws(tp *t) { while (t->p < t->e && (*t->p == ' ' || *t->p == '\t')) t->p++; }
static void comment(tp *t) { if (t->p < t->e && *t->p == '#') while (t->p < t->e && *t->p != '\n') t->p++; }
/* end of a line: spaces, an optional comment, then a newline or the end */
static bool eol(tp *t) {
    ws(t); comment(t);
    if (t->p < t->e && *t->p == '\r') t->p++;
    if (t->p >= t->e) return true;
    if (*t->p != '\n') return fail(t, "unexpected text after the value");
    t->p++; t->line++; return true;
}
static bool bare(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; }

static void put_utf8(aa_buf *b, unsigned long c) {
    if (c < 0x80) aa_buf_putc(b, (char)c);
    else if (c < 0x800) { aa_buf_putc(b, (char)(0xC0 | (c >> 6))); aa_buf_putc(b, (char)(0x80 | (c & 0x3F))); }
    else if (c < 0x10000) { aa_buf_putc(b, (char)(0xE0 | (c >> 12))); aa_buf_putc(b, (char)(0x80 | ((c >> 6) & 0x3F))); aa_buf_putc(b, (char)(0x80 | (c & 0x3F))); }
    else { aa_buf_putc(b, (char)(0xF0 | (c >> 18))); aa_buf_putc(b, (char)(0x80 | ((c >> 12) & 0x3F))); aa_buf_putc(b, (char)(0x80 | ((c >> 6) & 0x3F))); aa_buf_putc(b, (char)(0x80 | (c & 0x3F))); }
}
/* a string at t->p (opening quote included) into b */
static bool str(tp *t, aa_buf *b, bool allow_multi) {
    char q = *t->p; bool lit = q == '\'';
    bool multi = allow_multi && t->e - t->p >= 3 && t->p[1] == q && t->p[2] == q;
    t->p += multi ? 3 : 1;
    if (multi) { if (t->p < t->e && *t->p == '\r') t->p++; if (t->p < t->e && *t->p == '\n') { t->p++; t->line++; } } /* a newline right after the opening is trimmed */
    for (;;) {
        if (t->p >= t->e) return fail(t, "unterminated string");
        char c = *t->p;
        if (c == q && (!multi || (t->e - t->p >= 3 && t->p[1] == q && t->p[2] == q))) {
            t->p += multi ? 3 : 1;
            if (multi) for (int k = 0; k < 2 && t->p < t->e && *t->p == q; k++) { aa_buf_putc(b, q); t->p++; } /* up to two quotes may end the content */
            return true;
        }
        if (c == '\n') { if (!multi) return fail(t, "newline in a single-line string"); t->line++; aa_buf_putc(b, c); t->p++; continue; }
        if ((unsigned char)c < 0x20 && c != '\t' && !(multi && c == '\r')) return fail(t, "control character in a string");
        if (c == 0x7F) return fail(t, "control character in a string");
        if (c != '\\' || lit) { aa_buf_putc(b, c); t->p++; continue; }
        t->p++; if (t->p >= t->e) return fail(t, "unterminated string");
        char x = *t->p++;
        switch (x) {
        case 'b': aa_buf_putc(b, '\b'); break; case 't': aa_buf_putc(b, '\t'); break; case 'n': aa_buf_putc(b, '\n'); break;
        case 'f': aa_buf_putc(b, '\f'); break; case 'r': aa_buf_putc(b, '\r'); break; case 'e': aa_buf_putc(b, 0x1B); break;
        case '"': aa_buf_putc(b, '"'); break; case '\\': aa_buf_putc(b, '\\'); break;
        case 'u': case 'U': {
            int nd = x == 'u' ? 4 : 8; unsigned long cp = 0;
            for (int k = 0; k < nd; k++) {
                if (t->p >= t->e) return fail(t, "short \\u escape");
                char h = *t->p++; int v = h >= '0' && h <= '9' ? h - '0' : (h | 32) >= 'a' && (h | 32) <= 'f' ? (h | 32) - 'a' + 10 : -1;
                if (v < 0) return fail(t, "bad \\u escape");
                cp = cp * 16 + (unsigned long)v;
            }
            if (!cp || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) return fail(t, "\\u escape is not a character (or is NUL)");
            put_utf8(b, cp); break;
        }
        default:
            if (multi && (x == ' ' || x == '\t' || x == '\n' || x == '\r')) { /* line-ending backslash: drop the newline and the next line's leading space */
                t->p--; while (t->p < t->e && (*t->p == ' ' || *t->p == '\t')) t->p++;
                if (t->p < t->e && *t->p == '\r') t->p++;
                if (t->p >= t->e || *t->p != '\n') return fail(t, "backslash in a string must end its line");
                while (t->p < t->e && (*t->p == ' ' || *t->p == '\t' || *t->p == '\n' || *t->p == '\r')) { if (*t->p == '\n') t->line++; t->p++; }
                break;
            }
            return fail(t, "unknown escape in a string");
        }
    }
}
/* one key part: bare, "basic" or 'literal' */
static bool key_part(tp *t, aa_buf *k) {
    ws(t);
    if (t->p < t->e && (*t->p == '"' || *t->p == '\'')) return str(t, k, false);
    const char *s = t->p; while (t->p < t->e && bare(*t->p)) t->p++;
    if (t->p == s) return fail(t, "expected a key");
    aa_buf_put(k, s, (size_t)(t->p - s)); return true;
}
/* dotted key into parts, each NUL-terminated in parts (count in *np) */
static bool key_path(tp *t, aa_buf *parts, int *np) {
    *np = 0;
    for (;;) {
        aa_buf k = {0}; if (!key_part(t, &k)) { aa_buf_free(&k); return false; }
        aa_buf_put(parts, k.p ? k.p : "", k.n); aa_buf_putc(parts, 0); aa_buf_free(&k);
        if (++*np > 32) return fail(t, "key or table name has more than 32 parts");
        ws(t);
        if (t->p < t->e && *t->p == '.') { t->p++; continue; }
        return true;
    }
}
/* walk/create tables along parts[0..n-1] from base; a non-table in the way is an error */
static aj *descend(tp *t, aj *base, const char *parts, int n) {
    aj *cur = base;
    for (int i = 0; i < n; i++, parts += strlen(parts) + 1) {
        aj *nx = aj_get(cur, parts);
        if (!nx) { nx = aj_new(AJ_OBJ); aj_set(cur, parts, nx); }
        else if (nx->t != AJ_OBJ) { fail(t, "key is already a value, not a table"); return NULL; }
        cur = nx;
    }
    return cur;
}
static aj *value(tp *t, int depth);
static aj *array(tp *t, int depth) {
    t->p++; aj *arr = aj_new(AJ_ARR);
    for (;;) {
        for (;;) { ws(t); comment(t); if (t->p < t->e && (*t->p == '\n' || *t->p == '\r')) { if (*t->p == '\n') t->line++; t->p++; continue; } break; }
        if (t->p >= t->e) { aj_free(arr); fail(t, "unterminated array"); return NULL; }
        if (*t->p == ']') { t->p++; return arr; }
        aj *v = value(t, depth + 1); if (!v) { aj_free(arr); return NULL; }
        aj_push(arr, v);
        for (;;) { ws(t); comment(t); if (t->p < t->e && (*t->p == '\n' || *t->p == '\r')) { if (*t->p == '\n') t->line++; t->p++; continue; } break; }
        if (t->p < t->e && *t->p == ',') { t->p++; continue; }
        if (t->p < t->e && *t->p == ']') { t->p++; return arr; }
        aj_free(arr); fail(t, "expected , or ] in an array"); return NULL;
    }
}
static aj *value(tp *t, int depth) {
    ws(t);
    if (depth > 32) { fail(t, "arrays nested too deep"); return NULL; }
    if (t->p >= t->e) { fail(t, "expected a value"); return NULL; }
    char c = *t->p;
    if (c == '"' || c == '\'') { aa_buf b = {0}; if (!str(t, &b, true)) { aa_buf_free(&b); return NULL; } aj *v = aj_new_str(b.p ? aa_buf_cstr(&b) : ""); aa_buf_free(&b); return v; }
    if (c == '[') return array(t, depth);
    if (c == '{') { fail(t, "inline tables are not supported"); return NULL; }
    if (t->e - t->p >= 4 && !strncmp(t->p, "true", 4) && (t->e - t->p == 4 || !bare(t->p[4]))) { t->p += 4; return aj_new(AJ_TRUE); }
    if (t->e - t->p >= 5 && !strncmp(t->p, "false", 5) && (t->e - t->p == 5 || !bare(t->p[5]))) { t->p += 5; return aj_new(AJ_FALSE); }
    /* a number: digits with single underscores between them, optional sign, fraction and exponent */
    char num[64]; size_t k = 0; const char *s = t->p; bool dig = false, prev_us = false, frac = false;
    if (t->p < t->e && (*t->p == '+' || *t->p == '-')) num[k++] = *t->p++;
    while (t->p < t->e) {
        if (k + 3 > sizeof num) { fail(t, "number too long"); return NULL; } /* room for a digit, an exponent sign and the NUL */
        char d = *t->p;
        if (d >= '0' && d <= '9') { num[k++] = d; dig = true; prev_us = false; }
        else if (d == '_' && dig && !prev_us) prev_us = true;
        else if ((d == '.' || d == 'e' || d == 'E') && dig && !prev_us) { num[k++] = d; frac = true; dig = false; if ((d == 'e' || d == 'E') && t->p + 1 < t->e && (t->p[1] == '+' || t->p[1] == '-')) { t->p++; num[k++] = *t->p; } }
        else break;
        t->p++;
    }
    num[k] = 0;
    if (!dig || prev_us) { t->p = s; fail(t, "expected a value (string, number, true/false or array)"); return NULL; }
    if (t->p < t->e && (*t->p == ':' || *t->p == 'T' || (*t->p == '-' && !frac))) { fail(t, "dates and times are not supported"); return NULL; }
    if (!frac && ((num[0] == '0' && num[1]) || ((num[0] == '+' || num[0] == '-') && num[1] == '0' && num[2]))) { fail(t, "leading zeros are not allowed"); return NULL; }
    char *end; double d = strtod(num, &end);
    if (*end) { fail(t, "bad number"); return NULL; }
    return aj_new_num(d);
}
static bool declared_before(tp *t, const char *path) {
    for (const char *p = t->declared.p; p && p < t->declared.p + t->declared.n; p += strlen(p) + 1) if (!strcmp(p, path)) return true;
    aa_buf_puts(&t->declared, path); aa_buf_putc(&t->declared, 0); return false;
}

aj *aa_toml_parse(const char *s, size_t n, char *err, size_t en) {
    char dummy[8]; if (!err || !en) { err = dummy; en = sizeof dummy; }
    err[0] = 0;
    if (n > AA_TOML_MAX) { snprintf(err, en, "over %d KiB", AA_TOML_MAX / 1024); return NULL; }
    tp t = { s, s + n, 1, err, en, {0} };
    if (n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) t.p += 3;
    aj *root = aj_new(AJ_OBJ), *cur = root;
    bool ok = true;
    while (ok && t.p < t.e) {
        ws(&t); comment(&t);
        if (t.p < t.e && (*t.p == '\n' || *t.p == '\r')) { if (*t.p == '\n') t.line++; t.p++; continue; }
        if (t.p >= t.e) break;
        aa_buf parts = {0}; int np = 0;
        if (*t.p == '[') {
            t.p++;
            if (t.p < t.e && *t.p == '[') { ok = fail(&t, "arrays of tables ([[...]]) are not supported"); aa_buf_free(&parts); break; }
            ok = key_path(&t, &parts, &np);
            if (ok) { ws(&t); if (t.p >= t.e || *t.p != ']') ok = fail(&t, "expected ] after a table name"); else t.p++; }
            if (ok) { /* the path, dot-joined with NULs turned to dots, names the table once */
                char path[1024]; size_t L = parts.n < sizeof path ? parts.n : sizeof path - 1; memcpy(path, parts.p, L); path[L] = 0;
                for (size_t i = 0; i + 1 < L; i++) if (!path[i]) path[i] = '\x1f';
                if (declared_before(&t, path)) ok = fail(&t, "table defined twice");
            }
            if (ok) { cur = descend(&t, root, parts.p, np); ok = cur != NULL; }
            if (ok) ok = eol(&t);
        } else {
            ok = key_path(&t, &parts, &np);
            if (ok) { ws(&t); if (t.p >= t.e || *t.p != '=') ok = fail(&t, "expected = after a key"); else t.p++; }
            aj *tbl = NULL; const char *last = NULL;
            if (ok) { last = parts.p; for (int i = 0; i < np - 1; i++) last += strlen(last) + 1; tbl = descend(&t, cur, parts.p, np - 1); ok = tbl != NULL; }
            if (ok && aj_get(tbl, last)) ok = fail(&t, "duplicate key");
            aj *v = ok ? value(&t, 0) : NULL;
            if (ok && !v) ok = false;
            if (ok) { aj_set(tbl, last, v); ok = eol(&t); }
        }
        aa_buf_free(&parts);
    }
    aa_buf_free(&t.declared);
    if (!ok) { aj_free(root); if (!*err) snprintf(err, en, "line %d: not understood", t.line); return NULL; }
    return root;
}
