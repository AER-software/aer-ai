/* TZif reader. Civil-date arithmetic after H. Hinnant's days_from_civil/civil_from_days
 * (public-domain algorithms, reimplemented). */
#include "tz.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXZ 64
#define MAXT 2400
#define MAXTYPE 32

typedef struct { int32_t off; bool dst; char abbr[8]; } ttype;
typedef struct { int kind; int m, w, d, jday; int32_t secs; } prule; /* kind: 0 Mm.w.d, 1 Jn, 2 n */
struct aa_tz {
    char name[96];
    int64_t *at; uint8_t *idx; int nt;   /* transitions (UTC seconds) and the type after each */
    ttype ty[MAXTYPE]; int ntype;
    int first_type;                       /* type before the first transition */
    bool has_rule, rule_dst;              /* POSIX footer */
    ttype rstd, rdst; prule rs, re;
};

static aa_tz *cache[MAXZ]; static int ncache;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

int64_t aa_days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}
static void civil_from_days(int64_t z, int *y, int *m, int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}
static bool leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

/* ---- POSIX TZ footer: std offset [dst [offset] [,start[/time],end[/time]]] ---- */
static const char *pname(const char *s, char *out) {
    size_t n = 0;
    if (*s == '<') { s++; while (*s && *s != '>') { if (n < 7) out[n++] = *s; s++; } if (*s == '>') s++; }
    else while ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) { if (n < 7) out[n++] = *s; s++; }
    out[n] = 0;
    return n ? s : NULL;
}
static const char *ptime(const char *s, int32_t *secs) { /* [+-]hh[:mm[:ss]], hours may be up to 167 */
    int sign = 1; if (*s == '+' || *s == '-') { if (*s == '-') sign = -1; s++; }
    if (*s < '0' || *s > '9') return NULL;
    int h = 0, m = 0, sec = 0;
    while (*s >= '0' && *s <= '9') h = h * 10 + (*s++ - '0');
    if (*s == ':') { s++; while (*s >= '0' && *s <= '9') m = m * 10 + (*s++ - '0'); if (*s == ':') { s++; while (*s >= '0' && *s <= '9') sec = sec * 10 + (*s++ - '0'); } }
    *secs = sign * (h * 3600 + m * 60 + sec);
    return s;
}
static const char *prulep(const char *s, prule *r) {
    r->secs = 7200;
    if (*s == 'M') {
        r->kind = 0; s++;
        r->m = (int)strtol(s, (char **)&s, 10); if (*s++ != '.') return NULL;
        r->w = (int)strtol(s, (char **)&s, 10); if (*s++ != '.') return NULL;
        r->d = (int)strtol(s, (char **)&s, 10);
        if (r->m < 1 || r->m > 12 || r->w < 1 || r->w > 5 || r->d < 0 || r->d > 6) return NULL;
    } else if (*s == 'J') { r->kind = 1; s++; r->jday = (int)strtol(s, (char **)&s, 10); }
    else if (*s >= '0' && *s <= '9') { r->kind = 2; r->jday = (int)strtol(s, (char **)&s, 10); }
    else return NULL;
    if (*s == '/') { s = ptime(s + 1, &r->secs); if (!s) return NULL; }
    return s;
}
static bool parse_footer(aa_tz *z, const char *s) {
    int32_t o;
    if (!(s = pname(s, z->rstd.abbr)) || !(s = ptime(s, &o))) return false;
    z->rstd.off = -o; z->rstd.dst = false; z->has_rule = true;
    if (!*s) { z->rule_dst = false; return true; }
    if (!(s = pname(s, z->rdst.abbr))) return false;
    z->rdst.off = z->rstd.off + 3600; z->rdst.dst = true;
    if (*s && *s != ',') { if (!(s = ptime(s, &o))) return false; z->rdst.off = -o; }
    if (*s != ',') return false; /* shortcut: rule-less DST (US default rules) is not supported; such zones fall back to transitions only */
    if (!(s = prulep(s + 1, &z->rs)) || *s != ',' || !(s = prulep(s + 1, &z->re))) return false;
    z->rule_dst = true;
    return true;
}
/* local-standard-or-current seconds since epoch at which rule r occurs in year y (wall clock of `off`) */
static int64_t rule_at(const prule *r, int y, int32_t off) {
    int64_t day;
    if (r->kind == 0) {
        int64_t first = aa_days_from_civil(y, r->m, 1);
        int wd = (int)((first + 4) % 7); if (wd < 0) wd += 7; /* 1970-01-01 was a Thursday */
        int64_t d = first + ((r->d - wd + 7) % 7) + 7 * (r->w - 1);
        static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
        int ml = mdays[r->m - 1] + (r->m == 2 && leap(y));
        while (d >= first + ml) d -= 7; /* week 5 = last */
        day = d;
    } else if (r->kind == 1) { int j = r->jday; if (leap(y) && j >= 60) j++; day = aa_days_from_civil(y, 1, 1) + j - 1; }
    else day = aa_days_from_civil(y, 1, 1) + r->jday;
    return day * 86400 + r->secs - off;
}
static const ttype *rule_type(const aa_tz *z, int64_t t) {
    if (!z->rule_dst) return &z->rstd;
    int y; int m, d; civil_from_days((t + z->rstd.off) / 86400 - ((t + z->rstd.off) % 86400 < 0), &y, &m, &d);
    int64_t s = rule_at(&z->rs, y, z->rstd.off), e = rule_at(&z->re, y, z->rdst.off);
    bool in = s < e ? (t >= s && t < e) : !(t >= e && t < s); /* southern hemisphere wraps the year */
    return in ? &z->rdst : &z->rstd;
}

