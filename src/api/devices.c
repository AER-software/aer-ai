/* F079 simulators beside a session. A person picks a simulator by its id for one session and
 * names the app under test; that grant is the only device and app the session's tools can reach
 * (no udid argument exists on actions, so choosing another device revokes the old one). Actions go
 * through simctl: launch, terminate, open a URL in the app, screenshot (the app is brought forward
 * first). UI test results are recorded against that app only. Android emulators and devices go
 * through adb by serial: the same actions plus taps and typing, which are sent only while the app
 * under test is in front; everything that reaches the device shell is single-quoted. */
#include "cmd_int.h"
#include <ctype.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>

static char simout[1 << 20];
static int simctl(const char *const *tail, int *code) {
    const char *argv[16]; size_t n = 0; char xb[PATH_MAX];
    const char *o = getenv("AER_AI_SIMCTL"); /* tests: a stand-in */
    if (o && *o) argv[n++] = o;
    else { if (aa_which("xcrun", NULL, xb, sizeof xb)) return -1; argv[n++] = xb; argv[n++] = "simctl"; }
    for (; *tail && n < 15; tail++) argv[n++] = *tail;
    argv[n] = NULL; simout[0] = 0;
    return aa_run_capture(argv, "/", 60000, simout, sizeof simout, code);
}
/* ---- Android: adb by serial ---- */
static int adb_path(char *out, size_t n) {
    const char *o = getenv("AER_AI_ADB"); /* tests: a stand-in */
    if (o && *o) { snprintf(out, n, "%s", o); return 0; }
    if (!aa_which("adb", NULL, out, n)) return 0;
    const char *sd = getenv("ANDROID_SDK_ROOT"), *home = getenv("HOME"); struct stat st;
    if (sd && *sd == '/') { snprintf(out, n, "%s/platform-tools/adb", sd); if (!stat(out, &st) && (st.st_mode & S_IXUSR)) return 0; }
    if (home && *home == '/') { snprintf(out, n, "%s/Library/Android/sdk/platform-tools/adb", home); if (!stat(out, &st) && (st.st_mode & S_IXUSR)) return 0; }
    return -1;
}
static int adb(const char *serial, const char *const *tail, int *code) {
    const char *argv[24]; size_t n = 0; char ab[PATH_MAX];
    if (adb_path(ab, sizeof ab)) return -1;
    argv[n++] = ab; if (serial) { argv[n++] = "-s"; argv[n++] = serial; }
    for (; *tail && n < 23; tail++) argv[n++] = *tail;
    argv[n] = NULL; simout[0] = 0;
    return aa_run_capture(argv, "/", 60000, simout, sizeof simout, code);
}
static bool serial_ok(const char *s) { if (!s || !*s || *s == '-' || strlen(s) > 64) return false; for (; *s; s++) if (!(isalnum((unsigned char)*s) || strchr("._:-", *s))) return false; return true; }
/* one argument for the device's shell: adb joins its arguments into a command line there */
static void sq(aa_buf *b, const char *s) { aa_buf_putc(b, '\''); for (; *s; s++) { if (*s == '\'') aa_buf_puts(b, "'\\''"); else aa_buf_putc(b, *s); } aa_buf_putc(b, '\''); }
static aj *list_android(void) {
    const char *t[] = { "devices", NULL }; int code = 0;
    if (adb(NULL, t, &code) || code) return NULL;
    aj *out = aj_new(AJ_ARR);
    for (char *ln = strtok(simout, "\n"); ln; ln = strtok(NULL, "\n")) {
        char ser[80], st[32];
        if (sscanf(ln, "%79s %31s", ser, st) != 2 || !serial_ok(ser) || !strcmp(ser, "List")) continue;
        aj *x = aj_new(AJ_OBJ); aj_set_str(x, "udid", ser); aj_set_str(x, "name", !strncmp(ser, "emulator-", 9) ? "Android emulator" : "Android device");
        aj_set_str(x, "state", !strcmp(st, "device") ? "Booted" : st); aj_set_str(x, "platform", "android"); aj_push(out, x);
    }
    return out;
}
/* "<key>X{hash u0 pkg/Activity t9}" -> pkg equals app exactly; any other line shape is not trusted */
static int rec_pkg(const char *ln, const char *const *keys, const char *app) {
    while (*ln == ' ' || *ln == '\t') ln++;
    for (; *keys; keys++) if (!strncmp(ln, *keys, strlen(*keys))) {
        char h1[40], u0[16], comp[400];
        if (sscanf(ln + strlen(*keys), "%39s %15s %399s", h1, u0, comp) != 3) return 0;
        char *sl = strchr(comp, '/'); if (!sl) return 0; *sl = 0;
        return !strcmp(comp, app) ? 1 : 0;
    }
    return -1; /* not a record line */
}
/* the app under test is in front: its activity is the resumed one and its window has focus */
static bool android_front(const char *ser, const char *app) {
    static const char *const act_keys[] = { "topResumedActivity=ActivityRecord{", "mResumedActivity: ActivityRecord{", "ResumedActivity: ActivityRecord{", NULL };
    static const char *const win_keys[] = { "mCurrentFocus=Window{", NULL };
    const char *t[] = { "shell", "dumpsys", "activity", "activities", NULL }; int code = 0, r = -1;
    if (adb(ser, t, &code) || code) return false;
    for (char *ln = strtok(simout, "\n"); ln && r < 0; ln = strtok(NULL, "\n")) r = rec_pkg(ln, act_keys, app);
    if (r != 1) return false;
    const char *t2[] = { "shell", "dumpsys", "window", NULL }; r = -1; /* Android 15 prints mCurrentFocus only here, not under "windows" */
    if (adb(ser, t2, &code) || code) return false;
    for (char *ln = strtok(simout, "\n"); ln && r < 0; ln = strtok(NULL, "\n")) r = rec_pkg(ln, win_keys, app);
    return r == 1; /* shortcut: checked just before the input is sent, so a switch in between can still race; instrumentation bound to the package would close it */
}
static bool android_front_wait(const char *ser, const char *app) {
    for (int i = 0; i < 15; i++) { if (android_front(ser, app)) return true; struct timespec ts = { 0, 200000000 }; nanosleep(&ts, NULL); }
    return false;
}
static bool udid_ok(const char *u) { if (!u || strlen(u) != 36) return false; for (; *u; u++) if (!(isxdigit((unsigned char)*u) || *u == '-')) return false; return true; }
static bool bundle_ok(const char *b) { if (!b || !*b || strlen(b) > 155 || *b == '-' || *b == '.') return false; for (; *b; b++) if (!(isalnum((unsigned char)*b) || strchr("-.", *b))) return false; return true; }
static aj *list_devices(aa_buf *err) {
    const char *t[] = { "list", "devices", "available", "-j", NULL }; int code = 0;
    if (simctl(t, &code) || code) { aa_buf_puts(err, "simctl is not available (Xcode command line tools with simulators are needed)"); return NULL; }
    const char *e; aj *j = aj_parse(simout, strlen(simout), &e);
    if (!j || !aj_get(j, "devices")) { aj_free(j); aa_buf_puts(err, "simctl gave an unreadable device list"); return NULL; }
    aj *out = aj_new(AJ_ARR);
    for (const aj *rt = aj_get(j, "devices")->child; rt; rt = rt->next) for (const aj *d = rt->child; d; d = d->next) {
        if (!udid_ok(aj_str(d, "udid", ""))) continue;
        aj *x = aj_new(AJ_OBJ); aj_set_str(x, "udid", aj_str(d, "udid", "")); aj_set_str(x, "name", aj_str(d, "name", "")); aj_set_str(x, "state", aj_str(d, "state", ""));
        const char *dot = strrchr(rt->key ? rt->key : "", '.'); aj_set_str(x, "runtime", dot ? dot + 1 : ""); aj_set_str(x, "platform", "ios");
        aj_push(out, x);
    }
    aj_free(j);
    return out;
}

