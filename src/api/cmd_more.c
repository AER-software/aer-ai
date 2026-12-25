/* Projects, doctor, notes, schedules, event sources/routes, tasks, workspaces, organization. */
#include "cmd_int.h"
#include "remote/remote.h"
#include "platform/proc.h"
#include "platform/digest.h"
#include "sched/cron.h"
#include <dirent.h>
#include <ctype.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

/* ---------------- basics ---------------- */
CMD(c_version) {
    (void)h; (void)c; (void)a; (void)err;
    jw_kstr(w, "version", AA_VERSION); jw_kint(w, "api", 1); jw_kint(w, "journal_format", 1);
    jw_kstr(w, "language", "C17");
    return 0;
}
CMD(c_agents_list) {
    (void)c; (void)err;
    bool probe = aj_bool(a, "probe", false);
    if (probe) aa_probe_flush(); /* an explicit probe is a rescan */
    size_t n; const aa_profile *p = aa_profiles(&n);
    jw_key(w, "agents"); jw_arr(w);
    for (size_t i = 0; i < n; i++) {
        if (p[i].level == AL_CATALOG && !aj_bool(a, "include_catalog", false)) continue;
        jw_obj(w);
        jw_kstr(w, "id", p[i].id); jw_kstr(w, "name", p[i].name); jw_kstr(w, "command", p[i].exe);
        jw_kstr(w, "level", aa_level_name(p[i].level)); jw_kstr(w, "protocol", aa_proto_name(p[i].proto)); jw_kstr(w, "evidence", p[i].evidence);
        jw_key(w, "capabilities"); jw_arr(w);
        static const char *const cn[] = { "model", "effort", "approval", "resume", "fork", "steer", "questions", "usage", "remote", "plan", "status" };
        for (int b = 0; b < 11; b++) if (p[i].caps & (1u << b)) jw_str(w, cn[b]);
        jw_end_arr(w);
        if (probe) {
            aa_probe pr; aa_probe_profile(&p[i], NULL, NULL, &pr);
            jw_kstr(w, "status", aa_probe_state_name(pr.st)); jw_kstr(w, "path", pr.path); jw_kstr(w, "version", pr.version); jw_kstr(w, "fix", pr.fix);
        }
        jw_end_obj(w);
    }
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    for (size_t i = 0; i < st->n; i++) if (!strncmp(st->o[i].id, "agent:", 6)) { jw_value(w, st->o[i].v); }
    jw_end_arr(w);
    return 0;
}
CMD(c_agents_create) { /* custom profile: user names a trusted executable */
    (void)c;
    const char *name = sarg(a, "name"), *exe = sarg(a, "command");
    if (!name || !exe) FAIL(E_INVALID, "name and command are required");
    char path[PATH_MAX];
    int r = aa_which(exe, NULL, path, sizeof path);
    if (r) FAIL(E_INVALID, "command '%s' not found in trusted locations (absolute path or PATH, never the project folder)", exe);
    aj *v = aj_new(AJ_OBJ);
    aj_set_str(v, "id", name); aj_set_str(v, "name", name); aj_set_str(v, "command", path); aj_set_str(v, "level", "custom");
    aj_set_str(v, "protocol", aj_str(a, "protocol", "pty"));
    if (aj_get(a, "args")) aj_set(v, "args", aj_clone(aj_get(a, "args")));
    aj_set_str(v, "evidence", "user-declared");
    char id[80]; snprintf(id, sizeof id, "agent:%s", name);
    aa_host_put(h, AC_COLL_SETTINGS, id, v);
    jw_kstr(w, "id", name); jw_kstr(w, "command", path);
    return 0;
}
CMD(c_doctor) {
    (void)a; (void)c; (void)err;
    jw_kstr(w, "version", AA_VERSION);
    jw_kstr(w, "state_dir", aa_host_dir(h));
    jw_kbool(w, "state_writable", access(aa_host_dir(h), W_OK) == 0);
    char g[PATH_MAX]; jw_kbool(w, "git", aa_which("git", NULL, g, sizeof g) == 0);
#ifdef __APPLE__
    jw_kstr(w, "platform", "macos");
#else
    jw_kstr(w, "platform", "linux");
#endif
    aa_probe_flush(); /* doctor is an explicit rescan */
    size_t n; const aa_profile *p = aa_profiles(&n);
    jw_key(w, "agents"); jw_arr(w);
    int ready = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i].level == AL_CATALOG) continue;
        aa_probe pr; aa_probe_profile(&p[i], NULL, NULL, &pr);
        if (pr.st == PS_READY) ready++;
        jw_obj(w); jw_kstr(w, "id", p[i].id); jw_kstr(w, "status", aa_probe_state_name(pr.st));
        if (pr.version[0]) jw_kstr(w, "version", pr.version);
        jw_kstr(w, "fix", pr.fix); jw_end_obj(w);
    }
    jw_end_arr(w);
    jw_kint(w, "agents_ready", ready);
    return 0;
}

CMD(c_project_open) {
    (void)c;
    const char *path = sarg(a, "path");
    char real[PATH_MAX];
    if (!path || !realpath(path, real)) FAIL(E_INVALID, "folder not found: %s", path ? path : "(none)");
    struct stat st; if (stat(real, &st) || !S_ISDIR(st.st_mode)) FAIL(E_INVALID, "not a folder");
    aa_repo r; aa_git_inspect(real, &r);
    const char *root = r.is_git ? r.root : real;
    aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS);
    char pid[48] = "";
    for (size_t i = 0; i < ps->n; i++) if (!strcmp(aj_str(ps->o[i].v, "path", ""), root)) snprintf(pid, sizeof pid, "%s", ps->o[i].id);
    if (!pid[0]) aa_host_new_id(h, "p", pid);
    aj *v = aj_new(AJ_OBJ);
    const char *base = strrchr(root, '/');
    aj_set_str(v, "path", root); aj_set_str(v, "name", sarg(a, "name") ? sarg(a, "name") : base ? base + 1 : root);
    aj_set_bool(v, "git", r.is_git); aj_set_num(v, "opened", (double)aa_host_now(h));
    aa_host_put(h, AC_COLL_PROJECTS, pid, v);
    jw_kstr(w, "project_id", pid); jw_kstr(w, "path", root); jw_kbool(w, "git", r.is_git);
    if (r.is_git) { jw_kstr(w, "branch", r.branch); jw_kbool(w, "dirty", r.dirty); }
    else jw_kstr(w, "note", "Plain folder: chat and edits work; branches, separate copies and diffs need Git (run `git init` to enable them).");
    return 0;
}
CMD(c_projects_list) {
    (void)a; (void)err;
    aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS);
    jw_key(w, "projects"); jw_arr(w);
    for (size_t i = ps->n; i-- > 0;) {
        jw_obj(w); jw_kstr(w, "id", ps->o[i].id);
        for (aj *x = ps->o[i].v->child; x; x = x->next) {
            if (!strcmp(x->key, "overrides")) { /* F053: each person sees only their own script overrides */
                const aj *mine = c && c->principal && !c->session_id ? aj_get(x, c->principal) : NULL;
                if (mine) { jw_key(w, "my_overrides"); jw_value(w, mine); }
                continue;
            }
            jw_key(w, x->key); jw_value(w, x);
        }
        jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}
CMD(c_clone) {
    const char *url = sarg(a, "url"), *dest = sarg(a, "dest");
    if (!url || !dest) FAIL(E_INVALID, "url and dest are required");
    if (url[0] == '-' || dest[0] == '-') FAIL(E_INVALID, "invalid url or destination");
    if (strncmp(url, "https://", 8) && strncmp(url, "ssh://", 6) && strncmp(url, "git@", 4) && strncmp(url, "file://", 7)) FAIL(E_INVALID, "use an https, ssh or file URL");
    const char *args[] = { "clone", "--", url, dest, NULL };
    aa_buf o = {0};
    int r = aa_git(NULL, args, &o, 600000);
    aa_buf_free(&o);
    if (r) FAIL(E_UNAVAILABLE, "git clone failed (exit %d)", r);
    aj *b = aj_new(AJ_OBJ); aj_set_str(b, "path", dest);
    r = c_project_open(h, c, b, w, err); aj_free(b);
    return r;
}
CMD(c_hosts_list) {
    (void)a; (void)err;
    char hn[256] = "localhost"; gethostname(hn, sizeof hn);
    jw_key(w, "hosts"); jw_arr(w);
    jw_obj(w); jw_kstr(w, "id", "local"); jw_kstr(w, "name", hn); jw_kstr(w, "status", "connected");
    jw_kint(w, "cpus", sysconf(_SC_NPROCESSORS_ONLN));
    struct statvfs sv; if (!statvfs(aa_host_dir(h), &sv)) jw_kint(w, "disk_free_bytes", (long long)sv.f_bavail * (long long)sv.f_frsize);
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS); int nch = 0;
    for (size_t i = 0; i < ss->n; i++) if (!strcmp(aj_str(ss->o[i].v, "host", "local"), "local") && cmd_visible(h, c, ss->o[i].v)) nch++;
    jw_kint(w, "chats", nch);
    jw_end_obj(w);
    aa_coll *hs = aa_host_coll(h, AC_COLL_HOSTS);
    for (size_t i = 0; i < hs->n; i++) { jw_obj(w); jw_kstr(w, "id", hs->o[i].id); for (aj *x = hs->o[i].v->child; x; x = x->next) { jw_key(w, x->key); jw_value(w, x); } jw_end_obj(w); }
    jw_end_arr(w);
    return 0;
}

