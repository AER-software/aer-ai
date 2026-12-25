/* F014 settings: defaults < account < organization (unlocked) < user < repository < local; a locked
 * organization value wins over all. Files are `key = value` lines with `#` comments; an edit
 * rewrites only its own line, so comments and order survive. A malformed file is rejected whole
 * (its values are ignored and the error is shown); an edit never overwrites a malformed file.
 * Read on every lookup, so a change is live without restarting. The account layer holds the
 * person's preferences that follow them between computers (<state>/account.conf).
 * shortcut: no account service syncs that file yet; it is edited here like the user layer. */
#include "cmd_int.h"
#include "agents/agents.h"
#include "platform/digest.h"
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

enum { T_BOOL, T_INT, T_ENUM, T_STR };
enum { L_ORG = 1, L_USER = 2, L_REPO = 4, L_LOCAL = 8, L_ALL = 15, L_ACCT = 16 };
typedef struct { const char *key, *def, *desc; int type; long lo, hi; const char *choices; int layers; } setting_t;
static const setting_t REG[] = {
    { "session.mode", "ask", "Permission mode new sessions start in (plan, ask, auto, full). Not from the repository file (agents can write it).", T_ENUM, 0, 0, "plan|ask|auto|full", L_ACCT | L_ORG | L_USER | L_LOCAL },
    { "session.worktree", "false", "Open new sessions in a separate Git worktree by default.", T_BOOL, 0, 0, NULL, L_ALL | L_ACCT },
    { "ports.range_start", "41000", "First port aer hands out to project scripts and agents (1024-65000).", T_INT, 1024, 65000, NULL, L_ORG | L_USER | L_LOCAL },
    { "ports.range_size", "1000", "How many ports from ports.range_start aer hands out (20-10000).", T_INT, 20, 10000, NULL, L_ORG | L_USER | L_LOCAL },
    { "scripts.shell", "sh", "Shell that runs project scripts (sh, bash or zsh, from /bin). Not from the repository file (agents can write it).", T_ENUM, 0, 0, "sh|bash|zsh", L_ORG | L_USER | L_LOCAL },
    { "editor.preferred", "code", "Editor that open.editor uses when none is named.", T_ENUM, 0, 0, "code|cursor|windsurf|zed|subl|idea|fleet|xed", L_ALL | L_ACCT },
    { "discovery.external", "false", "Look for Claude Code and Codex sessions those tools keep on this computer (off: nothing is scanned).", T_BOOL, 0, 0, NULL, L_ORG | L_USER | L_LOCAL },
    { "worktree.branch_template", "aer/{slug}-{id}", "Branch name for a new separate copy: {slug} (from the title), {id} (unique), {agent}, {date}; letters, digits and / - _ . otherwise.", T_STR, 0, 0, NULL, L_ALL | L_ACCT },
    { "terminal.retention_mb", "256", "Megabytes of terminal output kept per session on this computer; older output is removed and counted.", T_INT, 1, 4096, NULL, L_ORG | L_USER },
    { "terminal.retention_days", "0", "Days of terminal output kept (0 keeps it until the size limit).", T_INT, 0, 3650, NULL, L_ORG | L_USER },
    { "history.retention_days", "0", "Days to keep archived transcripts (0 keeps them).", T_INT, 0, 3650, NULL, L_ACCT | L_ORG | L_USER },
};
#define NREG (sizeof REG / sizeof *REG)
static const char *const LNAME[] = { "default", "organization", "user", "repository", "local", "account" }; /* index 5 resolves before organization */
static const int LBIT[] = { 0, L_ORG, L_USER, L_REPO, L_LOCAL, L_ACCT };
static const int LORDER[] = { 5, 1, 2, 3, 4 }; /* lowest to highest precedence after the default */

