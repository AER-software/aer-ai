/* F037 terminal history: search the persisted term log of a session in constant memory, and show
 * what is retained (hot window in memory, bytes on disk, bytes dropped by the retention policy). */
#include "cmd_int.h"
#include <sys/stat.h>

/* strip ANSI CSI/OSC sequences and CR in place; returns the new length */
static size_t strip_ansi(char *s, size_t n) {
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == 0x1b && i + 1 < n && s[i + 1] == '[') { i += 2; while (i < n && !((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7e)) i++; continue; }
        if (ch == 0x1b && i + 1 < n && s[i + 1] == ']') { i += 2; while (i < n && s[i] != 0x07 && !(s[i] == 0x1b && i + 1 < n && s[i + 1] == '\\')) i++; if (i < n && s[i] == 0x1b) i++; continue; }
        if (ch == '\r') continue;
        s[w++] = s[i];
    }
    return w;
}
static unsigned long long dropped_bytes(aa_host *h, const char *sid) {
    char dp[1200]; aa_host_term_path(h, sid, 2, dp, sizeof dp);
    unsigned long long d = 0; FILE *f = fopen(dp, "r"); if (f) { if (fscanf(f, "%llu", &d) != 1) d = 0; fclose(f); }
    return d;
}
static aj *vis_session(aa_host *h, const aa_caller *c, const char *sid) { aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; return s && cmd_visible(h, c, s) ? s : NULL; }

#define SHOW 400 /* characters of a matching line returned */
typedef struct { long long line; char text[SHOW + 1]; } hit_t;

CMD(c_terminal_search) {
    const char *sid = sarg(a, "session_id"), *q = sarg(a, "query");
    if (!vis_session(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    if (!q || !*q || strlen(q) > 512) FAIL(E_INVALID, "query: 1-512 characters");
    int max = AJ_INT(int, a, "max_results", 50); if (max < 1) max = 1; if (max > 500) max = 500;
    bool newest = aj_bool(a, "newest_first", false);
    hit_t *hits = calloc((size_t)max, sizeof *hits);
    enum { CAP = 65536 }; char *buf = malloc(CAP + 1);
    if (!hits || !buf) { free(hits); free(buf); FAIL(E_INTERNAL, "out of memory"); }
    long long line_no = 0, total = 0; size_t bn = 0; bool long_lines = false;
    /* the rotated (older) file first, then the current one; streamed line by line */
    for (int which = 1; which >= 0; which--) {
        char lp[1200]; aa_host_term_path(h, sid, which, lp, sizeof lp);
        FILE *f = fopen(lp, "rb"); if (!f) continue;
        for (;;) {
            int ch = fgetc(f);
            if (ch != EOF && ch != '\n') { if (bn < CAP) buf[bn++] = (char)ch; else long_lines = true; continue; }
            if (ch == EOF && !bn) break;
            line_no++;
            size_t L = strip_ansi(buf, bn); buf[L] = 0; bn = 0;
            if (strstr(buf, q)) {
                long long k = total++;
                if (newest || k < max) { hit_t *x = &hits[k % max]; x->line = line_no; snprintf(x->text, sizeof x->text, "%s", buf); }
            }
            if (ch == EOF) break;
        }
        fclose(f);
    }
    free(buf);
    long long shown = total < max ? total : max;
    jw_key(w, "matches"); jw_arr(w);
    for (long long i = 0; i < shown; i++) {
        long long idx = newest ? (total - 1 - i) % max : i;
        jw_obj(w); jw_kint(w, "line", hits[idx].line); jw_kstr(w, "text", hits[idx].text); jw_end_obj(w);
    }
    jw_end_arr(w); free(hits);
    jw_kint(w, "lines_scanned", line_no); jw_kint(w, "total_matches", total); jw_kbool(w, "more", total > max);
    if (long_lines) jw_kstr(w, "long_lines", "lines over 64 KiB were searched in their first 64 KiB only");
    unsigned long long d = dropped_bytes(h, sid);
    jw_kint(w, "dropped_bytes", (long long)d);
    if (d) jw_kstr(w, "note", "older output was removed by the retention policy and was not searched");
    return 0;
}

CMD(c_terminal_history) {
    const char *sid = sarg(a, "session_id");
    if (!vis_session(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    aa_transcript *t = aa_host_transcript(h, sid);
    jw_key(w, "memory"); jw_obj(w);
    jw_kint(w, "bytes", t ? (long long)t->pty_bytes : 0); jw_kint(w, "lines", t ? (long long)t->pty_lines : 0);
    jw_kint(w, "evicted_chunks", t ? (long long)t->evicted_events : 0);
    if (t && t->evicted_to_seq) jw_kint(w, "evicted_through_seq", t->evicted_to_seq);
    jw_kstr(w, "policy", "at least 2000 lines; trimmed to 3 MiB above 4 MiB (fewer lines only above 16 MiB)");
    jw_end_obj(w);
    long long disk = 0;
    for (int which = 0; which < 2; which++) { char lp[1200]; aa_host_term_path(h, sid, which, lp, sizeof lp); struct stat st; if (!stat(lp, &st)) disk += (long long)st.st_size; }
    jw_key(w, "disk"); jw_obj(w);
    jw_kint(w, "bytes", disk); jw_kint(w, "dropped_bytes", (long long)dropped_bytes(h, sid));
    { char pol[200]; snprintf(pol, sizeof pol, "up to %llu MiB per session kept on this computer (terminal.retention_mb, terminal.retention_days); older output is removed and counted", (unsigned long long)(aa_host_term_keep(h) >> 20)); jw_kstr(w, "policy", pol); }
    jw_end_obj(w);
    return 0;
}