/* ---------------- notes (F069-F071, F101) ---------------- */
static void block_new(aa_host *h, aj *arr, const char *type, const char *text, int indent) {
    char id[48]; aa_host_new_id(h, "blk", id);
    aj *b = aj_new(AJ_OBJ);
    aj_set_str(b, "id", id); aj_set_str(b, "type", type); aj_set_str(b, "text", text); aj_set_num(b, "rev", 1);
    if (indent > 16) indent = 16; /* nesting depth bound: export loops over it */
    if (indent > 0) aj_set_num(b, "indent", indent);
    aj_push(arr, b);
}
aj *cmd_md_to_blocks(aa_host *h, const char *md) {
    aj *arr = aj_new(AJ_ARR);
    const char *p = md;
    while (p && *p) {
        const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p);
        char line[4096]; if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n); line[n] = 0;
        p = e ? e + 1 : NULL;
        int ind = 0; char *l = line; while (l[0] == ' ' && l[1] == ' ') { ind++; l += 2; }
        if (!strncmp(l, "```", 3)) { /* fenced code until closing fence */
            aa_buf code = {0}; char lang[32]; snprintf(lang, sizeof lang, "%s", l + 3);
            while (p && *p) {
                const char *e2 = strchr(p, '\n'); size_t n2 = e2 ? (size_t)(e2 - p) : strlen(p);
                if (n2 >= 3 && !strncmp(p, "```", 3)) { p = e2 ? e2 + 1 : NULL; break; }
                if (code.n) aa_buf_putc(&code, '\n');
                aa_buf_put(&code, p, n2); p = e2 ? e2 + 1 : NULL;
            }
            block_new(h, arr, "code_block", aa_buf_cstr(&code), ind);
            aj_set_str(aj_at(arr, arr->len - 1), "lang", lang);
            aa_buf_free(&code); continue;
        }
        if (!*l) continue;
        if (!strncmp(l, "### ", 4)) block_new(h, arr, "heading_3", l + 4, ind);
        else if (!strncmp(l, "## ", 3)) block_new(h, arr, "heading_2", l + 3, ind);
        else if (!strncmp(l, "# ", 2)) block_new(h, arr, "heading_1", l + 2, ind);
        else if (!strncmp(l, "- [ ] ", 6) || !strncmp(l, "- [x] ", 6) || !strncmp(l, "- [X] ", 6)) { block_new(h, arr, "todo_item", l + 6, ind); aj_set_bool(aj_at(arr, arr->len - 1), "checked", l[3] != ' '); }
        else if (!strncmp(l, "- ", 2) || !strncmp(l, "* ", 2)) block_new(h, arr, "bulleted_item", l + 2, ind);
        else if (l[0] >= '0' && l[0] <= '9' && strstr(l, ". ") && strstr(l, ". ") - l <= 3) block_new(h, arr, "numbered_item", strstr(l, ". ") + 2, ind);
        else if (!strncmp(l, "> [!", 4) && strchr(l, ']')) block_new(h, arr, "callout", strchr(l, ']') + 1 + (strchr(l, ']')[1] == ' '), ind);
        else if (!strncmp(l, "> ", 2)) block_new(h, arr, "quote", l + 2, ind);
        else if (!strcmp(l, "---") || !strcmp(l, "***")) block_new(h, arr, "divider", "", ind);
        else if (!strncmp(l, "$$", 2)) block_new(h, arr, "equation", l + 2, ind);
        else if (l[0] == '|') {
            if (strspn(l, "|-: ") == strlen(l) && strchr(l, '-')) continue; /* separator row (an all-empty row has no dashes) */
            aj *last = arr->len ? aj_at(arr, arr->len - 1) : NULL;
            aj *row = aj_new(AJ_ARR);
            aa_buf cell = {0}; /* cells split on unescaped '|'; "\\|" is a literal bar, "<br>" a line break */
            for (const char *q = l + 1; *q; q++) {
                if (*q == '\\' && q[1] == '|') { aa_buf_putc(&cell, '|'); q++; continue; }
                if (!strncmp(q, "<br>", 4)) { aa_buf_putc(&cell, '\n'); q += 3; continue; }
                if (*q != '|') { aa_buf_putc(&cell, *q); continue; }
                if (row->len >= 64) break; /* tables are at most 64 columns by 1000 rows */
                const char *cs = aa_buf_cstr(&cell); while (*cs == ' ') cs++;
                size_t cl = strlen(cs); while (cl && cs[cl - 1] == ' ') cl--;
                aj *v = aj_new(AJ_STR); v->s = malloc(cl + 1); memcpy(v->s, cs, cl); v->s[cl] = 0; v->sn = cl; aj_push(row, v);
                cell.n = 0;
            }
            aa_buf_free(&cell);
            if (last && !strcmp(aj_str(last, "type", ""), "table") && aj_get(last, "rows")->len >= 1000) { aj_free(row); continue; }
            if (last && !strcmp(aj_str(last, "type", ""), "table")) aj_push(aj_get(last, "rows"), row);
            else { block_new(h, arr, "table", "", ind); aj *t = aj_at(arr, arr->len - 1); aj_set(t, "rows", aj_new(AJ_ARR)); aj_push(aj_get(t, "rows"), row); }
        } else block_new(h, arr, "paragraph", l, ind);
    }
    return arr;
}
static void loss(aj *losses, const aj *b, const char *why) {
    if (!losses) return;
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "block_id", aj_str(b, "id", "")); aj_set_str(x, "reason", why); aj_push(losses, x);
}
static void md_cell(aa_buf *o, const char *s) {
    for (; *s; s++) { if (*s == '|') aa_buf_puts(o, "\\|"); else if (*s == '\n') aa_buf_puts(o, "<br>"); else if (*s != '\r') aa_buf_putc(o, *s); }
}
/* Markdown export; what Markdown cannot hold is listed per block in losses (never dropped silently) */
static void blocks_to_md(const aj *blocks, aa_buf *o, aj *losses) {
    int num = 0;
    for (const aj *b = blocks ? blocks->child : NULL; b; b = b->next) {
        const char *t = aj_str(b, "type", "paragraph"), *x = aj_str(b, "text", "");
        for (int i = 0, ind = (int)aj_numr(b, "indent", 0, 0, 16); i < ind; i++) aa_buf_puts(o, "  ");
        if (strcmp(t, "numbered_item")) num = 0;
        if (strcmp(t, "code_block") && strcmp(t, "table") && strchr(x, '\n')) loss(losses, b, "line breaks inside this block become separate paragraphs");
        if (!strcmp(t, "heading_1")) aa_buf_printf(o, "# %s\n", x);
        else if (!strcmp(t, "heading_2")) aa_buf_printf(o, "## %s\n", x);
        else if (!strcmp(t, "heading_3")) aa_buf_printf(o, "### %s\n", x);
        else if (!strcmp(t, "todo_item")) aa_buf_printf(o, "- [%c] %s\n", aj_bool(b, "checked", false) ? 'x' : ' ', x);
        else if (!strcmp(t, "bulleted_item")) aa_buf_printf(o, "- %s\n", x);
        else if (!strcmp(t, "numbered_item")) aa_buf_printf(o, "%d. %s\n", ++num, x);
        else if (!strcmp(t, "quote")) aa_buf_printf(o, "> %s\n", x);
        else if (!strcmp(t, "callout")) { aa_buf_printf(o, "> [!NOTE] %s\n", x); if (*aj_str(b, "icon", "")) loss(losses, b, "the callout icon is not kept"); }
        else if (!strcmp(t, "divider")) aa_buf_puts(o, "---\n");
        else if (!strcmp(t, "equation")) aa_buf_printf(o, "$$%s\n", x);
        else if (!strcmp(t, "code_block")) aa_buf_printf(o, "```%s\n%s\n```\n", aj_str(b, "lang", ""), x);
        else if (!strcmp(t, "toggle")) { aa_buf_printf(o, "- %s\n", x); loss(losses, b, "Markdown has no toggle: it becomes a bulleted item"); }
        else if (!strcmp(t, "table")) {
            aj *rows = aj_get(b, "rows"); size_t ri = 0, wmax = 0;
            for (aj *r = rows ? rows->child : NULL; r; r = r->next) if (r->len > wmax) wmax = r->len;
            for (aj *r = rows ? rows->child : NULL; r; r = r->next, ri++) {
                aa_buf_putc(o, '|'); size_t ci = 0;
                for (aj *cl = r->child; cl; cl = cl->next, ci++) { aa_buf_putc(o, ' '); md_cell(o, cl->t == AJ_STR ? cl->s : ""); aa_buf_puts(o, " |"); }
                for (; ci < wmax; ci++) aa_buf_puts(o, "  |"); /* short rows are padded to the table's width */
                aa_buf_putc(o, '\n');
                if (ri == 0) { aa_buf_putc(o, '|'); for (size_t k = 0; k < wmax; k++) aa_buf_puts(o, " --- |"); aa_buf_putc(o, '\n'); }
            }
        } else aa_buf_printf(o, "%s\n", x);
    }
}
static aj *note_vis(aa_host *h, const aa_caller *c, const char *id) {
    aj *n = id ? obj_get(h, AC_COLL_NOTES, id) : NULL;
    if (!n || strcmp(aj_str(n, "org", ""), c && c->org ? c->org : "")) return NULL;
    /* a worker may only read notes of its own project (F071) */
    if (c && c->session_id && *aj_str(n, "project_path", "")) {
        aj *s = obj_get(h, AC_COLL_SESSIONS, c->session_id);
        if (s && strcmp(aj_str(s, "project", ""), aj_str(n, "project_path", ""))) return NULL;
    }
    return n;
}
static void note_out(aa_jw *w, const char *id, const aj *n) {
    jw_key(w, "note"); jw_obj(w); jw_kstr(w, "id", id);
    for (aj *x = n->child; x; x = x->next) {
        if (!strcmp(x->key, "undo")) { jw_kint(w, "undo_steps", (long long)x->len); continue; } /* kept on the host, not sent */
        jw_key(w, x->key); jw_value(w, x);
    }
    aa_buf md = {0}; aj *losses = aj_new(AJ_ARR); blocks_to_md(aj_get(n, "blocks"), &md, losses);
    jw_kstr(w, "markdown", aa_buf_cstr(&md));
    if (losses->len) { jw_kint(w, "markdown_loss_warnings", (long long)losses->len); jw_key(w, "markdown_losses"); jw_value(w, losses); }
    aj_free(losses); aa_buf_free(&md); jw_end_obj(w);
}
static void note_save(aa_host *h, const char *id, aj *n, const aa_caller *c, const char *what) {
    const aj *old = obj_get(h, AC_COLL_NOTES, id);
    if (old && strcmp(what, "undone")) { /* bounded undo: the content before each change */
        aj *u = aj_clone(aj_get(n, "undo")); if (!u) u = aj_new(AJ_ARR);
        aj *snap = aj_new(AJ_OBJ); aj_set_str(snap, "title", aj_str(old, "title", "")); aj_set(snap, "blocks", aj_clone(aj_get(old, "blocks")));
        aj_set_str(snap, "what", what); aj_push(u, snap);
        while (u->len > 30) aj_free(aj_detach_at(u, 0));
        aj_set(n, "undo", u);
    }
    aj_set_num(n, "rev", aj_num(n, "rev", 0) + 1);
    aj_set_num(n, "updated", (double)aa_host_now(h));
    aj_set_str(n, "last_editor", c && c->session_id ? c->session_id : c && c->kind ? c->kind : "user");
    aa_host_put(h, AC_COLL_NOTES, id, n);
    aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "note"); aj_set_str(ev, "note", id); aj_set_str(ev, "t", what);
    aa_host_event(h, "_notes", ev);
}
CMD(c_notes_list) {
    (void)err;
    const char *pp = sarg(a, "project_path");
    aa_coll *ns = aa_host_coll(h, AC_COLL_NOTES);
    jw_key(w, "notes"); jw_arr(w);
    for (size_t i = ns->n; i-- > 0;) {
        aj *n = note_vis(h, c, ns->o[i].id);
        if (!n || (aj_bool(n, "archived", false) && !aj_bool(a, "include_archived", false))) continue;
        if (pp && !strstr(aj_str(n, "project_path", ""), pp) && !strstr(aj_str(n, "title", ""), pp)) continue;
        jw_obj(w); jw_kstr(w, "id", ns->o[i].id); jw_kstr(w, "title", aj_str(n, "title", "")); jw_kstr(w, "icon", aj_str(n, "icon", ""));
        jw_kstr(w, "project_path", aj_str(n, "project_path", "")); jw_kint(w, "rev", AJ_INT(long long, n, "rev", 0)); jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}
CMD(c_notes_read) { aj *n = note_vis(h, c, sarg(a, "note_id")); if (!n) FAIL(E_NOT_FOUND, "note not found"); note_out(w, sarg(a, "note_id"), n); return 0; }
CMD(c_notes_create) {
    const char *title = sarg(a, "title");
    if (!title) FAIL(E_INVALID, "title is required");
    char id[48]; aa_host_new_id(h, "n", id);
    aj *n = aj_new(AJ_OBJ);
    aj_set_str(n, "title", title); aj_set_str(n, "icon", aj_str(a, "icon", "")); aj_set_str(n, "project_path", aj_str(a, "project_path", ""));
    aj_set_str(n, "org", c && c->org ? c->org : ""); aj_set_num(n, "created", (double)aa_host_now(h));
    aj *blocks = sarg(a, "markdown") ? cmd_md_to_blocks(h, sarg(a, "markdown")) : aj_new(AJ_ARR);
    for (aj *b = aj_get(a, "blocks") ? aj_get(a, "blocks")->child : NULL; b; b = b->next) block_new(h, blocks, aj_str(b, "type", "paragraph"), aj_str(b, "text", ""), AJ_INT(int, b, "indent", 0));
    aj_set(n, "blocks", blocks);
    note_save(h, id, n, c, "created");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}
CMD(c_notes_append) {
    const char *id = sarg(a, "note_id");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    aj *n = aj_clone(n0);
    aj *blocks = aj_get(n, "blocks"); if (!blocks) { aj_set(n, "blocks", aj_new(AJ_ARR)); blocks = aj_get(n, "blocks"); }
    aj *add = sarg(a, "markdown") ? cmd_md_to_blocks(h, sarg(a, "markdown")) : aj_new(AJ_ARR);
    for (aj *b = aj_get(a, "blocks") ? aj_get(a, "blocks")->child : NULL; b; b = b->next) block_new(h, add, aj_str(b, "type", "paragraph"), aj_str(b, "text", ""), AJ_INT(int, b, "indent", 0));
    size_t at = blocks->len;
    if (sarg(a, "after_block_id")) {
        size_t i = 0; bool found = false;
        for (aj *b = blocks->child; b; b = b->next, i++) if (!strcmp(aj_str(b, "id", ""), sarg(a, "after_block_id"))) { at = i + 1; found = true; break; }
        if (!found) { aj_free(add); aj_free(n); FAIL(E_NOT_FOUND, "block not found"); }
    }
    while (add->len) aj_insert_at(blocks, at++, aj_detach_at(add, 0));
    aj_free(add);
    note_save(h, id, n, c, "appended");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}
CMD(c_notes_update_block) {
    const char *id = sarg(a, "note_id"), *bid = sarg(a, "block_id");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    aj *n = aj_clone(n0);
    if (sarg(a, "title")) aj_set_str(n, "title", sarg(a, "title"));
    aj *blk = NULL;
    for (aj *b = aj_get(n, "blocks") ? aj_get(n, "blocks")->child : NULL; b && bid; b = b->next) if (!strcmp(aj_str(b, "id", ""), bid)) blk = b;
    if (bid && !blk) { aj_free(n); FAIL(E_NOT_FOUND, "block not found"); }
    if (blk) {
        /* optimistic concurrency per block: a stale base revision keeps both versions */
        if (aj_get(a, "base_rev") && aj_num(a, "base_rev", 0) != aj_num(blk, "rev", 1)) {
            /* F101: every competing version is kept (offline edits from several devices) until a person chooses */
            aj *conf = aj_new(AJ_OBJ); aj_set_str(conf, "text", aj_str(a, "text", "")); aj_set_str(conf, "by", c && c->session_id ? c->session_id : c && c->client_id ? c->client_id : "user");
            aj_set_num(conf, "base_rev", aj_num(a, "base_rev", 0)); aj_set_num(conf, "at", (double)aa_now_ms());
            aj *cs = aj_get(blk, "conflicts"); if (!cs) { aj_set(blk, "conflicts", aj_new(AJ_ARR)); cs = aj_get(blk, "conflicts"); }
            if (cs->len >= 16) { aj_free(n); FAIL(E_CONFLICT, "this block already has 16 unresolved versions; resolve them first (notes.resolve_block)"); }
            aj_push(cs, conf);
            note_save(h, id, n, c, "conflict");
            FAIL(E_CONFLICT, "block changed since revision %d; both versions are kept on the block (notes.resolve_block: keep_host, keep_local or merge)", AJ_INT(int, a, "base_rev", 0));
        }
        if (aj_get(blk, "conflicts") && aj_get(blk, "conflicts")->len) { aj_free(n); FAIL(E_CONFLICT, "this block has unresolved versions; resolve them first (notes.resolve_block)"); }
        static const char *const sf[] = { "type", "text", "lang", "detail", "icon", NULL };
        for (int i = 0; sf[i]; i++) if (aj_get(a, sf[i])) aj_set_str(blk, sf[i], aj_str(a, sf[i], ""));
        if (aj_get(a, "checked")) aj_set_bool(blk, "checked", aj_bool(a, "checked", false));
        if (aj_get(a, "indent")) aj_set_num(blk, "indent", aj_numr(a, "indent", 0, 0, 16));
        aj_set_num(blk, "rev", aj_num(blk, "rev", 1) + 1);
    }
    note_save(h, id, n, c, "block updated");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}
/* F101: choose between the host's version and the kept ones; the versions not chosen go to the trash */
CMD(c_notes_resolve_block) {
    const char *id = sarg(a, "note_id"), *bid = sarg(a, "block_id"), *choice = aj_str(a, "choice", "");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    aj *n = aj_clone(n0); aj *blk = NULL;
    for (aj *b = aj_get(n, "blocks") ? aj_get(n, "blocks")->child : NULL; b && bid; b = b->next) if (!strcmp(aj_str(b, "id", ""), bid)) blk = b;
    aj *cs = blk ? aj_get(blk, "conflicts") : NULL;
    if (!blk) { aj_free(n); FAIL(E_NOT_FOUND, "block not found"); }
    if (!cs || !cs->len) { aj_free(n); FAIL(E_INVALID, "this block has no versions to resolve"); }
    int idx = AJ_INT(int, a, "index", 0);
    bool host = !strcmp(choice, "keep_host"), local = !strcmp(choice, "keep_local"), merge = !strcmp(choice, "merge");
    if (!host && !local && !merge) { aj_free(n); FAIL(E_INVALID, "choice is keep_host, keep_local or merge"); }
    if (local && (idx < 0 || (size_t)idx >= cs->len)) { aj_free(n); FAIL(E_INVALID, "index: which kept version (0-%zu)", cs->len - 1); }
    if (merge && !sarg(a, "text")) { aj_free(n); FAIL(E_INVALID, "merge needs text"); }
    if (aj_get(a, "base_rev") && aj_num(a, "base_rev", 0) != aj_num(blk, "rev", 1)) { aj_free(n); FAIL(E_CONFLICT, "the block changed while you chose; read it again"); }
    aj *trash = aj_clone(aj_get(n, "trash")); if (!trash) trash = aj_new(AJ_ARR);
    aj *keep_text = local ? aj_clone(aj_get(aj_at(cs, (size_t)idx), "text")) : NULL;
    /* the host's current text, unless kept */
    if (!host) { aj *t = aj_new(AJ_OBJ); aj_set_str(t, "type", aj_str(blk, "type", "paragraph")); aj_set_str(t, "text", aj_str(blk, "text", "")); aj_set_str(t, "from_block", bid); aj_set_str(t, "version", "host"); aj_push(trash, t); }
    size_t i = 0;
    for (const aj *x = cs->child; x; x = x->next, i++) {
        if (local && i == (size_t)idx) continue;
        aj *t = aj_new(AJ_OBJ); aj_set_str(t, "type", aj_str(blk, "type", "paragraph")); aj_set_str(t, "text", aj_str(x, "text", "")); aj_set_str(t, "from_block", bid); aj_set_str(t, "version", aj_str(x, "by", "kept")); aj_push(trash, t);
    }
    if (local) aj_set_str(blk, "text", keep_text && keep_text->t == AJ_STR ? keep_text->s : "");
    if (merge) aj_set_str(blk, "text", sarg(a, "text"));
    aj_free(keep_text);
    aj_del(blk, "conflicts");
    aj_set_num(blk, "rev", aj_num(blk, "rev", 1) + 1);
    aj_set(n, "trash", trash);
    note_save(h, id, n, c, "versions resolved");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}
CMD(c_notes_delete_block) {
    const char *id = sarg(a, "note_id"), *bid = sarg(a, "block_id");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    aj *n = aj_clone(n0); aj *blocks = aj_get(n, "blocks"); size_t i = 0;
    for (aj *b = blocks ? blocks->child : NULL; b; b = b->next, i++) if (bid && !strcmp(aj_str(b, "id", ""), bid)) {
        aj *gone = aj_detach_at(blocks, i);
        aj *trash = aj_clone(aj_get(n, "trash")); if (!trash) trash = aj_new(AJ_ARR); /* recoverable */
        aj_push(trash, gone); aj_set(n, "trash", trash);
        note_save(h, id, n, c, "block deleted");
        jw_kbool(w, "deleted", true);
        return 0;
    }
    aj_free(n);
    FAIL(E_NOT_FOUND, "block not found");
}
CMD(c_notes_replace) {
    const char *id = sarg(a, "note_id");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    if (!aj_get(a, "markdown")) FAIL(E_INVALID, "markdown is required");
    aj *n = aj_clone(n0);
    aj *hist = aj_clone(aj_get(n, "history")); if (!hist) hist = aj_new(AJ_ARR);
    aj_push(hist, aj_clone(aj_get(n, "blocks"))); /* previous content stays recoverable */
    while (hist->len > 20) aj_free(aj_detach_at(hist, 0));
    aj_set(n, "history", hist);
    aj_set(n, "blocks", cmd_md_to_blocks(h, aj_str(a, "markdown", "")));
    if (sarg(a, "title")) aj_set_str(n, "title", sarg(a, "title"));
    note_save(h, id, n, c, "replaced");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}

/* F070: the slash menu's block types and their Markdown shorthand */
CMD(c_notes_block_types) {
    (void)h; (void)c; (void)a; (void)err;
    static const char *const T[][2] = { { "paragraph", "" }, { "heading_1", "# " }, { "heading_2", "## " }, { "heading_3", "### " }, { "bulleted_item", "- " },
        { "numbered_item", "1. " }, { "todo_item", "- [ ] " }, { "toggle", "" }, { "quote", "> " }, { "callout", "> [!NOTE] " }, { "code_block", "```" },
        { "equation", "$$" }, { "divider", "---" }, { "table", "| |" } };
    jw_key(w, "types"); jw_arr(w);
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) { jw_obj(w); jw_kstr(w, "type", T[i][0]); jw_kstr(w, "markdown", T[i][1]); jw_end_obj(w); }
    jw_end_arr(w);
    return 0;
}
CMD(c_notes_undo) {
    const char *id = sarg(a, "note_id");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    aj *n = aj_clone(n0); aj *u = aj_get(n, "undo");
    if (!u || !u->len) { aj_free(n); FAIL(E_CONFLICT, "nothing to undo"); }
    aj *snap = aj_detach_at(u, u->len - 1);
    aj_set(n, "blocks", aj_clone(aj_get(snap, "blocks"))); aj_set_str(n, "title", aj_str(snap, "title", ""));
    jw_kstr(w, "undid", aj_str(snap, "what", "")); aj_free(snap);
    note_save(h, id, n, c, "undone");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}
