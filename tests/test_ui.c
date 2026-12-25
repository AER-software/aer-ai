/* Portable UI core against a real host: theme contrast floors (aer design system), then pointer and
 * key input driving real commands (allow an approval by clicking it, answer a question by number,
 * start a session from the New view), checked through the host's own state. */
#include "t.h"
#include "ui/ui.h"
#include "aer_ai/aer_ai.h"
#include "host/host.h"
#include "host/server.h"
#include "core/json.h"
#include <math.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <limits.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* recording canvas: 7 px per byte, remembers where each label was drawn */
typedef struct { char s[128]; double x, y; } rec;
static rec R[4096]; static int nR;
static void f_fill(void *c, double x, double y, double w, double h, double r, aa_rgba k) { (void)c; (void)x; (void)y; (void)w; (void)h; (void)r; (void)k; }
static void f_stroke(void *c, double x, double y, double w, double h, double r, double lw, aa_rgba k) { (void)c; (void)x; (void)y; (void)w; (void)h; (void)r; (void)lw; (void)k; }
static void f_seg(void *c, double a, double b, double d, double e, double lw, aa_rgba k) { (void)c; (void)a; (void)b; (void)d; (void)e; (void)lw; (void)k; }
static double f_text(void *c, double x, double y, const char *s, size_t n, int font, aa_rgba k) {
    (void)c; (void)font; (void)k;
    if (nR < 4096) { snprintf(R[nR].s, sizeof R[nR].s, "%.*s", (int)(n < 127 ? n : 127), s); R[nR].x = x; R[nR].y = y; nR++; }
    return 7.0 * (double)n;
}
static double f_measure(void *c, const char *s, size_t n, int font) { (void)c; (void)s; (void)font; return 7.0 * (double)n; }
static void f_clip(void *c, double x, double y, double w, double h) { (void)c; (void)x; (void)y; (void)w; (void)h; }
static void f_unclip(void *c) { (void)c; }
static aa_canvas CV = { NULL, f_fill, f_stroke, f_seg, f_text, f_measure, f_clip, f_unclip, 13, 12, 18 };

static void draw(aa_ui *u, double w, double h) { nR = 0; aa_ui_draw(u, &CV, w, h); }
static double list_y(const char *title) { for (int i = 0; i < nR; i++) if (R[i].x < 260 && R[i].x > 30 && !strcmp(R[i].s, title)) return R[i].y - 4; return -1; } /* a row's place in the list as last drawn */
static const rec *find(const char *prefix) { for (int i = nR - 1; i >= 0; i--) if (!strncmp(R[i].s, prefix, strlen(prefix))) return &R[i]; return NULL; }
static bool drawn(const char *part) { for (int i = 0; i < nR; i++) if (strstr(R[i].s, part)) return true; return false; } /* anywhere in a drawn text */
static const rec *exact(const char *label) { for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, label)) return &R[i]; return NULL; }
static bool click_exact(aa_ui *u, const char *label) {
    const rec *r = exact(label); if (!r) { fprintf(stderr, "  no '%s' on screen\n", label); return false; }
    aa_ui_pointer(u, AA_PTR_DOWN, r->x + 3, r->y - 4); aa_ui_pointer(u, AA_PTR_UP, r->x + 3, r->y - 4); return true;
}
static bool click(aa_ui *u, const char *label) {
    const rec *r = find(label);
    if (!r) { fprintf(stderr, "  no '%s' on screen\n", label); return false; }
    double x = r->x + 3, y = r->y - 4;
    aa_ui_pointer(u, AA_PTR_DOWN, x, y);
    aa_ui_pointer(u, AA_PTR_UP, x, y);
    return true;
}
static aer_ai_client *cl;
static char out_state[64];
static const char *state_of(const char *sid) {
    char a[200], *o = NULL; snprintf(a, sizeof a, "{\"session_id\":\"%s\"}", sid);
    out_state[0] = 0;
    if (aer_ai_call(cl, "session.read", a, 10, &o) == AER_AI_OK && o) {
        const char *p = strstr(o, "\"state\":\"");
        if (p) { p += 9; size_t n = strcspn(p, "\""); snprintf(out_state, sizeof out_state, "%.*s", (int)n, p); }
    }
    aer_ai_free(o);
    return out_state;
}
static bool wait_state(const char *sid, const char *want) {
    for (int i = 0; i < 300; i++) { if (!strcmp(state_of(sid), want)) return true; usleep(20000); }
    fprintf(stderr, "  %s: state %s, wanted %s\n", sid, out_state, want);
    return false;
}
static void open_sess(const char *cwd, const char *title, const char *scen, const char *args, char *sid) {
    static char a[16384]; char *o = NULL;
    snprintf(a, sizeof a, "{\"agent\":\"fixture\",\"cwd\":\"%s\",\"title\":\"%s\",\"prompt\":\"go\",\"mode\":\"ask\",\"fixture_scenario\":\"%s\"%s}", cwd, title, scen, args);
    CHECK(aer_ai_call(cl, "session.open", a, 10, &o) == AER_AI_OK);
    const char *p = o ? strstr(o, "\"id\":\"") : NULL;
    snprintf(sid, 48, "%.*s", p ? (int)strcspn(p + 6, "\"") : 0, p ? p + 6 : "");
    aer_ai_free(o);
}

