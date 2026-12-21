/* Minimal test harness: CHECK records failures and continues; main returns nonzero on any. */
#ifndef AA_T_H
#define AA_T_H
#include <stdio.h>
#include <string.h>
static int t_fail, t_pass;
#define CHECK(c) do { if (c) t_pass++; else { t_fail++; fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); if (_a && _b && !strcmp(_a, _b)) t_pass++; else { t_fail++; fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _a ? _a : "(null)", _b ? _b : "(null)"); } } while (0)
#define T_DONE() (printf("%s: %d passed, %d failed\n", __FILE__, t_pass, t_fail), t_fail != 0)
#endif