static aj *block_in(aj *n, const char *bid, size_t *idx) {
    size_t i = 0;
    for (aj *b = aj_get(n, "blocks") ? aj_get(n, "blocks")->child : NULL; b && bid; b = b->next, i++) if (!strcmp(aj_str(b, "id", ""), bid)) { if (idx) *idx = i; return b; }
    return NULL;
}
/* moves a selection of blocks (kept in document order) after a block, or to the top */
CMD(c_notes_move_blocks) {
    const char *id = sarg(a, "note_id"), *after = sarg(a, "after_block_id");
    const aj *sel = aj_get(a, "block_ids");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    if (!sel || sel->t != AJ_ARR || !sel->len || sel->len > 1000) FAIL(E_INVALID, "block_ids: 1-1000 blocks");
    aj *n = aj_clone(n0); aj *blocks = aj_get(n, "blocks");
    for (const aj *x = sel->child; x; x = x->next) {
        if (x->t != AJ_STR || !block_in(n, x->s, NULL)) { aj_free(n); FAIL(E_NOT_FOUND, "block not found"); }
        if (after && !strcmp(after, x->s)) { aj_free(n); FAIL(E_INVALID, "cannot move blocks after one of themselves"); }
    }
    if (after && !block_in(n, after, NULL)) { aj_free(n); FAIL(E_NOT_FOUND, "block not found"); }
    aj *moved = aj_new(AJ_ARR);
    for (size_t i = 0; i < blocks->len; ) {
        bool pick = false; for (const aj *x = sel->child; x; x = x->next) if (!strcmp(aj_str(aj_at(blocks, i), "id", ""), x->s)) pick = true;
        if (pick) aj_push(moved, aj_detach_at(blocks, i)); else i++;
    }
    size_t at = 0; if (after) { block_in(n, after, &at); at++; }
    while (moved->len) aj_insert_at(blocks, at++, aj_detach_at(moved, 0));
    aj_free(moved);
    note_save(h, id, n, c, "blocks moved");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}
/* table edits: set_cell, insert/delete/move a row or column; rows are kept the table's width */
CMD(c_notes_table) {
    const char *id = sarg(a, "note_id"), *op = aj_str(a, "op", "");
    aj *n0 = note_vis(h, c, id); if (!n0) FAIL(E_NOT_FOUND, "note not found");
    aj *n = aj_clone(n0); aj *t = block_in(n, sarg(a, "block_id"), NULL);
    if (!t || strcmp(aj_str(t, "type", ""), "table")) { aj_free(n); FAIL(E_NOT_FOUND, "table block not found"); }
    if (aj_get(a, "base_rev") && aj_num(a, "base_rev", 0) != aj_num(t, "rev", 1)) { aj_free(n); FAIL(E_CONFLICT, "the table changed since revision %d; read it again", AJ_INT(int, a, "base_rev", 0)); }
    aj *rows = aj_get(t, "rows"); if (!rows) { aj_set(t, "rows", aj_new(AJ_ARR)); rows = aj_get(t, "rows"); }
    size_t W = 0; for (aj *r = rows->child; r; r = r->next) if (r->len > W) W = r->len;
    if (W > 64 || rows->len > 1000) { aj_free(n); FAIL(E_INVALID, "this table is larger than 64 columns by 1000 rows"); }
    for (aj *r = rows->child; r; r = r->next) while (r->len < W) aj_push(r, aj_new_str(""));
    long row = AJ_INT(long, a, "row", -1), col = AJ_INT(long, a, "col", -1), to = AJ_INT(long, a, "to", -1);
    size_t R = rows->len;
#define BAD(cond, msg) do { if (cond) { aj_free(n); FAIL(E_INVALID, msg); } } while (0)
    if (!strcmp(op, "set_cell")) {
        BAD(row < 0 || (size_t)row >= R || col < 0 || (size_t)col >= W || !sarg(a, "text"), "set_cell needs row, col (inside the table) and text");
        aj *r = aj_at(rows, (size_t)row); aj_insert_at(r, (size_t)col, aj_new_str(sarg(a, "text"))); aj_free(aj_detach_at(r, (size_t)col + 1));
    } else if (!strcmp(op, "insert_row")) {
        BAD(row < 0 || (size_t)row > R || R >= 1000, "insert_row: row 0..rows (at most 1000 rows)");
        aj *r = aj_new(AJ_ARR); for (size_t k = 0; k < (W ? W : 1); k++) aj_push(r, aj_new_str("")); aj_insert_at(rows, (size_t)row, r);
    } else if (!strcmp(op, "delete_row")) {
        BAD(row < 0 || (size_t)row >= R || R < 2, "delete_row: an existing row (a table keeps one)");
        aj_free(aj_detach_at(rows, (size_t)row));
    } else if (!strcmp(op, "move_row")) {
        BAD(row < 0 || (size_t)row >= R || to < 0 || (size_t)to >= R, "move_row: row and to inside the table");
        aj_insert_at(rows, (size_t)to, aj_detach_at(rows, (size_t)row));
    } else if (!strcmp(op, "insert_col")) {
        BAD(col < 0 || (size_t)col > W || W >= 64, "insert_col: col 0..columns (at most 64 columns)");
        for (aj *r = rows->child; r; r = r->next) aj_insert_at(r, (size_t)col, aj_new_str(""));
    } else if (!strcmp(op, "delete_col")) {
        BAD(col < 0 || (size_t)col >= W || W < 2, "delete_col: an existing column (a table keeps one)");
        for (aj *r = rows->child; r; r = r->next) aj_free(aj_detach_at(r, (size_t)col));
    } else if (!strcmp(op, "move_col")) {
        BAD(col < 0 || (size_t)col >= W || to < 0 || (size_t)to >= W, "move_col: col and to inside the table");
        for (aj *r = rows->child; r; r = r->next) aj_insert_at(r, (size_t)to, aj_detach_at(r, (size_t)col));
    } else BAD(true, "op is set_cell, insert_row, delete_row, move_row, insert_col, delete_col or move_col");
#undef BAD
    aj_set_num(t, "rev", aj_num(t, "rev", 1) + 1);
    note_save(h, id, n, c, "table edited");
    note_out(w, id, obj_get(h, AC_COLL_NOTES, id));
    return 0;
}

/* ---------------- schedules / automations (F080-F082) ---------------- */
static int spec_of(aa_host *h, const aj *s, aa_spec *sp, const char **e) {
    (void)h;
    return aa_spec_parse(aj_str(s, "when", ""), AJ_INT(int64_t, s, "anchor", 0), aj_str(s, "zone", ""), sp, e);
}
static void sched_out(aa_host *h, aa_jw *w, const char *id, const aj *s) {
    jw_obj(w); jw_kstr(w, "id", id);
    for (aj *x = s->child; x; x = x->next) if (strcmp(x->key, "runs")) { jw_key(w, x->key); jw_value(w, x); }
    aa_spec sp; const char *e;
    if (!spec_of(h, s, &sp, &e)) {
        int64_t nx = aa_spec_next(&sp, aa_host_now(h), aj_str(s, "zone", ""));
        jw_kint(w, "next_run", nx);
        char b[64]; if (nx > 0) { aa_fmt_time(nx, aj_str(s, "zone", ""), b, sizeof b); jw_kstr(w, "next_run_text", b); }
        jw_kstr(w, "description", sp.text);
    }
    aj *runs = aj_get(s, "runs");
    jw_key(w, "recent_runs"); jw_arr(w);
    size_t skip = runs && runs->len > 5 ? runs->len - 5 : 0, i = 0;
    for (aj *r = runs ? runs->child : NULL; r; r = r->next, i++) if (i >= skip) jw_value(w, r);
    jw_end_arr(w);
    jw_end_obj(w);
}
/* Automations run later without the creator present, so they carry the creator's mode cap:
 * an agent cannot schedule or route work wider than its own mode. */
static void stamp_cap(aa_host *h, const aa_caller *c, aj *o) {
    int cap = cmd_caller_mode_cap(h, c);
    int old = aa_mode_parse(aj_str(o, "max_mode", "full"));
    if (c && c->session_id && old >= 0 && old < cap) cap = old; /* agents only lower it */
    aj_set_str(o, "max_mode", aa_mode_name((aa_mode)cap));
}
/* the mode a schedule or route run starts in: the one asked for, else the live default, never wider than
 * the cap. Always written, so the session cannot fall back to a wider session.mode default (fail closed) */
