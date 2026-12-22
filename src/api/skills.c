/* F088 skill catalogs. A catalog is a git origin; installs and updates name an exact commit, and
 * files are read from that commit's tree (never a checkout, never a script). A skill bundle is
 * <skill>/aer-skill.json (name, version, permissions) plus its files. Symlinks, submodules,
 * executables and paths that leave the bundle are refused. An update that asks for permissions the
 * installed version did not have is refused unless the person accepts each new one. The previous
 * version is kept for rollback; disable or remove revokes the skill's tools at once. */
#define _XOPEN_SOURCE 700
#include "cmd_int.h"
#include <ftw.h>
#include <ctype.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#define BUNDLE_MAX (4u << 20)

static bool name_ok(const char *s) { if (!s || !*s || strlen(s) > 64 || *s == '.' || *s == '-') return false; for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '-' || *s == '_' || *s == '.')) return false; return true; }
static bool sha_ok(const char *s) { if (!s || strlen(s) != 40) return false; for (; *s; s++) if (!isxdigit((unsigned char)*s)) return false; return true; }
static bool url_ok(const char *u) {
    if (!u || !*u || *u == '-' || strstr(u, "::") || strpbrk(u, " \t\n")) return false; /* no ext:: or other remote helpers */
    return !strncmp(u, "https://", 8) || !strncmp(u, "ssh://", 6) || !strncmp(u, "git@", 4) || u[0] == '/';
}
static const char *scope_of(const aj *a) { const char *s = sarg(a, "scope"); return s ? s : "user"; }
static void skey(const char *scope, const char *name, char k[160]) { snprintf(k, 160, "skill:%s:%s", scope, name); }
static void bare_dir(aa_host *h, const char *cat, char *out, size_t n) { snprintf(out, n, "%s/catalogs/%s.git", aa_host_dir(h), cat); }

CMD(c_skills_catalog_add) {
    if (!local_person(c)) FAIL(E_DENIED, "catalogs are added by a person at this computer");
    const char *name = sarg(a, "name"), *url = sarg(a, "url");
    if (!name_ok(name)) FAIL(E_INVALID, "name: letters, digits, - _ .");
    if (!url_ok(url)) FAIL(E_INVALID, "url: https://, ssh://, git@ or an absolute path (no remote helpers)");
    char k[160]; snprintf(k, sizeof k, "catalog:%s", name);
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "url", url); aj_set_str(x, "scope", sarg(a, "scope") ? sarg(a, "scope") : "user");
    aa_host_put(h, AC_COLL_SETTINGS, k, x);
    jw_kstr(w, "catalog", name); jw_kstr(w, "url", url);
    jw_kstr(w, "note", "nothing was fetched; installs name an exact commit");
    return 0;
}

/* the catalog's objects, fetched into aer's own bare repository; the commit must exist after */
static int fetch_commit(aa_host *h, const char *cat, const char *sha, aa_buf *err) {
    char k[160]; snprintf(k, sizeof k, "catalog:%s", cat); const aj *x = obj_get(h, AC_COLL_SETTINGS, k);
    if (!x) { aa_buf_printf(err, "no catalog %s", cat); return E_NOT_FOUND; }
    char url[PATH_MAX]; snprintf(url, sizeof url, "%s", aj_str(x, "url", ""));
    char d[PATH_MAX], cd[PATH_MAX]; snprintf(cd, sizeof cd, "%s/catalogs", aa_host_dir(h)); mkdir(cd, 0700); bare_dir(h, cat, d, sizeof d);
    aa_buf o = {0};
    char want[64]; snprintf(want, sizeof want, "%s^{commit}", sha);
    const char *have[] = { "cat-file", "-e", want, NULL };
    struct stat st;
    if (stat(d, &st)) { const char *init[] = { "init", "--bare", "-q", d, NULL }; if (aa_git(cd, init, &o, 10000)) { aa_buf_free(&o); aa_buf_puts(err, "could not create the catalog cache"); return E_INTERNAL; } }
    if (aa_git(d, have, &o, 10000)) {
        o.n = 0;
        const char *fe[] = { "fetch", "-q", "--no-tags", "--no-recurse-submodules", "--", url, "+refs/heads/*:refs/remotes/src/*", "+refs/tags/*:refs/remotes/src-tags/*", NULL };
        if (aa_git(d, fe, &o, 120000)) { aa_buf_printf(err, "fetching %s failed: %.200s", url, aa_buf_cstr(&o)); aa_buf_free(&o); return E_UNAVAILABLE; }
        o.n = 0;
        if (aa_git(d, have, &o, 10000)) { aa_buf_free(&o); aa_buf_printf(err, "commit %s is not in %s", sha, url); return E_NOT_FOUND; }
    }
    aa_buf_free(&o);
    return 0;
}