int main(void) {
    /* 1. design-system contrast floors, both themes */
    for (int d = 0; d < 2; d++) {
        aa_theme t; aa_theme_init(&t, d);
        CHECK(aa_contrast(t.text, t.bg) >= 7.0);
        CHECK(aa_contrast(t.text, t.surface) >= 7.0);
        CHECK(aa_contrast(t.muted, t.bg) >= 4.5);
        CHECK(aa_contrast(t.muted, t.surface) >= 4.5);
        CHECK(aa_contrast(t.accent_text, t.accent) >= 4.5);
        CHECK(aa_contrast(t.green, t.bg) >= 4.5);
        CHECK(aa_contrast(t.red, t.bg) >= 4.5);
    }
    const char *cli = getenv("AA_CLI"), *fa = getenv("AA_FAKE_AGENT");
    if (!cli || !fa) { fprintf(stderr, "AA_CLI/AA_FAKE_AGENT not set\n"); return 1; }
    char tmpl[] = "/tmp/aa_ui_XXXXXX", rbuf[PATH_MAX], *root = realpath(mkdtemp(tmpl), rbuf), st[300], proj[300], cmd[900];
    snprintf(st, sizeof st, "%s/state", root); snprintf(proj, sizeof proj, "%s/proj", root);
    { char cd[400]; snprintf(cd, sizeof cd, "%s/fake/.claude", root); setenv("CLAUDE_CONFIG_DIR", cd, 1); snprintf(cd, sizeof cd, "%s/fake/.codex", root); setenv("CODEX_HOME", cd, 1); } /* never the person's own history */
    setenv("AER_AI_EXE", cli, 1); setenv("AER_AI_NO_FSYNC", "1", 1); setenv("SHELL", "/bin/sh", 1); /* the host's plain terminals: not the person's own startup files */
    snprintf(cmd, sizeof cmd, "mkdir -p '%s' && cd '%s' && git init -q && git config user.email t@t && git config user.name t && echo x > a && git add a && git commit -qm i", proj, proj);
    CHECK(system(cmd) == 0);

    /* 2. empty state, both layouts */
    aa_ui *u = aa_ui_new(st, true, false, false);
    if (!system("command -v fleet >/dev/null 2>&1")) { fprintf(stderr, "fleet is installed here: refusing to run UI tests that could open it\n"); return 1; }
    CHECK(u != NULL && aa_ui_connected(u));
    draw(u, 1100, 720); CHECK(find("No sessions yet") != NULL);
    aa_ui_set_compact(u, true); draw(u, 390, 844); CHECK(find("No sessions yet") != NULL);
    aa_ui_set_compact(u, false);
    CHECK(aer_ai_connect(st, 0, &cl) == AER_AI_OK);
    { char *o = NULL; CHECK(aer_ai_call(cl, "settings.set", "{\"key\":\"editor.preferred\",\"value\":\"fleet\",\"layer\":\"user\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); } /* not installed: a stray click never opens a real editor */

    /* 3. approval: clicking Allow once resolves it and the turn finishes */
    char s1[48], s2[48];
    open_sess(proj, "Run it", "exec", ",\"fixture_args\":[\"--exec\",\"true\"]", s1);
    CHECK(wait_state(s1, "waiting_approval"));
    aa_ui_refresh(u); draw(u, 1100, 720);
    CHECK(find("Run it") != NULL);
    CHECK(find("Wants to exec") != NULL);
    char desc[512]; aa_ui_describe(u, desc, sizeof desc);
    CHECK(strstr(desc, "Approval needed") != NULL);
    CHECK(click(u, "Allow once")); CHECK(wait_state(s1, "waiting_approval")); /* too soon after it appeared: nothing happens */
    usleep(650000); draw(u, 1100, 720);
    CHECK(click(u, "Allow once"));
    CHECK(wait_state(s1, "succeeded"));

    /* 4. question: number key answers with that choice */
    open_sess(proj, "Choose", "ask", "", s2);
    CHECK(wait_state(s2, "waiting_reply"));
    aa_ui_refresh(u); draw(u, 1100, 720);
    CHECK(click(u, "Choose")); draw(u, 1100, 720);
    CHECK(find("1  ") != NULL);
    usleep(650000); draw(u, 1100, 720);
    CHECK(aa_ui_text(u, "1"));
    CHECK(wait_state(s2, "succeeded"));

    /* 5. New view: type a task, Return opens a session in the selected project */
    CHECK(click(u, "+")); draw(u, 1100, 720);
    CHECK(find("New session") != NULL);
    CHECK(find(proj) != NULL);
    CHECK(click(u, "fixture")); draw(u, 1100, 720);
    { /* F050: a folder that is not a project yet, typed as a path on the host; the task typed so far comes back */
        char other[400]; snprintf(other, sizeof other, "%s/other", root); CHECK(mkdir(other, 0700) == 0);
        aa_ui_text(u, "keep this task"); draw(u, 1100, 720);
        CHECK(click_exact(u, "Add folder…")); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "full path of a folder") != NULL && !find("keep this task"));
        aa_ui_text(u, "/no/such/folder"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "folder not found") != NULL); /* refused, still asking */
        for (int k = 0; k < 15; k++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
        aa_ui_text(u, other); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "Added ") != NULL && find("keep this task") != NULL && find(other) != NULL);
        CHECK(click_exact(u, "Add folder…")); aa_ui_text(u, "x"); aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        CHECK(find("keep this task") != NULL && exact("Add folder…") != NULL); /* Esc gives the task back */
        for (int k = 0; k < 14; k++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
        draw(u, 1100, 720); const rec *pr = NULL; for (int i = 0; i < nR && !pr; i++) if (!strcmp(R[i].s, proj)) pr = &R[i]; /* the Project row, not the "also give access" one below */
        CHECK(pr != NULL); if (pr) { aa_ui_pointer(u, AA_PTR_DOWN, pr->x + 3, pr->y - 4); aa_ui_pointer(u, AA_PTR_UP, pr->x + 3, pr->y - 4); } draw(u, 1100, 720); /* back to the first project for what follows */
    }
    { /* F052 review screen: setup files in a project show a notice; Review shows exactly what runs; Trust records that version on the host */
        char cfgp[500], other2[400]; snprintf(other2, sizeof other2, "%s/other", root); snprintf(cfgp, sizeof cfgp, "%s/.paradev", other2); CHECK(mkdir(cfgp, 0700) == 0);
        snprintf(cfgp, sizeof cfgp, "%s/.paradev/config.toml", other2);
        FILE *cf = fopen(cfgp, "w"); CHECK(cf != NULL); if (cf) { fputs("setup = \"echo hi-from-setup\"\nwait_for_setup = true\n", cf); fclose(cf); }
        CHECK(click_exact(u, "+")); /* the New tab, not a "+" link toggle further down */ draw(u, 1100, 720);
        const rec *orow = NULL; for (int i = 0; i < nR && !orow; i++) if (!strcmp(R[i].s, other2)) orow = &R[i];
        CHECK(orow != NULL); if (orow) { aa_ui_pointer(u, AA_PTR_DOWN, orow->x + 3, orow->y - 4); aa_ui_pointer(u, AA_PTR_UP, orow->x + 3, orow->y - 4); } draw(u, 1100, 720);
        CHECK(find("This project has setup scripts that were never reviewed") != NULL);
        CHECK(click_exact(u, "Review scripts")); draw(u, 1100, 720);
        CHECK(exact("Review setup scripts") && find("echo hi-from-setup") && find("the agent waits until setup succeeds"));
        CHECK(click_exact(u, "Trust these scripts")); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "Trusted:") != NULL && find("Trusted setup runs by itself") != NULL);
        char *o = NULL; CHECK(aer_ai_call(cl, "projects.list", "{}", 10, &o) == AER_AI_OK);
        const char *op = o ? strstr(o, other2) : NULL; const char *ch = op ? strstr(op, "\"config_hash\":\"") : NULL, *th = op ? strstr(op, "\"trusted_hash\":\"") : NULL;
        CHECK(ch && th && !strncmp(ch + 15, th + 16, 64)); aer_ai_free(o); o = NULL; /* the shown version is the trusted one */
        draw(u, 1100, 720); const rec *pr2 = NULL; for (int i = 0; i < nR && !pr2; i++) if (!strcmp(R[i].s, proj)) pr2 = &R[i];
        CHECK(pr2 != NULL); if (pr2) { aa_ui_pointer(u, AA_PTR_DOWN, pr2->x + 3, pr2->y - 4); aa_ui_pointer(u, AA_PTR_UP, pr2->x + 3, pr2->y - 4); } draw(u, 1100, 720);
    }
    { /* scripts too long to show whole cannot be trusted from the screen */
        char o3[400], cp3[500]; snprintf(o3, sizeof o3, "%s/other3", root); CHECK(mkdir(o3, 0700) == 0); snprintf(cp3, sizeof cp3, "%s/.paradev", o3); CHECK(mkdir(cp3, 0700) == 0);
        snprintf(cp3, sizeof cp3, "%s/.paradev/config.toml", o3); FILE *cf = fopen(cp3, "w"); CHECK(cf != NULL);
        if (cf) { fputs("setup = [", cf); for (int i = 0; i < 120; i++) fprintf(cf, "\"echo step %d\",", i); fputs("]\n", cf); fclose(cf); }
        char *o = NULL; char q3[600]; snprintf(q3, sizeof q3, "{\"path\":\"%s\"}", o3); CHECK(aer_ai_call(cl, "project.open", q3, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        CHECK(click_exact(u, "+")); draw(u, 1100, 720);
        const rec *row = NULL; for (int i = 0; i < nR && !row; i++) if (!strcmp(R[i].s, o3)) row = &R[i];
        CHECK(row != NULL); if (row) { aa_ui_pointer(u, AA_PTR_DOWN, row->x + 3, row->y - 4); aa_ui_pointer(u, AA_PTR_UP, row->x + 3, row->y - 4); } draw(u, 1100, 720);
        CHECK(click_exact(u, "Review scripts")); draw(u, 1100, 720);
        CHECK(find("echo step 0") != NULL && !exact("Trust these scripts") && find("Too long to show in full here") != NULL);
        CHECK(click_exact(u, "Not now")); draw(u, 1100, 720);
        const rec *pr3 = NULL; for (int i = 0; i < nR && !pr3; i++) if (!strcmp(R[i].s, proj)) pr3 = &R[i];
        CHECK(pr3 != NULL); if (pr3) { aa_ui_pointer(u, AA_PTR_DOWN, pr3->x + 3, pr3->y - 4); aa_ui_pointer(u, AA_PTR_UP, pr3->x + 3, pr3->y - 4); } draw(u, 1100, 720);
    }
    { /* F003: paths outside the project are asked about before Start; removing them keeps the rest */
        char t[700]; snprintf(t, sizeof t, "read @/etc/hosts and %s/a.c then %s/../x", proj, proj); aa_ui_text(u, t);
        aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(find("2 paths in the task are outside this project") != NULL);
        aa_ui_describe(u, desc, sizeof desc); CHECK(strstr(desc, "2 sessions") != NULL); /* nothing started */
        CHECK(click(u, "Remove them")); draw(u, 1100, 720);
        char want[600]; snprintf(want, sizeof want, "read and %s/a.c then", proj); CHECK(find(want) != NULL);
        CHECK(find("outside this project") == NULL);
        for (int i = 0; i < 700; i++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
        draw(u, 1100, 720);
    }
    aa_ui_text(u, "héllo wörld"); aa_ui_key(u, AA_KEY_BACKSPACE, 0); aa_ui_text(u, "d");
    aa_ui_key(u, AA_KEY_ENTER, 0);
    draw(u, 1100, 720);
    CHECK(find("héllo wörld") != NULL); /* UTF-8 backspace removed one code point */
    aa_ui_describe(u, desc, sizeof desc);
    CHECK(strstr(desc, "3 sessions") != NULL);

    /* 6. keyboard approve (cmd+Return) */
    char s3[48];
    open_sess(proj, "Again", "exec", ",\"fixture_args\":[\"--exec\",\"true\"]", s3);
    CHECK(wait_state(s3, "waiting_approval"));
    aa_ui_refresh(u); draw(u, 1100, 720);
    CHECK(click(u, "Again")); draw(u, 1100, 720);
    aa_ui_key(u, AA_KEY_ENTER, AA_MOD_CMD); /* within the 600 ms grace period: ignored */
    usleep(300000); CHECK(!strcmp(state_of(s3), "waiting_approval"));
    usleep(400000); draw(u, 1100, 720);
    aa_ui_refresh(u); /* model changed after the frame: keyboard and clicks refuse until redrawn */
    aa_ui_key(u, AA_KEY_ENTER, AA_MOD_CMD); CHECK(!click(u, "Allow once") || true);
    usleep(200000); CHECK(!strcmp(state_of(s3), "waiting_approval"));
    draw(u, 1100, 720); usleep(650000); draw(u, 1100, 720);
    CHECK(aa_ui_key(u, AA_KEY_ENTER, AA_MOD_CMD));
    CHECK(wait_state(s3, "succeeded"));

    /* 7. a request too long to show has no one-click Allow; control/bidi characters are neutralised */
    {
        static char big[9000], args[9200]; memset(big, 'a', sizeof big - 1); big[sizeof big - 1] = 0;
        memcpy(big, "echo \\u202Eevil", 15);
        snprintf(args, sizeof args, ",\"fixture_args\":[\"--exec\",\"%s\"]", big);
        char s4[48]; open_sess(proj, "Long", "exec", args, s4);
        CHECK(wait_state(s4, "waiting_approval"));
        aa_ui_refresh(u); draw(u, 1100, 720); CHECK(click(u, "Long")); draw(u, 1100, 720);
        CHECK(find("Wants to exec") != NULL);
        if (getenv("AA_UI_DEBUG")) { for (int i = 0; i < nR; i++) fprintf(stderr, "  [%d] %.60s\n", i, R[i].s); char *o = NULL; aer_ai_call(cl, "inbox", "{}", 10, &o); fprintf(stderr, "inbox len %zu: %.300s\n", o ? strlen(o) : 0, o ? o : ""); aer_ai_free(o); }
        CHECK(find("Allow once") == NULL);
        CHECK(find("Deny") != NULL);
        bool raw = false; for (int i = 0; i < nR; i++) if (strstr(R[i].s, "\xE2\x80\xAE")) raw = true;
        CHECK(!raw);
        CHECK(click(u, "Deny"));
        bool left = false; for (int i = 0; i < 300 && !left; i++) { left = strcmp(state_of(s4), "waiting_approval") != 0; usleep(20000); }
        CHECK(left);
    }
    { /* F060/F063 in the app: Changes lists files, stages per file, and commits exactly the reviewed diff */
        char s6[48]; open_sess(proj, "Git UI", "echo", "", s6); CHECK(wait_state(s6, "succeeded"));
        snprintf(cmd, sizeof cmd, "cd '%s' && echo y > a && echo new > gitui.txt", proj); CHECK(system(cmd) == 0);
        aa_ui_refresh(u); draw(u, 1100, 720); CHECK(click(u, "Git UI")); draw(u, 1100, 720);
        CHECK(click(u, "Changes")); draw(u, 1100, 720);
        CHECK(find("gitui.txt") != NULL && find("2 changed files") != NULL);
        CHECK(find("Review commit") == NULL); /* nothing staged yet */
        CHECK(click(u, "Stage")); draw(u, 1100, 720);
        CHECK(find("Unstage") != NULL && find("Review commit") != NULL);
        CHECK(click(u, "Review commit")); draw(u, 1100, 720);
        CHECK(find("This commit will contain exactly:") != NULL);
        CHECK(click(u, "Commit")); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "commit message") != NULL); /* no message yet: nothing committed */
        aa_ui_text(u, "ui commit");
        CHECK(click(u, "Commit")); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "Committed") != NULL);
        snprintf(cmd, sizeof cmd, "cd '%s' && git log -1 --format=%%s | grep -qx 'ui commit' && test $(git show --name-only --format= HEAD | wc -l) -eq 1 && test -n \"$(git status --porcelain)\"", proj);
        CHECK(system(cmd) == 0); /* one file committed, the other left alone */
        { /* F060 hunk level: open a file, its hunks show as a diff, stage just one */
            snprintf(cmd, sizeof cmd, "cd '%s' && seq 1 30 > h.txt && git add h.txt && git -c user.email=t@t -c user.name=t commit -qm h && sed -i.bak -e 's/^2$/two/' -e 's/^28$/twenty-eight/' h.txt && rm -f h.txt.bak", proj); CHECK(system(cmd) == 0);
            aa_ui_refresh(u); draw(u, 1100, 720);
            CHECK(click(u, "h.txt")); draw(u, 1100, 720);
            int nst = 0; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "Stage hunk")) nst++;
            CHECK(nst == 2); CHECK(find("+two") != NULL && find("-28") != NULL);
            { /* F059 side by side: a deletion and the addition replacing it on one row, old left, new right; context on both sides */
                CHECK(click(u, "Side by side")); draw(u, 1100, 720);
                const rec *del = NULL, *add = find("+two"); int ctx3 = 0;
                for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "-2")) del = &R[i];
                for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, " 3")) ctx3++;
                CHECK(del && add && del->y == add->y && add->x > del->x + 200 && ctx3 == 2 && find("Unified") != NULL);
                CHECK(click(u, "Unified")); draw(u, 1100, 720);
                del = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "-2")) del = &R[i];
                add = find("+two"); CHECK(del && add && add->y > del->y && find("Side by side") != NULL);
                draw(u, 560, 720); CHECK(find("Side by side") == NULL); draw(u, 1100, 720); /* narrow panes keep the unified diff */
            }
            { /* F059 collapse: clicking a hunk's header hides its lines, again shows them; kept across a refresh */
                CHECK(find("▾ @@") != NULL);
                const rec *first_h = NULL; for (int i = 0; i < nR && !first_h; i++) if (!strncmp(R[i].s, "▾ @@", strlen("▾ @@"))) first_h = &R[i];
                aa_ui_pointer(u, AA_PTR_DOWN, first_h->x + 3, first_h->y - 4); aa_ui_pointer(u, AA_PTR_UP, first_h->x + 3, first_h->y - 4); draw(u, 1100, 720);
                CHECK(find("▸ @@") != NULL && find("+two") == NULL && find("+twenty-eight") != NULL);
                aa_ui_refresh(u); draw(u, 1100, 720); CHECK(find("▸ @@") != NULL && find("+two") == NULL);
                CHECK(click(u, "▸ @@")); draw(u, 1100, 720); CHECK(find("▸ @@") == NULL && find("+two") != NULL);
            }
            { /* F059 syntax: a known file type is drawn by token (keyword, string, number apart), the +/- marker separate; .txt stays one run */
                snprintf(cmd, sizeof cmd, "cd '%s' && printf 'int f(void) {\\n    return 0;\\n}\\n' > syn.c && git add syn.c && git -c user.email=t@t -c user.name=t commit -qm syn && sed -i.bak 's/return 0;/return \"ok\";/' syn.c && rm -f syn.c.bak", proj); CHECK(system(cmd) == 0);
                aa_ui_refresh(u); draw(u, 1100, 720); CHECK(click(u, "syn.c")); draw(u, 1100, 720);
                int kw = 0, sq = 0, mk = 0; for (int i = 0; i < nR; i++) { kw += !strcmp(R[i].s, "return"); sq += !strcmp(R[i].s, "\"ok\""); mk += !strcmp(R[i].s, "-"); } /* "+" is also the new-tab button */
                CHECK(kw == 2 && sq == 1 && mk == 1 && find("+    return") == NULL);
                snprintf(cmd, sizeof cmd, "cd '%s' && git checkout -q syn.c", proj); CHECK(system(cmd) == 0);
                /* a block comment carries over lines: its inner line is one comment run, not code; code resumes after it */
                snprintf(cmd, sizeof cmd, "cd '%s' && printf 'int g;\\n' > blk.c && git add blk.c && git -c user.email=t@t -c user.name=t commit -qm blk && printf 'int g;\\n/* opens here\\n   return inside\\n*/ int after;\\n' > blk.c", proj); CHECK(system(cmd) == 0);
                aa_ui_refresh(u); draw(u, 1100, 720); CHECK(click(u, "blk.c")); draw(u, 1100, 720);
                { int inner = 0, ret = 0, after = 0; for (int i = 0; i < nR; i++) { inner += !strcmp(R[i].s, "   return inside"); ret += !strcmp(R[i].s, "return"); after += !strcmp(R[i].s, "after"); }
                  CHECK(inner == 1 && ret == 0 && after == 1); }
                snprintf(cmd, sizeof cmd, "cd '%s' && git rm -qf blk.c && git -c user.email=t@t -c user.name=t commit -qm rmblk", proj); CHECK(system(cmd) == 0);
                CHECK(click(u, "h.txt")); aa_ui_refresh(u); draw(u, 1100, 720); CHECK(find("+two") != NULL);
            }
            /* the first "Stage hunk" drawn */
            const rec *first = NULL; for (int i = 0; i < nR && !first; i++) if (!strcmp(R[i].s, "Stage hunk")) first = &R[i];
            aa_ui_pointer(u, AA_PTR_DOWN, first->x + 3, first->y - 4); aa_ui_pointer(u, AA_PTR_UP, first->x + 3, first->y - 4); draw(u, 1100, 720);
            snprintf(cmd, sizeof cmd, "cd '%s' && git diff --cached h.txt | grep -q '^+two' && ! git diff --cached h.txt | grep -q 'twenty-eight' && git diff h.txt | grep -q '^+twenty-eight'", proj);
            CHECK(system(cmd) == 0); /* only that hunk is staged */
            nst = 0; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "Stage hunk")) nst++;
            CHECK(nst == 1); /* the list re-read: one left */
            /* the file now has staged and unstaged changes: its staged hunks are one click away */
            CHECK(click(u, "Show staged hunks")); draw(u, 1100, 720);
            CHECK(find("Unstage hunk") != NULL && find("+two") != NULL && find("Show unstaged hunks") != NULL);
            CHECK(click(u, "Show unstaged hunks")); draw(u, 1100, 720); CHECK(find("Stage hunk") != NULL);
            /* discard needs a second click; then the change is gone from the file (the host keeps a recovery patch) */
            CHECK(click(u, "Discard")); draw(u, 1100, 720);
            snprintf(cmd, sizeof cmd, "cd '%s' && git diff h.txt | grep -q '^+twenty-eight'", proj); CHECK(system(cmd) == 0); /* not yet */
            CHECK(click(u, "Confirm discard")); draw(u, 1100, 720);
            snprintf(cmd, sizeof cmd, "cd '%s' && ! git diff h.txt | grep -q 'twenty-eight' && git diff --cached h.txt | grep -q '^+two'", proj); CHECK(system(cmd) == 0);
            /* a staged-only file opens to its staged hunks: Unstage hunk */
            CHECK(click(u, "h.txt")); draw(u, 1100, 720); CHECK(click(u, "h.txt")); draw(u, 1100, 720);
            CHECK(click(u, "Unstage hunk")); draw(u, 1100, 720);
            snprintf(cmd, sizeof cmd, "cd '%s' && ! git diff --cached h.txt | grep -q '^+two' && git diff h.txt | grep -q '^+two'", proj); CHECK(system(cmd) == 0);
        }
        { /* F063 merge from the palette; the conflict is resolved and the merge finished in Changes */
            snprintf(cmd, sizeof cmd, "cd '%s' && git add -A && git commit -qm wip && git switch -qc cf && echo cf > a && git commit -qam cf && git switch -q - && echo mine > a && git commit -qam mine", proj); CHECK(system(cmd) == 0);
            aa_ui_refresh(u); draw(u, 1100, 720);
            aa_ui_text(u, "cf");
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "Merge the branch"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            CHECK(strstr(aa_ui_status(u), "conflicts") != NULL);
            CHECK(find("Merge in progress · 1 conflict") != NULL && find("Continue") == NULL); /* not until resolved */
            CHECK(click(u, "Open")); draw(u, 1100, 720); CHECK(strstr(aa_ui_status(u), "fleet is not on PATH") != NULL);
            CHECK(click(u, "Open in editor")); draw(u, 1100, 720); CHECK(strstr(aa_ui_status(u), "fleet is not on PATH") != NULL);
            CHECK(click(u, "Take theirs")); draw(u, 1100, 720);
            CHECK(find("Merge in progress · 0 conflicts") != NULL);
            CHECK(click(u, "Continue")); draw(u, 1100, 720);
            CHECK(find("Merge in progress") == NULL);
            snprintf(cmd, sizeof cmd, "cd '%s' && test \"$(cat a)\" = cf && git log -1 --format=%%P | grep -q ' '", proj); CHECK(system(cmd) == 0);
            /* Abort takes a second click */
            snprintf(cmd, sizeof cmd, "cd '%s' && git switch -qc cf2 HEAD~1 && echo two > a && git commit -qam cf2 && git switch -q - && git rev-parse HEAD > ../head0", proj); CHECK(system(cmd) == 0);
            aa_ui_text(u, "cf2");
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "Merge the branch"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            CHECK(click(u, "Abort")); draw(u, 1100, 720); CHECK(find("Merge in progress") != NULL);
            CHECK(click(u, "Confirm abort")); draw(u, 1100, 720); CHECK(find("Merge in progress") == NULL);
            CHECK(strstr(aa_ui_status(u), "Opened") == NULL);
            snprintf(cmd, sizeof cmd, "cd '%s' && test \"$(git rev-parse HEAD)\" = \"$(cat ../head0)\" && test -z \"$(git status --porcelain)\"", proj); CHECK(system(cmd) == 0);
        }
        CHECK(click(u, "Transcript")); draw(u, 1100, 720);
    }
    { /* F053/F055: a session's listening servers show in it, with Open (browser) and Release */
        char sid[48], q[200], *o = NULL; open_sess(proj, "Server", "echo", "", sid); CHECK(wait_state(sid, "succeeded"));
        snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"name\":\"devsrv\"}", sid); CHECK(aer_ai_call(cl, "ports.claim", q, 10, &o) == AER_AI_OK);
        const char *pp = o ? strstr(o, "\"port\":") : NULL; int port = pp ? atoi(pp + 7) : 0; aer_ai_free(o); o = NULL; CHECK(port >= 41000);
        int l = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in sa; memset(&sa, 0, sizeof sa); sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK); sa.sin_port = htons((uint16_t)port);
        CHECK(l >= 0 && bind(l, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(l, 1) == 0);
        char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s", sid); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        char want[64]; snprintf(want, sizeof want, "Port %d: devsrv is listening", port);
        CHECK(exact(want) != NULL && exact("Open") != NULL);
        CHECK(click_exact(u, "Release")); draw(u, 1100, 720);
        CHECK(exact(want) == NULL && strstr(aa_ui_status(u), "released") != NULL);
        /* F103: a shared session says who is in it now; a member who has not looked is not listed */
        snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"principal\":\"ana\",\"role\":\"observer\"}", sid); CHECK(aer_ai_call(cl, "session.share", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        aa_ui_refresh(u); draw(u, 1100, 720); aa_ui_refresh(u); draw(u, 1100, 720);
        { const rec *hr = find("Shared with 1 · here now: "); CHECK(hr != NULL && !strstr(hr->s, "ana") && !strstr(hr->s, "nobody")); }
        if (l >= 0) close(l);
    }
    { /* F053: a session's running project script shows in it with Stop, which cancels that job */
        char pj[400], cf[500], sid[48], q[700], *o = NULL, pid[48] = "", hash[72] = "";
        snprintf(pj, sizeof pj, "%s/jobproj", root); snprintf(cf, sizeof cf, "%s/.paradev", pj);
        CHECK(mkdir(pj, 0700) == 0 && mkdir(cf, 0700) == 0); snprintf(cf, sizeof cf, "%s/.paradev/config.json", pj);
        FILE *f = fopen(cf, "w"); CHECK(f != NULL); if (f) { fputs("{\"run\":\"sleep 30\",\"terminals\":[{\"name\":\"srv\",\"command\":\"sleep 30\"},{\"name\":\"check\",\"command\":\"true\",\"after\":\"web\"},{\"name\":\"web\",\"command\":\"sleep 30\"}]}", f); fclose(f); }
        snprintf(q, sizeof q, "{\"path\":\"%s\"}", pj); CHECK(aer_ai_call(cl, "project.open", q, 10, &o) == AER_AI_OK);
        { const char *p = o ? strstr(o, "\"project_id\":\"") : NULL; if (p) snprintf(pid, sizeof pid, "%.*s", (int)strcspn(p + 14, "\""), p + 14); } aer_ai_free(o); o = NULL;
        snprintf(q, sizeof q, "{\"project_id\":\"%s\",\"dry_run\":false}", pid); CHECK(aer_ai_call(cl, "project.import", q, 10, &o) == AER_AI_OK);
        { const char *p = o ? strstr(o, "\"config_hash\":\"") : NULL; if (p) snprintf(hash, sizeof hash, "%.64s", p + 15); } aer_ai_free(o); o = NULL;
        snprintf(q, sizeof q, "{\"project_id\":\"%s\",\"config_hash\":\"%s\"}", pid, hash); CHECK(aer_ai_call(cl, "project.trust", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        open_sess(pj, "Job", "echo", "", sid); CHECK(wait_state(sid, "succeeded"));
        snprintf(q, sizeof q, "{\"action\":\"start\",\"script\":\"run\",\"session_id\":\"%s\"}", sid); CHECK(aer_ai_call(cl, "project.script", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s", sid); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        CHECK(exact("Project script \"run\" is running") != NULL);
        CHECK(click_exact(u, "Stop")); draw(u, 1100, 720);
        CHECK(exact("Project script \"run\" is running") == NULL && strstr(aa_ui_status(u), "Stopped") != NULL);
        /* F053: the trusted project's named scripts start together; the session's list shows each */
        CHECK(exact("Project scripts: srv, check, web") != NULL);
        CHECK(click_exact(u, "Start all")); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "is not listed before it") != NULL); /* check waits for web, listed after it: refused, nothing started */
        CHECK(exact("Project script \"terminal:srv\" is running") == NULL);
        /* F053: the session's variables, typed as NAME=value pairs; the host checks the names */
        CHECK(click_exact(u, "Variables")); draw(u, 1100, 720);
        CHECK(exact("NAME=value NAME2=value") != NULL); /* none yet */
        aa_ui_text(u, "PATH=/evil"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "PATH is not a variable") != NULL && exact("PATH=/evil") != NULL); /* refused, the field stays open */
        for (int k = 0; k < 10; k++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
        aa_ui_text(u, "PORT=4100 MODE=dev"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "Saved 2 variables") != NULL && exact("PORT=4100 MODE=dev") == NULL);
        snprintf(q, sizeof q, "{\"action\":\"env\",\"session_id\":\"%s\"}", sid); CHECK(aer_ai_call(cl, "project.script", q, 10, &o) == AER_AI_OK);
        CHECK(o && strstr(o, "\"PORT\":\"4100\"") && strstr(o, "\"MODE\":\"dev\"")); aer_ai_free(o); o = NULL;
        CHECK(click_exact(u, "Variables")); draw(u, 1100, 720); CHECK(exact("PORT=4100 MODE=dev") != NULL); /* reopened with what is set */
        aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720); CHECK(exact("PORT=4100 MODE=dev") == NULL);
    }
    { /* F054 root test mode from Changes: the root folder runs the session's commit, then goes back */
        char rd[400], sid[48], q[700], *o = NULL, wtp[600] = "";
        snprintf(rd, sizeof rd, "%s/r54ui", root);
        snprintf(cmd, sizeof cmd, "mkdir -p '%s' && cd '%s' && git init -q -b main && echo v1 > a.txt && git add . && git -c user.email=t@t -c user.name=t commit -qm init", rd, rd); CHECK(system(cmd) == 0);
        open_sess(rd, "Root test", "echo", ",\"worktree\":true", sid); CHECK(wait_state(sid, "succeeded"));
        snprintf(q, sizeof q, "{\"session_id\":\"%s\"}", sid);
        if (aer_ai_call(cl, "session.read", q, 10, &o) == AER_AI_OK && o) { const char *p = strstr(o, "\"cwd\":\""); if (p) snprintf(wtp, sizeof wtp, "%.*s", (int)strcspn(p + 7, "\""), p + 7); }
        aer_ai_free(o); o = NULL; CHECK(wtp[0] != 0);
        snprintf(cmd, sizeof cmd, "cd '%s' && echo v2 > a.txt && git -c user.email=t@t -c user.name=t commit -qam v2", wtp); CHECK(system(cmd) == 0);
        char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s/changes", sid); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720); /* F068: straight to its changes */
        CHECK(find("Run this session's commit in the root folder") != NULL);
        { char lw[120]; snprintf(lw, sizeof lw, "aerai://workspace/%s", sid); CHECK(aa_ui_open_link(u, lw)); /* F068: its managed worktree opens its session */
          CHECK(!aa_ui_open_link(u, "aerai://workspace/s_nope") && strstr(aa_ui_status(u), "cannot see")); draw(u, 1100, 720);
          CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720); }
        CHECK(click(u, "Test in root")); draw(u, 1100, 720);
        CHECK(find("Testing in the root folder") != NULL);
        snprintf(cmd, sizeof cmd, "test \"$(cat '%s/a.txt')\" = v2", rd); CHECK(system(cmd) == 0);
        CHECK(click(u, "Release root")); draw(u, 1100, 720);
        CHECK(find("Run this session's commit in the root folder") != NULL);
        snprintf(cmd, sizeof cmd, "cd '%s' && test \"$(cat a.txt)\" = v1 && test \"$(git symbolic-ref --short HEAD)\" = main", rd); CHECK(system(cmd) == 0);
        snprintf(cmd, sizeof cmd, "cd '%s' && echo v3 > a.txt", wtp); CHECK(system(cmd) == 0); /* uncommitted in the session */
        CHECK(click(u, "Test with my changes")); draw(u, 1100, 720);
        snprintf(cmd, sizeof cmd, "test \"$(cat '%s/a.txt')\" = v3", rd); CHECK(system(cmd) == 0);
        CHECK(click(u, "Release root")); draw(u, 1100, 720);
        snprintf(cmd, sizeof cmd, "cd '%s' && test \"$(cat a.txt)\" = v1 && test -z \"$(git status --porcelain)\"", rd); CHECK(system(cmd) == 0);
        CHECK(click(u, "Transcript")); draw(u, 1100, 720);
    }
    { /* F003: drafts stay with their session across switches and a restart; a sent message leaves none */
        char da[48], db[48]; open_sess(proj, "Draft A", "echo", "", da); open_sess(proj, "Draft B", "echo", "", db);
        CHECK(wait_state(da, "succeeded") && wait_state(db, "succeeded"));
        char lk[96];
        snprintf(lk, sizeof lk, "aerai://session/%s", da); CHECK(aa_ui_open_link(u, lk));
        aa_ui_text(u, "half-written for A"); draw(u, 1100, 720); CHECK(find("half-written for A") != NULL);
        snprintf(lk, sizeof lk, "aerai://session/%s", db); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        CHECK(find("half-written for A") == NULL);
        aa_ui_text(u, "B text"); draw(u, 1100, 720);
        snprintf(lk, sizeof lk, "aerai://session/%s", da); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        CHECK(find("half-written for A") != NULL && find("B text") == NULL);
        CHECK(click(u, "+")); draw(u, 1100, 720); CHECK(find("half-written for A") == NULL); /* the new-session form has its own */
        aa_ui_free(u); /* quit: A and B were kept when left */
        u = aa_ui_new(st, true, false, false); CHECK(u != NULL);
        snprintf(lk, sizeof lk, "aerai://session/%s", db); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        CHECK(find("B text") != NULL); /* restored after a restart */
        aa_ui_key(u, AA_KEY_ENTER, 0); /* send it */
        snprintf(lk, sizeof lk, "aerai://session/%s", da); CHECK(aa_ui_open_link(u, lk));
        snprintf(lk, sizeof lk, "aerai://session/%s", db); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        { int nb = 0; for (int i = 0; i < nR; i++) nb += !strcmp(R[i].s, "B text"); CHECK(nb <= 1); } /* transcript only, not the composer */
        { char *o = NULL; char qa[96]; snprintf(qa, sizeof qa, "{\"scope\":\"%s\"}", db);
          CHECK(aer_ai_call(cl, "draft.get", qa, 10, &o) == AER_AI_OK && o && strstr(o, "\"text\":\"\"")); aer_ai_free(o); }
    }
    { /* F008 palette, keyboard only: find a phrase in an archived session, jump to the turn, switch back, recover focus */
        char ar[48], cur[48]; open_sess(proj, "Archived talk", "echo", "", ar); open_sess(proj, "Current work", "echo", "", cur);
        CHECK(wait_state(ar, "succeeded") && wait_state(cur, "succeeded"));
        char *o = NULL; char q[256];
        snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"prompt\":\"zebra moonlight sonata\"}", ar);
        CHECK(aer_ai_call(cl, "session.send", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        for (int i = 0; i < 300 && strcmp(state_of(ar), "succeeded"); i++) usleep(20000);
        snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"archived\":true}", ar);
        CHECK(aer_ai_call(cl, "session.update", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s", cur); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        /* F040 since:/before: bound the history hits by date */
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "before:2001-01-01 moonlight"); draw(u, 1100, 720);
        CHECK(find("Found") == NULL); aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "since:1d moonlight"); draw(u, 1100, 720);
        CHECK(find("Found") != NULL); aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "since:2999-01-01 moonlight"); draw(u, 1100, 720);
        CHECK(find("Found") == NULL); aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        /* the date chips replace the date word: a future bound finds nothing, Today finds the turn, Any time drops the bound */
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "moonlight before:2001-01-01"); draw(u, 1100, 720); CHECK(find("Found") == NULL);
        { const rec *c = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "Today")) c = &R[i];
          CHECK(c != NULL); if (c) { aa_ui_pointer(u, AA_PTR_DOWN, c->x + 2, c->y - 4); aa_ui_pointer(u, AA_PTR_UP, c->x + 2, c->y - 4); } draw(u, 1100, 720); }
        CHECK(find("moonlight since:1d") != NULL && find("Found") != NULL);
        { const rec *c = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "Any time")) c = &R[i];
          if (c) { aa_ui_pointer(u, AA_PTR_DOWN, c->x + 2, c->y - 4); aa_ui_pointer(u, AA_PTR_UP, c->x + 2, c->y - 4); } draw(u, 1100, 720); }
        { bool bare = false; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "moonlight")) bare = true; CHECK(bare); }
        aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); draw(u, 1100, 720);
        CHECK(find("Search actions, sessions and history") != NULL);
        aa_ui_text(u, "moonlight"); draw(u, 1100, 720);
        CHECK(find("Found") != NULL); /* no action matches "moonlight": the first row is the history hit */
        aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720); draw(u, 1100, 720);
        CHECK(find("Archived talk") != NULL && find("You asked: zebra moonlight sonata") != NULL);
        CHECK(find("Search actions") == NULL); /* closed */
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "back"); draw(u, 1100, 720);
        aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);

        CHECK(find("Current work") != NULL && find("You asked: zebra moonlight sonata") == NULL);
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "zzz"); aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        CHECK(find("Search actions") == NULL && find("Current work") != NULL); /* Escape: back where it was */
        { /* F024 from the composer: "@fixture:r1 ..." starts a tagged child; an unknown name keeps the text */
            aa_ui_text(u, "@nosuchagent hi"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            CHECK(strstr(aa_ui_status(u), "unknown agent mention") != NULL && find("@nosuchagent hi") != NULL);
            for (int i = 0; i < 20; i++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
            aa_ui_text(u, "@fixture:r1 look"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            for (int i = 0; i < 100 && !find("@fixture:r1: @fixture:r1 look"); i++) { usleep(20000); aa_ui_refresh(u); draw(u, 1100, 720); }
            CHECK(find("@fixture:r1: @fixture:r1 look") != NULL); /* the tagged child is listed */
        }
        { /* F027 from the palette: fork with the composer text; the replay is its own labelled entry */
            aa_ui_text(u, "try another angle"); draw(u, 1100, 720);
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "fork"); draw(u, 1100, 720);
            aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            for (int i = 0; i < 100 && !find("Current work (fork)"); i++) { usleep(20000); aa_ui_refresh(u); draw(u, 1100, 720); }
            CHECK(find("Current work (fork)") != NULL);
            for (int i = 0; i < 400 && !find("\xE2\x86\xB3 Summarized replay of "); i++) { aa_ui_scroll(u, 700, 300, 120); draw(u, 1100, 720); } /* the echoed replay is long: scroll to the top */
            CHECK(find("\xE2\x86\xB3 Summarized replay of ") != NULL); /* its own marked entry, not an agent message */
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "back"); draw(u, 1100, 720); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        }
        { /* an approval covered by the palette cannot be approved by keyboard right after closing it */
            char ap[48]; open_sess(proj, "Covered", "exec", ",\"fixture_args\":[\"--exec\",\"true\"]", ap);
            CHECK(wait_state(ap, "waiting_approval"));
            snprintf(lk, sizeof lk, "aerai://session/%s", ap); CHECK(aa_ui_open_link(u, lk));
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); draw(u, 1100, 720); usleep(1200000); draw(u, 1100, 720);
            aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
            aa_ui_key(u, AA_KEY_ENTER, AA_MOD_CMD); usleep(300000);
            CHECK(!strcmp(state_of(ap), "waiting_approval")); /* still waiting: grace period restarted */
            CHECK(click(u, "Deny"));
        }
        CHECK(aa_ui_bind(u, "new", "k") == 1 && strstr(aa_ui_status(u), "palette"));
        CHECK(aa_ui_bind(u, "new", "q") == 1);
        CHECK(aa_ui_bind(u, "nope", "y") == -1);
        CHECK(aa_ui_bind(u, "new", "") == 0 && !aa_ui_shortcut(u, "n", AA_MOD_CMD)); /* disabled */
        CHECK(aa_ui_bind(u, "new", "y") == 0 && aa_ui_shortcut(u, "y", AA_MOD_CMD)); draw(u, 1100, 720);
        { /* the rebind is kept: a fresh client (a restart) uses it; a reset is kept too */
            aa_ui *u2 = aa_ui_new(st, true, false, false); CHECK(u2 != NULL);
            if (u2) { draw(u2, 1100, 720); CHECK(aa_ui_shortcut(u2, "y", AA_MOD_CMD) && !aa_ui_shortcut(u2, "n", AA_MOD_CMD)); aa_ui_free(u2); }
        }
        aa_ui_bind_reset(u); CHECK(!aa_ui_shortcut(u, "y", AA_MOD_CMD) && aa_ui_shortcut(u, "i", AA_MOD_CTRL));
        { aa_ui *u2 = aa_ui_new(st, true, false, false); if (u2) { draw(u2, 1100, 720); CHECK(!aa_ui_shortcut(u2, "y", AA_MOD_CMD) && aa_ui_shortcut(u2, "n", AA_MOD_CMD)); aa_ui_free(u2); } }
        draw(u, 1100, 720);
        { /* F050 linked folders from the new-session form: another project toggled on goes to the agent */
            char p2[400]; snprintf(p2, sizeof p2, "%s/linkedproj", root); mkdir(p2, 0700);
            char a2[600], *po = NULL; snprintf(a2, sizeof a2, "{\"path\":\"%s\"}", p2);
            CHECK(aer_ai_call(cl, "project.open", a2, 10, &po) == AER_AI_OK); aer_ai_free(po);
            snprintf(a2, sizeof a2, "{\"path\":\"%s\"}", proj); CHECK(aer_ai_call(cl, "project.open", a2, 10, &po) == AER_AI_OK); aer_ai_free(po);
            CHECK(aa_ui_shortcut(u, "n", AA_MOD_CMD)); draw(u, 1100, 720);
            CHECK(find("Also give the agent access to") != NULL);
            const rec *pr = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, proj)) pr = &R[i];
            CHECK(pr != NULL); if (pr) { char pl[400]; snprintf(pl, sizeof pl, "%s", pr->s); CHECK(click(u, pl)); draw(u, 1100, 720); }
            CHECK(click(u, p2)); draw(u, 1100, 720);
            { int on = 0; for (int i = 0; i < nR; i++) on += !strcmp(R[i].s, "✓"); CHECK(on == 1); } /* shown with its full path, marked on */
            CHECK(click(u, "fixture")); draw(u, 1100, 720);
            aa_ui_text(u, "use the linked folder"); aa_ui_key(u, AA_KEY_ENTER, 0);
            char want[500]; snprintf(want, sizeof want, "(linked: %s)", p2); bool seen = false;
            for (int i = 0; i < 200 && !seen; i++) { usleep(20000); aa_ui_refresh(u); draw(u, 1100, 720); for (int k = 0; k < nR && !seen; k++) seen = strstr(R[k].s, want) != NULL; }
            CHECK(seen);
            /* F068 links: a project link opens New on that project; unknown or malformed links do nothing */
            char *pl = NULL, pid[64] = ""; CHECK(aer_ai_call(cl, "projects.list", "{}", 10, &pl) == AER_AI_OK);
            { const char *q2 = pl ? strstr(pl, "linkedproj") : NULL; const char *idp = NULL;
              for (const char *z = pl; z && q2 && (z = strstr(z, "\"id\":\"")) && z < q2; z++) idp = z; /* the id of the object holding linkedproj */
              if (idp) snprintf(pid, sizeof pid, "%.*s", (int)strcspn(idp + 6, "\""), idp + 6); }
            aer_ai_free(pl); CHECK(pid[0] != 0);
            char lk2[160]; snprintf(lk2, sizeof lk2, "aerai://project/%s", pid); CHECK(aa_ui_open_link(u, lk2)); draw(u, 1100, 720);
            CHECK(find("New session") != NULL);
            { aa_ui_text(u, "x"); bool hl = false; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, p2)) hl = true; CHECK(hl); aa_ui_key(u, AA_KEY_BACKSPACE, 0); }
            { /* a project past the 8 the form shows is moved into view and named before anything can start there */
                for (int k = 0; k < 9; k++) { char d[400], q3[500], *po2 = NULL; snprintf(d, sizeof d, "%s/more%d", root, k); mkdir(d, 0700);
                    snprintf(q3, sizeof q3, "{\"path\":\"%s\"}", d); CHECK(aer_ai_call(cl, "project.open", q3, 10, &po2) == AER_AI_OK); aer_ai_free(po2); }
                char *pl2 = NULL, oid[64] = ""; CHECK(aer_ai_call(cl, "projects.list", "{}", 10, &pl2) == AER_AI_OK);
                { char key[400]; snprintf(key, sizeof key, "\"path\":\"%s\"", proj); const char *q2 = pl2 ? strstr(pl2, key) : NULL, *idp = NULL;
                  for (const char *z = pl2; z && q2 && (z = strstr(z, "\"id\":\"")) && z < q2; z++) idp = z;
                  if (idp) snprintf(oid, sizeof oid, "%.*s", (int)strcspn(idp + 6, "\""), idp + 6); }
                aer_ai_free(pl2); CHECK(oid[0] != 0);
                snprintf(lk2, sizeof lk2, "aerai://project/%s", oid); CHECK(aa_ui_open_link(u, lk2)); draw(u, 1100, 720);
                bool shown = false; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, proj)) shown = true;
                CHECK(shown && strstr(aa_ui_status(u), proj));
            }
            CHECK(!aa_ui_open_link(u, "aerai://project/prj_nope") && strstr(aa_ui_status(u), "cannot see"));
            CHECK(!aa_ui_open_link(u, "aerai://task/tsk_nope") && strstr(aa_ui_status(u), "cannot see"));
            CHECK(!aa_ui_open_link(u, "aerai://session/a/../b") && strstr(aa_ui_status(u), "does not know"));
            CHECK(!aa_ui_open_link(u, "aerai://settings?key=x&value=y") && strstr(aa_ui_status(u), "does not know"));
            CHECK(!aa_ui_open_link(u, "aerai://session/x;rm -rf ~"));
            aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        }
        { /* F008 projects in the palette: typing part of a folder offers a new session there */
            const char *pb = strrchr(proj, '/'); pb = pb ? pb + 1 : proj;
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, pb); draw(u, 1100, 720);
            char want[200]; snprintf(want, sizeof want, "New session in %s", pb); CHECK(find(want) != NULL);
            CHECK(click(u, want)); draw(u, 1100, 720);
            CHECK(find("Pick a project and an agent") != NULL);
            /* a terminal in that folder from the palette; then found again by the word "terminal" */
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, pb); draw(u, 1100, 720);
            snprintf(want, sizeof want, "New terminal in %s", pb); CHECK(click(u, want)); draw(u, 1100, 720);
            { char d9[2048]; aa_ui_describe(u, d9, sizeof d9); CHECK(strstr(d9, "Selected: Terminal, shell") != NULL); }
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "terminal"); draw(u, 1100, 720);
            { bool tl = false; for (int i = 0; i < nR; i++) if (strstr(R[i].s, "Terminal · ")) tl = true; CHECK(tl); }
            aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
            /* hosts: this computer is listed; choosing it lists the sessions on it */
            CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "host"); draw(u, 1100, 720);
            const rec *hr = NULL; for (int i = 0; i < nR && !hr; i++) if (!strncmp(R[i].s, "Host ", 5) && strstr(R[i].s, "this computer")) hr = &R[i];
            CHECK(hr != NULL);
            if (hr) { char hl[128]; snprintf(hl, sizeof hl, "%s", hr->s); CHECK(click(u, hl)); draw(u, 1100, 720);
                      int nsr = 0; for (int i = 0; i < nR; i++) nsr += !strcmp(R[i].s, "Session"); CHECK(nsr >= 2 && find("Host ") == NULL); }
            aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
            CHECK(click(u, "1  Sessions") || click(u, "Sessions")); draw(u, 1100, 720);
        }
    }
    { /* F068 direct links navigate only; unknown or unseen targets change nothing */
        char s5[48]; open_sess(proj, "Linked", "echo", "", s5);
        aa_ui_refresh(u);
        char lk[128]; snprintf(lk, sizeof lk, "aerai://session/%s", s5);
        CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        CHECK(find("Linked") != NULL);
        CHECK(!aa_ui_open_link(u, "aerai://session/s_doesnotexist"));
        CHECK(!aa_ui_open_link(u, "aerai://settings?agent=evil"));
        CHECK(!aa_ui_open_link(u, "aerai://session/../../x"));
        CHECK(!aa_ui_open_link(u, "https://example.com"));
    }
    { /* F012 canvas drawn by the client: tabs to it, fits all sessions, zooms, pans (the host culls), opens a tile */
        draw(u, 1100, 720); CHECK(click(u, "3  Canvas")); draw(u, 1100, 720);
        char d[512]; aa_ui_describe(u, d, sizeof d);
        CHECK(strstr(d, "Canvas:") != NULL);
        int total = 0, shown = 0, pct = 0; const char *cp = strstr(d, "Canvas: ");
        CHECK(cp && sscanf(cp, "Canvas: %d of %d sessions in view at %d%%", &shown, &total, &pct) == 3);
        CHECK(total >= 5 && shown == total && pct <= 100); /* fit shows every session */
        CHECK(find("Linked") != NULL);
        aa_ui_text(u, "+"); aa_ui_text(u, "+"); aa_ui_text(u, "+"); aa_ui_text(u, "+"); aa_ui_text(u, "+"); aa_ui_text(u, "+"); draw(u, 1100, 720);
        aa_ui_describe(u, d, sizeof d); int sh2 = 0, t2 = 0, p2 = 0; cp = strstr(d, "Canvas: ");
        CHECK(cp && sscanf(cp, "Canvas: %d of %d sessions in view at %d%%", &sh2, &t2, &p2) == 3 && p2 > pct && sh2 < t2); /* zoomed in: fewer tiles sent */
        for (int i = 0; i < 40; i++) aa_ui_scroll(u, 500, 400, -400); /* pan far away: nothing in view */
        draw(u, 1100, 720); aa_ui_describe(u, d, sizeof d); cp = strstr(d, "Canvas: "); CHECK(cp && sscanf(cp, "Canvas: %d", &sh2) == 1 && sh2 == 0);
        aa_ui_text(u, "0"); draw(u, 1100, 720); /* fit again */
        { /* pinch: zooms about the fingers, so what is under them stays under them; Ctrl/Cmd + wheel does the same */
            const rec *t0 = NULL; for (int i = 0; i < nR && !t0; i++) if (!strcmp(R[i].s, "Linked")) t0 = &R[i];
            CHECK(t0 != NULL);
            if (t0) {
                double px = t0->x - 30, py = t0->y - 12 - CV.ascent; int q0 = 0, q1 = 0; /* the tile's corner: its title sits 30, 12 px inside it */
                aa_ui_describe(u, d, sizeof d); cp = strstr(d, "Canvas: "); CHECK(cp && sscanf(cp, "Canvas: %*d of %*d sessions in view at %d%%", &q0) == 1);
                CHECK(aa_ui_pinch(u, 1.5, px, py) && aa_ui_pinch(u, 4.0 / 3.0, px, py)); draw(u, 1100, 720);
                aa_ui_describe(u, d, sizeof d); cp = strstr(d, "Canvas: "); CHECK(cp && sscanf(cp, "Canvas: %*d of %*d sessions in view at %d%%", &q1) == 1);
                CHECK(q1 >= 2 * q0 - 1 && q1 <= 2 * q0 + 1);
                const rec *t1 = NULL; for (int i = 0; i < nR && !t1; i++) if (!strcmp(R[i].s, "Linked")) t1 = &R[i];
                CHECK(t1 && fabs(t1->x - 30 - px) < 1 && fabs(t1->y - 12 - CV.ascent - py) < 1); /* the tile's corner stayed under the pinch */
                aa_ui_set_pointer_mods(u, AA_MOD_CTRL); CHECK(aa_ui_scroll(u, px, py, -100)); aa_ui_set_pointer_mods(u, 0); draw(u, 1100, 720);
                aa_ui_describe(u, d, sizeof d); cp = strstr(d, "Canvas: "); int q2 = 0; CHECK(cp && sscanf(cp, "Canvas: %*d of %*d sessions in view at %d%%", &q2) == 1 && q2 < q1);
                CHECK(!aa_ui_pinch(u, 0, px, py)); /* nonsense scales are ignored */
            }
            aa_ui_text(u, "0"); draw(u, 1100, 720);
        }
        { /* dragging a tile moves it there and the host keeps it (the redraw after release comes from the host) */
            const rec *t0 = NULL; for (int i = 0; i < nR && !t0; i++) if (!strcmp(R[i].s, "Linked")) t0 = &R[i];
            CHECK(t0 != NULL);
            if (t0) {
                double x0 = t0->x, y0 = t0->y, gx = t0->x + 3, gy = t0->y - 4;
                aa_ui_pointer(u, AA_PTR_DOWN, gx, gy); aa_ui_pointer(u, AA_PTR_MOVE, gx + 100, gy + 50); aa_ui_pointer(u, AA_PTR_MOVE, gx + 200, gy + 100); draw(u, 1100, 720);
                const rec *tm = NULL; for (int i = 0; i < nR && !tm; i++) if (!strcmp(R[i].s, "Linked")) tm = &R[i];
                CHECK(tm && fabs(tm->x - x0 - 200) < 1 && fabs(tm->y - y0 - 100) < 1); /* follows the pointer */
                aa_ui_pointer(u, AA_PTR_UP, gx + 200, gy + 100); draw(u, 1100, 720);
                aa_ui_describe(u, d, sizeof d); CHECK(!strstr(d, "Selected: Linked") || strstr(d, "Canvas:")); /* a drag is not a click */
                const rec *t1 = NULL; for (int i = 0; i < nR && !t1; i++) if (!strcmp(R[i].s, "Linked")) t1 = &R[i];
                CHECK(t1 && fabs(t1->x - x0 - 200) < 2 && fabs(t1->y - y0 - 100) < 2);
                aa_ui_pointer(u, AA_PTR_DOWN, t1->x + 3, t1->y - 4); aa_ui_pointer(u, AA_PTR_MOVE, t1->x + 60, t1->y + 40); aa_ui_pointer(u, AA_PTR_LEAVE, 0, 0); draw(u, 1100, 720);
                const rec *tb = NULL; for (int i = 0; i < nR && !tb; i++) if (!strcmp(R[i].s, "Linked")) tb = &R[i];
                CHECK(tb && fabs(tb->x - x0 - 200) < 2); /* a drag that leaves the window goes back */
            }
        }
        { /* touch: a quick move is a pan (no drag); a tile held 400 ms follows the finger and stays */
            aa_ui *tu = aa_ui_new(st, true, false, true); CHECK(tu != NULL);
            if (tu) {
                draw(tu, 1100, 720); CHECK(click(tu, "3  Canvas")); draw(tu, 1100, 720);
                const rec *t0 = NULL; for (int i = 0; i < nR && !t0; i++) if (!strcmp(R[i].s, "Linked")) t0 = &R[i];
                CHECK(t0 != NULL);
                if (t0) {
                    double x0 = t0->x, y0 = t0->y, gx = x0 + 3, gy = y0 - 4;
                    aa_ui_pointer(tu, AA_PTR_DOWN, gx, gy); aa_ui_pointer(tu, AA_PTR_MOVE, gx + 40, gy + 40); CHECK(!aa_ui_dragging(tu));
                    aa_ui_pointer(tu, AA_PTR_LEAVE, 0, 0);
                    aa_ui_pointer(tu, AA_PTR_DOWN, gx, gy); usleep(450000); aa_ui_pointer(tu, AA_PTR_MOVE, gx + 80, gy + 30); CHECK(aa_ui_dragging(tu));
                    aa_ui_pointer(tu, AA_PTR_UP, gx + 80, gy + 30); CHECK(!aa_ui_dragging(tu)); draw(tu, 1100, 720);
                    const rec *t1 = NULL; for (int i = 0; i < nR && !t1; i++) if (!strcmp(R[i].s, "Linked")) t1 = &R[i];
                    CHECK(t1 && fabs(t1->x - x0 - 80) < 2 && fabs(t1->y - y0 - 30) < 2);
                }
                aa_ui_free(tu);
            }
            draw(u, 1100, 720);
        }
        { /* live tiles: a visible tile shows its newest message, and a host change is drawn on the next refresh */
            char *o = NULL; char lid[48] = "";
            CHECK(aer_ai_call(cl, "session.list", "{\"query\":\"Linked\"}", 10, &o) == AER_AI_OK);
            const char *ip = o ? strstr(o, "\"id\":\"") : NULL; snprintf(lid, sizeof lid, "%.*s", ip ? (int)strcspn(ip + 6, "\"") : 0, ip ? ip + 6 : ""); aer_ai_free(o); o = NULL;
            char q[256]; snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"prompt\":\"tile ping 42\"}", lid);
            aa_ui_text(u, "0"); draw(u, 1100, 720); /* where the tiles are now (the touch test moved one) */
            const rec *t0 = NULL; for (int i = 0; i < nR && !t0; i++) if (!strcmp(R[i].s, "Linked")) t0 = &R[i];
            CHECK(t0 != NULL);
            if (t0) { aa_ui_pinch(u, 2.5, t0->x - 30, t0->y - 12 - CV.ascent); }
            draw(u, 1100, 720); CHECK(find("Linked") != NULL);
            char wq[128]; snprintf(wq, sizeof wq, "{\"session_id\":\"%s\",\"timeout_s\":10}", lid);
            CHECK(aer_ai_call(cl, "session.wait", wq, 15, &o) == AER_AI_OK); aer_ai_free(o); o = NULL; /* its first turn ends first */
            CHECK(aer_ai_call(cl, "session.send", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"timeout_s\":10}", lid);
            CHECK(aer_ai_call(cl, "session.wait", q, 15, &o) == AER_AI_OK); aer_ai_free(o);
            draw(u, 1100, 720); CHECK(find("You asked: tile") == NULL); /* not yet: the view is what was fetched */
            aa_ui_refresh(u); draw(u, 1100, 720); CHECK(find("You asked: tile") != NULL);
            aa_ui_text(u, "0"); draw(u, 1100, 720);
        }
        CHECK(click(u, "Linked")); draw(u, 1100, 720);
        CHECK(!aa_ui_pinch(u, 2, 500, 400)); /* only the canvas zooms */
        aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Selected: Linked") != NULL && !strstr(d, "Canvas:"));
    }
    { /* F027 per-message controls: Edit forks a new session with the changed text, Fork starts one from before it, Quote puts the reply in the composer */
        char se[48]; open_sess(proj, "Edit me", "echo", "", se); CHECK(wait_state(se, "succeeded"));
        char lk3[96]; snprintf(lk3, sizeof lk3, "aerai://session/%s", se); CHECK(aa_ui_open_link(u, lk3)); aa_ui_refresh(u); draw(u, 1100, 720);
        const rec *ub = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "go") && R[i].x > 300) ub = &R[i];
        CHECK(ub != NULL); CHECK(!exact("Edit")); /* only near the message */
        if (ub) {
            double gx = ub->x + 3, gy = ub->y - 4;
            aa_ui_pointer(u, AA_PTR_MOVE, gx, gy); draw(u, 1100, 720); CHECK(exact("Edit") && exact("Fork"));
            CHECK(click_exact(u, "Edit")); draw(u, 1100, 720);
            char d[600]; aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Editing an earlier message") != NULL);
            aa_ui_text(u, " again"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Started a new session from the earlier message") != NULL && !strstr(d, "Selected: Edit me,"));
            char *o = NULL; char q[200]; snprintf(q, sizeof q, "{\"session_id\":\"%s\"}", se);
            CHECK(aer_ai_call(cl, "session.read", q, 10, &o) == AER_AI_OK); CHECK(o && !strstr(o, "go again")); aer_ai_free(o); o = NULL; /* the original is unchanged */
            CHECK(aer_ai_call(cl, "session.list", "{}", 10, &o) == AER_AI_OK); CHECK(o && strstr(o, "\"parent\":\"") != NULL); aer_ai_free(o); o = NULL;
            CHECK(aa_ui_open_link(u, lk3)); aa_ui_refresh(u); draw(u, 1100, 720);
            aa_ui_pointer(u, AA_PTR_MOVE, gx, gy); draw(u, 1100, 720); CHECK(click_exact(u, "Fork")); draw(u, 1100, 720);
            aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Forking from before this message") != NULL);
            aa_ui_key(u, AA_KEY_ESCAPE, 0); aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Cancelled; nothing was changed.") != NULL && strstr(d, "Selected: Edit me,") != NULL);
            { aa_ui *u2 = aa_ui_new(st, true, false, false); /* a fresh window: the very first move hovers (nothing starts out held) */
              if (u2) { CHECK(aa_ui_open_link(u2, lk3)); aa_ui_refresh(u2); draw(u2, 1100, 720); aa_ui_pointer(u2, AA_PTR_MOVE, gx, gy); draw(u2, 1100, 720); CHECK(exact("Edit") != NULL); aa_ui_free(u2); }
              draw(u, 1100, 720); }
            const rec *rr = find("You asked: go"); CHECK(rr != NULL);
            if (rr) { aa_ui_pointer(u, AA_PTR_MOVE, rr->x + 3, rr->y - 4); draw(u, 1100, 720); CHECK(click_exact(u, "Quote")); draw(u, 1100, 720); CHECK(find("> You asked: go") != NULL); }
        }
    }
    { /* F027 quoting: after typed text the quote starts its own line, so an "@agent" in the reply tags nobody; a long reply is cut on a whole character */
        static char big[4096]; size_t bo = 0; bo += (size_t)snprintf(big + bo, sizeof big - bo, "@fixture:a  "); /* the quote's 25-byte prefix leaves an odd number of bytes for the "é"s */
        for (int k = 0; k < 1100; k++) { big[bo++] = (char)0xC3; big[bo++] = (char)0xA9; } big[bo] = 0; /* "é" x1100: the quote is cut inside one */
        char *o = NULL; static char a[8192]; char sq[48];
        snprintf(a, sizeof a, "{\"agent\":\"fixture\",\"cwd\":\"%s\",\"title\":\"Quote checks\",\"prompt\":\"%s\",\"mode\":\"ask\",\"fixture_scenario\":\"echo\"}", proj, big);
        CHECK(aer_ai_call(cl, "session.open", a, 10, &o) == AER_AI_OK);
        const char *pi = o ? strstr(o, "\"id\":\"") : NULL; snprintf(sq, sizeof sq, "%.*s", pi ? (int)strcspn(pi + 6, "\"") : 0, pi ? pi + 6 : ""); aer_ai_free(o); o = NULL;
        CHECK(wait_state(sq, "succeeded"));
        char lk4[96]; snprintf(lk4, sizeof lk4, "aerai://session/%s", sq); CHECK(aa_ui_open_link(u, lk4)); aa_ui_refresh(u); draw(u, 1100, 720);
        aa_ui_text(u, "hi "); const rec *rr = find("You asked: @fixture:a"); CHECK(rr != NULL);
        if (rr) {
            aa_ui_pointer(u, AA_PTR_MOVE, rr->x + 3, rr->y - 4); draw(u, 1100, 720); CHECK(click_exact(u, "Quote")); draw(u, 1100, 720);
            aa_ui_key(u, AA_KEY_ENTER, 0); CHECK(wait_state(sq, "succeeded"));
            char q2[160]; snprintf(q2, sizeof q2, "{\"session_id\":\"%s\"}", sq);
            CHECK(aer_ai_call(cl, "session.list", "{}", 10, &o) == AER_AI_OK);
            char par[80]; snprintf(par, sizeof par, "\"parent\":\"%s\"", sq); CHECK(o && !strstr(o, par)); aer_ai_free(o); o = NULL; /* nobody was tagged */
            CHECK(aer_ai_call(cl, "session.read", q2, 10, &o) == AER_AI_OK);
            const char *hq = o ? strstr(o, "hi \\n> You asked: @fixture:a ") : NULL; CHECK(hq != NULL); /* sent as typed text, then the quote on its own line */
            bool valid = true; /* every multi-byte sequence in the reply is whole */
            for (const unsigned char *b = (const unsigned char *)o; b && *b; ) {
                int L = *b < 0x80 ? 1 : (*b & 0xE0) == 0xC0 ? 2 : (*b & 0xF0) == 0xE0 ? 3 : (*b & 0xF8) == 0xF0 ? 4 : 0;
                if (!L) { valid = false; break; }
                for (int k = 1; k < L; k++) if ((b[k] & 0xC0) != 0x80) { valid = false; break; }
                if (!valid) break;
                b += L;
            }
            CHECK(valid && !strstr(o, "\xEF\xBF\xBD") && !strstr(o, "\\ufffd") && !strstr(o, "\\uFFFD")); aer_ai_free(o); o = NULL; /* no half character either (the escaper would make it U+FFFD) */
        }
    }
    { /* F011 the client draws the host's layout: two panes side by side, the focused one is the workspace, clicking the other focuses it */
        char sa[48], sb[48], q[300]; char *o = NULL;
        open_sess(proj, "Left pane", "echo", "", sa); open_sess(proj, "Right pane", "echo", "", sb);
        snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"chat\",\"ref\":\"%s\"}", sa); CHECK(aer_ai_call(cl, "layout.edit", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"chat\",\"ref\":\"%s\",\"split\":\"right\"}", sb); CHECK(aer_ai_call(cl, "layout.edit", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        aa_ui_refresh(u); draw(u, 1100, 720);
        char d[512]; aa_ui_describe(u, d, sizeof d);
        CHECK(strstr(d, "Layout: 2 panes") != NULL && strstr(d, "Selected: Right pane") != NULL); /* the newly opened pane has focus */
        const rec *lp = find("Left pane"), *rp = find("Right pane"); /* the session list also draws titles: use the rightmost copies */
        double lx = -1, rx = -1; for (int i = 0; i < nR; i++) { if (!strcmp(R[i].s, "Left pane") && R[i].x > lx) lx = R[i].x; if (!strcmp(R[i].s, "Right pane") && R[i].x > rx) rx = R[i].x; }
        CHECK(lp && rp && lx > 260 && rx > lx + 200); /* both drawn in the main area, left then right */
        aa_ui_pointer(u, AA_PTR_DOWN, lx + 3, 90); aa_ui_pointer(u, AA_PTR_UP, lx + 3, 90); draw(u, 1100, 720);
        aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Selected: Left pane") != NULL);
        CHECK(aer_ai_call(cl, "layout.get", "{\"name\":\"main\"}", 10, &o) == AER_AI_OK); CHECK(o && strstr(o, "\"focus\":1") ); aer_ai_free(o); o = NULL; /* the host's focus moved */
        { /* dragging the divider between the panes: it follows the pointer, the host keeps it, leaving cancels, undo puts it back */
            const char *g = "{\"name\":\"main\",\"w\":1000,\"h\":1000,\"gap\":0}";
            double dx = 261 + 839 / 2.0, my = 400; int w0 = -1, w1 = -1, w2 = -1;
#define LW(var) do { CHECK(aer_ai_call(cl, "layout.get", g, 10, &o) == AER_AI_OK); const char *pw = o ? strstr(o, "\"w\":") : NULL; var = pw ? atoi(pw + 4) : -1; aer_ai_free(o); o = NULL; } while (0)
            LW(w0); CHECK(w0 >= 490 && w0 <= 510);
            aa_ui_pointer(u, AA_PTR_DOWN, dx, my); aa_ui_pointer(u, AA_PTR_MOVE, dx + 50, my); aa_ui_pointer(u, AA_PTR_MOVE, dx + 100, my); draw(u, 1100, 720);
            double rx2 = -1; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "Right pane") && R[i].x > rx2) rx2 = R[i].x;
            CHECK(rx2 > rx + 80); /* the right pane is drawn further right while held */
            aa_ui_pointer(u, AA_PTR_UP, dx + 100, my); LW(w1); CHECK(w1 >= w0 + 100 && w1 <= w0 + 140); /* 100 px of 839 is about 119 thousandths */
            aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Selected: Left pane") != NULL); /* a divider drag is not a click on a pane */
            double d2 = 261 + 839 * w1 / 1000.0;
            aa_ui_pointer(u, AA_PTR_DOWN, d2, my); aa_ui_pointer(u, AA_PTR_MOVE, d2 - 200, my); aa_ui_pointer(u, AA_PTR_LEAVE, 0, 0); LW(w2); CHECK(w2 == w1); /* cancelled */
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"undo\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            LW(w2); CHECK(w2 == w0);
#undef LW
            aa_ui_refresh(u); draw(u, 1100, 720);
        }
        { /* tabs: a third session stacked onto the right pane shows as tabs there; clicking one brings it to the front */
            char sc[48]; open_sess(proj, "Tabbed third", "echo", "", sc);
            snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"chat\",\"ref\":\"%s\",\"split\":\"right\"}", sc); CHECK(aer_ai_call(cl, "layout.edit", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"stack\",\"pane\":3,\"target\":2}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            aa_ui_refresh(u); draw(u, 1100, 720);
            const rec *tr = NULL, *tt = NULL; for (int i = 0; i < nR; i++) { if (R[i].x > 600 && R[i].y < 90 && !strcmp(R[i].s, "Right pane")) tr = &R[i]; if (R[i].x > 600 && R[i].y < 90 && !strcmp(R[i].s, "Tabbed third")) tt = &R[i]; }
            CHECK(tr && tt && tt->x > tr->x); /* both tabs drawn along the top of the right pane */
            aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Selected: Tabbed third") != NULL);
            if (tr) { aa_ui_pointer(u, AA_PTR_DOWN, tr->x + 2, tr->y - 4); aa_ui_pointer(u, AA_PTR_UP, tr->x + 2, tr->y - 4); }
            draw(u, 1100, 720); aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "Selected: Right pane") != NULL);
            CHECK(aer_ai_call(cl, "layout.get", "{\"name\":\"main\"}", 10, &o) == AER_AI_OK); CHECK(o && strstr(o, "\"active\":0") && strstr(o, "\"focus\":2")); aer_ai_free(o); o = NULL;
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"activate\",\"pane\":2,\"index\":7}", 10, &o) != AER_AI_OK); aer_ai_free(o); o = NULL; /* no such tab */
            /* a tab dragged onto the left pane moves there and comes to the front; the right pane keeps its other tab */
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"move_item\",\"pane\":2,\"index\":0,\"target\":2}", 10, &o) != AER_AI_OK); aer_ai_free(o); o = NULL; /* not onto itself */
            draw(u, 1100, 720); tt = NULL; for (int i = 0; i < nR; i++) if (R[i].x > 600 && R[i].y < 90 && !strcmp(R[i].s, "Tabbed third")) tt = &R[i];
            CHECK(tt != NULL);
            if (tt) {
                double sx = tt->x + 2, sy = tt->y - 4;
                aa_ui_pointer(u, AA_PTR_DOWN, sx, sy); aa_ui_pointer(u, AA_PTR_MOVE, sx - 100, sy + 100); aa_ui_pointer(u, AA_PTR_MOVE, 400, 300); draw(u, 1100, 720);
                aa_ui_pointer(u, AA_PTR_UP, 400, 300); aa_ui_refresh(u); draw(u, 1100, 720);
                CHECK(aer_ai_call(cl, "layout.get", "{\"name\":\"main\"}", 10, &o) == AER_AI_OK);
                const char *p1 = o ? strstr(o, "\"pane\":1,") : NULL, *p2 = o ? strstr(o, "\"pane\":2,") : NULL;
                CHECK(p1 && p2 && p1 < p2 && strstr(p1, sc) && strstr(p1, sc) < p2 && !strstr(p2, sc)); /* the tab is in pane 1 now, not pane 2 */
                CHECK(o && strstr(o, "\"focus\":1")); aer_ai_free(o); o = NULL;
                const rec *lt = NULL; for (int i = 0; i < nR; i++) if (R[i].x < 600 && R[i].y < 90 && !strcmp(R[i].s, "Tabbed third")) lt = &R[i];
                CHECK(lt != NULL); /* drawn as a tab of the left pane */
                aa_ui_pointer(u, AA_PTR_DOWN, 400, 300); aa_ui_pointer(u, AA_PTR_MOVE, 450, 350); aa_ui_pointer(u, AA_PTR_LEAVE, 0, 0); /* not a tab: nothing */
            }
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"tile\",\"pane\":1}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            aa_ui_refresh(u); draw(u, 1100, 720);
        }
        { /* panes that are not chats show their content: a note's text, a folder's files, a turn's changes */
            CHECK(aer_ai_call(cl, "notes.create", "{\"title\":\"Plan\",\"markdown\":\"Ship the pane bodies\"}", 10, &o) == AER_AI_OK);
            const char *ni = o ? strstr(o, "\"id\":\"") : NULL; char nid[48]; snprintf(nid, sizeof nid, "%.*s", ni ? (int)strcspn(ni + 6, "\"") : 0, ni ? ni + 6 : ""); aer_ai_free(o); o = NULL;
            snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"note\",\"ref\":\"%s\",\"split\":\"right\"}", nid); CHECK(aer_ai_call(cl, "layout.edit", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"files\",\"ref\":\"%s\",\"split\":\"down\"}", sa); CHECK(aer_ai_call(cl, "layout.edit", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"diff\",\"ref\":\"%s\",\"split\":\"down\"}", sa); CHECK(aer_ai_call(cl, "layout.edit", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            CHECK(aer_ai_call(cl, "files.list", "{\"session_id\":\"x\"}", 10, &o) != AER_AI_OK); aer_ai_free(o); o = NULL;
            snprintf(q, sizeof q, "{\"session_id\":\"%s\"}", sa); CHECK(aer_ai_call(cl, "files.list", q, 10, &o) == AER_AI_OK);
            const char *en = o ? strstr(o, "\"name\":\"") : NULL; char fname[64]; snprintf(fname, sizeof fname, "%.*s", en ? (int)strcspn(en + 8, "\"") : 0, en ? en + 8 : ""); aer_ai_free(o); o = NULL;
            aa_ui_refresh(u); draw(u, 1100, 720);
            CHECK(exact("Note") && find("Ship the pane bodies") && exact("Files") && exact("Changes")); /* labelled panes with their content */
            CHECK(fname[0] && find(fname) != NULL); /* the folder's first entry */
            CHECK(!find("note · ")); /* no bare "kind · ref" placeholders */
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"undo\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"undo\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"undo\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            aa_ui_refresh(u); draw(u, 1100, 720);
        }
        { /* F070: a note opens to edit block by block; "/" picks a block type; a to-do's box toggles */
            char q2[400]; CHECK(aer_ai_call(cl, "notes.create", "{\"title\":\"Edit plan\",\"markdown\":\"Ship the pane bodies\"}", 10, &o) == AER_AI_OK);
            const char *ni = o ? strstr(o, "\"id\":\"") : NULL; char nid[48]; snprintf(nid, sizeof nid, "%.*s", ni ? (int)strcspn(ni + 6, "\"") : 0, ni ? ni + 6 : ""); aer_ai_free(o); o = NULL;
            snprintf(q2, sizeof q2, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"note\",\"ref\":\"%s\",\"split\":\"right\"}", nid); CHECK(aer_ai_call(cl, "layout.edit", q2, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            aa_ui_refresh(u); draw(u, 1100, 720);
            CHECK(click_exact(u, "Ship the pane bodies")); draw(u, 1100, 720);
            aa_ui_text(u, " **now**"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            CHECK(exact("now") != NULL); /* the bold span drawn on its own */
            CHECK(click_exact(u, "+ Add a block")); draw(u, 1100, 720);
            aa_ui_text(u, "/head"); draw(u, 1100, 720); CHECK(exact("Heading 1") && exact("Heading 2") && !exact("To-do")); /* the slash menu, filtered */
            aa_ui_key(u, AA_KEY_ENTER, 0); aa_ui_text(u, "Big"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            CHECK(click_exact(u, "+ Add a block")); draw(u, 1100, 720);
            aa_ui_text(u, "/"); draw(u, 1100, 720); CHECK(click_exact(u, "To-do")); aa_ui_text(u, "ship it"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
            snprintf(q2, sizeof q2, "{\"note_id\":\"%s\"}", nid); CHECK(aer_ai_call(cl, "notes.read", q2, 10, &o) == AER_AI_OK);
            CHECK(o && strstr(o, "\"text\":\"Ship the pane bodies **now**\"") && strstr(o, "\"type\":\"heading_1\",\"text\":\"Big\"") && strstr(o, "\"type\":\"todo_item\",\"text\":\"ship it\""));
            aer_ai_free(o); o = NULL;
            { const rec *tr = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "ship it")) tr = &R[i];
              CHECK(tr != NULL); if (tr) { aa_ui_pointer(u, AA_PTR_DOWN, tr->x - 14, tr->y - 4); aa_ui_pointer(u, AA_PTR_UP, tr->x - 14, tr->y - 4); } }
            CHECK(aer_ai_call(cl, "notes.read", q2, 10, &o) == AER_AI_OK); CHECK(o && strstr(o, "\"text\":\"ship it\",\"rev\":") && strstr(o, "\"checked\":true")); aer_ai_free(o); o = NULL;
            { /* review fix: a block deleted above the one being edited must not shift the edit onto its neighbour */
              CHECK(click_exact(u, "ship it")); draw(u, 1100, 720);
              const char *bi = NULL; CHECK(aer_ai_call(cl, "notes.read", q2, 10, &o) == AER_AI_OK); bi = o ? strstr(o, "\"id\":\"blk_") : NULL; /* the first block */
              char b0[48]; snprintf(b0, sizeof b0, "%.*s", bi ? (int)strcspn(bi + 6, "\"") : 0, bi ? bi + 6 : ""); aer_ai_free(o); o = NULL;
              char q3[300]; snprintf(q3, sizeof q3, "{\"note_id\":\"%s\",\"block_id\":\"%s\"}", nid, b0); CHECK(aer_ai_call(cl, "notes.delete_block", q3, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
              aa_ui_refresh(u); draw(u, 1100, 720);
              aa_ui_text(u, " now"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
              CHECK(aer_ai_call(cl, "notes.read", q2, 10, &o) == AER_AI_OK);
              CHECK(o && strstr(o, "\"type\":\"todo_item\",\"text\":\"ship it now\"") && strstr(o, "\"text\":\"Big\"")); /* the to-do changed, the heading kept */
              aer_ai_free(o); o = NULL; }
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"undo\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            aa_ui_refresh(u); draw(u, 1100, 720);
        }
        { /* F072: a file in a Files pane opens to edit; Save writes only over the version read */
            char cwd[600] = "", fp[700]; snprintf(q, sizeof q, "{\"session_id\":\"%s\"}", sa);
            if (aer_ai_call(cl, "session.read", q, 10, &o) == AER_AI_OK && o) { const char *p = strstr(o, "\"cwd\":\""); if (p) snprintf(cwd, sizeof cwd, "%.*s", (int)strcspn(p + 7, "\""), p + 7); }
            aer_ai_free(o); o = NULL; CHECK(cwd[0] != 0);
            snprintf(fp, sizeof fp, "%s/aaa_edit.txt", cwd); FILE *f = fopen(fp, "w"); CHECK(f != NULL); if (f) { fputs("line one\n", f); fclose(f); }
            snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"open\",\"kind\":\"files\",\"ref\":\"%s\",\"split\":\"right\"}", sa); CHECK(aer_ai_call(cl, "layout.edit", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            aa_ui_refresh(u); draw(u, 1100, 720);
            CHECK(click_exact(u, "aaa_edit.txt")); draw(u, 1100, 720);
            CHECK(find("aaa_edit.txt") && exact("Save") && find("line one"));
            aa_ui_key(u, AA_KEY_DOWN, 0); aa_ui_text(u, "line two"); aa_ui_key(u, AA_KEY_ENTER, 0); /* the caret moves: below line one */
            aa_ui_key(u, AA_KEY_UP, 0); aa_ui_key(u, AA_KEY_UP, 0); for (int k = 0; k < 4; k++) aa_ui_key(u, AA_KEY_RIGHT, 0);
            aa_ui_text(u, "!\xc3\xa9"); aa_ui_key(u, AA_KEY_LEFT, 0); aa_ui_text(u, "x"); aa_ui_key(u, AA_KEY_BACKSPACE, 0); /* left over a two-byte character, then back */
            aa_ui_key(u, AA_KEY_END, 0); aa_ui_key(u, AA_KEY_DELETE, 0); aa_ui_text(u, "\n"); /* join and split the line again */
            draw(u, 1100, 720);
            { size_t before = strlen(aa_ui_status(u)); (void)before; /* keys go to what is on top: with the command palette open the file gets none */
              CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); draw(u, 1100, 720); aa_ui_text(u, "zzq"); aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720); }
            CHECK(find("aaa_edit.txt · edited") != NULL);
            CHECK(aa_ui_shortcut(u, "s", AA_MOD_CMD)); draw(u, 1100, 720);
            CHECK(strstr(aa_ui_status(u), "Saved") != NULL);
            { char buf[100] = ""; f = fopen(fp, "r"); if (f) { size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f); } CHECK_STR(buf, "line!\xc3\xa9 one\nline two\n"); }
            { /* selection: Cmd+A, Shift+arrows, typing over it, cut; a long line scrolls sideways to keep the caret in view */
              const char *sp = NULL; size_t sn = 0;
              CHECK(aa_ui_shortcut(u, "a", AA_MOD_CMD) && aa_ui_selection(u, &sp, &sn) && sn == 21 && !memcmp(sp, "line!\xc3\xa9 one\nline two\n", 21));
              aa_ui_key(u, AA_KEY_HOME, 0); CHECK(!aa_ui_selection(u, &sp, &sn)); /* a plain move drops it */
              CHECK(aa_ui_shortcut(u, "a", AA_MOD_CMD)); aa_ui_text(u, "abc"); /* typing replaces the selection */
              aa_ui_key(u, AA_KEY_LEFT, AA_MOD_SHIFT); aa_ui_key(u, AA_KEY_LEFT, AA_MOD_SHIFT);
              CHECK(aa_ui_selection(u, &sp, &sn) && sn == 2 && !memcmp(sp, "bc", 2));
              CHECK(aa_ui_shortcut(u, "x", AA_MOD_CMD) && !aa_ui_selection(u, &sp, &sn)); /* cut: the platform copied it first */
              CHECK(aa_ui_shortcut(u, "a", AA_MOD_CMD) && aa_ui_selection(u, &sp, &sn) && sn == 1 && sp[0] == 'a');
              aa_ui_key(u, AA_KEY_RIGHT, AA_MOD_SHIFT); CHECK(aa_ui_selection(u, &sp, &sn) && sn == 1); /* at the end: it stays as it was */
              aa_ui_key(u, AA_KEY_END, 0); aa_ui_key(u, AA_KEY_BACKSPACE, 0); /* the selection gone, backspace removes one character */
              char lw[320]; memset(lw, 'w', 300); memcpy(lw + 300, "TAILEND", 8); aa_ui_text(u, lw); draw(u, 1100, 720);
              CHECK(drawn("wwwTAILEND")); /* scrolled: the caret's end of the long line is shown */
              aa_ui_key(u, AA_KEY_HOME, 0); draw(u, 1100, 720); CHECK(!drawn("TAILEND") && drawn("wwwwwwww")); /* back at its start */
              aa_ui_key(u, AA_KEY_END, AA_MOD_SHIFT); draw(u, 1100, 720); CHECK(drawn("wwwTAILEND") && aa_ui_selection(u, &sp, &sn) && sn == 307); }
            f = fopen(fp, "w"); if (f) { fputs("changed outside\n", f); fclose(f); } /* someone else writes it */
            aa_ui_text(u, "mine"); CHECK(click_exact(u, "Save")); draw(u, 1100, 720);
            CHECK(strstr(aa_ui_status(u), "changed since you opened it") != NULL);
            { char buf[100] = ""; f = fopen(fp, "r"); if (f) { size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f); } CHECK_STR(buf, "changed outside\n"); } /* nothing overwritten */
            CHECK(click_exact(u, "Close")); draw(u, 1100, 720); CHECK(exact("Save") == NULL);
            { char dp[700]; snprintf(dp, sizeof dp, "%s/aaa_dir", cwd); CHECK(mkdir(dp, 0700) == 0); snprintf(dp, sizeof dp, "%s/aaa_dir/inner.txt", cwd); f = fopen(dp, "w"); if (f) { fputs("deep\n", f); fclose(f); }
              aa_ui_refresh(u); draw(u, 1100, 720);
              CHECK(click_exact(u, "aaa_dir/")); draw(u, 1100, 720); /* into the folder */
              CHECK(exact("../") != NULL && exact("inner.txt") != NULL && exact("aaa_edit.txt") == NULL);
              CHECK(click_exact(u, "inner.txt")); draw(u, 1100, 720); CHECK(exact("aaa_dir/inner.txt") != NULL && find("deep") != NULL);
              CHECK(click_exact(u, "Close")); draw(u, 1100, 720);
              CHECK(click_exact(u, "../")); draw(u, 1100, 720); CHECK(exact("aaa_edit.txt") != NULL && exact("../") == NULL);
              unlink(dp); snprintf(dp, sizeof dp, "%s/aaa_dir", cwd); rmdir(dp); }
            CHECK(aer_ai_call(cl, "layout.edit", "{\"name\":\"main\",\"op\":\"undo\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
            unlink(fp); aa_ui_refresh(u); draw(u, 1100, 720);
        }
    }
    { /* F096 a session that moved to another machine: the notice and "Bring it back here" are drawn; here it is read-only */
        char sm[48]; open_sess(proj, "Moved away", "echo", "", sm); CHECK(wait_state(sm, "succeeded"));
        snprintf(cmd, sizeof cmd, "'%s' --state '%s' host stop >/dev/null 2>&1", cli, st); CHECK(system(cmd) == 0);
        int lk = -1; for (int i = 0; i < 200 && (lk = aa_host_lock(st)) < 0; i++) usleep(50000); /* the host has let go of the state */
        CHECK(lk >= 0);
        if (lk >= 0) { /* what session.migrate leaves behind once the other machine has taken it */
            const char *err = NULL; aa_host_opts ho = { .durable = false }; aa_host *hh = aa_host_open(st, &ho, &err); CHECK(hh != NULL);
            const aa_obj *so = hh ? aa_coll_get(aa_host_coll(hh, AC_COLL_SESSIONS), sm) : NULL; CHECK(so != NULL);
            if (so) { aj *v = aj_clone(so->v), *mt = aj_new(AJ_OBJ); aj_set_str(mt, "host", "buildbox"); aj_set(v, "moved_to", mt); CHECK(aa_host_put(hh, AC_COLL_SESSIONS, sm, v) == 0); }
            if (hh) aa_host_close(hh);
            close(lk);
        }
        char lk2[96]; snprintf(lk2, sizeof lk2, "aerai://session/%s", sm);
        aa_ui_refresh(u); aa_ui_refresh(u); /* the app notices the dropped connection, reconnects and starts the host again */
        aer_ai_disconnect(cl); cl = NULL; CHECK(aer_ai_connect(st, AER_AI_CONNECT_AUTOSTART, &cl) == AER_AI_OK); /* and so does this test's own client */
        CHECK(aa_ui_open_link(u, lk2)); aa_ui_refresh(u); draw(u, 1100, 720);
        CHECK(find("Running on buildbox") != NULL && find("Bring it back here") != NULL); /* the notice may be cut to the pane width */
        char *o = NULL; char q[200]; snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"prompt\":\"more\"}", sm);
        CHECK(aer_ai_call(cl, "session.send", q, 10, &o) != AER_AI_OK); aer_ai_free(o); /* one writer: over there */
    }
    { /* F022 Steps: the turn's steps a page at a time; it opens on the failing step with its output */
        char sf[48]; open_sess(proj, "Steps view", "exec", ",\"fixture_args\":[\"--exec\",\"sh\",\"-c\",\"exit 3\",\"--\"]", sf);
        CHECK(wait_state(sf, "waiting_approval"));
        char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s", sf); CHECK(aa_ui_open_link(u, lk)); aa_ui_refresh(u); draw(u, 1100, 720);
        usleep(650000); draw(u, 1100, 720); CHECK(click(u, "Allow once"));
        CHECK(wait_state(sf, "failed")); /* the command failed, so the turn did */
        aa_ui_refresh(u); draw(u, 1100, 720);
        CHECK(click(u, "Steps")); draw(u, 1100, 720);
        CHECK(find("Failed:") != NULL && find("Chat") != NULL);
        { bool step = false, out = false; for (int i = 0; i < nR; i++) { if (strstr(R[i].s, "Step ") && strstr(R[i].s, "failed")) step = true; if (!strncmp(R[i].s, "command fail", 12)) out = true; } CHECK(step && out); }
        CHECK(click(u, "Chat")); draw(u, 1100, 720); CHECK(find("Failed:") == NULL);
    }
    { /* F037 the palette searches the open session's saved terminal output */
        char *o = NULL, q[600], tid[48] = "";
        snprintf(q, sizeof q, "{\"cwd\":\"%s\",\"kind\":\"terminal\",\"title\":\"Shell find\",\"worktree\":false}", proj);
        CHECK(aer_ai_call(cl, "session.open", q, 10, &o) == AER_AI_OK);
        { const char *p = o ? strstr(o, "\"id\":\"") : NULL; if (p) { p += 6; size_t i = 0; while (p[i] && p[i] != '"' && i < 47) { tid[i] = p[i]; i++; } tid[i] = 0; } }
        aer_ai_free(o); o = NULL; CHECK(tid[0] != 0);
        snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"prompt\":\"echo pal-marker-$((6*7))\"}", tid); /* the first message starts the shell */
        { CHECK(aer_ai_call(cl, "session.send", q, 10, &o) == AER_AI_OK); } aer_ai_free(o); o = NULL;
        bool seen = false;
        for (int i = 0; i < 100 && !seen; i++) { snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"query\":\"pal-marker-42\"}", tid);
            if (aer_ai_call(cl, "terminal.search", q, 10, &o) == AER_AI_OK && o && !strstr(o, "\"total_matches\":0")) seen = true;
            aer_ai_free(o); o = NULL;
            if (!seen) usleep(50000);
        }
        CHECK(seen); /* the shell's output (42, not the typed $((6*7))) reached the log */
        char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s", tid); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "pal-marker-42"); draw(u, 1100, 720);
        { bool row = false; for (int i = 0; i < nR; i++) if (strstr(R[i].s, "pal-marker-42") && strstr(R[i].s, "Terminal line")) row = true; CHECK(row); } /* the output line, labelled with its line number */
        aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        /* F035/F037 the terminal pane shows the screen; Cmd+F finds on it and in the saved history */
        aa_ui_refresh(u); draw(u, 1100, 720);
        CHECK(click(u, "Terminal")); draw(u, 1100, 720);
        { bool on = false; for (int i = 0; i < nR; i++) if (strstr(R[i].s, "pal-marker-42")) on = true; /* the output row (the typed line reads $((6*7))) */
          if (!on) for (int i = 0; i < nR; i++) if (R[i].x > 280 && R[i].y > 120) fprintf(stderr, "PANE %s\n", R[i].s);
          CHECK(on); }
        CHECK(aa_ui_shortcut(u, "f", AA_MOD_CMD)); aa_ui_text(u, "marker-42"); draw(u, 1100, 720);
        CHECK(find("Find: marker-42") != NULL && find("1 on screen") != NULL);
        aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        { bool hist = false, cnt = false; for (int i = 0; i < nR; i++) { if (!strncmp(R[i].s, "line ", 5) && strstr(R[i].s, "pal-marker-42")) hist = true; if (strstr(R[i].s, "1 on screen · 1 in history")) cnt = true; } CHECK(hist && cnt); }
        aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720); CHECK(find("Find: ") == NULL);
        CHECK(click(u, "Chat")); draw(u, 1100, 720);
        snprintf(q, sizeof q, "{\"session_id\":\"%s\"}", tid); CHECK(aer_ai_call(cl, "session.stop", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
    }
    { /* an Allow on an Inbox card counts only once that card was drawn unchanged for 600 ms */
        char si[48]; open_sess(proj, "Inbox allow", "exec", ",\"fixture_args\":[\"--exec\",\"true\"]", si);
        CHECK(wait_state(si, "waiting_approval"));
        aa_ui_refresh(u); draw(u, 1100, 720); CHECK(click(u, "Inbox")); draw(u, 1100, 720);
        CHECK(click(u, "Allow once")); CHECK(wait_state(si, "waiting_approval")); /* just appeared: nothing happens */
        usleep(650000); draw(u, 1100, 720);
        CHECK(click(u, "Allow once")); CHECK(wait_state(si, "succeeded"));
        aa_ui_refresh(u); draw(u, 1100, 720); CHECK(click(u, "Sessions")); draw(u, 1100, 720);
    }
    { /* F004 the list grouped by folder: a header with the folder's name and count before its sessions */
        draw(u, 1100, 720); CHECK(click(u, "By folder")); draw(u, 1100, 720);
        const rec *hd = NULL; for (int i = 0; i < nR; i++) if (R[i].x < 260 && !strncmp(R[i].s, "▾ proj · ", 11) && atoi(R[i].s + 11) > 0) hd = &R[i];
        bool head = hd != NULL; CHECK(head);
        int rows0 = 0; for (int i = 0; i < nR; i++) if (R[i].x < 260 && R[i].x > 30 && list_y(R[i].s) >= 0) rows0++;
        if (hd) { double hx = hd->x + 4, hy = hd->y - 4; aa_ui_pointer(u, AA_PTR_DOWN, hx, hy); aa_ui_pointer(u, AA_PTR_UP, hx, hy); draw(u, 1100, 720); }
        CHECK(find("▸ proj · ") != NULL); /* collapsed: its sessions are hidden */
        { int rows1 = 0; for (int i = 0; i < nR; i++) if (R[i].x < 260 && R[i].x > 30 && list_y(R[i].s) >= 0) rows1++; CHECK(rows1 < rows0); }
        aa_ui_free(u); u = aa_ui_new(st, true, false, false); CHECK(u != NULL); draw(u, 1100, 720); /* restart: the group stays collapsed */
        CHECK(click(u, "By folder")); draw(u, 1100, 720); CHECK(find("▸ proj · ") != NULL);
        hd = find("▸ proj · "); if (hd) { double hx = hd->x + 4, hy = hd->y - 4; aa_ui_pointer(u, AA_PTR_DOWN, hx, hy); aa_ui_pointer(u, AA_PTR_UP, hx, hy); draw(u, 1100, 720); }
        CHECK(find("▾ proj · ") != NULL);
        CHECK(click(u, "By host")); draw(u, 1100, 720);
        head = false; for (int i = 0; i < nR; i++) if (R[i].x < 260 && strstr(R[i].s, "This computer · ")) head = true;
        CHECK(head);
        { char par[48], kid[48], pa[120]; open_sess(proj, "Parent run", "exec", "", par); snprintf(pa, sizeof pa, ",\"parent_session_id\":\"%s\"", par); open_sess(proj, "Child run", "exec", pa, kid);
          CHECK(click(u, "By parent")); aa_ui_refresh(u); draw(u, 1100, 720);
          const rec *own = find("▾ Started on their own · "); CHECK(own != NULL); /* collapsed, so the child's group comes into view */
          if (own) { double hx = own->x + 4, hy = own->y - 4; aa_ui_pointer(u, AA_PTR_DOWN, hx, hy); aa_ui_pointer(u, AA_PTR_UP, hx, hy); draw(u, 1100, 720); }
          CHECK(find("▾ From Parent run · 1") != NULL);
          own = find("▸ Started on their own · "); if (own) { double hx = own->x + 4, hy = own->y - 4; aa_ui_pointer(u, AA_PTR_DOWN, hx, hy); aa_ui_pointer(u, AA_PTR_UP, hx, hy); draw(u, 1100, 720); } }
        CHECK(click(u, "In order")); draw(u, 1100, 720);
        head = false; for (int i = 0; i < nR; i++) if (R[i].x < 260 && strstr(R[i].s, "proj · ")) head = true;
        CHECK(!head);
    }
#ifdef AA_HAVE_AER_VT
    { /* F017 one conversation as chat or as the agent's own terminal, switched from the header */
        char sf[48]; open_sess(proj, "Surface switch", "echo", "", sf); CHECK(wait_state(sf, "succeeded"));
        aa_ui_refresh(u); draw(u, 1100, 720);
        CHECK(click(u, "Surface switch")); draw(u, 1100, 720);
        CHECK(find("As terminal") == NULL); /* a narrow split pane keeps its room for the title */
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "as terminal"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        bool seen = false;
        for (int i = 0; i < 100 && !seen; i++) { usleep(50000); aa_ui_refresh(u); draw(u, 1100, 720); for (int k = 0; k < nR; k++) if (strstr(R[k].s, "fixture terminal: resumed")) seen = true; }
        CHECK(seen && find("As chat") != NULL); /* the terminal resumed the same conversation */
        CHECK(click(u, "As chat")); aa_ui_refresh(u); draw(u, 1100, 720);
        CHECK(find("As chat") == NULL && find("You asked: go") != NULL); /* back to the chat transcript */
    }
#endif
    { /* F009 Claude Code and Codex sessions on this computer: off until turned on, import, then open */
        char fp[700]; snprintf(cmd, sizeof cmd, "mkdir -p '%s/fake/.claude/projects/-p' '%s/fake/.codex/sessions/2026/12/01'", root, root); CHECK(system(cmd) == 0);
        snprintf(fp, sizeof fp, "%s/fake/.claude/projects/-p/11111111-old.jsonl", root);
        FILE *f = fopen(fp, "w"); CHECK(f != NULL);
        if (f) { fprintf(f, "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"fix the login bug\"},\"cwd\":\"%s\",\"sessionId\":\"11111111-old\"}\n{\"type\":\"ai-title\",\"aiTitle\":\"Login bug\",\"sessionId\":\"11111111-old\"}\n", proj); fclose(f); }
        snprintf(cmd, sizeof cmd, "touch -t 202601010000 '%s'", fp); CHECK(system(cmd) == 0);
        snprintf(fp, sizeof fp, "%s/fake/.codex/sessions/2026/12/01/rollout-2026-12-01T10-00-00-cdx-1.jsonl", root);
        f = fopen(fp, "w"); CHECK(f != NULL);
        if (f) { fprintf(f, "{\"type\":\"session_meta\",\"payload\":{\"id\":\"cdx-1\",\"cwd\":\"%s\"}}\n{\"type\":\"response_item\",\"payload\":{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\",\"text\":\"add tests\"}]}}\n", proj); fclose(f); }
        snprintf(cmd, sizeof cmd, "touch -t 202601010000 '%s'", fp); CHECK(system(cmd) == 0);
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "Codex sessions"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(find("Sessions on this computer") != NULL && find("Login bug") == NULL); /* off: nothing scanned */
        CHECK(click(u, "Turn on")); draw(u, 1100, 720);
        CHECK(find("Login bug") != NULL && find("add tests") != NULL);
        { bool sub = false; for (int i = 0; i < nR; i++) if (!strncmp(R[i].s, "Codex · ", 8) && strstr(R[i].s, "days ago")) sub = true; CHECK(sub); }
        { const rec *b = NULL; const rec *t = find("Login bug"); for (int i = 0; t && i < nR; i++) if (!strcmp(R[i].s, "Import") && R[i].y > t->y - 12 && R[i].y < t->y + 12) b = &R[i];
          CHECK(b != NULL); if (b) { aa_ui_pointer(u, AA_PTR_DOWN, b->x + 2, b->y - 4); aa_ui_pointer(u, AA_PTR_UP, b->x + 2, b->y - 4); } draw(u, 1100, 720); }
        CHECK(find("fix the login bug") != NULL); /* the imported transcript, opened */
        char *o = NULL; CHECK(aer_ai_call(cl, "sessions.discover", "{}", 10, &o) == AER_AI_OK && o && strstr(o, "imported_as")); aer_ai_free(o);
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "Codex sessions"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(click(u, "Open")); draw(u, 1100, 720); CHECK(find("fix the login bug") != NULL);
        CHECK(click(u, "1  Sessions")); draw(u, 1100, 720);
    }
    { /* F085/F087 the Automations view: schedules (pause, resume, run now), routes and sources */
        char *o = NULL, q[700];
        snprintf(q, sizeof q, "{\"name\":\"Nightly check\",\"prompt\":\"check\",\"in_minutes\":600,\"cwd\":\"%s\",\"agent\":\"fixture\",\"fixture_scenario\":\"echo\"}", proj);
        CHECK(aer_ai_call(cl, "schedule.create", q, 10, &o) == AER_AI_OK && o && strstr(o, "\"ok\":true")); aer_ai_free(o); o = NULL;
        snprintf(q, sizeof q, "{\"kind\":\"folder\",\"path\":\"%s\",\"name\":\"proj folder\"}", proj);
        CHECK(aer_ai_call(cl, "sources.connect", q, 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "Automations"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(find("Nightly check") != NULL && find("proj folder · folder") != NULL && find("No routes") != NULL);
        snprintf(q, sizeof q, "{\"source\":\"proj folder\",\"event\":\"change\",\"project\":\"%s\",\"agent\":\"fixture\",\"prompt\":\"look\",\"name\":\"on change\"}", proj);
        CHECK(aer_ai_call(cl, "routes.create", q, 10, &o) == AER_AI_OK && o && strstr(o, "\"ok\":true")); aer_ai_free(o); o = NULL;
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "Automations"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720); /* reloads */
        CHECK(find("No routes") == NULL);
        { const rec *b = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "On")) b = &R[i];
          CHECK(b != NULL); if (b) { aa_ui_pointer(u, AA_PTR_DOWN, b->x + 2, b->y - 4); aa_ui_pointer(u, AA_PTR_UP, b->x + 2, b->y - 4); } draw(u, 1100, 720); }
        CHECK(aer_ai_call(cl, "routes.list", "{}", 10, &o) == AER_AI_OK && o && strstr(o, "\"on\":false")); aer_ai_free(o); o = NULL;
        { const rec *b = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "Off")) b = &R[i];
          CHECK(b != NULL); if (b) { aa_ui_pointer(u, AA_PTR_DOWN, b->x + 2, b->y - 4); aa_ui_pointer(u, AA_PTR_UP, b->x + 2, b->y - 4); } draw(u, 1100, 720); }
        CHECK(aer_ai_call(cl, "routes.list", "{}", 10, &o) == AER_AI_OK && o && strstr(o, "\"on\":true")); aer_ai_free(o); o = NULL;
        CHECK(click(u, "Pause")); draw(u, 1100, 720);
        CHECK(aer_ai_call(cl, "schedule.list", "{}", 10, &o) == AER_AI_OK && o && strstr(o, "\"paused\":true")); aer_ai_free(o); o = NULL;
        { bool p2 = false; for (int i = 0; i < nR; i++) if (!strncmp(R[i].s, "Paused · ", 9)) p2 = true; CHECK(p2); }
        CHECK(click(u, "Resume")); draw(u, 1100, 720);
        CHECK(aer_ai_call(cl, "schedule.list", "{}", 10, &o) == AER_AI_OK && o && strstr(o, "\"paused\":false")); aer_ai_free(o); o = NULL;
        CHECK(click(u, "Run now")); draw(u, 1100, 720);
        CHECK(strstr(aa_ui_status(u), "Started a run of Nightly check") != NULL);
        CHECK(click(u, "1  Sessions")); draw(u, 1100, 720); CHECK(find("No routes") == NULL);
        CHECK(!aa_ui_key(u, AA_KEY_ESCAPE, 0)); /* nothing left to close: a phone's Back may leave the app */
    }
    { /* F014 the settings view: choices, toggles and Reset write the person's own layer */
        char *o = NULL;
        CHECK(aa_ui_shortcut(u, "k", AA_MOD_CMD)); aa_ui_text(u, "Settings"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(find("session.mode") != NULL && find("from default") != NULL);
        const rec *au = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "auto")) au = &R[i];
        CHECK(au != NULL);
        if (au) { aa_ui_pointer(u, AA_PTR_DOWN, au->x + 2, au->y - 4); aa_ui_pointer(u, AA_PTR_UP, au->x + 2, au->y - 4); draw(u, 1100, 720); }
        CHECK(aer_ai_call(cl, "settings.get", "{\"key\":\"session.mode\"}", 10, &o) == AER_AI_OK && o && strstr(o, "\"value\":\"auto\"") && strstr(o, "\"source\":\"user\"")); aer_ai_free(o); o = NULL;
        { const rec *mr = find("session.mode"), *rs = NULL; /* the Reset on that setting's row (editor.preferred is set for this run too) */
          for (int i = 0; mr && i < nR; i++) if (!strcmp(R[i].s, "Reset") && R[i].y > mr->y && (!rs || R[i].y < rs->y)) rs = &R[i];
          CHECK(rs != NULL); if (rs) { aa_ui_pointer(u, AA_PTR_DOWN, rs->x + 2, rs->y - 4); aa_ui_pointer(u, AA_PTR_UP, rs->x + 2, rs->y - 4); } draw(u, 1100, 720); }
        CHECK(aer_ai_call(cl, "settings.get", "{\"key\":\"session.mode\"}", 10, &o) == AER_AI_OK && o && strstr(o, "\"value\":\"ask\"")); aer_ai_free(o); o = NULL;
        { const rec *off = NULL; for (int i = 0; i < nR && !off; i++) if (!strcmp(R[i].s, "Off")) off = &R[i]; /* the first toggle: session.worktree */
          CHECK(off != NULL); if (off) { aa_ui_pointer(u, AA_PTR_DOWN, off->x + 2, off->y - 4); aa_ui_pointer(u, AA_PTR_UP, off->x + 2, off->y - 4); } draw(u, 1100, 720); }
        CHECK(aer_ai_call(cl, "settings.get", "{\"key\":\"session.worktree\"}", 10, &o) == AER_AI_OK && o && strstr(o, "\"value\":\"true\"")); aer_ai_free(o); o = NULL;
        { const rec *mr = find("session.worktree"), *rs = NULL;
          for (int k = 0; mr && k < nR; k++) if (!strcmp(R[k].s, "Reset") && R[k].y > mr->y && (!rs || R[k].y < rs->y)) rs = &R[k];
          CHECK(rs != NULL); if (rs) { aa_ui_pointer(u, AA_PTR_DOWN, rs->x + 2, rs->y - 4); aa_ui_pointer(u, AA_PTR_UP, rs->x + 2, rs->y - 4); } draw(u, 1100, 720); }
        CHECK(aer_ai_call(cl, "settings.get", "{\"key\":\"session.worktree\"}", 10, &o) == AER_AI_OK && o && strstr(o, "\"value\":\"false\"")); aer_ai_free(o); o = NULL;
        /* a number: click its value, type, Return; a value the host refuses is not stored */
        { const rec *v = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "256")) v = &R[i]; /* terminal.retention_mb */
          CHECK(v != NULL);
          if (v) { aa_ui_pointer(u, AA_PTR_DOWN, v->x + 2, v->y - 4); aa_ui_pointer(u, AA_PTR_UP, v->x + 2, v->y - 4); draw(u, 1100, 720); }
          for (int i = 0; i < 3; i++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
          aa_ui_text(u, "64"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
          CHECK(aer_ai_call(cl, "settings.get", "{\"key\":\"terminal.retention_mb\"}", 10, &o) == AER_AI_OK && o && strstr(o, "\"value\":\"64\"")); aer_ai_free(o); o = NULL;
          const rec *v2 = NULL; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "64")) v2 = &R[i];
          if (v2) { aa_ui_pointer(u, AA_PTR_DOWN, v2->x + 2, v2->y - 4); aa_ui_pointer(u, AA_PTR_UP, v2->x + 2, v2->y - 4); draw(u, 1100, 720); }
          for (int i = 0; i < 3; i++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
          aa_ui_text(u, "0"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720); /* below the minimum */
          CHECK(aer_ai_call(cl, "settings.get", "{\"key\":\"terminal.retention_mb\"}", 10, &o) == AER_AI_OK && o && strstr(o, "\"value\":\"64\"")); aer_ai_free(o); o = NULL;
          CHECK(aer_ai_call(cl, "settings.revert", "{\"key\":\"terminal.retention_mb\",\"layer\":\"user\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL; }
        aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
    }
    { /* F018 the New view offers the agent's enabled models when it can pick one, effort only where supported */
        char *o = NULL; char d[512];
        CHECK(aer_ai_call(cl, "models.set", "{\"agent\":\"fixture\",\"id\":\"fx-large\",\"alias\":\"large\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        CHECK(aer_ai_call(cl, "models.set", "{\"agent\":\"fixture\",\"id\":\"fx-off\",\"enabled\":false}", 10, &o) == AER_AI_OK); aer_ai_free(o); o = NULL;
        draw(u, 1100, 720); CHECK(click(u, "+")); draw(u, 1100, 720);
        CHECK(click(u, "fixture")); draw(u, 1100, 720);
        CHECK(find("Model") != NULL && find("fx-large") != NULL && find("Default") != NULL);
        CHECK(find("fx-off") == NULL); /* disabled models are not offered */
        CHECK(find("Reasoning effort") == NULL); /* the fixture cannot set effort */
        CHECK(click(u, "fx-large")); draw(u, 1100, 720);
        aa_ui_text(u, "with a model"); aa_ui_key(u, AA_KEY_ENTER, 0); draw(u, 1100, 720);
        CHECK(aer_ai_call(cl, "session.list", "{\"query\":\"with a model\"}", 10, &o) == AER_AI_OK);
        CHECK(o && strstr(o, "fx-large") != NULL); aer_ai_free(o); o = NULL; /* the session uses the picked model */
        aa_ui_describe(u, d, sizeof d); (void)d;
    }
    { /* F024 typing "@" plus the start of a name suggests agents; Tab completes, Escape closes */
        char sm[48]; open_sess(proj, "Mentions", "echo", "", sm); CHECK(wait_state(sm, "succeeded"));
        char lk[96]; snprintf(lk, sizeof lk, "aerai://session/%s", sm); CHECK(aa_ui_open_link(u, lk)); draw(u, 1100, 720);
        aa_ui_text(u, "ask @fix"); draw(u, 1100, 720);
        CHECK(find("@fixture") != NULL);
        aa_ui_key(u, AA_KEY_TAB, 0); draw(u, 1100, 720);
        CHECK(find("ask @fixture ") != NULL && find("@fixture") != find("ask @fixture ")); /* completed with a space; list gone */
        { bool popup = false; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "@fixture")) popup = true; CHECK(!popup); }
        aa_ui_text(u, "and @ow"); draw(u, 1100, 720); CHECK(find("@owner") != NULL);
        aa_ui_key(u, AA_KEY_ESCAPE, 0); draw(u, 1100, 720);
        { bool popup = false; for (int i = 0; i < nR; i++) if (!strcmp(R[i].s, "@owner")) popup = true; CHECK(!popup); }
        aa_ui_text(u, "n"); draw(u, 1100, 720); CHECK(find("@owner") != NULL); /* typing opens it again */
        CHECK(click(u, "@owner")); draw(u, 1100, 720); CHECK(find("ask @fixture and @owner ") != NULL);
        for (int i = 0; i < 64; i++) aa_ui_key(u, AA_KEY_BACKSPACE, 0);
        /* @path: a folder completes with "/" and keeps the list open for its entries; a file completes with a space */
        snprintf(cmd, sizeof cmd, "mkdir -p '%s/docs' && echo g > '%s/docs/guide.md'", proj, proj); CHECK(system(cmd) == 0);
        snprintf(cmd, sizeof cmd, "touch '%s/fixture' '%s/bad\xe2\x80\xaename.txt'", proj, proj); CHECK(system(cmd) == 0); /* named like an agent; a bidi override */
        aa_ui_text(u, "see @do"); draw(u, 1100, 720); CHECK(find("@docs/  · folder") != NULL);
        aa_ui_key(u, AA_KEY_TAB, 0); draw(u, 1100, 720); CHECK(find("see @docs/") != NULL && find("@docs/guide.md  · file") != NULL);
        aa_ui_key(u, AA_KEY_TAB, 0); draw(u, 1100, 720); CHECK(find("see @docs/guide.md ") != NULL);
        aa_ui_text(u, "x @fi"); draw(u, 1100, 720);
        CHECK(find("@./fixture  · file") != NULL && find("@fixture") != NULL); /* the agent, and the file kept a file */
        { bool bidi = false; for (int i = 0; i < nR; i++) if (strstr(R[i].s, "name.txt")) bidi = true; aa_ui_text(u, " @ba"); draw(u, 1100, 720); for (int i = 0; i < nR; i++) if (strstr(R[i].s, "name.txt")) bidi = true; CHECK(!bidi); }
        { char *o = NULL; CHECK(aer_ai_call(cl, "models.set", "{\"agent\":\"fixture\",\"id\":\"fx-small\",\"alias\":\"small\"}", 10, &o) == AER_AI_OK); aer_ai_free(o); }
        aa_ui_text(u, " @fixture:sm"); draw(u, 1100, 720); CHECK(find("@fixture:small  · model") != NULL);
        aa_ui_key(u, AA_KEY_TAB, 0); draw(u, 1100, 720); CHECK(find("@fixture:small  · model") == NULL);
        { bool done = false; for (int i = 0; i < nR; i++) if (strstr(R[i].s, "@fixture:small ")) done = true; CHECK(done); }
        aa_ui_text(u, " @nobody:x"); draw(u, 1100, 720); { bool any = false; for (int i = 0; i < nR; i++) if (strstr(R[i].s, "  · model")) any = true; CHECK(!any); } /* not a known agent */
        aa_ui_text(u, " and @../"); draw(u, 1100, 720); { bool up = false; for (int i = 0; i < nR; i++) if (!strncmp(R[i].s, "@../", 4)) up = true; CHECK(!up); } /* never outside the folder */
        for (int i = 0; i < 64; i++) aa_ui_key(u, AA_KEY_BACKSPACE, 0); /* leave the composer empty for what follows */
        draw(u, 1100, 720); CHECK(find("ask @") == NULL);
    }
    { /* F005 multi-select (Cmd-click, Shift-click range, bar acts through session.update_many) and F004 drag reorder */
        char q[200], *o = NULL, d[512];
        char lay[] = "{\"name\":\"main\",\"op\":\"close\",\"pane\":0}"; /* back to one pane: the list is what is tested */
        for (int k = 0; k < 4; k++) { snprintf(q, sizeof q, "{\"name\":\"main\",\"op\":\"close\",\"pane\":%d}", k); aer_ai_call(cl, "layout.edit", q, 10, &o); aer_ai_free(o); o = NULL; } (void)lay;
        aa_ui_refresh(u); draw(u, 1100, 720);
        /* rows in the list are at x < 260: the first three titles there that are not the current session */
        aa_ui_describe(u, d, sizeof d); char cur[128] = ""; { const char *sp = strstr(d, "Selected: "); if (sp) snprintf(cur, sizeof cur, "%.*s", (int)strcspn(sp + 10, ","), sp + 10); }
        const rec *rows[3]; int nrw = 0;
        for (int i = 0; i < nR && nrw < 3; i++) if (R[i].x < 260 && R[i].x > 30 && R[i].y > 60 && strcmp(R[i].s, "Sessions") && !strstr(R[i].s, " · ") && strcmp(R[i].s, cur)) rows[nrw++] = &R[i];
        CHECK(nrw == 3);
        char t0[128], t1[128], t2[128]; snprintf(t0, sizeof t0, "%s", rows[0]->s); snprintf(t1, sizeof t1, "%s", rows[1]->s); snprintf(t2, sizeof t2, "%s", rows[2]->s);
        double y1 = rows[1]->y - 4, y2 = rows[2]->y - 4, rx = rows[0]->x + 3;
        (void)y1; (void)y2;
        draw(u, 1100, 720); y1 = list_y(t1);
        aa_ui_set_pointer_mods(u, AA_MOD_CMD); aa_ui_pointer(u, AA_PTR_DOWN, rx, y1); aa_ui_pointer(u, AA_PTR_UP, rx, y1);
        aa_ui_set_pointer_mods(u, 0); draw(u, 1100, 720);
        aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "2 selected") != NULL); /* the current one plus the clicked one */
        y2 = list_y(t2); aa_ui_pointer(u, AA_PTR_DOWN, rx, y2); aa_ui_pointer(u, AA_PTR_UP, rx, y2); draw(u, 1100, 720); /* while selecting, a plain click adds */
        aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "3 selected") != NULL);
        { const rec *cr = find("Clear"); CHECK(cr && cr->x < 260); } /* the actions stay inside the list */
        CHECK(click(u, "Clear")); draw(u, 1100, 720); aa_ui_describe(u, d, sizeof d); CHECK(!strstr(d, "selected."));
        y2 = list_y(t2); aa_ui_set_pointer_mods(u, AA_MOD_SHIFT); aa_ui_pointer(u, AA_PTR_DOWN, rx, y2); aa_ui_pointer(u, AA_PTR_UP, rx, y2); aa_ui_set_pointer_mods(u, 0); draw(u, 1100, 720);
        aa_ui_describe(u, d, sizeof d); CHECK(strstr(d, "selected") != NULL);
        CHECK(click(u, "Pin")); draw(u, 1100, 720);
        CHECK(aer_ai_call(cl, "session.list", "{\"pinned_only\":true}", 10, &o) == AER_AI_OK); CHECK(o && strstr(o, t2) != NULL); aer_ai_free(o); o = NULL;
        { /* F005 snooze from the bar: the row leaves the list until the time; then woken again for the tests below */
            double ys = list_y(t2); aa_ui_set_pointer_mods(u, AA_MOD_CMD); aa_ui_pointer(u, AA_PTR_DOWN, rx, ys); aa_ui_pointer(u, AA_PTR_UP, rx, ys); aa_ui_set_pointer_mods(u, 0); draw(u, 1100, 720);
            CHECK(click(u, "Snooze 1 h")); draw(u, 1100, 720);
            CHECK(aer_ai_call(cl, "session.list", "{}", 10, &o) == AER_AI_OK); CHECK(o && !strstr(o, t2)); aer_ai_free(o); o = NULL;
            CHECK(aer_ai_call(cl, "session.list", "{\"include_snoozed\":true}", 10, &o) == AER_AI_OK);
            { const char *p = o ? strstr(o, t2) : NULL; const char *sn = p ? strstr(p, "\"snoozed_until\":") : NULL; CHECK(sn != NULL);
              if (sn) { double until = atof(sn + 16), now = (double)time(NULL) * 1000; CHECK(until > now + 3500e3 && until < now + 3700e3); } } /* about an hour */
            { const char *p = o; char ids[64][48]; int ni = 0;
              while ((p = strstr(p, "\"id\":\"")) && ni < 64) { p += 6; snprintf(ids[ni++], 48, "%.*s", (int)strcspn(p, "\""), p); }
              aer_ai_free(o); o = NULL;
              for (int i = 0; i < ni; i++) { snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"snooze_until\":0}", ids[i]); aer_ai_call(cl, "session.update", q, 10, &o); aer_ai_free(o); o = NULL; } }
            aa_ui_refresh(u); draw(u, 1100, 720);
        }
        { /* F005 long press on touch selects a row instead of opening it; then taps add */
            aa_ui *ut = aa_ui_new(st, true, false, true); CHECK(ut != NULL);
            if (ut) {
                draw(ut, 1100, 720); double yl = list_y(t0), yt = list_y(t2);
                aa_ui_pointer(ut, AA_PTR_DOWN, rx, yl); struct timespec hold = { 0, 600000000 }; nanosleep(&hold, NULL); aa_ui_pointer(ut, AA_PTR_UP, rx, yl); draw(ut, 1100, 720);
                aa_ui_describe(ut, d, sizeof d); CHECK(strstr(d, "1 selected") != NULL);
                aa_ui_pointer(ut, AA_PTR_DOWN, rx, yt); aa_ui_pointer(ut, AA_PTR_UP, rx, yt); draw(ut, 1100, 720);
                aa_ui_describe(ut, d, sizeof d); CHECK(strstr(d, "2 selected") != NULL);
                aa_ui_free(ut); draw(u, 1100, 720);
            }
        }
        CHECK(aer_ai_call(cl, "session.list", "{\"pinned_only\":true}", 10, &o) == AER_AI_OK);
        { /* unpin them again so the drag below works on one partition */
            const char *p = o; char ids[16][48]; int ni = 0;
            while ((p = strstr(p, "\"id\":\"")) && ni < 16) { p += 6; snprintf(ids[ni++], 48, "%.*s", (int)strcspn(p, "\""), p); }
            aer_ai_free(o); o = NULL;
            for (int i = 0; i < ni; i++) { snprintf(q, sizeof q, "{\"session_id\":\"%s\",\"pinned\":false}", ids[i]); aer_ai_call(cl, "session.update", q, 10, &o); aer_ai_free(o); o = NULL; }
        }
        aa_ui_refresh(u); draw(u, 1100, 720);
        nrw = 0; for (int i = 0; i < nR && nrw < 3; i++) if (R[i].x < 260 && R[i].x > 30 && R[i].y > 60 && strcmp(R[i].s, "Sessions") && !strstr(R[i].s, " · ")) rows[nrw++] = &R[i];
        CHECK(nrw == 3);
        snprintf(t0, sizeof t0, "%s", rows[0]->s); snprintf(t2, sizeof t2, "%s", rows[2]->s);
        double ya = rows[0]->y - 4, yc = rows[2]->y - 4;
        /* drag the first row onto the third: it lands third */
        aa_ui_pointer(u, AA_PTR_DOWN, rx, ya);
        for (double yy = ya; yy <= yc; yy += 8) { aa_ui_pointer(u, AA_PTR_MOVE, rx, yy); draw(u, 1100, 720); }
        aa_ui_pointer(u, AA_PTR_MOVE, rx, yc); draw(u, 1100, 720);
        aa_ui_pointer(u, AA_PTR_UP, rx, yc); draw(u, 1100, 720);
        nrw = 0; for (int i = 0; i < nR && nrw < 3; i++) if (R[i].x < 260 && R[i].x > 30 && R[i].y > 60 && strcmp(R[i].s, "Sessions") && !strstr(R[i].s, " · ")) rows[nrw++] = &R[i];
        CHECK(nrw == 3 && !strcmp(rows[2]->s, t0) && strcmp(rows[0]->s, t0)); /* moved, and the order is the host's (list re-read) */
    }

    aa_ui_free(u);
    char *o = NULL; aer_ai_call(cl, "host.stop", "{}", 10, &o); aer_ai_free(o);
    aer_ai_disconnect(cl);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root); (void)system(cmd);
    { /* scanned pairing links only fill the form; malformed or injected ones are refused */
        aa_ui *r = aa_ui_new_remote("", "", true, true, true, NULL, NULL);
        CHECK(r != NULL);
        CHECK(aa_ui_pair_link(r, "aerai://pair?h=100.64.1.2:8765&c=ABCDE-FGHJK"));
        char d[2048]; aa_ui_describe(r, d, sizeof d);
        CHECK(strstr(d, "100.64.1.2:8765 ABCDE-FGHJK") != NULL);
        CHECK(aa_ui_pair_link(r, "aerai://pair?c=ABCDE-FGHJK&h=%5Bfd7a%3A115c%3Aa1e0%3A%3A1%5D%3A8765"));
        CHECK(!aa_ui_pair_link(r, "aerai://pair?h=evil.com/x&c=A"));
        CHECK(!aa_ui_pair_link(r, "aerai://pair?h=1.2.3.4:1%20rm&c=A"));
        CHECK(!aa_ui_pair_link(r, "aerai://pair?h=1.2.3.4:1"));
        CHECK(!aa_ui_pair_link(r, "https://pair?h=1.2.3.4:1&c=A"));
        CHECK(!aa_ui_pair_link(r, "aerai://pair?h=evil.com:8765&c=ABCDE-FGHJK")); /* names: no */
        CHECK(!aa_ui_pair_link(r, "aerai://pair?h=8.8.8.8:8765&c=ABCDE-FGHJK"));  /* public address: no */
        aa_ui_free(r);
        aa_ui *p2 = aa_ui_new_remote("http://100.64.1.2:8765", "aad_x", true, true, true, NULL, NULL);
        CHECK(!aa_ui_pair_link(p2, "aerai://pair?h=100.64.9.9:8765&c=ABCDE-FGHJK")); /* already paired: no swap */
        aa_ui_free(p2);
    }
    return T_DONE();
}