static void clamp_mode(aa_host *h, const aj *o, aj *oa) {
    int cap = aa_mode_parse(aj_str(o, "max_mode", "ask"));
    char def[16] = "ask"; const char *cwd = aj_str(oa, "cwd", aj_str(o, "cwd", ""));
    if (!aj_get(oa, "mode") && *cwd) { char real[PATH_MAX]; cmd_setting(h, realpath(cwd, real) ? real : cwd, "session.mode", def, sizeof def); }
    int m = aa_mode_parse(aj_str(oa, "mode", def));
    if (cap < 0) cap = AM_ASK;
    if (m < 0 || m > cap) m = cap;
    aj_set_str(oa, "mode", aa_mode_name((aa_mode)m));
}
static void arm(aa_host *h, const char *id) {
    aj *s = obj_get(h, AC_COLL_SCHEDULES, id);
    aa_spec sp; const char *e;
    if (!s || spec_of(h, s, &sp, &e)) return;
    int64_t nx = aa_spec_next(&sp, aa_host_now(h), aj_str(s, "zone", ""));
    if (nx > 0) aa_host_arm_timer(h, aj_bool(s, "wake", false) ? nx - 120000 : nx, id); /* optional wake 2 min early */
}
static aj *sched_ctl(aa_host *h, const aa_caller *c, const char *id);
CMD(c_schedule_preview) {
    (void)c;
    const char *when = sarg(a, "when") ? sarg(a, "when") : sarg(a, "cron");
    if (!when) FAIL(E_INVALID, "when is required");
    const char *zone = aj_str(a, "zone", "");
    aa_spec sp; const char *e;
    int64_t now = aa_host_now(h);
    if (aa_spec_parse(when, now, zone, &sp, &e)) { jw_kbool(w, "needs_clarification", true); jw_kstr(w, "question", e); return 0; }
    jw_kstr(w, "description", sp.text);
    int count = AJ_INT(int, a, "count", 5); if (count < 1 || count > 50) count = 5;
    jw_key(w, "next"); jw_arr(w);
    int64_t t = now;
    for (int i = 0; i < count; i++) {
        t = aa_spec_next(&sp, t, zone);
        if (t < 0) break;
        char lz[64], tz[64]; aa_fmt_time(t, NULL, lz, sizeof lz); aa_fmt_time(t, zone, tz, sizeof tz);
        jw_obj(w); jw_kint(w, "at_ms", t); jw_kstr(w, "local", lz); jw_kstr(w, "target_zone", tz); jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}
/* an agent's schedules keep the tools its session was denied (only ever widened by union, never cleared) */
static void stamp_deny(aa_host *h, const aa_caller *c, aj *s) {
    const aj *me = c && c->session_id ? obj_get(h, AC_COLL_SESSIONS, c->session_id) : NULL;
    const char *add = aj_str(me, "deny_tools", ""); if (!*add) return;
    char cur[2200]; snprintf(cur, sizeof cur, "%s", aj_str(s, "deny_tools", ""));
    char tmp[2200]; snprintf(tmp, sizeof tmp, "%s", add);
    for (char *sv = NULL, *tk = strtok_r(tmp, ",", &sv); tk; tk = strtok_r(NULL, ",", &sv)) {
        char pad[2204], nd[84]; snprintf(pad, sizeof pad, ",%s,", cur); snprintf(nd, sizeof nd, ",%s,", tk);
        if (!strstr(pad, nd) && strlen(cur) + strlen(tk) + 2 < sizeof cur) { if (*cur) strcat(cur, ","); strcat(cur, tk); }
    }
    aj_set_str(s, "deny_tools", cur);
}
static void set_deny_arr(aj *oa, const char *deny) { /* "a,b" -> deny_tools:["a","b"] for cmd_open_session */
    if (!deny || !*deny) return;
    aj *dt = aj_new(AJ_ARR); char tmp[2200]; snprintf(tmp, sizeof tmp, "%s", deny);
    for (char *sv = NULL, *tk = strtok_r(tmp, ",", &sv); tk; tk = strtok_r(NULL, ",", &sv)) aj_push(dt, aj_new_str(tk));
    aj_set(oa, "deny_tools", dt);
}
CMD(c_schedule_create) {
    const char *sid0 = sarg(a, "schedule_id");
    if (sid0 && !sched_ctl(h, c, sid0)) FAIL(E_NOT_FOUND, "schedule not found");
    aj *s = sid0 ? obj_copy(h, AC_COLL_SCHEDULES, sid0) : aj_new(AJ_OBJ);
    if (sid0 && !s) FAIL(E_NOT_FOUND, "schedule not found");
    if (!sid0 || !c || !c->session_id) aj_set_str(s, "created_by_session", c && c->session_id ? c->session_id : ""); /* new, or a person's edit: owner is the editor */
    if (c && c->session_id) { const aj *me = obj_get(h, AC_COLL_SESSIONS, c->session_id); if (*aj_str(me, "route", "")) aj_set_str(s, "route", aj_str(me, "route", "")); } /* F084: a routed agent's schedules keep its posting limits */
    stamp_deny(h, c, s);
    char when[160] = "";
    if (sarg(a, "when")) snprintf(when, sizeof when, "%s", sarg(a, "when"));
    else if (sarg(a, "cron")) snprintf(when, sizeof when, "%s", sarg(a, "cron"));
    else if (aj_get(a, "in_minutes")) snprintf(when, sizeof when, "in %ld minutes", AJ_INT(long, a, "in_minutes", 1));
    else if (aj_get(a, "at_ms")) { long long d = AJ_INT(long long, a, "at_ms", 0) - aa_host_now(h); if (d <= 0) { aj_free(s); FAIL(E_INVALID, "at_ms is in the past"); } snprintf(when, sizeof when, "in %lld seconds", d / 1000 + 1); }
    if (when[0]) {
        aa_spec sp; const char *e;
        if (aa_spec_parse(when, aa_host_now(h), aj_str(a, "zone", ""), &sp, &e)) { aj_free(s); FAIL(E_INVALID, "%s", e); }
        aj_set_str(s, "when", when); aj_set_num(s, "anchor", (double)aa_host_now(h)); aj_set_str(s, "zone", aj_str(a, "zone", ""));
    } else if (!sid0) { aj_free(s); FAIL(E_INVALID, "say when: when, cron, in_minutes or at_ms"); }
    const char *prompt = sarg(a, "prompt");
    if (!prompt && !sid0) { aj_free(s); FAIL(E_INVALID, "prompt is required"); }
    if (prompt) aj_set_str(s, "prompt", prompt);
    char nm[64]; snprintf(nm, sizeof nm, "%.60s", prompt ? prompt : aj_str(s, "name", "schedule"));
    aj_set_str(s, "name", sarg(a, "name") ? sarg(a, "name") : aj_str(s, "name", nm));
    static const char *const sf[] = { "cwd", "model_id", "host", "agent", "mode", "fixture_scenario", NULL };
    for (int i = 0; sf[i]; i++) if (sarg(a, sf[i])) aj_set_str(s, sf[i], sarg(a, sf[i]));
    if (!aj_get(s, "cwd") && c && c->session_id) { aj *cs = obj_get(h, AC_COLL_SESSIONS, c->session_id); if (cs) aj_set_str(s, "cwd", aj_str(cs, "cwd", "")); }
    if (!aj_get(s, "cwd")) { aj_free(s); FAIL(E_INVALID, "cwd is required (which project should it run in?)"); }
    stamp_cap(h, c, s);
    if (aj_get(a, "wake_mac")) aj_set_bool(s, "wake", aj_bool(a, "wake_mac", false));
    if (aj_get(a, "paused")) aj_set_bool(s, "paused", aj_bool(a, "paused", false));
    if (aj_get(a, "reuse")) aj_set_bool(s, "reuse", aj_bool(a, "reuse", true));
    aj_set_str(s, "org", c && c->org ? c->org : "");
    aj_set_num(s, "gen", aj_num(s, "gen", 0) + 1); /* invalidates armed timers of the old version */
    char id[48]; if (sid0) snprintf(id, sizeof id, "%s", sid0); else aa_host_new_id(h, "sch", id);
    aa_host_put(h, AC_COLL_SCHEDULES, id, s);
    arm(h, id);
    jw_key(w, "schedule"); sched_out(h, w, id, obj_get(h, AC_COLL_SCHEDULES, id));
    return 0;
}
static aj *sched_vis(aa_host *h, const aa_caller *c, const char *id) {
    aj *s = id ? obj_get(h, AC_COLL_SCHEDULES, id) : NULL;
    return s && !strcmp(aj_str(s, "org", ""), c && c->org ? c->org : "") ? s : NULL;
}
/* Changing or running a schedule: humans always; an agent only for schedules that it or one of its
 * descendants created (an agent must not repurpose automation set up by the user). */
static aj *sched_ctl(aa_host *h, const aa_caller *c, const char *id) {
    aj *s = sched_vis(h, c, id);
    if (!s || !c || !c->session_id) return s;
    const char *by = aj_str(s, "created_by_session", "");
    return *by && cmd_agent_controls(h, c, by) ? s : NULL;
}
CMD(c_schedule_list) {
    (void)a; (void)err;
    aa_coll *sc = aa_host_coll(h, AC_COLL_SCHEDULES);
    jw_key(w, "schedules"); jw_arr(w);
    for (size_t i = 0; i < sc->n; i++) if (sched_vis(h, c, sc->o[i].id)) sched_out(h, w, sc->o[i].id, sc->o[i].v);
    jw_end_arr(w);
    return 0;
}
CMD(c_schedule_retrieve) { const char *id = sarg(a, "schedule_id"); aj *s = sched_vis(h, c, id); if (!s) FAIL(E_NOT_FOUND, "schedule not found"); jw_key(w, "schedule"); sched_out(h, w, id, s); return 0; }
CMD(c_schedule_delete) {
    const char *id = sarg(a, "schedule_id");
    if (!sched_ctl(h, c, id)) FAIL(E_NOT_FOUND, "schedule not found");
    aa_host_del(h, AC_COLL_SCHEDULES, id);
    jw_kbool(w, "deleted", true); jw_kstr(w, "note", "sessions it opened remain");
    return 0;
}
static int set_paused(aa_host *h, const aa_caller *c, const aj *a, aa_jw *w, aa_buf *err, bool p) {
    const char *id = sarg(a, "schedule_id");
    aj *s0 = sched_ctl(h, c, id); if (!s0) FAIL(E_NOT_FOUND, "schedule not found");
    aj *s = aj_clone(s0); aj_set_bool(s, "paused", p);
    if (c && c->session_id) stamp_cap(h, c, s); /* an agent resuming its schedule brings it down to its own current mode */
    aa_host_put(h, AC_COLL_SCHEDULES, id, s);
    if (!p) arm(h, id);
    jw_kbool(w, "paused", p);
    return 0;
}
CMD(c_schedule_pause) { return set_paused(h, c, a, w, err, true); }
CMD(c_schedule_resume) { return set_paused(h, c, a, w, err, false); }
CMD(c_schedule_get_prompt) { aj *s = sched_vis(h, c, sarg(a, "schedule_id")); if (!s) FAIL(E_NOT_FOUND, "schedule not found"); jw_kstr(w, "prompt", aj_str(s, "prompt", "")); return 0; }
CMD(c_schedule_set_prompt) {
    const char *id = sarg(a, "schedule_id");
    aj *s0 = sched_ctl(h, c, id); if (!s0) FAIL(E_NOT_FOUND, "schedule not found");
    if (!sarg(a, "prompt")) FAIL(E_INVALID, "prompt is required");
    aj *s = aj_clone(s0); aj_set_str(s, "prompt", sarg(a, "prompt"));
    { /* a prompt edit never widens the cap, whoever makes it */
        int cap = cmd_caller_mode_cap(h, c), old = aa_mode_parse(aj_str(s0, "max_mode", "ask"));
        if (old < 0) old = AM_ASK;
        aj_set_str(s, "max_mode", aa_mode_name((aa_mode)(old < cap ? old : cap)));
    }
    if (!c || !c->session_id) aj_set_str(s, "created_by_session", ""); /* a person's edit makes it user-owned */
    stamp_deny(h, c, s);
    aa_host_put(h, AC_COLL_SCHEDULES, id, s);
    jw_kbool(w, "updated", true);
    return 0;
}
CMD(c_schedule_logs) {
    aj *s = sched_vis(h, c, sarg(a, "schedule_id")); if (!s) FAIL(E_NOT_FOUND, "schedule not found");
    jw_key(w, "runs"); jw_value(w, aj_get(s, "runs") ? aj_get(s, "runs") : NULL);
    return 0;
}
static void run_schedule(aa_host *h, const char *id, int64_t now, bool manual) {
    aj *s = obj_copy(h, AC_COLL_SCHEDULES, id);
    if (!s) return;
    aj *runs = aj_clone(aj_get(s, "runs")); if (!runs) runs = aj_new(AJ_ARR);
    aj *rec = aj_new(AJ_OBJ); aj_set_num(rec, "ts", (double)now); aj_set_bool(rec, "manual", manual);
    const char *prev = aj_str(s, "session", "");
    aj *ps = *prev ? obj_get(h, AC_COLL_SESSIONS, prev) : NULL;
    bool reuse = aj_bool(s, "reuse", true) && ps && !strcmp(aj_str(ps, "cwd", ""), aj_str(s, "cwd", "")) &&
                 (!aj_get(s, "agent") || !strcmp(aj_str(ps, "agent", ""), aj_str(s, "agent", ""))) &&
                 !strcmp(aj_str(ps, "deny_tools", ""), aj_str(s, "deny_tools", "")); /* a session with other tool limits is not reused */
    if (ps && aa_host_find_run(h, prev)) {
        aj_set_str(rec, "outcome", "skipped: previous run still going"); /* no overlapping runs */
    } else {
        aa_buf e2 = {0}; aa_caller sys = { .kind = "schedule", .client_id = id, .principal = "scheduler", .org = aj_str(s, "org", "") };
        char sid[48];
        int r;
        if (*aj_str(s, "bot", "")) { /* F087: a bot's schedule starts the bot, with the schedule's mode cap and tool limits */
            aj *ex = aj_new(AJ_OBJ); set_deny_arr(ex, aj_str(s, "deny_tools", ""));
            if (aj_get(s, "mode")) aj_set_str(ex, "mode", aj_str(s, "mode", ""));
            if (aj_get(s, "host")) aj_set_str(ex, "host", aj_str(s, "host", ""));
            { char bk[96]; snprintf(bk, sizeof bk, "bot:%s", aj_str(s, "bot", "")); const aj *bo = obj_get(h, AC_COLL_SETTINGS, bk); /* the default comes from the folder the bot runs in now */
              aj_set_str(ex, "cwd", *aj_str(bo, "project", "") ? aj_str(bo, "project", "") : aa_host_dir(h)); }
            clamp_mode(h, s, ex);
            if (aj_get(s, "fixture_scenario")) aj_set_str(ex, "fixture_scenario", aj_str(s, "fixture_scenario", ""));
            aa_buf gone = {0}, kept = {0};
            r = cmd_bot_start(h, &sys, aj_str(s, "bot", ""), aj_str(s, "prompt", ""), ex, sid, &gone, &kept, &e2);
            aj_free(ex); aa_buf_free(&gone); aa_buf_free(&kept);
            if (!r) aj_set_str(s, "session", sid);
        } else if (reuse) {
            snprintf(sid, sizeof sid, "%s", prev);
            aj *s2 = aj_clone(ps); aj_set_bool(s2, "resume_native", aj_get(s2, "native_id") != NULL);
            if (aj_get(s, "mode")) { /* the schedule's mode may narrow the session, never widen it (a wider one needs a person or a new session) */
                int sm = aa_mode_parse(aj_str(s, "mode", "")), cm = aa_mode_parse(aj_str(s2, "mode", "ask"));
                if (sm >= 0 && (cm < 0 || sm < cm)) aj_set_str(s2, "mode", aa_mode_name((aa_mode)sm));
            }
            clamp_mode(h, s, s2); aa_host_put(h, AC_COLL_SESSIONS, sid, s2);
            r = aa_host_start_run(h, sid, aj_str(s, "prompt", ""), &e2);
        } else {
            aj *oa = aj_new(AJ_OBJ);
            aj_set_str(oa, "cwd", aj_str(s, "cwd", "")); aj_set_str(oa, "prompt", aj_str(s, "prompt", ""));
            aj_set_str(oa, "title", aj_str(s, "name", "Scheduled task"));
            static const char *const pass[] = { "agent", "mode", "fixture_scenario", "host", NULL };
            for (int i = 0; pass[i]; i++) if (aj_get(s, pass[i])) aj_set_str(oa, pass[i], aj_str(s, pass[i], ""));
            if (aj_get(s, "model_id")) aj_set_str(oa, "model_id", aj_str(s, "model_id", ""));
            set_deny_arr(oa, aj_str(s, "deny_tools", ""));
            clamp_mode(h, s, oa);
            r = cmd_open_session(h, &sys, oa, sid, &e2);
            aj_free(oa);
            if (!r && *aj_str(s, "route", "")) { aj *sx = obj_copy(h, AC_COLL_SESSIONS, sid); if (sx) { aj_set_str(sx, "route", aj_str(s, "route", "")); aa_host_put(h, AC_COLL_SESSIONS, sid, sx); } }
            if (!r) aj_set_str(s, "session", sid);
        }
        aj_set_str(rec, "session", r ? "" : sid);
        aj_set_str(rec, "outcome", r ? aa_buf_cstr(&e2) : "started");
        if (r) { aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "schedule_failed"); aj_set_str(ev, "schedule", id); aj_set_str(ev, "t", aa_buf_cstr(&e2)); aa_host_event(h, "_notify", ev); }
        aa_buf_free(&e2);
    }
    aj_push(runs, rec);
    while (runs->len > 50) aj_free(aj_detach_at(runs, 0));
    aj_set(s, "runs", runs);
    if (!manual) aj_set_num(s, "last_fire", (double)now);
    aa_host_put(h, AC_COLL_SCHEDULES, id, s);
}
CMD(c_schedule_run) {
    const char *id = sarg(a, "schedule_id");
    if (!sched_ctl(h, c, id)) FAIL(E_NOT_FOUND, "schedule not found");
    if (c && c->session_id) { aj *s = obj_copy(h, AC_COLL_SCHEDULES, id); stamp_cap(h, c, s); aa_host_put(h, AC_COLL_SCHEDULES, id, s); } /* an agent running it lowers the cap to its own */
    run_schedule(h, id, aa_host_now(h), true); /* runs even if paused; does not unpause (F081) */
    jw_key(w, "schedule"); sched_out(h, w, id, obj_get(h, AC_COLL_SCHEDULES, id));
    return 0;
}
void aa_cmd_fire_schedule(aa_host *h, const char *id, int64_t now, int64_t due);
void aa_cmd_fire_schedule(aa_host *h, const char *id, int64_t now, int64_t due) {
    aj *s = obj_get(h, AC_COLL_SCHEDULES, id);
    if (!s) return;
    if (aj_num(s, "last_due", 0) >= (double)due) return; /* duplicate timer for an already handled tick */
    aj *s2 = aj_clone(s); aj_set_num(s2, "last_due", (double)due); aa_host_put(h, AC_COLL_SCHEDULES, id, s2);
    s = obj_get(h, AC_COLL_SCHEDULES, id);
    if (!aj_bool(s, "paused", false)) run_schedule(h, id, now, false);
    arm(h, id);
}
/* Missed ticks after sleep/closed app: run only the newest, and only if within 12 hours. */
static void catch_up(aa_host *h) {
    aa_coll *sc = aa_host_coll(h, AC_COLL_SCHEDULES);
    int64_t now = aa_host_now(h);
    for (size_t i = 0; i < sc->n; i++) {
        aj *s = sc->o[i].v;
        char id[48]; snprintf(id, sizeof id, "%s", sc->o[i].id);
        aa_spec sp; const char *e;
        if (spec_of(h, s, &sp, &e)) continue;
        int64_t last = AJ_INT(int64_t, s, "last_fire", aj_num(s, "anchor", 0));
        int64_t nx = aa_spec_next(&sp, last, aj_str(s, "zone", "")), newest = -1;
        int guard = 0;
        while (nx > 0 && nx <= now && guard++ < 100000) { newest = nx; nx = aa_spec_next(&sp, nx, aj_str(s, "zone", "")); }
        if (newest > 0 && !aj_bool(s, "paused", false)) {
            if (now - newest <= 12LL * 3600 * 1000) run_schedule(h, id, now, false);
            else { aj *s2 = aj_clone(s); aj_set_num(s2, "last_fire", (double)now); aa_host_put(h, AC_COLL_SCHEDULES, id, s2); }
        }
        arm(h, id);
    }
}

