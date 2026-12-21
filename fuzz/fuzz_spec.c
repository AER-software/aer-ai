/* Schedule expressions: natural language, delays, intervals, cron, time zones. */
#include "sched/cron.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    if (n > 512) return 0;
    char s[513]; memcpy(s, d, n); s[n] = 0;
    static const char *zones[] = { "UTC", "Europe/Bucharest", "America/New_York", "Australia/Lord_Howe" };
    for (int z = 0; z < 4; z++) { aa_spec sp; const char *e; (void)aa_spec_parse(s, 1766361600000LL, zones[z], &sp, &e); }
    return 0;
}