/* ---- TZif ---- */
static int64_t be(const unsigned char *p, int n) { int64_t v = (p[0] & 0x80) ? -1 : 0; for (int i = 0; i < n; i++) v = (int64_t)((uint64_t)v << 8 | p[i]); return v; }
static aa_tz *load_file(const char *path, const char *name) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char *b = malloc(1 << 20);
    size_t n = b ? fread(b, 1, 1 << 20, f) : 0;
    fclose(f);
    if (n < 44 || memcmp(b, "TZif", 4)) { free(b); return NULL; }
    aa_tz *z = calloc(1, sizeof *z);
    snprintf(z->name, sizeof z->name, "%s", name);
    const unsigned char *p = b;
    int ver = b[4];
    int64_t cnt[6]; for (int i = 0; i < 6; i++) cnt[i] = be(b + 20 + 4 * i, 4);
    /* counts: isutcnt, isstdcnt, leapcnt, timecnt, typecnt, charcnt */
    int tsz = 4;
    if (ver >= '2') { /* skip the v1 block; use the 64-bit one */
        size_t skip = 44 + (size_t)(cnt[3] * 5 + cnt[4] * 6 + cnt[5] + cnt[2] * 8 + cnt[1] + cnt[0]);
        if (skip + 44 > n || memcmp(b + skip, "TZif", 4)) goto bad;
        p = b + skip; for (int i = 0; i < 6; i++) cnt[i] = be(p + 20 + 4 * i, 4);
        tsz = 8;
    }
    int64_t timecnt = cnt[3], typecnt = cnt[4], charcnt = cnt[5];
    if (timecnt < 0 || timecnt > MAXT || typecnt < 1 || typecnt > MAXTYPE || charcnt < 0) goto bad;
    size_t need = 44 + (size_t)(timecnt * tsz + timecnt + typecnt * 6 + charcnt + cnt[2] * (tsz + 4) + cnt[1] + cnt[0]);
    if ((size_t)(p - b) + need > n) goto bad;
    const unsigned char *q = p + 44;
    z->at = malloc(sizeof *z->at * (size_t)(timecnt ? timecnt : 1)); z->idx = malloc((size_t)(timecnt ? timecnt : 1));
    for (int64_t i = 0; i < timecnt; i++) z->at[i] = be(q + i * tsz, tsz);
    q += timecnt * tsz;
    for (int64_t i = 0; i < timecnt; i++) { z->idx[i] = q[i]; if (q[i] >= typecnt) goto bad; }
    q += timecnt;
    const unsigned char *chars = q + typecnt * 6;
    for (int64_t i = 0; i < typecnt; i++) {
        z->ty[i].off = (int32_t)be(q + i * 6, 4); z->ty[i].dst = q[i * 6 + 4] != 0;
        int ai = q[i * 6 + 5]; if (ai >= charcnt) ai = 0;
        snprintf(z->ty[i].abbr, sizeof z->ty[i].abbr, "%.*s", (int)strnlen((const char *)chars + ai, (size_t)(charcnt - ai)), chars + ai);
    }
    z->nt = (int)timecnt; z->ntype = (int)typecnt;
    z->first_type = 0;
    for (int i = 0; i < z->ntype; i++) if (!z->ty[i].dst) { z->first_type = i; break; }
    if (ver >= '2') { /* footer: \n<POSIX TZ>\n */
        const unsigned char *ft = p + need;
        if (ft < b + n && *ft == '\n') {
            char rule[128]; size_t k = 0; ft++;
            while (ft < b + n && *ft != '\n' && k < sizeof rule - 1) rule[k++] = (char)*ft++;
            rule[k] = 0;
            if (k && !parse_footer(z, rule)) z->has_rule = false;
        }
    }
    free(b);
    return z;
