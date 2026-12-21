#include "cron.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Zone switching uses TZ + tzset. The host is single-threaded for scheduling, so this is safe
 * there. shortcut: process-global TZ; move to a tz database reader if threads need zones. */
static char saved_tz[128]; static bool had_tz;
static void zone_push(const char *zone) {
    const char *t = getenv("TZ");
    had_tz = t != NULL;
    if (t) snprintf(saved_tz, sizeof saved_tz, "%s", t);
    if (zone && *zone) setenv("TZ", zone, 1); else unsetenv("TZ");
    tzset();
}
static void zone_pop(void) {
    if (had_tz) setenv("TZ", saved_tz, 1); else unsetenv("TZ");
    tzset();
}
bool aa_zone_valid(const char *zone) {
    if (!zone || !*zone) return true;
    if (strstr(zone, "..") || zone[0] == '/') return false;
    char p[256];
    const char *dirs[] = { "/usr/share/zoneinfo", "/var/db/timezone/zoneinfo", "/etc/zoneinfo" };
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof p, "%s/%s", dirs[i], zone);
        FILE *f = fopen(p, "rb");
        if (f) { char m[4]; size_t k = fread(m, 1, 4, f); fclose(f); if (k == 4 && !memcmp(m, "TZif", 4)) return true; }
    }
    return !strcmp(zone, "UTC");
}

void aa_fmt_time(int64_t ms, const char *zone, char *out, int n) {
    zone_push(zone);
    time_t t = (time_t)(ms / 1000);
    struct tm tm; localtime_r(&t, &tm);
    strftime(out, (size_t)n, "%Y-%m-%d %H:%M %Z", &tm);
    zone_pop();
}

/* ---- five-field cron ---- */
static int field(const char *s, int lo, int hi, uint64_t *bits, bool *star) {
    *bits = 0; if (star) *star = false;
    char buf[128]; snprintf(buf, sizeof buf, "%s", s);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int a = lo, b = hi, step = 1;
        char *slash = strchr(tok, '/');
        if (slash) { *slash = 0; char *e; long st = strtol(slash + 1, &e, 10); if (*e || st < 1 || st > hi) return -1; step = (int)st; }
        if (!strcmp(tok, "*")) { if (star && !slash) *star = true; }
        else {
            char *dash = strchr(tok, '-'), *e;
            if (dash) *dash = 0;
            long x = strtol(tok, &e, 10); if (*e || e == tok) return -1;
            a = (int)x; b = slash ? hi : a;
            if (dash) { long y = strtol(dash + 1, &e, 10); if (*e) return -1; b = (int)y; }
        }
        if (hi == 7 && b == 7) b = 7; /* dow 7 = Sunday */
        if (a < lo || b > hi || a > b) return -1;
        for (int v = a; v <= b; v += step) *bits |= 1ull << (hi == 7 ? v % 7 : v);
    }
    return 0;
}
static int parse_cron(const char *in, aa_spec *sp) {
    char f[5][64]; int n = sscanf(in, "%63s %63s %63s %63s %63s", f[0], f[1], f[2], f[3], f[4]);
    if (n != 5) return -1;
    char extra[2]; if (sscanf(in, "%*s %*s %*s %*s %*s %1s", extra) == 1) return -1;
    uint64_t b;
    if (field(f[0], 0, 59, &sp->min, NULL)) return -1;
    if (field(f[1], 0, 23, &b, NULL)) return -1;
    sp->hour = (uint32_t)b;
    if (field(f[2], 1, 31, &b, &sp->dom_star)) return -1;
    sp->dom = (uint32_t)b;
    if (field(f[3], 1, 12, &b, NULL)) return -1;
    sp->mon = (uint16_t)b;
    if (field(f[4], 0, 7, &b, &sp->dow_star)) return -1;
    sp->dow = (uint8_t)b;
    sp->kind = AA_SPEC_CRON;
    snprintf(sp->text, sizeof sp->text, "cron %s", in);
    return 0;
}

static int hhmm(const char *s, int *h, int *m, const char **rest) {
    int hh, mm = 0, k = 0;
    if (sscanf(s, "%d:%d%n", &hh, &mm, &k) == 2 || (mm = 0, sscanf(s, "%d%n", &hh, &k) == 1)) {
        const char *r = s + k;
        while (*r == ' ') r++;
        if (!strncmp(r, "pm", 2) || !strncmp(r, "am", 2)) {
            if (hh < 1 || hh > 12) return -1;
            hh = hh % 12 + (r[0] == 'p' ? 12 : 0); r += 2;
        }
        if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return -1;
        *h = hh; *m = mm; if (rest) *rest = r; return 0;
    }
    return -1;
}
static const char *DOW[7] = { "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday" };