CMD(c_devices_list) {
    aa_buf e = {0}; aj *d = list_devices(&e);
    jw_key(w, "simulators"); if (d) jw_value(w, d); else { jw_arr(w); jw_end_arr(w); jw_kstr(w, "ios_unavailable", aa_buf_cstr(&e)); }
    char ab[PATH_MAX]; bool have = !adb_path(ab, sizeof ab); aj *ad = have ? list_android() : NULL;
    jw_key(w, "android"); jw_obj(w); jw_kbool(w, "available", have);
    if (!have) jw_kstr(w, "needs", "Android SDK platform-tools (adb) and an emulator image; not installed on this computer");
    jw_key(w, "devices"); if (ad) jw_value(w, ad); else { jw_arr(w); jw_end_arr(w); }
    jw_end_obj(w); aj_free(ad);
    aj_free(d); aa_buf_free(&e);
    return 0;
}
CMD(c_devices_select) {
    if (!local_person(c)) FAIL(E_DENIED, "a person chooses which simulator a session may use");
    const char *sid = sarg(a, "session_id"), *u = sarg(a, "udid"), *app = sarg(a, "app");
    aj *s = sid ? obj_copy(h, AC_COLL_SESSIONS, sid) : NULL; if (!s || !cmd_visible(h, c, s)) { aj_free(s); FAIL(E_NOT_FOUND, "session not found"); }
    bool android = !udid_ok(u) && serial_ok(u);
    if ((!udid_ok(u) && !android) || !bundle_ok(app)) { aj_free(s); FAIL(E_INVALID, "udid (the simulator's id or Android serial) and app (the bundle id or package under test) are required"); }
    aj *d = android ? list_android() : list_devices(err);
    if (!d) { aj_free(s); if (android) FAIL(E_UNAVAILABLE, "adb is not available (Android SDK platform-tools)"); return E_UNAVAILABLE; }
    bool found = false; for (const aj *x = d->child; x; x = x->next) if (!strcmp(aj_str(x, "udid", ""), u)) found = true;
    aj_free(d);
    if (!found) { aj_free(s); FAIL(E_NOT_FOUND, "no available simulator has that id"); }
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS); /* one session per simulator */
    for (size_t i = 0; i < ss->n; i++) if (strcmp(ss->o[i].id, sid) && !strcmp(aj_str(aj_get(ss->o[i].v, "device"), "udid", ""), u)) { char m[120]; snprintf(m, sizeof m, "that simulator is in use by session %s", ss->o[i].id); aj_free(s); FAIL(E_CONFLICT, "%s", m); }
    char old[48]; snprintf(old, sizeof old, "%s", aj_str(aj_get(s, "device"), "udid", ""));
    aj *g = aj_new(AJ_OBJ); aj_set_str(g, "udid", u); aj_set_str(g, "app", app); aj_set_str(g, "platform", android ? "android" : "ios"); aj_set_num(g, "gen", aj_num(aj_get(s, "device"), "gen", 0) + 1);
    aj_set(s, "device", g); aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "status"); char t[200];
    if (*old && strcmp(old, u)) snprintf(t, sizeof t, "Simulator access moved: %s revoked, %s granted for %s", old, u, app); else snprintf(t, sizeof t, "Simulator %s granted for %s", u, app);
    aj_set_str(ev, "t", t); aa_host_event(h, sid, ev);
    jw_kstr(w, "udid", u); jw_kstr(w, "app", app); if (*old && strcmp(old, u)) jw_kstr(w, "revoked", old);
    return 0;
}
CMD(c_devices_act) {
    const char *sid = cmd_caller_session(c, a, "session_id"), *act = aj_str(a, "action", "");
    const aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s || !cmd_visible(h, c, s) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    const aj *g = aj_get(s, "device"); if (!g) FAIL(E_DENIED, "no simulator is granted to this session; a person selects one");
    char u[48], app[160]; snprintf(u, sizeof u, "%s", aj_str(g, "udid", "")); snprintf(app, sizeof app, "%s", aj_str(g, "app", ""));
    int code = 0;
    if (!strcmp(aj_str(g, "platform", "ios"), "android")) {
        if (!serial_ok(u) || !bundle_ok(app)) FAIL(E_INVALID, "the granted device is not usable; a person selects it again");
        aa_buf cmd = {0}; bool shot = !strcmp(act, "screenshot");
        if (!strcmp(act, "launch") || shot) { aa_buf_puts(&cmd, "monkey -p "); sq(&cmd, app); aa_buf_puts(&cmd, " -c android.intent.category.LAUNCHER 1"); }
        else if (!strcmp(act, "terminate")) { aa_buf_puts(&cmd, "am force-stop "); sq(&cmd, app); }
        else if (!strcmp(act, "open_url")) {
            const char *url = sarg(a, "url"); if (!url || strncmp(url, "https://", 8) || strlen(url) > 2000) { aa_buf_free(&cmd); FAIL(E_INVALID, "open_url takes an https URL (it opens on the device)"); }
            for (const char *q = url; *q; q++) if ((unsigned char)*q <= 0x20 || (unsigned char)*q >= 0x7f) { aa_buf_free(&cmd); FAIL(E_INVALID, "the URL has spaces, control or non-ASCII characters (percent-encode them)"); }
            aa_buf_puts(&cmd, "am start -W -a android.intent.action.VIEW -p "); sq(&cmd, app); aa_buf_puts(&cmd, " -d "); sq(&cmd, url); /* only the app under test may open it */
        } else if (!strcmp(act, "tap") || !strcmp(act, "type")) {
            if (!android_front(u, app)) { aa_buf_free(&cmd); FAIL(E_CONFLICT, "%s is not in front on the device; launch it first (taps and typing reach only the app under test)", app); }
            if (!strcmp(act, "tap")) {
                double x = aj_num(a, "x", -1), y = aj_num(a, "y", -1); if (x < 0 || y < 0 || x > 20000 || y > 20000) { aa_buf_free(&cmd); FAIL(E_INVALID, "x and y: pixels on the device screen"); }
                aa_buf_printf(&cmd, "input tap %d %d", (int)x, (int)y);
            } else {
                const char *tx = sarg(a, "text"); if (!tx || !*tx || strlen(tx) > 500) { aa_buf_free(&cmd); FAIL(E_INVALID, "text: up to 500 characters"); }
                aa_buf e = {0}; for (const char *q = tx; *q; q++) { if ((unsigned char)*q < 0x20 || (unsigned char)*q > 0x7e) { aa_buf_free(&e); aa_buf_free(&cmd); FAIL(E_INVALID, "typing takes printable ASCII (the device's input tool cannot type other characters)"); }
                    if (*q == ' ') aa_buf_puts(&e, "%s"); else aa_buf_putc(&e, *q); }
                aa_buf_puts(&cmd, "input text "); sq(&cmd, aa_buf_cstr(&e)); aa_buf_free(&e);
            }
        } else { aa_buf_free(&cmd); FAIL(E_INVALID, "action is launch, terminate, open_url, screenshot, tap or type"); }
        const char *t[] = { "shell", aa_buf_cstr(&cmd), NULL };
        int rc = adb(u, t, &code); aa_buf_free(&cmd);
        if (rc || code || strstr(simout, "Error:") || strstr(simout, "Exception")) FAIL(E_UNAVAILABLE, "adb %s failed: %.200s", act, simout);
        if (shot) {
            if (!android_front_wait(u, app)) FAIL(E_CONFLICT, "%s did not come to the front; no screenshot taken", app);
            char dir[PATH_MAX], path[PATH_MAX + 80]; snprintf(dir, sizeof dir, "%s/shots", aa_host_dir(h)); mkdir(dir, 0700);
            snprintf(path, sizeof path, "%s/%s-%lld.png", dir, sid, (long long)aa_now_ms());
            const char *t1[] = { "shell", "screencap -p /data/local/tmp/aer-ai-shot.png", NULL };
            const char *t2[] = { "pull", "/data/local/tmp/aer-ai-shot.png", path, NULL };
            const char *t3[] = { "shell", "rm -f /data/local/tmp/aer-ai-shot.png", NULL };
            if (adb(u, t1, &code) || code) { adb(u, t3, &code); FAIL(E_UNAVAILABLE, "screenshot failed: %.200s", simout); }
            if (!android_front(u, app)) { adb(u, t3, &code); FAIL(E_CONFLICT, "%s left the front while the screenshot was taken; it was deleted", app); }
            if (adb(u, t2, &code) || code) { adb(u, t3, &code); FAIL(E_UNAVAILABLE, "screenshot failed: %.200s", simout); }
            adb(u, t3, &code);
            jw_kstr(w, "path", path);
        }
        jw_kstr(w, "udid", u); jw_kstr(w, "app", app);
        return 0;
    }
    if (!strcmp(act, "launch") || !strcmp(act, "terminate")) {
        const char *t[] = { act, u, app, NULL };
        if (simctl(t, &code) || code) FAIL(E_UNAVAILABLE, "simctl %s failed: %.200s", act, simout);
    } else if (!strcmp(act, "open_url")) {
        const char *url = sarg(a, "url"); if (!url || strncmp(url, "https://", 8) || strlen(url) > 2000) FAIL(E_INVALID, "open_url takes an https URL (it opens in the simulator)");
        const char *t[] = { "openurl", u, url, NULL };
        if (simctl(t, &code) || code) FAIL(E_UNAVAILABLE, "simctl openurl failed: %.200s", simout);
    } else if (!strcmp(act, "screenshot")) {
        const char *t1[] = { "launch", u, app, NULL }; /* the app under test in front, not whatever else is open */
        if (simctl(t1, &code) || code) FAIL(E_UNAVAILABLE, "could not bring %s forward: %.200s", app, simout);
        char dir[PATH_MAX], path[PATH_MAX + 80]; snprintf(dir, sizeof dir, "%s/shots", aa_host_dir(h)); mkdir(dir, 0700);
        snprintf(path, sizeof path, "%s/%s-%lld.png", dir, sid, (long long)aa_now_ms());
        const char *t2[] = { "io", u, "screenshot", path, NULL };
        if (simctl(t2, &code) || code) FAIL(E_UNAVAILABLE, "screenshot failed: %.200s", simout);
        jw_kstr(w, "path", path);
    } else if (!strcmp(act, "tap") || !strcmp(act, "type")) {
        FAIL(E_UNAVAILABLE, "taps and typing need a UI test runner (XCUITest) for %s; simctl alone cannot send them", app);
    } else FAIL(E_INVALID, "action is launch, terminate, open_url, screenshot, tap or type");
    jw_kstr(w, "udid", u); jw_kstr(w, "app", app);
    return 0;
}
CMD(c_devices_record) {
    const char *sid = cmd_caller_session(c, a, "session_id");
    const aj *s0 = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (!s0 || !cmd_visible(h, c, s0) || !cmd_agent_controls(h, c, sid)) FAIL(E_NOT_FOUND, "session not found");
    const aj *g = aj_get(s0, "device"); if (!g) FAIL(E_DENIED, "no simulator is granted to this session");
    const char *nm = sarg(a, "name"); if (!nm || !*nm || strlen(nm) > 200) FAIL(E_INVALID, "name: the test's name");
    if (sarg(a, "app") && strcmp(sarg(a, "app"), aj_str(g, "app", ""))) FAIL(E_DENIED, "results are recorded only for the app under test (%s)", aj_str(g, "app", ""));
    aj *s = obj_copy(h, AC_COLL_SESSIONS, sid); aj *ts = aj_get(s, "ui_tests"); if (!ts) { aj_set(s, "ui_tests", aj_new(AJ_ARR)); ts = aj_get(s, "ui_tests"); }
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "name", nm); aj_set_bool(x, "passed", aj_bool(a, "passed", false)); aj_set_str(x, "app", aj_str(g, "app", "")); aj_set_str(x, "udid", aj_str(g, "udid", ""));
    if (sarg(a, "details")) { char dt[2001]; snprintf(dt, sizeof dt, "%s", sarg(a, "details")); aj_set_str(x, "details", dt); }
    aj_set_num(x, "at", (double)aa_host_now(h)); aj_push(ts, x);
    while (ts->len > 200) aj_free(aj_detach_at(ts, 0));
    aa_host_put(h, AC_COLL_SESSIONS, sid, s);
    jw_kbool(w, "recorded", true);
    return 0;
}