static const setting_t *reg_find(const char *k) { for (size_t i = 0; i < NREG; i++) if (k && !strcmp(REG[i].key, k)) return &REG[i]; return NULL; }
static bool valid(const setting_t *s, const char *v, char *why, size_t wn) {
    if (s->type == T_BOOL && strcmp(v, "true") && strcmp(v, "false")) { snprintf(why, wn, "%s takes true or false", s->key); return false; }
    if (s->type == T_INT) {
        char *e; long n = strtol(v, &e, 10);
        if (!*v || *e || n < s->lo || n > s->hi) { snprintf(why, wn, "%s takes a whole number from %ld to %ld", s->key, s->lo, s->hi); return false; }
    }
    if (s->type == T_ENUM) {
        size_t L = strlen(v); bool ok = false;
        for (const char *c = s->choices; c && *c;) { const char *b = strchr(c, '|'); size_t n = b ? (size_t)(b - c) : strlen(c); if (n == L && !strncmp(c, v, L)) ok = true; c += n + (b ? 1 : 0); if (!b) break; }
        if (!ok) { snprintf(why, wn, "%s takes one of %s", s->key, s->choices); return false; }
    }
    if (strlen(v) > 200 || strchr(v, '\n')) { snprintf(why, wn, "%s: value too long or multi-line", s->key); return false; }
    if (!strcmp(s->key, "worktree.branch_template") && !cmd_branch_template_ok(v)) { snprintf(why, wn, "%s: use {slug} {id} {agent} {date} and letters, digits, / - _ . (no leading - or /, no .., //, or trailing / or .lock)", s->key); return false; }
    return true;
}

/* one layer's file, parsed. kv: up to 64 entries. */
typedef struct { char key[64], val[208]; int line; } kv_t;
typedef struct { char path[PATH_MAX]; bool present, bad; char err[200]; kv_t kv[64]; int n; } layer_t;
static void trim(char **s, char **e) { while (*s < *e && isspace((unsigned char)**s)) (*s)++; while (*e > *s && isspace((unsigned char)(*e)[-1])) (*e)--; }
static void load(layer_t *l, const char *path) {
    memset(l, 0, sizeof *l); snprintf(l->path, sizeof l->path, "%s", path);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); if (fd < 0) return;
    struct stat st; char buf[65537]; ssize_t n = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size <= 65536) n = read(fd, buf, sizeof buf - 1);
    close(fd);
    l->present = true;
    if (n < 0) { l->bad = true; snprintf(l->err, sizeof l->err, "not a regular file under 64 KiB"); return; }
    buf[n] = 0;
    int ln = 0;
    for (char *p = buf; *p || p == buf; ) {
        char *e = strchr(p, '\n'); char *end = e ? e : p + strlen(p); ln++;
        char *s = p, *t = end; trim(&s, &t);
        if (s < t && *s != '#') {
            char *eq = memchr(s, '=', (size_t)(t - s));
            char *ks = s, *ke = eq ? eq : t; trim(&ks, &ke);
            bool keyok = eq && ke > ks && ke - ks < 64;
            for (char *k = ks; keyok && k < ke; k++) if (!(islower((unsigned char)*k) || isdigit((unsigned char)*k) || *k == '.' || *k == '_')) keyok = false;
            if (!keyok) { l->bad = true; snprintf(l->err, sizeof l->err, "line %d: expected `key = value`", ln); l->n = 0; return; }
            char *vs = eq + 1, *ve = t; trim(&vs, &ve);
            if (ve - vs >= 2 && *vs == '"' && ve[-1] == '"') { vs++; ve--; }
            if (l->n == 64 || ve - vs >= 208) { l->bad = true; snprintf(l->err, sizeof l->err, "line %d: too many settings or value too long", ln); l->n = 0; return; }
            for (int i = 0; i < l->n; i++) if ((size_t)(ke - ks) == strlen(l->kv[i].key) && !strncmp(l->kv[i].key, ks, (size_t)(ke - ks))) { l->bad = true; snprintf(l->err, sizeof l->err, "line %d: %.*s is set twice", ln, (int)(ke - ks), ks); l->n = 0; return; }
            kv_t *kv = &l->kv[l->n++];
            snprintf(kv->key, sizeof kv->key, "%.*s", (int)(ke - ks), ks); snprintf(kv->val, sizeof kv->val, "%.*s", (int)(ve - vs), vs); kv->line = ln;
        }
        if (!e) break;
        p = e + 1;
    }
}
static const kv_t *lget(const layer_t *l, const char *k) { if (l->bad) return NULL; for (int i = 0; i < l->n; i++) if (!strcmp(l->kv[i].key, k)) return &l->kv[i]; return NULL; }

/* where the files are: user in the state folder; repository in <root>/.aer/settings.conf; local
 * (this machine, this repository) in the state folder keyed by the repository's path, outside the
 * tree agents write to, so it can hold values a repository may not (session.mode) */
static void paths(aa_host *h, const char *root, char user[PATH_MAX], char repo[PATH_MAX], char local[PATH_MAX]) {
    snprintf(user, PATH_MAX, "%s/settings.conf", aa_host_dir(h));
    if (root && *root) {
        char hx[65]; aa_sha256_hex(root, strlen(root), hx);
        snprintf(repo, PATH_MAX, "%s/.aer/settings.conf", root);
        snprintf(local, PATH_MAX, "%s/repos/%.16s/settings.local.conf", aa_host_dir(h), hx);
    } else { repo[0] = local[0] = 0; }
}
static const aj *org_policy(aa_host *h) { return obj_get(h, AC_COLL_SETTINGS, "org_policy"); } /* {key: {value, locked}} */