int aa_spec_parse(const char *in0, int64_t now, const char *zone, aa_spec *sp, const char **err) {
    memset(sp, 0, sizeof *sp);
    *err = NULL;
    if (!aa_zone_valid(zone)) { *err = "unknown time zone"; return -1; }
    char in[160]; size_t L = 0;
    for (const char *p = in0; *p && L < sizeof in - 1; p++) in[L++] = (char)tolower((unsigned char)*p);
    in[L] = 0;
    while (L && in[L - 1] == ' ') in[--L] = 0;
    char *s = in; while (*s == ' ') s++;
    if (!*s) { *err = "empty schedule: say when, e.g. \"every weekday at 09:00\""; return -1; }
    if (isdigit((unsigned char)*s) || *s == '*') {
        if (!parse_cron(s, sp)) return 0;
        if (strchr(s, ' ') && strlen(s) > 8) { *err = "invalid cron expression: expected five fields (minute hour day month weekday)"; return -1; }
    }
    long n; char unit[32]; int k = 0;
    if (sscanf(s, "every %ld %31s%n", &n, unit, &k) == 2 && !s[k]) {
        int64_t u = !strncmp(unit, "minute", 6) || !strcmp(unit, "min") || !strcmp(unit, "mins") ? 60000
                  : !strncmp(unit, "hour", 4) ? 3600000 : !strncmp(unit, "day", 3) ? 86400000 : 0;
        if (!u || n < 1 || n > 100000) { *err = "interval must be N minutes, hours or days"; return -1; }
        sp->kind = AA_SPEC_INTERVAL; sp->interval_ms = n * u; sp->anchor_ms = now;
        snprintf(sp->text, sizeof sp->text, "every %ld %s", n, unit);
        return 0;
    }
    if (!strcmp(s, "every minute")) { sp->kind = AA_SPEC_INTERVAL; sp->interval_ms = 60000; sp->anchor_ms = now; snprintf(sp->text, sizeof sp->text, "every minute"); return 0; }
    if (!strcmp(s, "every hour") || !strcmp(s, "hourly")) { sp->kind = AA_SPEC_INTERVAL; sp->interval_ms = 3600000; sp->anchor_ms = now; snprintf(sp->text, sizeof sp->text, "every hour"); return 0; }
    if (sscanf(s, "in %ld %31s%n", &n, unit, &k) == 2 && !s[k]) {
        int64_t u = !strncmp(unit, "minute", 6) || !strcmp(unit, "min") || !strcmp(unit, "mins") ? 60000 : !strncmp(unit, "hour", 4) ? 3600000 : !strncmp(unit, "day", 3) ? 86400000 : !strncmp(unit, "second", 6) ? 1000 : 0;
        if (!u || n < 1) { *err = "say \"in N minutes\", \"in N hours\" or \"in N days\""; return -1; }
        sp->kind = AA_SPEC_ONCE; sp->once_ms = now + n * u;
        snprintf(sp->text, sizeof sp->text, "once, in %ld %s", n, unit);
        return 0;
    }
    /* day selector then "at" times */
    uint8_t dow = 0; const char *rest = NULL; bool tomorrow = false, today = false;
    if (!strncmp(s, "every weekday", 13)) { dow = 0x3E; rest = s + 13; }
    else if (!strncmp(s, "weekdays", 8)) { dow = 0x3E; rest = s + 8; }
    else if (!strncmp(s, "every weekend", 13)) { dow = 0x41; rest = s + 13; }
    else if (!strncmp(s, "every day", 9)) { dow = 0x7F; rest = s + 9; }
    else if (!strncmp(s, "daily", 5)) { dow = 0x7F; rest = s + 5; }
    else if (!strncmp(s, "tomorrow", 8)) { tomorrow = true; rest = s + 8; }
    else if (!strncmp(s, "today", 5)) { today = true; rest = s + 5; }
    else if (!strncmp(s, "at ", 3)) { today = true; rest = s; }
    else if (!strncmp(s, "every ", 6)) {
        const char *p = s + 6;
        for (;;) {
            int hit = -1;
            for (int d = 0; d < 7; d++) { size_t l = strlen(DOW[d]); if (!strncmp(p, DOW[d], l)) { hit = d; p += l; if (*p == 's') p++; break; } if (!strncmp(p, DOW[d], 3) && !isalpha((unsigned char)p[3])) { hit = d; p += 3; break; } }
            if (hit < 0) break;
            dow |= (uint8_t)(1u << hit);
            while (*p == ' ' || *p == ',') p++;
            if (!strncmp(p, "and ", 4)) p += 4;
        }
        if (dow) rest = p;
    }
    if (!rest) { *err = "unrecognised schedule; try \"every weekday at 09:00\", \"every 2 hours\", \"in 30 minutes\" or a five-field cron"; return -1; }
    while (*rest == ' ') rest++;
    if (!*rest) {
        if (tomorrow || today) { *err = "at what time? e.g. \"tomorrow at 09:00\""; return -1; }
        *err = "at what time? e.g. \"every day at 09:00\""; return -1;
    }
    if (strncmp(rest, "at ", 3)) { *err = "expected \"at HH:MM\""; return -1; }
    rest += 3;
    uint64_t mins = 0; uint32_t hours = 0; int nt = 0, H = 0, M = 0;
    int pairs[8][2];
    while (*rest) {
        while (*rest == ' ' || *rest == ',') rest++;
        if (!strncmp(rest, "and ", 4)) { rest += 4; continue; }
        if (!*rest) break;
        if (hhmm(rest, &H, &M, &rest)) { *err = "time must be HH:MM (24-hour) or H am/pm"; return -1; }
        if (nt == 8) { *err = "at most 8 times per schedule"; return -1; }
        pairs[nt][0] = H; pairs[nt][1] = M; nt++;
        mins |= 1ull << M; hours |= 1u << H;
    }
    if (!nt) { *err = "expected a time"; return -1; }
    if (tomorrow || today) {
        if (nt != 1) { *err = "give one time for a one-off run"; return -1; }
        zone_push(zone);
        time_t t = (time_t)(now / 1000); struct tm tm; localtime_r(&t, &tm);
        tm.tm_mday += tomorrow; tm.tm_hour = H; tm.tm_min = M; tm.tm_sec = 0; tm.tm_isdst = -1;
        time_t f = mktime(&tm);
        zone_pop();
        if (today && (int64_t)f * 1000 <= now) { *err = "that time has already passed today; say \"tomorrow at ...\""; return -1; }
        sp->kind = AA_SPEC_ONCE; sp->once_ms = (int64_t)f * 1000;
        snprintf(sp->text, sizeof sp->text, "once, %s at %02d:%02d", tomorrow ? "tomorrow" : "today", H, M);
        return 0;
    }
    /* several times with differing minutes cannot be a cross-product; reject rather than over-fire */
    for (int i = 0; i < nt; i++) for (int j = 0; j < nt; j++)
        if (pairs[i][1] != pairs[j][1] && pairs[i][0] != pairs[j][0]) { *err = "times with different minutes need separate schedules"; return -1; }
    sp->kind = AA_SPEC_CRON; sp->min = mins; sp->hour = hours; sp->dom = 0xFFFFFFFE; sp->dom_star = true;
    sp->mon = 0x1FFE; sp->dow = dow; sp->dow_star = dow == 0x7F;
    snprintf(sp->text, sizeof sp->text, "%s", s);
    return 0;
}