/* reads a bundle at a commit: manifest and file list; refuses anything unsafe */
typedef struct { aj *manifest; aj *paths; } bundle;
static int read_bundle(aa_host *h, const char *cat, const char *sha, const char *skill, bundle *b, aa_buf *err) {
    char d[PATH_MAX]; bare_dir(h, cat, d, sizeof d);
    char pre[128]; snprintf(pre, sizeof pre, "%s/", skill);
    aa_buf o = {0}; const char *ls[] = { "ls-tree", "-r", "-z", "-l", "--full-tree", sha, "--", pre, NULL };
    if (aa_git(d, ls, &o, 30000)) { aa_buf_free(&o); aa_buf_printf(err, "cannot list %s at %.12s", skill, sha); return E_INTERNAL; }
    b->paths = aj_new(AJ_ARR); size_t total = 0; bool has_manifest = false;
    for (size_t i = 0; i < o.n; ) {
        const char *e = o.p + i; size_t L = strnlen(e, o.n - i); i += L + 1;
        /* "<mode> <type> <sha> <size>\t<path>" */
        const char *tab = memchr(e, '\t', L); if (!tab) continue;
        char mode[8] = ""; snprintf(mode, sizeof mode, "%.6s", e);
        const char *path = tab + 1; long long sz = 0; { const char *sp = tab; while (sp > e && sp[-1] != ' ') sp--; sz = atoll(sp); }
        const char *rel = path + strlen(pre);
        if (strcmp(mode, "100644")) {
            aa_buf_printf(err, "%s: %s is %s; symlinks, submodules and executables are not installed", skill, rel,
                          !strcmp(mode, "120000") ? "a symlink" : !strcmp(mode, "160000") ? "a submodule" : !strcmp(mode, "100755") ? "executable" : "not a plain file");
            aj_free(b->paths); aa_buf_free(&o); return E_DENIED;
        }
        if (strstr(rel, "..") || rel[0] == '/' || strchr(rel, '\\')) { aa_buf_printf(err, "%s: path %s leaves the bundle", skill, rel); aj_free(b->paths); aa_buf_free(&o); return E_DENIED; }
        total += (size_t)sz;
        if (total > BUNDLE_MAX) { aa_buf_printf(err, "%s is over %u bytes", skill, BUNDLE_MAX); aj_free(b->paths); aa_buf_free(&o); return E_INVALID; }
        if (!strcmp(rel, "aer-skill.json")) has_manifest = true;
        aj_push(b->paths, aj_new_str(rel));
    }
    aa_buf_free(&o);
    if (!has_manifest) { aj_free(b->paths); aa_buf_printf(err, "%s has no aer-skill.json at %.12s", skill, sha); return E_NOT_FOUND; }
    aa_buf m = {0}; char spec[200]; snprintf(spec, sizeof spec, "%s:%s/aer-skill.json", sha, skill);
    const char *cf[] = { "cat-file", "blob", spec, NULL };
    const char *pe; b->manifest = aa_git(d, cf, &m, 10000) ? NULL : aj_parse(m.p ? m.p : "", m.n, &pe); aa_buf_free(&m);
    const aj *perm = b->manifest ? aj_get(b->manifest, "permissions") : NULL;
    if (!b->manifest || !sarg(b->manifest, "version") || (perm && perm->t != AJ_ARR)) { aj_free(b->manifest); aj_free(b->paths); aa_buf_printf(err, "%s: aer-skill.json needs version and a permissions list", skill); return E_INVALID; }
    for (const aj *p = perm ? perm->child : NULL; p; p = p->next) if (p->t != AJ_STR || !p->s[0] || strlen(p->s) > 200) { aj_free(b->manifest); aj_free(b->paths); aa_buf_printf(err, "%s: permissions are strings", skill); return E_INVALID; }
    return 0;
}
static int rm_cb(const char *p, const struct stat *sb, int fl, struct FTW *f) { (void)sb; (void)fl; (void)f; return remove(p); }
static void rm_tree(const char *p) { nftw(p, rm_cb, 16, FTW_DEPTH | FTW_PHYS); }
/* writes the bundle's files into <state>/skills/<scope>/<name>/<sha>, via a fresh folder renamed into place */
static int materialize(aa_host *h, const char *cat, const char *sha, const char *skill, const char *scope, const bundle *b, char *dir, size_t dn, aa_buf *err) {
    char d[PATH_MAX]; bare_dir(h, cat, d, sizeof d);
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s/skills", aa_host_dir(h)); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/skills/%s", aa_host_dir(h), scope); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/skills/%s/%s", aa_host_dir(h), scope, skill); mkdir(p, 0700);
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s/.new-XXXXXX", p);
    if (!mkdtemp(tmp)) { aa_buf_puts(err, "cannot create the install folder"); return E_INTERNAL; }
    snprintf(dir, dn, "%s/%s", p, sha); /* the full commit id: no two commits share a folder */
    for (const aj *x = b->paths->child; x; x = x->next) {
        char out[PATH_MAX]; snprintf(out, sizeof out, "%s/%s", tmp, x->s);
        for (char *s = out + strlen(tmp) + 1; (s = strchr(s, '/')); s++) { *s = 0; mkdir(out, 0700); *s = '/'; }
        aa_buf f = {0}; char spec[PATH_MAX]; snprintf(spec, sizeof spec, "%s:%s/%s", sha, skill, x->s);
        const char *cf[] = { "cat-file", "blob", spec, NULL };
        if (aa_git(d, cf, &f, 10000)) { aa_buf_free(&f); aa_buf_printf(err, "cannot read %s", x->s); return E_INTERNAL; }
        FILE *o = fopen(out, "wb"); bool ok = o && fwrite(f.p ? f.p : "", 1, f.n, o) == f.n; if (o && fclose(o)) ok = false;
        aa_buf_free(&f); if (!ok) { rm_tree(tmp); aa_buf_printf(err, "cannot write %s", out); return E_INTERNAL; }
        chmod(out, 0600);
    }
    rm_tree(dir); /* an earlier copy of this same commit, written by aer, is replaced whole */
    if (rename(tmp, dir)) { rm_tree(tmp); aa_buf_puts(err, "cannot move the install folder into place"); return E_INTERNAL; }
    return 0;
}
static bool scope_ok(const char *s) { return !strcmp(s, "user") || !strncmp(s, "project-", 8); }