bad:
    free(b); free(z->at); free(z->idx); free(z);
    return NULL;
}
static bool safe_name(const char *z) {
    if (!*z || z[0] == '/' || strstr(z, "..") || strlen(z) > 80) return false;
    for (const char *c = z; *c; c++) if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || strchr("/_-+", *c))) return false;
    return true;
}
static aa_tz *utc_zone(void) {
    aa_tz *z = calloc(1, sizeof *z);
    snprintf(z->name, sizeof z->name, "UTC"); snprintf(z->ty[0].abbr, 8, "UTC"); z->ntype = 1;
    z->has_rule = true; z->rstd = z->ty[0];
    return z;
}
const aa_tz *aa_tz_get(const char *zone) {
    char key[96]; snprintf(key, sizeof key, "%s", zone ? zone : "");
    pthread_mutex_lock(&mu);
    for (int i = 0; i < ncache; i++) if (!strcmp(cache[i]->name, key)) { pthread_mutex_unlock(&mu); return cache[i]; }
    aa_tz *z = NULL;
    const char *nm = key;
    if (!*nm) { const char *e = getenv("TZ"); if (e && *e) nm = e[0] == ':' ? e + 1 : e; }
    if (!*nm) z = load_file("/etc/localtime", "");
    else if (!strcmp(nm, "UTC") || !strcmp(nm, "Etc/UTC") || !strcmp(nm, "GMT")) z = utc_zone();
    else if (safe_name(nm)) {
        static const char *dirs[] = { "/usr/share/zoneinfo", "/var/db/timezone/zoneinfo", "/etc/zoneinfo" };
        char p[256];
        for (int i = 0; i < 3 && !z; i++) { snprintf(p, sizeof p, "%s/%s", dirs[i], nm); z = load_file(p, key); }
    }
    if (!z && !*key) z = utc_zone(); /* unknown system zone: UTC rather than failure */
    if (z) {
        snprintf(z->name, sizeof z->name, "%s", key);
        if (ncache < MAXZ) cache[ncache++] = z;
        else { /* shortcut: bounded cache; beyond 64 zones the oldest stays and the new one leaks until exit */ }
    }
    pthread_mutex_unlock(&mu);
    return z;
}

static const ttype *type_at(const aa_tz *z, int64_t t) {
    if (z->nt == 0 || t >= z->at[z->nt - 1]) {
        if (z->has_rule && (z->nt == 0 || t >= z->at[z->nt - 1])) return rule_type(z, t);
        return &z->ty[z->nt ? z->idx[z->nt - 1] : z->first_type];
    }
    if (t < z->at[0]) return &z->ty[z->first_type];
    int lo = 0, hi = z->nt - 1; /* largest i with at[i] <= t */
    while (lo < hi) { int mid = (lo + hi + 1) / 2; if (z->at[mid] <= t) lo = mid; else hi = mid - 1; }
    return &z->ty[z->idx[lo]];
}

void aa_tz_local(const aa_tz *z, int64_t t, aa_civil *o) {
    const ttype *ty = type_at(z, t);
    int64_t l = t + ty->off;
    int64_t days = l / 86400, rem = l % 86400;
    if (rem < 0) { rem += 86400; days--; }
    civil_from_days(days, &o->year, &o->mon, &o->mday);
    o->hour = (int)(rem / 3600); o->min = (int)(rem % 3600 / 60); o->sec = (int)(rem % 60);
    o->wday = (int)((days + 4) % 7); if (o->wday < 0) o->wday += 7;
    o->yday = (int)(days - aa_days_from_civil(o->year, 1, 1));
    o->gmtoff = ty->off; o->isdst = ty->dst;
    snprintf(o->abbr, sizeof o->abbr, "%s", ty->abbr);
}

int aa_tz_from_local(const aa_tz *z, int year, int mon, int mday, int hour, int min, int sec, int64_t out[2]) {
    /* normalise month overflow, then let days carry the rest */
    int y = year + (mon - 1) / 12, m = (mon - 1) % 12; if (m < 0) { m += 12; y--; }
    int64_t local = aa_days_from_civil(y, m + 1, 1) * 86400 + (int64_t)(mday - 1) * 86400 + hour * 3600 + min * 60 + sec;
    /* every offset in effect within a day of this wall time is a candidate */
    int32_t offs[4]; int no = 0;
    for (int k = -1; k <= 1; k++) {
        int32_t o = type_at(z, local + k * 86400 - 0)->off;
        bool seen = false; for (int i = 0; i < no; i++) seen |= offs[i] == o;
        if (!seen && no < 4) offs[no++] = o;
        o = type_at(z, local + k * 86400 - type_at(z, local)->off)->off;
        seen = false; for (int i = 0; i < no; i++) seen |= offs[i] == o;
        if (!seen && no < 4) offs[no++] = o;
    }
    int n = 0;
    for (int i = 0; i < no && n < 2; i++) {
        int64_t u = local - offs[i];
        if (type_at(z, u)->off != offs[i]) continue; /* that offset is not in force then */
        bool dup = false; for (int k = 0; k < n; k++) dup |= out[k] == u;
        if (!dup) out[n++] = u;
    }
    if (n == 2 && out[0] > out[1]) { int64_t t = out[0]; out[0] = out[1]; out[1] = t; }
    return n;
}
