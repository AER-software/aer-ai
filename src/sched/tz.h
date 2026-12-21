/* Time zones without process-global state: a TZif (RFC 8536) reader with a per-zone cache,
 * transitions from the file and the POSIX TZ footer rule for instants after the last one.
 * Thread-compatible after load (zones are immutable once cached; loading takes a mutex). */
#ifndef AA_TZ_H
#define AA_TZ_H
#include <stdbool.h>
#include <stdint.h>

typedef struct aa_tz aa_tz;
typedef struct { int year, mon, mday, hour, min, sec, wday, yday; int32_t gmtoff; bool isdst; char abbr[8]; } aa_civil;

/* zone "" or NULL = the system zone (TZ env, else /etc/localtime, else UTC). NULL if unknown. */
const aa_tz *aa_tz_get(const char *zone);
/* UTC seconds → local civil time. */
void aa_tz_local(const aa_tz *z, int64_t t, aa_civil *out);
/* Local wall time → the UTC instants that show it: 0 (gap), 1, or 2 (fall-back repeat),
 * ascending. Fields are normalised first (mday may overflow, like mktime). */
int aa_tz_from_local(const aa_tz *z, int year, int mon, int mday, int hour, int min, int sec, int64_t out[2]);
/* Days since 1970-01-01 for a proleptic Gregorian date (month 1..12, day may overflow). */
int64_t aa_days_from_civil(int64_t y, int m, int d);
#endif