/* ---------------- events, sources, routes (F083-F086) ---------------- */
static aj *src_find(aa_host *h, const char *name) {
    aa_coll *sc = aa_host_coll(h, AC_COLL_SOURCES);
    for (size_t i = 0; i < sc->n; i++) if (!strcmp(sc->o[i].id, name) || !strcmp(aj_str(sc->o[i].v, "name", ""), name)) return sc->o[i].v;
    return NULL;
}
CMD(c_sources_list) {
    (void)a; (void)c; (void)err;
    aa_coll *sc = aa_host_coll(h, AC_COLL_SOURCES);
    jw_key(w, "sources"); jw_arr(w);
    for (size_t i = 0; i < sc->n; i++) {
        aj *s = sc->o[i].v;
        jw_obj(w); jw_kstr(w, "id", sc->o[i].id); jw_kstr(w, "name", aj_str(s, "name", "")); jw_kstr(w, "kind", aj_str(s, "kind", ""));
        jw_kstr(w, "path", aj_str(s, "path", ""));
        const char *ref = aj_str(s, "secret_env", "");
        bool works = !*ref || getenv(ref);
        jw_kbool(w, "working", works);
        if (!works) jw_kstr(w, "problem", "its secret is not available in this host's environment");
        jw_end_obj(w); /* never returns tokens */
    }
    jw_end_arr(w);
    return 0;
}
/* F084 scoped providers. Scopes read "read:<what>:<id>": gmail label, gcal calendar, notion database
 * or page, teams channel. Each provider's test payload names its resource; an event outside the
 * source's scopes is dropped before anything is stored or started. */
static bool scoped_kind(const char *k) { return k && (!strcmp(k, "gmail") || !strcmp(k, "gcal") || !strcmp(k, "notion") || !strcmp(k, "teams")); }
static const char *scope_example(const char *k) { return !strcmp(k, "gmail") ? "read:label:INBOX" : !strcmp(k, "gcal") ? "read:calendar:primary" : !strcmp(k, "notion") ? "read:database:<id>" : "read:channel:<id>"; }
static bool scope_ok(const char *k, const char *sc) {
    const char *what = !strcmp(k, "gmail") ? "read:label:" : !strcmp(k, "gcal") ? "read:calendar:" : !strcmp(k, "teams") ? "read:channel:" : NULL;
    const char *id = NULL;
    if (what && !strncmp(sc, what, strlen(what))) id = sc + strlen(what);
    else if (!strcmp(k, "notion") && !strncmp(sc, "read:database:", 14)) id = sc + 14;
    else if (!strcmp(k, "notion") && !strncmp(sc, "read:page:", 10)) id = sc + 10;
    if (!id || !*id || strlen(id) > 200) return false;
    for (; *id; id++) if ((unsigned char)*id <= ' ' || *id == '*') return false; /* no wildcards: the person names each one */
    return true;
}
static void scope_put(aj *arr, const char *what, const char *id, size_t n) { if (!id || !n || n > 200) return; char b[260]; snprintf(b, sizeof b, "read:%s:%.*s", what, (int)n, id); aj_push(arr, aj_new_str(b)); }
/* the resources a provider event is about, from that provider's documented payload shape */
static aj *event_resources(const char *kind, const aj *p) {
    aj *r = aj_new(AJ_ARR);
    if (!strcmp(kind, "gmail")) { for (const aj *x = aj_get(p, "labelIds") ? aj_get(p, "labelIds")->child : NULL; x; x = x->next) if (x->t == AJ_STR) scope_put(r, "label", x->s, strlen(x->s)); }
    else if (!strcmp(kind, "gcal")) {
        const char *cid = aj_str(p, "calendarId", NULL);
        if (cid) scope_put(r, "calendar", cid, strlen(cid));
        else { const char *u = aj_str(p, "resourceUri", ""), *k = strstr(u, "/calendars/"); if (k) { k += 11; const char *e = strchr(k, '/'); scope_put(r, "calendar", k, e ? (size_t)(e - k) : strlen(k)); } }
    } else if (!strcmp(kind, "notion")) {
        const aj *par = aj_get(aj_get(p, "data"), "parent");
        if (!strcmp(aj_str(par, "type", ""), "database")) scope_put(r, "database", aj_str(par, "id", ""), strlen(aj_str(par, "id", "")));
        const aj *en = aj_get(p, "entity"); if (!strcmp(aj_str(en, "type", ""), "page")) scope_put(r, "page", aj_str(en, "id", ""), strlen(aj_str(en, "id", "")));
    } else if (!strcmp(kind, "teams")) {
        for (const aj *v = aj_get(p, "value") ? aj_get(p, "value")->child : NULL; v; v = v->next) {
            const char *res = aj_str(v, "resource", ""), *k = strstr(res, "channels('");
            if (k) { k += 10; const char *e = strchr(k, '\''); if (e) scope_put(r, "channel", k, (size_t)(e - k)); }
        }
    }
    return r;
}
static bool in_scope(const aj *src, const aj *payload);
/* a copy of the payload holding only what is in scope, or NULL. A Teams batch keeps only its items
 * whose own channel is in scope; an item naming no channel counts as outside. */
static aj *scope_filter(const aj *src, const aj *payload) {
    if (!payload) return NULL;
    if (!strcmp(aj_str(src, "kind", ""), "teams")) {
        const aj *v = aj_get(payload, "value"); if (!v || v->t != AJ_ARR) return NULL;
        aj *keep = aj_new(AJ_ARR);
        for (const aj *it = v->child; it; it = it->next) {
            aj *one = aj_new(AJ_OBJ); aj *arr = aj_new(AJ_ARR); aj_push(arr, aj_clone(it)); aj_set(one, "value", arr);
            if (in_scope(src, one)) aj_push(keep, aj_clone(it));
            aj_free(one);
        }
        if (!keep->len) { aj_free(keep); return NULL; }
        aj *out = aj_clone(payload); aj_set(out, "value", keep); return out;
    }
    return in_scope(src, payload) ? aj_clone(payload) : NULL;
}
static bool in_scope(const aj *src, const aj *payload) {
    aj *res = event_resources(aj_str(src, "kind", ""), payload); bool hit = false;
    for (const aj *x = res->child; x && !hit; x = x->next) for (const aj *s = aj_get(src, "scopes") ? aj_get(src, "scopes")->child : NULL; s && !hit; s = s->next) if (!strcmp(x->s, s->s)) hit = true;
    aj_free(res);
    return hit;
}
CMD(c_source_connect) {
    const char *kind = sarg(a, "kind");
    /* a command source runs a program on this computer every interval, outside any approval:
     * only a person at the host may set one up (not an agent, not a paired device) */
    if (kind && !strcmp(kind, "command") && (!c || c->session_id || !c->kind || (strcmp(c->kind, "cli") && strcmp(c->kind, "ui") && strcmp(c->kind, "sdk"))))
        FAIL(E_DENIED, "command sources can only be set up by a person at the host computer");
    static const char *const kinds[] = { "folder", "git", "slack", "github", "linear", "sentry", "vercel", "webhook", "command", "teams", "notion", "gmail", "gcal", NULL };
    bool ok = false; for (int i = 0; kinds[i] && kind; i++) ok |= !strcmp(kinds[i], kind);
    if (!ok) FAIL(E_INVALID, "unknown source kind");
    if ((!strcmp(kind, "folder") || !strcmp(kind, "git")) && !sarg(a, "path")) FAIL(E_INVALID, "path is required for %s sources", kind);
    char real[PATH_MAX] = "";
    if (sarg(a, "path") && !realpath(sarg(a, "path"), real)) FAIL(E_INVALID, "path not found");
    if (c && c->session_id && *real) { /* an agent may watch only inside its own session folder */
        char own[PATH_MAX]; const aj *me = obj_get(h, AC_COLL_SESSIONS, c->session_id);
        size_t ol = me && realpath(aj_str(me, "cwd", ""), own) ? strlen(own) : 0;
        if (!ol || strncmp(real, own, ol) || (real[ol] != '/' && real[ol] != 0)) FAIL(E_DENIED, "an agent can watch only folders inside its own session folder");
    }
    char id[48]; aa_host_new_id(h, "src", id);
    aj *s = aj_new(AJ_OBJ);
    aj_set_str(s, "kind", kind); aj_set_str(s, "path", real);
    { struct stat sst; if (*real && !stat(real, &sst)) { aj_set_num(s, "dev", (double)sst.st_dev); aj_set_num(s, "ino", (double)sst.st_ino); } } /* triggers.c checks the opened folder is this one */
    aj_set_str(s, "pattern", aj_str(a, "pattern", ""));
    const char *base = strrchr(real, '/');
    aj_set_str(s, "name", sarg(a, "name") ? sarg(a, "name") : *real ? (base ? base + 1 : real) : kind);
    if (sarg(a, "secret_env")) aj_set_str(s, "secret_env", sarg(a, "secret_env")); /* name of an env var; the secret itself is never stored */
    if (!strcmp(kind, "command")) { /* F085: setup error now, not a silent failure later */
        const aj *av = aj_get(a, "argv"); const aj *a0 = av && av->t == AJ_ARR && av->len ? aj_at(av, 0) : NULL;
        if (!a0 || a0->t != AJ_STR || av->len > 32) { aj_free(s); FAIL(E_INVALID, "command sources need argv (1 to 32 strings)"); }
        char exe[PATH_MAX];
        if (aa_which(a0->s, NULL, exe, sizeof exe)) { aj_free(s); FAIL(E_INVALID, "setup error: '%s' was not found (absolute path or trusted PATH)", a0->s); }
        aj *av2 = aj_new(AJ_ARR); aj_push(av2, aj_new_str(exe));
        for (size_t k = 1; k < av->len; k++) { const aj *e = aj_at(av, k); if (!e || e->t != AJ_STR) { aj_free(av2); aj_free(s); FAIL(E_INVALID, "argv must be strings"); } aj_push(av2, aj_new_str(e->s)); }
        aj_set(s, "argv", av2);
        aj_set_bool(s, "set_up_by_person", true); /* triggers.c runs only command sources carrying this */
    } else if (aj_get(a, "argv")) aj_set(s, "argv", aj_clone(aj_get(a, "argv")));
    if (aj_get(a, "ignore")) { const aj *ig = aj_get(a, "ignore"); if (ig->t != AJ_ARR || ig->len > 64) { aj_free(s); FAIL(E_INVALID, "ignore: at most 64 patterns"); } aj_set(s, "ignore", aj_clone(ig)); }
    if (scoped_kind(kind)) { /* F084: the person picks what aer may read; nothing outside it is kept */
        if (c && c->session_id) { aj_free(s); FAIL(E_DENIED, "a person chooses what %s data aer may read", kind); }
        const aj *sc = aj_get(a, "scopes");
        if (!sc || sc->t != AJ_ARR || !sc->len || sc->len > 50) { aj_free(s); FAIL(E_INVALID, "%s sources need scopes: what may be read, e.g. %s", kind, scope_example(kind)); }
        for (const aj *x = sc->child; x; x = x->next) if (x->t != AJ_STR || !scope_ok(kind, x->s)) { aj_free(s); FAIL(E_INVALID, "scope '%s' is not valid for %s (e.g. %s)", x->t == AJ_STR ? x->s : "?", kind, scope_example(kind)); }
        aj_set(s, "scopes", aj_clone(sc));
    }
    aj_set_num(s, "cooldown_ms", aj_numr(a, "cooldown_ms", 0, 0, 86400000));
    aj_set_num(s, "interval_ms", aj_numr(a, "interval_ms", 60000, 1000, 86400000));
    aj_set_num(s, "debounce_ms", aj_numr(a, "debounce_ms", 2000, 0, 600000));
    aa_host_put(h, AC_COLL_SOURCES, id, s);
    jw_kstr(w, "source_id", id);
    return 0;
}
static void route_sentence(const aj *r, aa_buf *b) {
    aa_buf_printf(b, "When %s sends %s%s, %s %s in %s", aj_str(r, "source", "?"), aj_str(r, "event", "*"),
                  aj_get(r, "filter") && aj_get(r, "filter")->len ? " (filtered)" : "", aj_str(r, "agent", "the agent"),
                  !strcmp(aj_str(r, "sessions", "per_conversation"), "one_session") ? "continues one session" : "handles each conversation in its own session",
                  aj_str(r, "project", "?"));
    if (!aj_bool(r, "on", true)) aa_buf_puts(b, " (off)");
}
/* agents change only routes their own session tree created; people change any */
static bool route_ctl(aa_host *h, const aa_caller *c, const aj *r) {
    if (!c || !c->session_id) return true;
    const char *by = aj_str(r, "created_by_session", "");
    return *by && cmd_agent_controls(h, c, by);
}
CMD(c_route_create) {
    (void)c;
    const char *src = sarg(a, "source"), *ev = sarg(a, "event");
    if (!src || !ev) FAIL(E_INVALID, "source and event are required");
    if (!src_find(h, src)) FAIL(E_NOT_FOUND, "connect the source first");
    if (!sarg(a, "project")) FAIL(E_INVALID, "project (folder) is required");
    const char *ss = aj_str(a, "sessions", "per_conversation");
    if (strcmp(ss, "per_conversation") && strcmp(ss, "one_session")) FAIL(E_INVALID, "sessions must be per_conversation or one_session");
    char id[48]; aa_host_new_id(h, "rt", id);
    aj *r = aj_clone(a); aj_del(r, "_deadline");
    aj_set_str(r, "sessions", ss); if (!aj_get(r, "on")) aj_set_bool(r, "on", true);
    if (!aj_get(r, "mode")) aj_set_str(r, "mode", "ask"); /* event text can never raise this */
    aj_del(r, "max_mode"); stamp_cap(h, c, r); stamp_deny(h, c, r);
    aj_set_str(r, "created_by_session", c && c->session_id ? c->session_id : "");
    aj_set(r, "threads", aj_new(AJ_OBJ));
    if (aj_get(r, "grants")) { /* F084: outbound posting needs an explicit grant, given by a person */
        const aj *g = aj_get(r, "grants");
        if (!local_person(c)) { aj_free(r); FAIL(E_DENIED, "a person on this computer grants where a route may post"); }
        if (g->t != AJ_ARR || g->len > 20) { aj_free(r); FAIL(E_INVALID, "grants: up to 20 \"post:<target>\" entries"); }
        for (const aj *x = g->child; x; x = x->next) if (x->t != AJ_STR || strncmp(x->s, "post:", 5) || strlen(x->s) < 6 || strlen(x->s) > 300 || strchr(x->s, '*')) { aj_free(r); FAIL(E_INVALID, "a grant reads post:<channel or URL>, with no wildcards"); }
    }
    aa_buf b = {0}; route_sentence(r, &b); /* before the put: the store owns r afterwards */
    aa_host_put(h, AC_COLL_ROUTES, id, r);
    jw_kstr(w, "route_id", id); jw_kstr(w, "description", aa_buf_cstr(&b)); aa_buf_free(&b);
    return 0;
}
CMD(c_route_update) {
    (void)c;
    const char *id = sarg(a, "route_id");
    aj *r = id ? obj_copy(h, AC_COLL_ROUTES, id) : NULL; if (!r) FAIL(E_NOT_FOUND, "route not found");
    if (!route_ctl(h, c, r)) { aj_free(r); FAIL(E_NOT_FOUND, "route not found"); }
    if (!local_person(c) && (aj_get(r, "grants") || aj_get(a, "grants"))) { aj_free(r); FAIL(E_DENIED, "a route that may post is changed only by a person on this computer"); } /* F084 */
    if (aj_get(a, "grants")) {
        const aj *g = aj_get(a, "grants");
        if (g->t != AJ_ARR || g->len > 20) { aj_free(r); FAIL(E_INVALID, "grants: up to 20 \"post:<target>\" entries"); }
        for (const aj *x = g->child; x; x = x->next) if (x->t != AJ_STR || strncmp(x->s, "post:", 5) || strlen(x->s) < 6 || strlen(x->s) > 300 || strchr(x->s, '*')) { aj_free(r); FAIL(E_INVALID, "a grant reads post:<channel or URL>, with no wildcards"); }
    }
    for (const aj *x = a->child; x; x = x->next) if (strcmp(x->key, "route_id") && strcmp(x->key, "_deadline") && strcmp(x->key, "threads") && strcmp(x->key, "max_mode") && strcmp(x->key, "created_by_session")) aj_set(r, x->key, aj_clone(x));
    bool only_on = true; /* switching a route on or off is not a review of what it does */
    for (const aj *x = a->child; x; x = x->next) if (strcmp(x->key, "route_id") && strcmp(x->key, "_deadline") && strcmp(x->key, "on")) only_on = false;
    bool agent = c && c->session_id;
    if (agent || !only_on) stamp_cap(h, c, r); /* an agent's edit only ever lowers it; a person's real edit sets it */
    if (!agent && !only_on) aj_set_str(r, "created_by_session", ""); /* a person's edit makes it theirs */
    stamp_deny(h, c, r);
    aa_host_put(h, AC_COLL_ROUTES, id, r);
    aa_buf b = {0}; route_sentence(obj_get(h, AC_COLL_ROUTES, id), &b); jw_kstr(w, "description", aa_buf_cstr(&b)); aa_buf_free(&b);
    return 0;
}
CMD(c_routes_list) {
    (void)a; (void)c; (void)err;
    aa_coll *rs = aa_host_coll(h, AC_COLL_ROUTES);
    jw_key(w, "routes"); jw_arr(w);
    for (size_t i = 0; i < rs->n; i++) {
        aa_buf b = {0}; route_sentence(rs->o[i].v, &b);
        jw_obj(w); jw_kstr(w, "id", rs->o[i].id); jw_kstr(w, "description", aa_buf_cstr(&b)); jw_kbool(w, "on", aj_bool(rs->o[i].v, "on", true)); jw_end_obj(w);
        aa_buf_free(&b);
    }
    jw_end_arr(w);
    return 0;
}
CMD(c_route_delete) {
    const char *id = sarg(a, "route_id");
    if (!id || !obj_get(h, AC_COLL_ROUTES, id) || !route_ctl(h, c, obj_get(h, AC_COLL_ROUTES, id))) FAIL(E_NOT_FOUND, "route not found");
    if (!local_person(c) && aj_get(obj_get(h, AC_COLL_ROUTES, id), "grants")) FAIL(E_DENIED, "a route that may post is removed only by a person on this computer");
    aa_host_del(h, AC_COLL_ROUTES, id);
    jw_kbool(w, "deleted", true);
    return 0;
}
static void evlog_list(aa_host *h, aa_jw *w, const char *route, const char *source, const char *outcome, int limit) {
    aa_coll *el = aa_host_coll(h, AC_COLL_EVLOG);
    jw_arr(w);
    int k = 0;
    for (size_t i = el->n; i-- > 0 && k < limit;) {
        aj *e = el->o[i].v;
        if (route && strcmp(aj_str(e, "route", ""), route)) continue;
        if (source && strcmp(aj_str(e, "source", ""), source)) continue;
        if (outcome && strcmp(aj_str(e, "outcome", ""), outcome)) continue;
        jw_obj(w); jw_kstr(w, "log_id", el->o[i].id);
        for (aj *x = e->child; x; x = x->next) if (strcmp(x->key, "payload")) { jw_key(w, x->key); jw_value(w, x); }
        jw_end_obj(w); k++;
    }
    jw_end_arr(w);
}
CMD(c_route_runs) { (void)c; (void)err; int lim = AJ_INT(int, a, "limit", 10); if (lim > 50) lim = 50; if (lim < 1) lim = 1; jw_key(w, "runs"); evlog_list(h, w, sarg(a, "route_id"), NULL, NULL, lim); return 0; }
CMD(c_events_log) { (void)c; (void)err; int lim = AJ_INT(int, a, "limit", 30); if (lim < 1 || lim > 500) lim = 30; jw_key(w, "events"); evlog_list(h, w, NULL, sarg(a, "source"), sarg(a, "outcome"), lim); return 0; }