typedef struct { const char *value; int source; bool locked; } eff_t;
static eff_t resolve(aa_host *h, const setting_t *s, layer_t L[6]) {
    eff_t r = { s->def, 0, false };
    { const kv_t *kv = lget(&L[5], s->key); char why[160];
      if (kv && (s->layers & L_ACCT) && valid(s, kv->val, why, sizeof why)) { r.value = kv->val; r.source = 5; } }
    const aj *op = aj_get(org_policy(h), s->key);
    if (op && (s->layers & L_ORG)) { r.value = aj_str(op, "value", s->def); r.source = 1; r.locked = aj_bool(op, "locked", false); if (r.locked) return r; }
    for (int i = 2; i <= 4; i++) {
        const kv_t *kv = lget(&L[i], s->key); char why[160];
        if (kv && (s->layers & LBIT[i]) && valid(s, kv->val, why, sizeof why)) { r.value = kv->val; r.source = i; }
    }
    return r;
}
static void load_all(aa_host *h, const char *root, layer_t L[6]) {
    char u[PATH_MAX], rp[PATH_MAX], lc[PATH_MAX]; paths(h, root, u, rp, lc);
    char ac[PATH_MAX]; snprintf(ac, sizeof ac, "%s/account.conf", aa_host_dir(h)); load(&L[5], ac);
    memset(&L[0], 0, sizeof L[0]); memset(&L[1], 0, sizeof L[1]);
    load(&L[2], u);
    if (*rp) load(&L[3], rp); else memset(&L[3], 0, sizeof L[3]);
    if (*lc) load(&L[4], lc); else memset(&L[4], 0, sizeof L[4]);
}
/* the repository a folder belongs to: git's top level only if it really contains the folder
 * (repository config such as core.worktree can point git elsewhere), else the folder itself */
static bool repo_root_for(const char *path, char *out, size_t n) {
    char real[PATH_MAX], top[PATH_MAX];
    if (!realpath(path, real)) return false;
    aa_repo r; aa_git_inspect(real, &r);
    size_t L;
    if (r.is_git && realpath(r.root, top) && (L = strlen(top), !strncmp(real, top, L) && (real[L] == 0 || real[L] == '/' || L == 1))) snprintf(out, n, "%s", top);
    else snprintf(out, n, "%s", real);
    return true;
}
/* for other commands: the effective value now (no restart); root may be NULL */
const char *cmd_setting(aa_host *h, const char *root, const char *key, char *out, size_t n) {
    const setting_t *s = reg_find(key); if (!s) return NULL;
    layer_t *L = calloc(6, sizeof *L); if (!L) { snprintf(out, n, "%s", s->def); return out; }
    char rr[PATH_MAX] = "";
    if (root && *root && !repo_root_for(root, rr, sizeof rr)) rr[0] = 0; /* a subfolder reads its repository's files */
    load_all(h, rr, L);
    eff_t e = resolve(h, s, L); snprintf(out, n, "%s", e.value); free(L);
    return out;
}

static const char *root_of(aa_host *h, const aj *a, char *buf, size_t n) {
    const char *pid = sarg(a, "project_id"), *cwd = sarg(a, "cwd");
    if (pid) { aj *p = obj_get(h, AC_COLL_PROJECTS, pid); if (!p) return NULL; return repo_root_for(aj_str(p, "path", ""), buf, n) ? buf : NULL; }
    if (cwd) return repo_root_for(cwd, buf, n) ? buf : NULL;
    buf[0] = 0; return buf;
}
static bool ci_has(const char *hay, const char *q) {
    size_t n = strlen(q); if (!n) return true;
    for (; *hay; hay++) { size_t i = 0; while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)q[i])) i++; if (i == n) return true; }
    return false;
}