static int install_at(aa_host *h, const aa_caller *c, const aj *a, aa_jw *w, aa_buf *err, bool update) {
    if (!local_person(c)) FAIL(E_DENIED, "skills are installed by a person at this computer");
    const char *cat = sarg(a, "catalog"), *skill = sarg(a, "skill"), *sha = sarg(a, "commit"), *scope = scope_of(a);
    if (!scope_ok(scope) || !name_ok(scope)) FAIL(E_INVALID, "scope is user or project-<id>");
    if (!name_ok(skill)) FAIL(E_INVALID, "skill: letters, digits, - _ .");
    if (!sha_ok(sha)) FAIL(E_INVALID, "commit is a full 40-character commit id (installs are pinned)");
    char k[160]; skey(scope, skill, k); const aj *cur = obj_get(h, AC_COLL_SETTINGS, k);
    if (update && !cur) FAIL(E_NOT_FOUND, "%s is not installed in %s", skill, scope);
    if (!update && cur) FAIL(E_CONFLICT, "%s is already installed; use skills.update", skill);
    if (update) cat = aj_str(cur, "catalog", "");
    if (!cat || !name_ok(cat)) FAIL(E_INVALID, "catalog is required");
    char catc[80]; snprintf(catc, sizeof catc, "%s", cat);
    int r = fetch_commit(h, catc, sha, err); if (r) return r;
    bundle b = {0}; r = read_bundle(h, catc, sha, skill, &b, err); if (r) return r;
    const aj *np = aj_get(b.manifest, "permissions");
    { /* every permission not already granted needs the person's explicit yes, on install and on update */
        const aj *op = update ? aj_get(cur, "permissions") : NULL, *acc = aj_get(a, "accept_permissions"); aa_buf added = {0};
        for (const aj *p = np ? np->child : NULL; p; p = p->next) {
            bool had = false, ok = false;
            for (const aj *q = op ? op->child : NULL; q; q = q->next) if (!strcmp(q->s, p->s)) had = true;
            for (const aj *q = acc ? acc->child : NULL; q; q = q->next) if (q->s && !strcmp(q->s, p->s)) ok = true;
            if (!had && !ok) aa_buf_printf(&added, "%s%s", added.n ? ", " : "", p->s);
        }
        if (added.n) { aj_free(b.manifest); aj_free(b.paths); aa_buf_printf(err, "%s asks for permissions not granted yet: %s; list them in accept_permissions to allow", update ? "this version" : "this skill", aa_buf_cstr(&added)); aa_buf_free(&added); return E_DENIED; }
        aa_buf_free(&added);
    }
    char dir[PATH_MAX]; r = materialize(h, catc, sha, skill, scope, &b, dir, sizeof dir, err);
    if (r) { aj_free(b.manifest); aj_free(b.paths); return r; }
    aj *rec = aj_new(AJ_OBJ);
    aj_set_str(rec, "catalog", catc); aj_set_str(rec, "commit", sha); aj_set_str(rec, "version", aj_str(b.manifest, "version", ""));
    aj_set(rec, "permissions", np ? aj_clone(np) : aj_new(AJ_ARR)); aj_set_str(rec, "path", dir); aj_set_bool(rec, "enabled", true);
    if (update) {
        aj *prev = aj_new(AJ_OBJ); aj_set_str(prev, "commit", aj_str(cur, "commit", "")); aj_set_str(prev, "version", aj_str(cur, "version", ""));
        aj_set(prev, "permissions", aj_get(cur, "permissions") ? aj_clone(aj_get(cur, "permissions")) : aj_new(AJ_ARR)); aj_set_str(prev, "path", aj_str(cur, "path", ""));
        aj_set(rec, "previous", prev); aj_set_bool(rec, "enabled", aj_bool(cur, "enabled", true));
    }
    aj_free(b.manifest); aj_free(b.paths);
    aa_host_put(h, AC_COLL_SETTINGS, k, rec);
    jw_kstr(w, "skill", skill); jw_kstr(w, "scope", scope); jw_kstr(w, "version", aj_str(obj_get(h, AC_COLL_SETTINGS, k), "version", "")); jw_kstr(w, "commit", sha);
    jw_key(w, "permissions"); jw_value(w, aj_get(obj_get(h, AC_COLL_SETTINGS, k), "permissions"));
    return 0;
}
CMD(c_skills_install) { return install_at(h, c, a, w, err, false); }
CMD(c_skills_update) { return install_at(h, c, a, w, err, true); }