static bool filter_ok(const aj *filters, const aj *payload) {
    for (const aj *f = filters ? filters->child : NULL; f; f = f->next) {
        const aj *v = aj_get(payload, aj_str(f, "field", ""));
        const char *op = aj_str(f, "op", "eq"), *want = aj_str(f, "value", "");
        char have[512] = "";
        if (v && v->t == AJ_STR) snprintf(have, sizeof have, "%s", v->s); else if (v && v->t == AJ_NUM) snprintf(have, sizeof have, "%g", v->num); else if (v) snprintf(have, sizeof have, "%s", v->t == AJ_TRUE ? "true" : "false");
        bool ok = !strcmp(op, "eq") ? !strcmp(have, want) : !strcmp(op, "ne") ? strcmp(have, want) != 0 : !strcmp(op, "contains") ? strstr(have, want) != NULL : !strcmp(op, "exists") ? v != NULL : false;
        if (!ok) return false;
    }
    return true;
}
static bool event_match(const char *pat, const char *ev) {
    size_t n = strlen(pat);
    if (!strcmp(pat, "*")) return true;
    if (n && pat[n - 1] == '*') return !strncmp(pat, ev, n - 1);
    return !strcmp(pat, ev);
}
static void template(const char *t, const aj *p, const char *ev, aa_buf *o) {
    for (const char *x = t; *x; x++) {
        if (x[0] == '{' && x[1] == '{') {
            const char *e = strstr(x, "}}");
            if (e) { char key[32]; snprintf(key, sizeof key, "%.*s", (int)(e - x - 2), x + 2); aa_buf_puts(o, aj_str(p, key, "")); x = e + 1; continue; }
        }
        aa_buf_putc(o, *x);
    }
    if (!*t) aa_buf_printf(o, "Event %s:\n%s", ev, aj_str(p, "text", ""));
}
/* Routes an accepted event. External text is data: it only fills the prompt template. */
static void dispatch_event(aa_host *h, const char *log_id, aj *log) {
    aa_coll *rs = aa_host_coll(h, AC_COLL_ROUTES);
    const aj *payload = aj_get(log, "payload");
    const char *src = aj_str(log, "source", ""), *ev = aj_str(log, "event", "");
    int matched = 0;
    for (size_t i = 0; i < rs->n; i++) {
        aj *r = rs->o[i].v;
        aj *sv = src_find(h, aj_str(r, "source", ""));
        if (!aj_bool(r, "on", true) || !sv || strcmp(aj_str(sv, "name", ""), src) || !event_match(aj_str(r, "event", "*"), ev) || !filter_ok(aj_get(r, "filter"), payload)) continue;
        matched++;
        char rid[48]; snprintf(rid, sizeof rid, "%s", rs->o[i].id);
        aa_buf prompt = {0}; template(aj_str(r, "prompt", ""), payload, ev, &prompt);
        const char *conv = aj_str(log, "conversation", "");
        bool one = !strcmp(aj_str(r, "sessions", ""), "one_session");
        const char *key = one ? "_one" : *conv ? conv : log_id;
        aj *threads = aj_get(r, "threads");
        const char *existing = aj_str(threads, key, NULL);
        if (existing && strcmp(aj_str(obj_get(h, AC_COLL_SESSIONS, existing), "deny_tools", ""), aj_str(r, "deny_tools", ""))) existing = NULL; /* other tool limits: a new session */
        if (existing) { /* nor a session wider than the route allows (its mode within its cap), or for another folder or agent */
            const aj *es = obj_get(h, AC_COLL_SESSIONS, existing);
            int cap = aa_mode_parse(aj_str(r, "max_mode", "ask")), rm = aa_mode_parse(aj_str(r, "mode", "ask")), m = aa_mode_parse(aj_str(es, "mode", "ask"));
            if (cap < 0) cap = AM_ASK;
            if (rm < 0 || rm > cap) rm = cap;
            if (m < 0 || m > rm) existing = NULL;
            else {
                char rp[PATH_MAX]; if (!realpath(aj_str(r, "project", ""), rp)) snprintf(rp, sizeof rp, "%s", aj_str(r, "project", ""));
                bool same_folder = !strcmp(aj_str(es, "project", ""), rp) || !strcmp(aj_str(es, "cwd", ""), rp); /* a worktree session's project is its repository */
                if (!same_folder || (aj_get(r, "agent") && strcmp(aj_str(es, "agent", ""), aj_str(r, "agent", "")))) existing = NULL;
            }
        }
        char sid[48] = ""; aa_buf e2 = {0}; int rc;
        if (existing && obj_get(h, AC_COLL_SESSIONS, existing) && !aa_host_find_run(h, existing)) {
            snprintf(sid, sizeof sid, "%s", existing);
            aj *s2 = obj_copy(h, AC_COLL_SESSIONS, sid); aj_set_bool(s2, "resume_native", aj_get(s2, "native_id") != NULL); aa_host_put(h, AC_COLL_SESSIONS, sid, s2);
            rc = aa_host_start_run(h, sid, aa_buf_cstr(&prompt), &e2);
        } else if (existing && aa_host_find_run(h, existing)) {
            snprintf(sid, sizeof sid, "%s", existing);
            aj *s2 = obj_copy(h, AC_COLL_SESSIONS, sid); aj *q = aj_clone(aj_get(s2, "queue")); if (!q) q = aj_new(AJ_ARR);
            aj_push(q, aj_new_str(aa_buf_cstr(&prompt))); aj_set(s2, "queue", q); aa_host_put(h, AC_COLL_SESSIONS, sid, s2); rc = 0;
        } else {
            aj *oa = aj_new(AJ_OBJ);
            aj_set_str(oa, "cwd", aj_str(r, "project", "")); aj_set_str(oa, "prompt", aa_buf_cstr(&prompt));
            aj_set_str(oa, "mode", aj_str(r, "mode", "ask"));
            if (aj_get(r, "agent")) aj_set_str(oa, "agent", aj_str(r, "agent", ""));
            if (aj_get(r, "fixture_scenario")) aj_set_str(oa, "fixture_scenario", aj_str(r, "fixture_scenario", ""));
            set_deny_arr(oa, aj_str(r, "deny_tools", ""));
            char title[96]; snprintf(title, sizeof title, "%s: %.60s", src, aj_str(payload, "title", ev)); aj_set_str(oa, "title", title);
            clamp_mode(h, r, oa);
            aa_caller sys = { .kind = "route", .client_id = rid, .principal = "router" };
            rc = cmd_open_session(h, &sys, oa, sid, &e2);
            aj_free(oa);
            if (!rc) { aj *sx = obj_copy(h, AC_COLL_SESSIONS, sid); if (sx) { aj_set_str(sx, "route", rid); aa_host_put(h, AC_COLL_SESSIONS, sid, sx); } }
            if (!rc) { aj *r2 = obj_copy(h, AC_COLL_ROUTES, rid); aj *t2 = aj_get(r2, "threads"); if (!t2) { aj_set(r2, "threads", aj_new(AJ_OBJ)); t2 = aj_get(r2, "threads"); } aj_set_str(t2, key, sid); aa_host_put(h, AC_COLL_ROUTES, rid, r2); }
        }
        aj_set_str(log, "route", rid); aj_set_str(log, "session", sid);
        aj_set_str(log, "outcome", rc ? "failed" : "started"); if (rc) aj_set_str(log, "error", aa_buf_cstr(&e2));
        aa_buf_free(&prompt); aa_buf_free(&e2);
    }
    if (!matched) aj_set_str(log, "outcome", "no matching route");
}
CMD(c_events_ingest) {
    (void)c;
    const char *src = sarg(a, "source"), *ev = sarg(a, "event"), *delivery = sarg(a, "delivery_id");
    aj *sv = src ? src_find(h, src) : NULL;
    if (!sv) FAIL(E_NOT_FOUND, "unknown source");
    if (!ev) FAIL(E_INVALID, "event is required");
    int64_t now = aa_host_now(h);
    /* authenticated webhooks: HMAC-SHA256 over "<timestamp>.<body>", 5-minute window */
    const char *senv = aj_str(sv, "secret_env", "");
    if (*senv) {
        const char *secret = getenv(senv);
        const char *sig = aj_str(a, "signature", ""), *body = aj_str(a, "body", "");
        double ts = aj_num(a, "timestamp_ms", 0);
        if (!secret) FAIL(E_UNAVAILABLE, "source secret is not configured on this host");
        if (ts < (double)(now - 300000) || ts > (double)(now + 300000)) FAIL(E_DENIED, "event rejected: timestamp outside the 5-minute window");
        aa_buf msg = {0}; aa_buf_printf(&msg, "%lld.%s", (long long)ts, body);
        char mac[65]; aa_hmac_sha256_hex(secret, strlen(secret), msg.p, msg.n, mac); aa_buf_free(&msg);
        if (!aa_ct_equal(mac, sig)) FAIL(E_DENIED, "event rejected: bad signature");
    }
    aj *signed_payload = NULL;
    if (*senv) { /* the signature covers body: that, not a separately sent payload, is the event */
        const char *e2; signed_payload = aj_parse(aj_str(a, "body", ""), strlen(aj_str(a, "body", "")), &e2);
        if (!signed_payload || signed_payload->t != AJ_OBJ) { aj_free(signed_payload); FAIL(E_INVALID, "a signed event's body must be a JSON object"); }
    }
    const aj *payload_in = signed_payload ? signed_payload : aj_get(a, "payload");
    aj *scoped = NULL;
    if (scoped_kind(aj_str(sv, "kind", ""))) { /* F084: only what the scopes name is kept or routed */
        scoped = scope_filter(sv, payload_in);
        if (!scoped) { aj_free(signed_payload); jw_kstr(w, "outcome", "outside the source's scopes; dropped without being stored"); return 0; }
        payload_in = scoped;
    }
    char lid[48];
    if (delivery) {
        char d[48]; snprintf(d, sizeof d, "dl_%.40s", delivery);
        for (char *p = d; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) *p = '_';
        if (obj_get(h, AC_COLL_EVLOG, d)) { aj_free(scoped); aj_free(signed_payload); jw_kbool(w, "duplicate", true); jw_kstr(w, "log_id", d); return 0; } /* duplicates collapse */
        snprintf(lid, sizeof lid, "%s", d);
    } else aa_host_new_id(h, "ev", lid);
    aj *log = aj_new(AJ_OBJ);
    aj_set_str(log, "source", aj_str(sv, "name", "")); aj_set_str(log, "event", ev); aj_set_num(log, "ts", (double)now);
    aj_set_str(log, "conversation", aj_str(a, "conversation", ""));
    aj_set(log, "payload", payload_in ? aj_clone(payload_in) : aj_new(AJ_OBJ)); aj_free(scoped); aj_free(signed_payload);
    dispatch_event(h, lid, log);
    jw_kstr(w, "log_id", lid); jw_kstr(w, "outcome", aj_str(log, "outcome", "")); jw_kstr(w, "session", aj_str(log, "session", ""));
    aa_host_put(h, AC_COLL_EVLOG, lid, log);
    return 0;
}
CMD(c_events_replay) {
    (void)c;
    const char *id = sarg(a, "log_id");
    aj *old = id ? obj_get(h, AC_COLL_EVLOG, id) : NULL; if (!old) FAIL(E_NOT_FOUND, "event not found");
    char lid[48]; aa_host_new_id(h, "ev", lid); /* new run id; replies are never re-sent automatically */
    aj *log = aj_new(AJ_OBJ);
    aj_set_str(log, "source", aj_str(old, "source", "")); aj_set_str(log, "event", aj_str(old, "event", ""));
    aj_set_str(log, "conversation", aj_str(old, "conversation", "")); aj_set_num(log, "ts", (double)aa_host_now(h));
    aj_set(log, "payload", aj_clone(aj_get(old, "payload"))); aj_set_str(log, "replay_of", id);
    dispatch_event(h, lid, log);
    jw_kstr(w, "log_id", lid); jw_kstr(w, "outcome", aj_str(log, "outcome", ""));
    aa_host_put(h, AC_COLL_EVLOG, lid, log);
    return 0;
}
CMD(c_events_reply) {
    const char *text = sarg(a, "text");
    if (!text) FAIL(E_INVALID, "text is required");
    const char *kind = aj_str(a, "action_kind", "webhook_post");
    const char *sid = cmd_caller_session(c, a, "thread_id");
    if (c && c->session_id) { /* an agent replies for itself or a session it controls, never for a name it made up */
        if (!sid || !obj_get(h, AC_COLL_SESSIONS, sid)) FAIL(E_NOT_FOUND, "session not found");
        if (strcmp(sid, c->session_id) && !cmd_agent_controls(h, c, sid)) FAIL(E_DENIED, "an agent replies only for sessions it controls");
    }
    { const aj *ss = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL; const char *rid = aj_str(ss, "route", "");
      if (c && c->session_id && !*rid) { const aj *me = obj_get(h, AC_COLL_SESSIONS, c->session_id); rid = aj_str(me, "route", ""); } /* the caller's own route binds it too */
      if (*rid) { /* F084: a routed session posts only where its route was granted */
          const aj *rt = obj_get(h, AC_COLL_ROUTES, rid); char want[320]; snprintf(want, sizeof want, "post:%s", aj_str(a, "channel_or_url", ""));
          bool granted = false; for (const aj *x = rt && aj_get(rt, "grants") ? aj_get(rt, "grants")->child : NULL; x; x = x->next) if (!strcmp(x->s, want)) granted = true;
          if (!granted) FAIL(E_DENIED, "this route has no grant to post to %s; a person adds it to the route", aj_str(a, "channel_or_url", "(nowhere)"));
      } }
    char did[48]; aa_host_new_id(h, "rep", did);
    aj *d = aj_new(AJ_OBJ);
    aj_set_str(d, "kind", "reply"); aj_set_str(d, "session", sid ? sid : ""); aj_set_str(d, "op", kind);
    aj_set_str(d, "detail", aj_str(a, "target_label", aj_str(a, "channel_or_url", ""))); aj_set_str(d, "text", text);
    aj_set_str(d, "channel_or_url", aj_str(a, "channel_or_url", "")); aj_set_str(d, "thread_ref", aj_str(a, "thread_ts_or_ref", ""));
    aj_set_str(d, "source_name", aj_str(a, "source_name", ""));
    aj_set_str(d, "state", "pending"); aj_set_num(d, "revision", 1); aj_set_num(d, "created", (double)aa_host_now(h));
    aj_set_num(d, "expires", (double)(aa_host_now(h) + AA_DEFAULT_DECISION_TTL_MS));
    aa_host_put(h, AC_COLL_DECISIONS, did, d);
    jw_kstr(w, "decision_id", did);
    jw_kstr(w, "status", "waiting for your OK");
    jw_kstr(w, "delivery", "outbound posting needs a configured connector on this host; none is configured, so an approved reply is recorded but not sent");
    return 0;
}