static bool day_ok(const aa_spec *sp, const struct tm *tm) {
    if (!(sp->mon >> (tm->tm_mon + 1) & 1)) return false;
    bool d = sp->dom >> tm->tm_mday & 1, w = sp->dow >> tm->tm_wday & 1;
    if (sp->dom_star && sp->dow_star) return true;
    if (sp->dom_star) return w;
    if (sp->dow_star) return d;
    return d || w; /* POSIX cron: both restricted -> either matches */
}

int64_t aa_spec_next(const aa_spec *sp, int64_t after, const char *zone) {
    if (sp->kind == AA_SPEC_ONCE) return sp->once_ms > after ? sp->once_ms : -1;
    if (sp->kind == AA_SPEC_INTERVAL) {
        if (after < sp->anchor_ms) return sp->anchor_ms + sp->interval_ms;
        int64_t k = (after - sp->anchor_ms) / sp->interval_ms + 1;
        return sp->anchor_ms + k * sp->interval_ms;
    }
    zone_push(zone);
    time_t t0 = (time_t)(after / 1000);
    struct tm day; localtime_r(&t0, &day);
    int64_t best = -1;
    /* walk calendar days (<= 5 years, 1827 iterations worst case); inside a day only the set
     * hour/minute bits are visited, so the cost is O(days + fires) not O(minutes) */
    for (int dd = 0; dd < 1827 && best < 0; dd++) {
        struct tm d = day; d.tm_mday += dd; d.tm_hour = 12; d.tm_min = 0; d.tm_sec = 0; d.tm_isdst = -1;
        mktime(&d); /* normalise date */
        if (!day_ok(sp, &d)) continue;
        for (int h = 0; h < 24 && best < 0; h++) {
            if (!(sp->hour >> h & 1)) continue;
            for (int m = 0; m < 60; m++) {
                if (!(sp->min >> m & 1)) continue;
                /* A wall time has 0 (gap), 1 or 2 (fall-back) real instants. It fires once, at the
                 * first instant, so the repeated hour never fires twice. */
                int64_t first = -1;
                for (int isdst = 0; isdst <= 1; isdst++) {
                    struct tm c = d; c.tm_hour = h; c.tm_min = m; c.tm_sec = 0; c.tm_isdst = isdst;
                    time_t f = mktime(&c);
                    struct tm back; localtime_r(&f, &back);
                    if (back.tm_hour != h || back.tm_min != m || back.tm_mday != d.tm_mday) continue; /* gap */
                    if (back.tm_isdst != isdst) continue; /* this interpretation does not exist */
                    int64_t ms = (int64_t)f * 1000;
                    if (first < 0 || ms < first) first = ms;
                }
                if (first > after && (best < 0 || first < best)) best = first;
                if (best >= 0) break;
            }
        }
    }
    zone_pop();
    return best;
}