CMD(c_settings_get) {
    char rb[PATH_MAX]; const char *root = root_of(h, a, rb, sizeof rb);
    if (!root) FAIL(E_NOT_FOUND, "project or folder not found");
    layer_t *L = calloc(6, sizeof *L); if (!L) FAIL(E_INTERNAL, "out of memory");
    load_all(h, root, L);
    const char *q = aj_str(a, "query", ""), *only = sarg(a, "key");
    jw_key(w, "settings"); jw_arr(w);
    for (size_t i = 0; i < NREG; i++) {
        const setting_t *s = &REG[i];
        if (only && strcmp(only, s->key)) continue;
        if (!ci_has(s->key, q) && !ci_has(s->desc, q)) continue;
        eff_t e = resolve(h, s, L);
        jw_obj(w); jw_kstr(w, "key", s->key); jw_kstr(w, "value", e.value); jw_kstr(w, "source", LNAME[e.source]); jw_kbool(w, "locked", e.locked);
        jw_kstr(w, "default", s->def); jw_kstr(w, "description", s->desc);
        if (s->choices) jw_kstr(w, "choices", s->choices);
        jw_key(w, "settable_in"); jw_arr(w); for (int j = 0; j < 5; j++) if (s->layers & LBIT[LORDER[j]]) jw_str(w, LNAME[LORDER[j]]); jw_end_arr(w);
        jw_key(w, "layers"); jw_arr(w); /* every layer that sets it, and whether it counted */
        { const kv_t *kv = lget(&L[5], s->key); char why[160] = "";
          if (kv) { bool allowed = s->layers & L_ACCT, ok = allowed && valid(s, kv->val, why, sizeof why);
            jw_obj(w); jw_kstr(w, "layer", "account"); jw_kstr(w, "value", kv->val); jw_kstr(w, "file", L[5].path); jw_kint(w, "line", kv->line);
            if (!allowed) jw_kstr(w, "ignored", "this setting cannot be set in this layer"); else if (!ok) jw_kstr(w, "ignored", why);
            else if (e.source != 5) jw_kstr(w, "ignored", e.locked ? "the organization locked this setting" : "a later layer overrides it");
            jw_end_obj(w); } }
        const aj *op = aj_get(org_policy(h), s->key);
        if (op) { jw_obj(w); jw_kstr(w, "layer", "organization"); jw_kstr(w, "value", aj_str(op, "value", "")); jw_kbool(w, "locked", aj_bool(op, "locked", false)); jw_end_obj(w); }
        for (int k = 2; k <= 4; k++) {
            const kv_t *kv = lget(&L[k], s->key); if (!kv) continue;
            char why[160] = ""; bool allowed = s->layers & (1 << (k - 1)), ok = allowed && valid(s, kv->val, why, sizeof why);
            jw_obj(w); jw_kstr(w, "layer", LNAME[k]); jw_kstr(w, "value", kv->val); jw_kstr(w, "file", L[k].path); jw_kint(w, "line", kv->line);
            if (!allowed) jw_kstr(w, "ignored", "this setting cannot be set in this layer");
            else if (!ok) jw_kstr(w, "ignored", why);
            else if (e.locked) jw_kstr(w, "ignored", "the organization locked this setting");
            jw_end_obj(w);
        }
        jw_end_arr(w); jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_key(w, "files"); jw_arr(w);
    for (int j = 0; j < 5; j++) { int k = LORDER[j]; if (k != 1 && L[k].path[0]) { jw_obj(w); jw_kstr(w, "layer", LNAME[k]); jw_kstr(w, "path", L[k].path); jw_kbool(w, "present", L[k].present); if (L[k].bad) jw_kstr(w, "error", L[k].err); jw_end_obj(w); } }
    jw_end_arr(w);
    free(L);
    return 0;
}

/* rewrite the key's own line (or append); everything else byte for byte */
static int edit_file(const char *path, const char *key, const char *val, bool unset, mode_t mode, aa_buf *err) {
    layer_t *l = calloc(1, sizeof *l); if (!l) FAIL(E_INTERNAL, "out of memory");
    load(l, path);
    if (l->bad) { char m[300]; snprintf(m, sizeof m, "%s is malformed (%s); fix it first, it was not changed", path, l->err); free(l); FAIL(E_INVALID, "%s", m); }
    const kv_t *kv = lget(l, key); int target = kv ? kv->line : 0; free(l);
    if (unset && !target) return 0;
    aa_buf old = {0};
    { int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); if (fd >= 0) { char b[8192]; ssize_t k; while ((k = read(fd, b, sizeof b)) > 0) aa_buf_put(&old, b, (size_t)k); close(fd); } }
    aa_buf nw = {0}; int ln = 0; const char *p = old.p ? old.p : "", *end = p + old.n;
    while (p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p)); const char *le = e ? e + 1 : end; ln++;
        if (ln == target) { if (!unset) aa_buf_printf(&nw, "%s = %s\n", key, val); }
        else aa_buf_put(&nw, p, (size_t)(le - p));
        p = le;
    }
    if (!target && !unset) { if (nw.n && nw.p[nw.n - 1] != '\n') aa_buf_putc(&nw, '\n'); aa_buf_printf(&nw, "%s = %s\n", key, val); }
    aa_buf_free(&old);
    char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", path); char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; char *up = strrchr(dir, '/'); if (up && !strcmp(up, "/.aer")) mkdir(dir, 0755); else { if (up) { *up = 0; mkdir(dir, 0700); *up = '/'; } mkdir(dir, 0700); } }
    char tmp[PATH_MAX + 8]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) { aa_buf_free(&nw); FAIL(E_UNAVAILABLE, "cannot write %s", path); }
    bool ok = nw.n == 0 || write(fd, nw.p, nw.n) == (ssize_t)nw.n;
    ok = !fsync(fd) && ok; close(fd); aa_buf_free(&nw);
    if (!ok || rename(tmp, path)) { unlink(tmp); FAIL(E_UNAVAILABLE, "cannot write %s", path); }
    return 0;
}