/* ---------------- tasks (SDK) ---------------- */
static const char *const STATUSES[] = { "backlog", "todo", "in_progress", "in_review", "done", "cancelled", NULL };
static bool status_ok(const char *s) { for (int i = 0; STATUSES[i]; i++) if (!strcmp(STATUSES[i], s)) return true; return false; }
static aj *task_vis(aa_host *h, const aa_caller *c, const char *id) { aj *t = id ? obj_get(h, AC_COLL_TASKS, id) : NULL; return t && !strcmp(aj_str(t, "org", ""), c && c->org ? c->org : "") ? t : NULL; }
static void task_out(aa_jw *w, const char *id, const aj *t) { jw_obj(w); jw_kstr(w, "id", id); for (aj *x = t->child; x; x = x->next) { jw_key(w, x->key); jw_value(w, x); } jw_end_obj(w); }
CMD(c_task_statuses) { (void)h; (void)c; (void)a; (void)err; jw_key(w, "statuses"); jw_arr(w); for (int i = 0; STATUSES[i]; i++) jw_str(w, STATUSES[i]); jw_end_arr(w); return 0; }
CMD(c_tasks_create) {
    const char *title = sarg(a, "title");
    if (!title) FAIL(E_INVALID, "title is required");
    const char *st = aj_str(a, "status", "todo");
    if (!status_ok(st)) FAIL(E_INVALID, "unknown status");
    /* repeated open finds existing work: same external ref -> same task */
    const char *ext = sarg(a, "external_ref");
    aa_coll *ts = aa_host_coll(h, AC_COLL_TASKS);
    for (size_t i = 0; ext && i < ts->n; i++) if (!strcmp(aj_str(ts->o[i].v, "external_ref", ""), ext) && task_vis(h, c, ts->o[i].id)) { jw_kbool(w, "existing", true); jw_key(w, "task"); task_out(w, ts->o[i].id, ts->o[i].v); return 0; }
    char id[48]; aa_host_new_id(h, "t", id);
    aj *t = aj_new(AJ_OBJ);
    aj_set_str(t, "title", title); aj_set_str(t, "description", aj_str(a, "description", "")); aj_set_str(t, "status", st);
    aj_set_num(t, "priority", aj_num(a, "priority", 0)); aj_set_str(t, "assignee", aj_str(a, "assignee", ""));
    if (ext) aj_set_str(t, "external_ref", ext);
    if (aj_get(a, "labels")) aj_set(t, "labels", aj_clone(aj_get(a, "labels")));
    aj_set_str(t, "org", c && c->org ? c->org : ""); aj_set_num(t, "created", (double)aa_host_now(h));
    aa_host_put(h, AC_COLL_TASKS, id, t);
    if (aj_bool(a, "start", false) && sarg(a, "cwd")) {
        aj *oa = aj_new(AJ_OBJ); aa_buf p = {0};
        aa_buf_printf(&p, "Task: %s\n\n%s", title, aj_str(a, "description", ""));
        aj_set_str(oa, "cwd", sarg(a, "cwd")); aj_set_str(oa, "prompt", aa_buf_cstr(&p)); aj_set_str(oa, "title", title);
        aj_set_bool(oa, "worktree", aj_bool(a, "worktree", false));
        if (sarg(a, "agent")) aj_set_str(oa, "agent", sarg(a, "agent"));
        if (sarg(a, "fixture_scenario")) aj_set_str(oa, "fixture_scenario", sarg(a, "fixture_scenario"));
        char sid[48]; aa_buf e2 = {0};
        if (!cmd_open_session(h, c, oa, sid, &e2)) { aj *t2 = obj_copy(h, AC_COLL_TASKS, id); aj_set_str(t2, "session", sid); aj_set_str(t2, "status", "in_progress"); aa_host_put(h, AC_COLL_TASKS, id, t2); }
        else jw_kstr(w, "start_error", aa_buf_cstr(&e2));
        aj_free(oa); aa_buf_free(&p); aa_buf_free(&e2);
    }
    jw_key(w, "task"); task_out(w, id, obj_get(h, AC_COLL_TASKS, id));
    return 0;
}
CMD(c_tasks_list) {
    (void)err;
    const char *st = sarg(a, "status");
    aa_coll *ts = aa_host_coll(h, AC_COLL_TASKS);
    jw_key(w, "tasks"); jw_arr(w);
    for (size_t i = ts->n; i-- > 0;) { if (!task_vis(h, c, ts->o[i].id)) continue; if (st && strcmp(aj_str(ts->o[i].v, "status", ""), st)) continue; task_out(w, ts->o[i].id, ts->o[i].v); }
    jw_end_arr(w);
    return 0;
}
CMD(c_tasks_retrieve) { aj *t = task_vis(h, c, sarg(a, "task_id")); if (!t) FAIL(E_NOT_FOUND, "task not found"); jw_key(w, "task"); task_out(w, sarg(a, "task_id"), t); return 0; }
CMD(c_tasks_update) {
    const char *id = sarg(a, "task_id");
    aj *t0 = task_vis(h, c, id); if (!t0) FAIL(E_NOT_FOUND, "task not found");
    if (sarg(a, "status") && !status_ok(sarg(a, "status"))) FAIL(E_INVALID, "unknown status");
    aj *t = aj_clone(t0);
    static const char *const f[] = { "title", "description", "status", "assignee", NULL };
    for (int i = 0; f[i]; i++) if (aj_get(a, f[i])) aj_set_str(t, f[i], aj_str(a, f[i], ""));
    if (aj_get(a, "priority")) aj_set_num(t, "priority", aj_num(a, "priority", 0));
    if (aj_get(a, "labels")) aj_set(t, "labels", aj_clone(aj_get(a, "labels")));
    aa_host_put(h, AC_COLL_TASKS, id, t);
    jw_key(w, "task"); task_out(w, id, obj_get(h, AC_COLL_TASKS, id));
    return 0;
}
CMD(c_tasks_delete) { const char *id = sarg(a, "task_id"); if (!task_vis(h, c, id)) FAIL(E_NOT_FOUND, "task not found"); aa_host_del(h, AC_COLL_TASKS, id); jw_kbool(w, "deleted", true); return 0; }

