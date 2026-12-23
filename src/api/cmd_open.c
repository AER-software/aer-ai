/* F068: hand a file to the person's editor at a line, or reveal it in the file manager.
 * Only known editors, resolved on PATH, with a fixed argument shape: a request cannot name a
 * command. People only (an agent must not pop windows on the person's screen). */
#include "cmd_int.h"
#include "git/git.h"
#include "platform/proc.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { const char *name, *exe, *shape; } editor_t; /* shape: g = "-g F:L", c = "F:L", l = "--line L F", x = "-l L F" */
static const editor_t EDITORS[] = {
    { "code", "code", "g" }, { "cursor", "cursor", "g" }, { "windsurf", "windsurf", "g" }, { "zed", "zed", "c" },
    { "subl", "subl", "c" }, { "idea", "idea", "l" }, { "fleet", "fleet", "c" }, { "xed", "xed", "x" },
};
CMD(c_open_editor) {
    if (c && c->session_id) FAIL(E_DENIED, "opening apps on the person's screen is for people");
    const char *sid = sarg(a, "session_id"), *rel = sarg(a, "path");
    aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s)) FAIL(E_NOT_FOUND, "session not found");
    if (!rel) FAIL(E_INVALID, "path is required");
    char root[PATH_MAX], full[PATH_MAX], want[PATH_MAX];
    if (!realpath(aj_str(s, "cwd", "."), root)) FAIL(E_NOT_FOUND, "the session folder is gone");
    if (sarg(a, "relative_to") && !strcmp(sarg(a, "relative_to"), "checkout")) { /* git's paths count from the top of the checkout */
        aa_buf t = {0}; const char *ta[] = { "rev-parse", "--show-toplevel", NULL };
        if (aa_git(root, ta, &t, 10000) || !t.n) { aa_buf_free(&t); FAIL(E_NOT_FOUND, "not a git checkout"); }
        while (t.n && t.p[t.n - 1] == '\n') t.n--;
        char tp[PATH_MAX]; snprintf(tp, sizeof tp, "%.*s", (int)t.n, t.p); aa_buf_free(&t);
        char sess[PATH_MAX]; snprintf(sess, sizeof sess, "%s", root);
        if (!realpath(tp, root)) FAIL(E_NOT_FOUND, "the checkout is gone");
        size_t tl = strlen(root); /* the top must hold the session folder: a repository's core.worktree can point anywhere */
        if (strncmp(sess, root, tl) || (sess[tl] != '/' && sess[tl] != 0)) FAIL(E_DENIED, "the checkout's work tree is outside the session folder's repository");
    }
    snprintf(want, sizeof want, "%s/%s", root, rel);
    if (rel[0] == '/' ? !realpath(rel, full) : !realpath(want, full)) FAIL(E_NOT_FOUND, "no such file");
    size_t rl = strlen(root);
    if (strncmp(full, root, rl) || (full[rl] != '/' && full[rl] != 0)) FAIL(E_DENIED, "only files inside the session's folder");
    long line = AJ_INT(long, a, "line", 1); if (line < 1) line = 1;
    char exe[PATH_MAX], fl[PATH_MAX + 32], ln[32];
    const char *argv[8]; int n = 0;
    snprintf(ln, sizeof ln, "%ld", line);
    if (aj_bool(a, "reveal", false)) {
#if defined(__APPLE__)
        argv[n++] = "/usr/bin/open"; argv[n++] = "-R"; argv[n++] = full;
#else
        if (aa_which("xdg-open", root, exe, sizeof exe)) FAIL(E_UNAVAILABLE, "xdg-open not found");
        char *slash = strrchr(full, '/'); if (slash && slash != full) *slash = 0; /* the folder that holds it */
        argv[n++] = exe; argv[n++] = full;
#endif
    } else {
        char pref[32]; cmd_setting(h, root, "editor.preferred", pref, sizeof pref);
        const char *name = sarg(a, "editor") ? sarg(a, "editor") : pref;
        const editor_t *e = NULL;
        for (size_t i = 0; i < sizeof EDITORS / sizeof *EDITORS; i++) if (!strcmp(EDITORS[i].name, name)) e = &EDITORS[i];
        if (!e) FAIL(E_INVALID, "unknown editor %s (known: code, cursor, windsurf, zed, subl, idea, fleet, xed)", name);
        if (aa_which(e->exe, root, exe, sizeof exe)) FAIL(E_UNAVAILABLE, "%s is not on PATH", e->exe);
        snprintf(fl, sizeof fl, "%s:%ld", full, line);
        argv[n++] = exe;
        switch (e->shape[0]) {
        case 'g': argv[n++] = "-g"; argv[n++] = fl; break;
        case 'c': argv[n++] = fl; break;
        case 'l': argv[n++] = "--line"; argv[n++] = ln; argv[n++] = full; break;
        default:  argv[n++] = "-l"; argv[n++] = ln; argv[n++] = full; break;
        }
    }
    argv[n] = NULL;
    jw_key(w, "argv"); jw_arr(w); for (int i = 0; i < n; i++) jw_str(w, argv[i]); jw_end_arr(w);
    if (aj_bool(a, "dry_run", false)) return 0;
    aa_proc p; aa_spawn_opts o = { .argv = argv, .cwd = root };
    if (aa_proc_spawn(&p, &o)) FAIL(E_UNAVAILABLE, "could not start %s", argv[0]);
    if (p.in >= 0) { close(p.in); p.in = -1; }
    /* shortcut: launcher CLIs return at once; one that keeps running is left to the OS after 3 s */
    if (aa_proc_wait(&p, 3000) == 0) aa_proc_close_fds(&p);
    jw_kbool(w, "opened", true);
    return 0;
}
