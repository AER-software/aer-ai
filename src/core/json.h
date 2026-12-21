/* Bounded JSON: a DOM parser into one owned allocation tree and a string-builder writer.
 * Limits (depth, bytes) are enforced at parse time; input is untrusted. */
#ifndef AA_JSON_H
#define AA_JSON_H
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
#include <stdbool.h>

/* growable byte buffer; on allocation failure it sets oom and further appends are no-ops */
typedef struct { char *p; size_t n, cap; bool oom; } aa_buf;
void aa_buf_free(aa_buf *b);
void aa_buf_put(aa_buf *b, const void *s, size_t n);
void aa_buf_puts(aa_buf *b, const char *s);
void aa_buf_putc(aa_buf *b, char c);
void aa_buf_printf(aa_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
const char *aa_buf_cstr(aa_buf *b); /* NUL-terminated view (never NULL) */
char *aa_buf_take(aa_buf *b);       /* caller frees; buffer reset */

typedef enum { AJ_NULL, AJ_FALSE, AJ_TRUE, AJ_NUM, AJ_STR, AJ_ARR, AJ_OBJ } aj_type;
typedef struct aj aj;
struct aj {
    aj_type t;
    char *key;          /* member name when inside an object */
    char *s; size_t sn; /* string value (NUL-terminated, may contain NUL) */
    double num;
    aj *child, *next;   /* first child / next sibling */
    size_t len;         /* number of children */
};

#define AJ_MAX_DEPTH 64
aj *aj_parse(const char *s, size_t n, const char **err); /* NULL on error, err static msg */
void aj_free(aj *v);
aj *aj_get(const aj *obj, const char *key);              /* NULL if absent or not object */
const char *aj_str(const aj *obj, const char *key, const char *dflt);
double aj_num(const aj *obj, const char *key, double dflt);
/* JSON numbers come from agents and remote callers: converting an out-of-range double to an
 * integer is undefined behaviour, so integer reads go through AJ_INT, which clamps first
 * (64-bit types to +-9e15, exactly representable; NaN to the low bound). */
double aj_numr(const aj *obj, const char *key, double dflt, double lo, double hi);
#define AJ_LO_(T) _Generic((T)0, int: (double)INT_MIN, long: -9e15, long long: -9e15, default: 0.0)
#define AJ_HI_(T) _Generic((T)0, int: (double)INT_MAX, unsigned: (double)UINT_MAX, default: 9e15)
#define AJ_INT(T, ...) ((T)aj_numr(__VA_ARGS__, AJ_LO_(T), AJ_HI_(T)))
bool aj_bool(const aj *obj, const char *key, bool dflt);
aj *aj_at(const aj *arr, size_t i);

/* writer helpers: caller manages commas via aa_jw */
typedef struct { aa_buf *b; int depth; bool keyed; bool first[AJ_MAX_DEPTH]; } aa_jw;
void jw_init(aa_jw *w, aa_buf *b);
void jw_obj(aa_jw *w);  void jw_end_obj(aa_jw *w);
void jw_arr(aa_jw *w);  void jw_end_arr(aa_jw *w);
void jw_key(aa_jw *w, const char *k);
void jw_str(aa_jw *w, const char *s);
void jw_strn(aa_jw *w, const char *s, size_t n);
void jw_int(aa_jw *w, long long v);
void jw_num(aa_jw *w, double v);
void jw_bool(aa_jw *w, bool v);
void jw_null(aa_jw *w);
void jw_raw(aa_jw *w, const char *json); /* already-valid JSON value */
void jw_value(aa_jw *w, const aj *v);    /* re-serialize a parsed value */
/* convenience key+value */
void jw_kstr(aa_jw *w, const char *k, const char *s);
void jw_kint(aa_jw *w, const char *k, long long v);
void jw_kbool(aa_jw *w, const char *k, bool v);
void aa_json_escape(aa_buf *b, const char *s, size_t n);

/* mutation helpers (owned trees) */
aj *aj_new(aj_type t);
aj *aj_new_str(const char *s);
aj *aj_new_num(double d);
aj *aj_clone(const aj *v);
void aj_set(aj *obj, const char *key, aj *val);   /* replaces existing key; takes ownership */
void aj_set_str(aj *obj, const char *key, const char *s);
void aj_set_num(aj *obj, const char *key, double d);
void aj_set_bool(aj *obj, const char *key, bool b);
void aj_del(aj *obj, const char *key);
void aj_push(aj *arr, aj *val);                    /* takes ownership */
aj *aj_detach_at(aj *arr, size_t i);               /* removes and returns element i */
void aj_insert_at(aj *arr, size_t i, aj *val);
char *aj_dump(const aj *v);                         /* malloc'd JSON text */
#endif