/* ---------------- workspaces: isolated checkouts without a running agent ---------------- */
CMD(c_workspaces_list) {
    (void)a; (void)err;
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    jw_key(w, "workspaces"); jw_arr(w);
    for (size_t i = 0; i < ss->n; i++) {
        aj *s = ss->o[i].v;
        if (!cmd_visible(h, c, s) || !aj_bool(s, "worktree_managed", false) || aj_bool(s, "worktree_removed", false)) continue;
        jw_obj(w); jw_kstr(w, "id", ss->o[i].id); jw_kstr(w, "name", aj_str(s, "title", "")); jw_kstr(w, "path", aj_str(s, "worktree", ""));
        jw_kstr(w, "branch", aj_str(s, "branch", "")); jw_kstr(w, "project", aj_str(s, "project", "")); jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}
CMD(c_workspaces_create) {
    aj *b = aj_clone(a); aj_set_str(b, "kind", "workspace"); aj_set_bool(b, "worktree", true); aj_del(b, "prompt");
    if (sarg(a, "name")) aj_set_str(b, "title", sarg(a, "name"));
    char sid[48]; int r = cmd_open_session(h, c, b, sid, err); aj_free(b);
    if (r) return r;
    aj *s = obj_get(h, AC_COLL_SESSIONS, sid);
    jw_key(w, "workspace"); jw_obj(w); jw_kstr(w, "id", sid); jw_kstr(w, "path", aj_str(s, "worktree", "")); jw_kstr(w, "branch", aj_str(s, "branch", "")); jw_end_obj(w);
    return 0;
}
CMD(c_workspaces_update) {
    aj *b = aj_new(AJ_OBJ); aj_set_str(b, "session_id", aj_str(a, "workspace_id", ""));
    if (sarg(a, "name")) aj_set_str(b, "title", sarg(a, "name"));
    if (aj_get(a, "archived")) aj_set_bool(b, "archived", aj_bool(a, "archived", false));
    int r = c_session_update(h, c, b, w, err); aj_free(b); return r;
}
CMD(c_workspaces_delete) {
    const char *id = sarg(a, "workspace_id");
    aj *s = id ? obj_get(h, AC_COLL_SESSIONS, id) : NULL;
    if (!s || !cmd_visible(h, c, s) || !aj_bool(s, "worktree_managed", false)) FAIL(E_NOT_FOUND, "workspace not found");
    if (aa_host_find_run(h, id)) FAIL(E_CONFLICT, "a job is running in this workspace");
    aa_buf why = {0};
    int r = aa_git_worktree_remove(aj_str(s, "repo_root", ""), aj_str(s, "worktree", ""), aj_bool(a, "force", false), &why);
    if (r) { aa_buf_printf(err, "%s", aa_buf_cstr(&why)); aa_buf_free(&why); return r == 1 ? E_CONFLICT : E_INTERNAL; }
    aa_buf_free(&why);
    aj *s2 = aj_clone(s); aj_set_bool(s2, "worktree_removed", true); aj_set_bool(s2, "archived", true); aa_host_put(h, AC_COLL_SESSIONS, id, s2);
    jw_kbool(w, "deleted", true);
    return 0;
}
CMD(c_org_members) {
    (void)a; (void)err;
    aa_coll *o = aa_host_coll(h, AC_COLL_ORG);
    jw_key(w, "members"); jw_arr(w);
    int k = 0;
    for (size_t i = 0; i < o->n; i++) if (!strcmp(aj_str(o->o[i].v, "org", ""), c && c->org ? c->org : "")) { jw_obj(w); jw_kstr(w, "id", o->o[i].id); for (aj *x = o->o[i].v->child; x; x = x->next) { jw_key(w, x->key); jw_value(w, x); } jw_end_obj(w); k++; }
    if (!k) { jw_obj(w); jw_kstr(w, "id", c && c->principal ? c->principal : "local-user"); jw_kstr(w, "role", "owner"); jw_end_obj(w); }
    jw_end_arr(w);
    return 0;
}

/* ---------------- periodic maintenance ---------------- */
static aa_host *armed_for;
void aa_cmd_tick(aa_host *h, int64_t now);
void aa_cmd_tick(aa_host *h, int64_t now) {
    if (armed_for != h) { armed_for = h; catch_up(h); }
    cmd_triggers_tick(h, now);
    cmd_coord_tick(h, now);
    cmd_discover_tick(h, now);
    { /* F037 terminal retention from settings, once every 10 s (and on the first tick) */
        static int64_t tnext; static aa_host *th;
        if (th != h) { th = h; tnext = 0; }
        if (now >= tnext) {
            tnext = now + 10000; char v[32];
            aa_host_term_set_keep(h, (uint64_t)strtol(cmd_setting(h, NULL, "terminal.retention_mb", v, sizeof v), NULL, 10) << 20);
            long days = strtol(cmd_setting(h, NULL, "terminal.retention_days", v, sizeof v), NULL, 10);
            if (days > 0) { aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS); for (size_t i = 0; i < ss->n; i++) aa_host_term_expire(h, ss->o[i].id, (int64_t)days * 86400, (int64_t)time(NULL)); }
        }
    }
    cmd_jobs_tick(h);
    /* expire pending decisions: default deny after one hour (F020) */
    aa_coll *ds = aa_host_coll(h, AC_COLL_DECISIONS);
    for (size_t i = 0; i < ds->n; i++) {
        aj *d = ds->o[i].v;
        if (strcmp(aj_str(d, "state", ""), "pending") || !aj_get(d, "expires") || now < AJ_INT(int64_t, d, "expires", 0)) continue;
        char id[48], sid[48], req[64]; snprintf(id, sizeof id, "%s", ds->o[i].id); snprintf(sid, sizeof sid, "%s", aj_str(d, "session", "")); snprintf(req, sizeof req, "%s", aj_str(d, "agent_req", ""));
        bool question = !strcmp(aj_str(d, "kind", ""), "question");
        aj *d2 = aj_clone(d); aj_set_str(d2, "state", "expired"); aj_set_str(d2, "reason", "timed out: denied"); aj_set_num(d2, "revision", aj_num(d2, "revision", 1) + 1);
        aa_host_put(h, AC_COLL_DECISIONS, id, d2);
        if (!question) aa_host_send_input(h, sid, "permission_response", req, false, "timed out after one hour");
        aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "decision"); aj_set_str(ev, "decision", id); aj_set_str(ev, "outcome", "expired"); aa_host_event(h, sid, ev);
        aa_host_transition(h, sid, AA_EV_TIMEOUT);
    }
    /* tagged/child sessions report their answer back to the parent chat once */
    aa_coll *ss = aa_host_coll(h, AC_COLL_SESSIONS);
    for (size_t i = 0; i < ss->n; i++) {
        aj *s = ss->o[i].v;
        if (!aj_bool(s, "report_to_parent", false) || aj_num(s, "reported_attempt", 0) >= aj_num(s, "attempt", 0)) continue;
        int st = aa_state_parse(aj_str(s, "state", ""));
        if (st < 0 || !aa_state_terminal((aa_state)st) || aa_host_find_run(h, ss->o[i].id)) continue;
        char sid[48], parent[48]; snprintf(sid, sizeof sid, "%s", ss->o[i].id); snprintf(parent, sizeof parent, "%s", aj_str(s, "parent", ""));
        aj *ev = aj_new(AJ_OBJ); aj_set_str(ev, "k", "child_result"); aj_set_str(ev, "child", sid); aj_set_str(ev, "agent", aj_str(s, "agent", ""));
        aj_set_str(ev, "state", aj_str(s, "state", "")); aj_set_str(ev, "t", aj_str(s, "last_result", ""));
        aj *s2 = aj_clone(s); aj_set_num(s2, "reported_attempt", aj_num(s, "attempt", 0)); aa_host_put(h, AC_COLL_SESSIONS, sid, s2);
        if (*parent) aa_host_event(h, parent, ev); else aj_free(ev);
    }
}
/* the server loop performs the actual stop after replying; agents may not stop the host */
CMD(c_host_stop) {
    if (c && c->session_id) FAIL(E_DENIED, "an agent session cannot stop the host");
    jw_kbool(w, "stopping", true);
    return 0;
}
/* Long-poll for UIs: returns at once if anything committed after `after`, else waits (deferred
 * reply in the server loop). No client needs a periodic timer. */
CMD(c_changes_wait) {
    (void)c; (void)err;
    int64_t seq = aa_host_seq(h), after = AJ_INT(int64_t, a, "after", -1);
    if (after >= 0 && seq <= after && aj_num(a, "_deadline", 0) > (double)aa_host_now(h)) return AA_RC_PENDING;
    jw_kint(w, "seq", seq);
    return 0;
}

/* Device management is local-only: a paired device can neither mint codes nor list or revoke others. */
static bool local_kind(const aa_caller *c) { return c && c->kind && (!strcmp(c->kind, "cli") || !strcmp(c->kind, "ui") || !strcmp(c->kind, "sdk")); }
CMD(c_device_pair_code) {
    if (!local_kind(c)) FAIL(E_DENIED, "pairing codes are made on the host computer");
    const char *sc = aj_str(a, "scopes", "read,respond,work");
    if (!aa_remote_scopes_valid(sc)) FAIL(E_INVALID, "scopes is a comma list of read, respond and work");
    char code[16]; aa_remote_new_code(h, aj_str(a, "name", ""), sc, code);
    jw_kstr(w, "code", code); jw_kint(w, "expires_in_ms", 600000); jw_kstr(w, "scopes", sc);
    const char *ad = aa_remote_addr();
    if (*ad) {
        char u[200]; snprintf(u, sizeof u, "http://%s/", ad); jw_kstr(w, "url", u);
        snprintf(u, sizeof u, "aerai://pair?h=%s&c=%s", ad, code); jw_kstr(w, "pair_link", u); /* shown as a QR code */
    }
    return 0;
}
CMD(c_device_list) {
    (void)a;
    if (!local_kind(c)) FAIL(E_DENIED, "devices are listed on the host computer");
    aa_coll *ds = aa_host_coll(h, AC_COLL_DEVICES);
    jw_key(w, "devices"); jw_arr(w);
    for (size_t i = 0; i < ds->n; i++) {
        jw_obj(w); jw_kstr(w, "id", ds->o[i].id); jw_kstr(w, "name", aj_str(ds->o[i].v, "name", ""));
        jw_kstr(w, "scopes", aj_str(ds->o[i].v, "scopes", "")); jw_kint(w, "created", AJ_INT(long long, ds->o[i].v, "created", 0)); jw_end_obj(w);
    }
    jw_end_arr(w);
    return 0;
}
CMD(c_device_revoke) {
    if (!local_kind(c)) FAIL(E_DENIED, "devices are revoked on the host computer");
    const char *id = aj_str(a, "device_id", "");
    if (!obj_get(h, AC_COLL_DEVICES, id)) FAIL(E_NOT_FOUND, "no device '%s'", id);
    if (aa_host_del(h, AC_COLL_DEVICES, id)) FAIL(E_INTERNAL, "could not remove the device");
    jw_kstr(w, "revoked", id);
    return 0;
}

/* F003 drafts: the person's unsent text per scope (a session id, or "new"), kept in the store so
 * a restart restores it. Agents have no access. */
/* key draft:<org>:<scope>; a session scope must be a session the caller can see */
static int draft_key(aa_host *h, const aa_caller *c, const char *sc, char *id, size_t n, aa_buf *err) {
    if (strcmp(sc, "new") && strcmp(sc, "ui-collapsed") && strcmp(sc, "ui-binds")) { aj *s = obj_get(h, AC_COLL_SESSIONS, sc); if (!s || !cmd_visible(h, c, s)) { aa_buf_puts(err, "session not found"); return E_NOT_FOUND; } }
    snprintf(id, n, "draft:%s:%s", c && c->org ? c->org : "", sc);
    return 0;
}
static bool draft_scope_ok(const char *s) { if (!s || !*s || strlen(s) > 47) return false; for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-') return false; return true; }
CMD(c_draft_set) {
    if (c && c->session_id) FAIL(E_DENIED, "drafts belong to people");
    const char *sc = sarg(a, "scope"), *t = aj_str(a, "text", "");
    if (!draft_scope_ok(sc)) FAIL(E_INVALID, "bad scope");
    if (strlen(t) > 16384) FAIL(E_INVALID, "a draft is at most 16 KB");
    char id[160]; int rk = draft_key(h, c, sc, id, sizeof id, err); if (rk) return rk;
    if (!*t) { if (obj_get(h, AC_COLL_SETTINGS, id)) aa_host_del(h, AC_COLL_SETTINGS, id); jw_kbool(w, "cleared", true); return 0; }
    if (!strcmp(aj_str(obj_get(h, AC_COLL_SETTINGS, id), "text", "\x01"), t)) { jw_kbool(w, "unchanged", true); return 0; }
    aj *v = aj_new(AJ_OBJ); aj_set_str(v, "text", t); aj_set_num(v, "ts", (double)aa_host_now(h));
    aa_host_put(h, AC_COLL_SETTINGS, id, v);
    jw_kbool(w, "saved", true);
    return 0;
}
CMD(c_draft_get) {
    if (c && c->session_id) FAIL(E_DENIED, "drafts belong to people");
    const char *sc = sarg(a, "scope");
    if (!draft_scope_ok(sc)) FAIL(E_INVALID, "bad scope");
    char id[160]; int rk = draft_key(h, c, sc, id, sizeof id, err); if (rk) return rk;
    jw_kstr(w, "text", aj_str(obj_get(h, AC_COLL_SETTINGS, id), "text", ""));
    return 0;
}

/* F026 push-to-talk (a dictation left open over 10 minutes is abandoned; a new one replaces it). The client captures audio and recognises it (on the device by default); the
 * host keeps the dictation's state: the exact prior draft and cursor, the live preview, who holds
 * the microphone, and whether any recognition leaves the machine. Cancel puts the prior text back
 * byte for byte and releases the microphone; nothing here is needed to type. */
static int dict_load(aa_host *h, const aa_caller *c, const aj *a, char did[200], char drid[160], aa_buf *err) {
    if (c && c->session_id) { aa_buf_puts(err, "dictation belongs to people"); return E_DENIED; }
    const char *sc = sarg(a, "scope"); if (!draft_scope_ok(sc)) { aa_buf_puts(err, "bad scope"); return E_INVALID; }
    int rk = draft_key(h, c, sc, drid, 160, err); if (rk) return rk;
    snprintf(did, 200, "dict:%s", drid);
    return 0;
}
static void dict_preview(const aj *d, const char *heard, aa_buf *out) {
    const char *prior = aj_str(d, "prior", ""); size_t cur = (size_t)aj_num(d, "cursor", 0), pl = strlen(prior);
    if (cur > pl) cur = pl;
    while (cur && cur < pl && ((unsigned char)prior[cur] & 0xC0) == 0x80) cur--; /* never split a UTF-8 sequence */
    aa_buf_put(out, prior, cur); aa_buf_puts(out, heard ? heard : ""); aa_buf_put(out, prior + cur, pl - cur);
}
CMD(c_dictation_begin) {
    char did[200], drid[160]; int r = dict_load(h, c, a, did, drid, err); if (r) return r;
    const aj *cur = obj_get(h, AC_COLL_SETTINGS, did);
    if (cur && aj_bool(cur, "mic", false) && aa_host_now(h) - (int64_t)aj_num(cur, "started", 0) < 10 * 60000) FAIL(E_CONFLICT, "dictation is already running here (from %s); accept or cancel it first", aj_str(cur, "client", "another client"));
    const char *eng = aj_str(a, "engine", "local");
    if (strcmp(eng, "local") && strcmp(eng, "external")) FAIL(E_INVALID, "engine is local or external");
    if (!strcmp(eng, "external") && !aj_bool(a, "allow_external", false))
        FAIL(E_DENIED, "external recognition sends your audio to the recogniser's provider; pass allow_external after showing that to the person, or use the local engine");
    const char *prior = aj_str(obj_get(h, AC_COLL_SETTINGS, drid), "text", "");
    aj *d = aj_new(AJ_OBJ); aj_set_str(d, "prior", prior); aj_set_num(d, "cursor", aj_numr(a, "cursor", (double)strlen(prior), 0, (double)strlen(prior)));
    aj_set_str(d, "engine", eng); aj_set_bool(d, "mic", true); aj_set_str(d, "client", c && c->client_id ? c->client_id : "client"); aj_set_num(d, "started", (double)aa_host_now(h));
    aa_host_put(h, AC_COLL_SETTINGS, did, d);
    jw_kbool(w, "listening", true); jw_kstr(w, "engine", eng);
    jw_kstr(w, "processing", !strcmp(eng, "local") ? "on this device; no audio leaves it" : "audio goes to the external recogniser the person allowed");
    return 0;
}
CMD(c_dictation_partial) {
    char did[200], drid[160]; int r = dict_load(h, c, a, did, drid, err); if (r) return r;
    const aj *d = obj_get(h, AC_COLL_SETTINGS, did); if (!d || !aj_bool(d, "mic", false)) FAIL(E_CONFLICT, "no dictation is running");
    if (strlen(aj_str(a, "text", "")) > 16384) FAIL(E_INVALID, "too long");
    aa_buf pv = {0}; dict_preview(d, aj_str(a, "text", ""), &pv);
    jw_kstr(w, "preview", aa_buf_cstr(&pv)); aa_buf_free(&pv);
    return 0;
}
CMD(c_dictation_finish) { /* accept: true puts the preview in the draft; false (cancel) restores the prior text exactly */
    char did[200], drid[160]; int r = dict_load(h, c, a, did, drid, err); if (r) return r;
    const aj *d0 = obj_get(h, AC_COLL_SETTINGS, did); if (!d0 || !aj_bool(d0, "mic", false)) FAIL(E_CONFLICT, "no dictation is running");
    aj *d = aj_clone(d0); bool accept = aj_bool(a, "accept", false);
    aa_buf t = {0};
    if (accept) dict_preview(d, aj_str(a, "text", ""), &t); else aa_buf_puts(&t, aj_str(d, "prior", ""));
    if (t.n > 16384) { aa_buf_free(&t); aj_free(d); FAIL(E_INVALID, "a draft is at most 16 KB"); }
    if (t.n) { aj *v = aj_new(AJ_OBJ); aj_set_str(v, "text", aa_buf_cstr(&t)); aj_set_num(v, "ts", (double)aa_host_now(h)); aa_host_put(h, AC_COLL_SETTINGS, drid, v); }
    else if (obj_get(h, AC_COLL_SETTINGS, drid)) aa_host_del(h, AC_COLL_SETTINGS, drid);
    aa_host_del(h, AC_COLL_SETTINGS, did); aj_free(d); /* the microphone is released */
    jw_kstr(w, "text", aa_buf_cstr(&t)); jw_kbool(w, "microphone_released", true); aa_buf_free(&t);
    return 0;
}
CMD(c_dictation_status) {
    char did[200], drid[160]; int r = dict_load(h, c, a, did, drid, err); if (r) return r;
    const aj *d = obj_get(h, AC_COLL_SETTINGS, did);
    jw_kbool(w, "microphone_held", d && aj_bool(d, "mic", false)); if (d) jw_kstr(w, "engine", aj_str(d, "engine", ""));
    return 0;
}