CMD(c_skills_rollback) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer changes skills");
    char k[160]; skey(scope_of(a), aj_str(a, "skill", ""), k); const aj *cur = obj_get(h, AC_COLL_SETTINGS, k);
    if (!cur) FAIL(E_NOT_FOUND, "not installed");
    const aj *prev = aj_get(cur, "previous"); if (!prev) FAIL(E_CONFLICT, "there is no earlier version to go back to");
    aj *rec = aj_clone(cur);
    static const char *const F[] = { "commit", "version", "path", NULL };
    for (int i = 0; F[i]; i++) aj_set_str(rec, F[i], aj_str(prev, F[i], ""));
    aj_set(rec, "permissions", aj_clone(aj_get(prev, "permissions"))); aj_del(rec, "previous");
    aa_host_put(h, AC_COLL_SETTINGS, k, rec);
    jw_kstr(w, "version", aj_str(obj_get(h, AC_COLL_SETTINGS, k), "version", ""));
    return 0;
}
CMD(c_skills_set_enabled) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer changes skills");
    char k[160]; skey(scope_of(a), aj_str(a, "skill", ""), k); const aj *cur = obj_get(h, AC_COLL_SETTINGS, k);
    if (!cur) FAIL(E_NOT_FOUND, "not installed");
    aj *rec = aj_clone(cur); aj_set_bool(rec, "enabled", aj_bool(a, "enabled", true)); aa_host_put(h, AC_COLL_SETTINGS, k, rec);
    jw_kbool(w, "enabled", aj_bool(a, "enabled", true));
    return 0;
}
CMD(c_skills_remove) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer changes skills");
    char k[160]; skey(scope_of(a), aj_str(a, "skill", ""), k);
    if (!obj_get(h, AC_COLL_SETTINGS, k)) FAIL(E_NOT_FOUND, "not installed");
    aa_host_del(h, AC_COLL_SETTINGS, k);
    jw_kbool(w, "removed", true); jw_kstr(w, "note", "its tools are revoked now; installed files stay in aer's state until cleanup");
    return 0;
}
/* tools granted by enabled skills in a scope set (user plus a project), deduplicated */
void cmd_skill_tools(aa_host *h, const char *project_scope, aj *out) {
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    for (size_t i = 0; i < st->n; i++) {
        const char *id = st->o[i].id;
        if (strncmp(id, "skill:", 6) || !aj_bool(st->o[i].v, "enabled", false)) continue;
        bool in = !strncmp(id + 6, "user:", 5) || (project_scope && !strncmp(id + 6, project_scope, strlen(project_scope)) && id[6 + strlen(project_scope)] == ':');
        if (!in) continue;
        for (const aj *p = aj_get(st->o[i].v, "permissions") ? aj_get(st->o[i].v, "permissions")->child : NULL; p; p = p->next) {
            bool dup = false; for (const aj *q = out->child; q; q = q->next) if (!strcmp(q->s, p->s)) dup = true;
            if (!dup) aj_push(out, aj_new_str(p->s));
        }
    }
}
CMD(c_skills_list) {
    (void)c; (void)err;
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    jw_key(w, "skills"); jw_arr(w);
    for (size_t i = 0; i < st->n; i++) if (!strncmp(st->o[i].id, "skill:", 6)) {
        const aj *x = st->o[i].v; const char *rest = st->o[i].id + 6, *colon = strrchr(rest, ':');
        jw_obj(w); jw_kstr(w, "skill", colon ? colon + 1 : rest);
        char sc[80]; snprintf(sc, sizeof sc, "%.*s", colon ? (int)(colon - rest) : 0, rest); jw_kstr(w, "scope", sc);
        static const char *const F[] = { "catalog", "commit", "version", NULL };
        for (int k = 0; F[k]; k++) jw_kstr(w, F[k], aj_str(x, F[k], ""));
        jw_kbool(w, "enabled", aj_bool(x, "enabled", false)); jw_key(w, "permissions"); jw_value(w, aj_get(x, "permissions"));
        if (aj_get(x, "previous")) jw_kstr(w, "rollback_to", aj_str(aj_get(x, "previous"), "version", ""));
        jw_end_obj(w);
    }
    jw_end_arr(w);
    aj *t = aj_new(AJ_ARR); cmd_skill_tools(h, sarg(a, "scope"), t); jw_key(w, "granted_tools"); jw_value(w, t); aj_free(t);
    return 0;
}