static int set_or_unset(ARGS, bool unset) {
    if (c && c->session_id) FAIL(E_DENIED, "settings are changed by people");
    const char *layer = aj_str(a, "layer", "user"), *key = sarg(a, "key"), *val = aj_str(a, "value", "");
    const setting_t *s = reg_find(key);
    if (!s) FAIL(E_NOT_FOUND, "unknown setting %s", key ? key : "(none)");
    int bit = !strcmp(layer, "organization") ? L_ORG : !strcmp(layer, "user") ? L_USER : !strcmp(layer, "repository") ? L_REPO : !strcmp(layer, "local") ? L_LOCAL : !strcmp(layer, "account") ? L_ACCT : 0;
    if (!bit) FAIL(E_INVALID, "layer is account, organization, user, repository or local");
    if (!(s->layers & bit)) FAIL(E_DENIED, "%s cannot be set in the %s layer", key, layer);
    char why[160]; if (!unset && !valid(s, val, why, sizeof why)) FAIL(E_INVALID, "%s", why);
    if (bit == L_ORG) {
        if (!c || c->session_id || !c->kind || (strcmp(c->kind, "cli") && strcmp(c->kind, "ui") && strcmp(c->kind, "sdk"))) FAIL(E_DENIED, "organization policy is set at the host computer");
        const aj *op = org_policy(h); aj *np = op ? aj_clone(op) : aj_new(AJ_OBJ);
        if (unset) { aj *n2 = aj_new(AJ_OBJ); for (aj *x = np->child; x; x = x->next) if (strcmp(x->key, key)) aj_set(n2, x->key, aj_clone(x)); aj_free(np); np = n2; }
        else { aj *e = aj_new(AJ_OBJ); aj_set_str(e, "value", val); aj_set_bool(e, "locked", aj_bool(a, "locked", false)); aj_set(np, key, e); }
        aa_host_put(h, AC_COLL_SETTINGS, "org_policy", np);
    } else {
        char rb[PATH_MAX]; const char *root = root_of(h, a, rb, sizeof rb);
        if (!root) FAIL(E_NOT_FOUND, "project or folder not found");
        if (bit != L_USER && bit != L_ACCT && !*root) FAIL(E_INVALID, "repository and local settings need project_id or cwd");
        char u[PATH_MAX], rp[PATH_MAX], lc[PATH_MAX]; paths(h, root, u, rp, lc);
        if (bit == L_REPO) { /* a planted .aer symlink must not move the write outside the repository */
            char d[PATH_MAX]; snprintf(d, sizeof d, "%s/.aer", root); struct stat st;
            if (!lstat(d, &st) && !S_ISDIR(st.st_mode)) FAIL(E_DENIED, "%s is not a plain folder; not writing through it", d);
        }
        char ac[PATH_MAX]; snprintf(ac, sizeof ac, "%s/account.conf", aa_host_dir(h));
        int r = edit_file(bit == L_ACCT ? ac : bit == L_USER ? u : bit == L_REPO ? rp : lc, key, val, unset, bit == L_USER || bit == L_ACCT ? 0600 : 0644, err);
        if (r) return r;
    }
    jw_kstr(w, "key", key); jw_kstr(w, "layer", layer); jw_kbool(w, unset ? "reverted" : "set", true);
    return 0;
}
CMD(c_settings_set) { return set_or_unset(h, c, a, w, err, false); }
CMD(c_settings_revert) { return set_or_unset(h, c, a, w, err, true); }
