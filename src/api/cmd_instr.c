/* F029: where an agent's instructions, hooks, MCP servers and skills come from, and which are on.
 * Instruction files are plain text every listed agent reads. Repository hooks, MCP servers and
 * settings can run programs, so aer starts Claude with user settings only (--setting-sources user,
 * --strict-mcp-config) until a person at the host trusts that project's agent config. aer never
 * installs skills or runs hooks when a project is opened. */
#include "cmd_int.h"
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include "platform/digest.h"

typedef struct { const char *path, *kind, *agents; bool runs_code; } src_t;
static const src_t SRC[] = {
    { "AGENTS.md", "instructions", "codex, opencode, amp, cursor", false },
    { "CLAUDE.md", "instructions", "claude", false },
    { "CLAUDE.local.md", "instructions", "claude", false },
    { ".claude/CLAUDE.md", "instructions", "claude", false },
    { "GEMINI.md", "instructions", "gemini", false },
    { ".github/copilot-instructions.md", "instructions", "copilot", false },
    { ".cursorrules", "instructions", "cursor", false },
    { ".cursor/rules", "instructions", "cursor", false },
    { ".claude/settings.json", "settings and hooks", "claude", true },
    { ".claude/settings.local.json", "settings and hooks", "claude", true },
    { ".mcp.json", "MCP servers", "claude", true },
    { ".claude/commands", "slash commands", "claude", false },
    { ".claude/agents", "subagents", "claude", false },
    { ".claude/skills", "skills", "claude", true },
    { ".codex/config.toml", "settings", "codex", true },
};
static int count_entries(const char *dir) { DIR *d = opendir(dir); if (!d) return 0; int n = 0; struct dirent *e; while ((e = readdir(d))) if (e->d_name[0] != '.') n++; closedir(d); return n; }

/* hash of everything in a folder that can run code when Claude starts there: settings/hooks, MCP
 * servers, skills (paths and contents, sorted). Trust binds to it, so an edit needs a new review. */
static int cmp_str(const void *x, const void *y) { return strcmp(*(char *const *)x, *(char *const *)y); }
static void walk(const char *base, const char *rel, char ***v, size_t *n, size_t *cap, int depth) {
    if (depth > 6 || *n >= 2000) return;
    char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", base, rel);
    struct stat st; if (lstat(full, &st)) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(full); if (!d) return; struct dirent *e;
        while ((e = readdir(d))) { if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; char r2[PATH_MAX]; snprintf(r2, sizeof r2, "%s/%s", rel, e->d_name); walk(base, r2, v, n, cap, depth + 1); }
        closedir(d); return;
    }
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 32; char **nv = realloc(*v, *cap * sizeof **v); if (!nv) return; *v = nv; }
    (*v)[(*n)++] = strdup(rel);
}
void cmd_agent_config_hash(const char *dir, char out[65]);
void cmd_agent_config_hash(const char *dir, char out[65]) {
    static const char *const CODE[] = { ".claude/settings.json", ".claude/settings.local.json", ".mcp.json", ".claude/skills", ".claude/hooks", NULL };
    char **v = NULL; size_t n = 0, cap = 0;
    for (int i = 0; CODE[i]; i++) walk(dir, CODE[i], &v, &n, &cap, 0);
    if (n > 1) qsort(v, n, sizeof *v, cmp_str);
    aa_buf b = {0};
    for (size_t i = 0; i < n; i++) {
        if (!v[i]) continue;
        char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", dir, v[i]);
        aa_buf_printf(&b, "%s\n", v[i]);
        struct stat st; if (!lstat(full, &st) && S_ISLNK(st.st_mode)) { char t[PATH_MAX]; ssize_t k = readlink(full, t, sizeof t - 1); if (k > 0) { t[k] = 0; aa_buf_printf(&b, "-> %s\n", t); } free(v[i]); continue; }
        FILE *f = fopen(full, "rb"); if (f) { char buf[8192]; size_t k; size_t tot = 0; while ((k = fread(buf, 1, sizeof buf, f)) > 0 && tot < (8u << 20)) { char hx[65]; aa_sha256_hex(buf, k, hx); aa_buf_puts(&b, hx); tot += k; } fclose(f); }
        aa_buf_putc(&b, '\n'); free(v[i]);
    }
    free(v);
    aa_sha256_hex(b.p ? b.p : "", b.n, out); aa_buf_free(&b);
}
static aj *project_by_path(aa_host *h, const char *root, char *id, size_t n) {
    aa_coll *ps = aa_host_coll(h, AC_COLL_PROJECTS);
    for (size_t i = 0; i < ps->n; i++) if (!strcmp(aj_str(ps->o[i].v, "path", ""), root)) { snprintf(id, n, "%s", ps->o[i].id); return ps->o[i].v; }
    return NULL;
}

CMD(c_instructions_sources) {
    const char *sid = sarg(a, "session_id");
    aj *s = sid ? obj_get(h, AC_COLL_SESSIONS, sid) : NULL;
    if (sid && (!s || !cmd_visible(h, c, s))) FAIL(E_NOT_FOUND, "session not found");
    const char *cwd = s ? aj_str(s, "cwd", "") : sarg(a, "cwd");
    if (!cwd) FAIL(E_INVALID, "session_id or cwd is required");
    char real[PATH_MAX]; if (!realpath(cwd, real)) FAIL(E_NOT_FOUND, "folder not found");
    aa_repo r; aa_git_inspect(real, &r);
    const char *root = s ? aj_str(s, "repo_root", r.is_git ? r.root : real) : (r.is_git ? r.root : real);
    char pid[48] = ""; aj *p = project_by_path(h, root, pid, sizeof pid);
    char hash[65]; cmd_agent_config_hash(real, hash);
    bool trusted = p && aj_bool(p, "agent_config_trusted", false) && !strcmp(aj_str(p, "agent_config_hash", ""), hash);
    jw_kstr(w, "folder", real); jw_kbool(w, "project_config_trusted", trusted); jw_kstr(w, "agent_config_hash", hash);
    if (p && aj_bool(p, "agent_config_trusted", false) && !trusted) jw_kstr(w, "note", "the hooks, MCP servers or skills changed since you trusted them; review again");
    if (*pid) jw_kstr(w, "project_id", pid);
    jw_key(w, "sources"); jw_arr(w);
    for (size_t i = 0; i < sizeof SRC / sizeof *SRC; i++) {
        char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", real, SRC[i].path);
        struct stat st; if (lstat(full, &st)) continue;
        jw_obj(w); jw_kstr(w, "path", SRC[i].path); jw_kstr(w, "kind", SRC[i].kind); jw_kstr(w, "read_by", SRC[i].agents); jw_kstr(w, "scope", "repository");
        if (S_ISDIR(st.st_mode)) jw_kint(w, "entries", count_entries(full)); else jw_kint(w, "bytes", (long long)st.st_size);
        if (S_ISLNK(st.st_mode)) jw_kbool(w, "symlink", true);
        bool claude_cfg = SRC[i].runs_code && strstr(SRC[i].agents, "claude");
        jw_kstr(w, "state", !SRC[i].runs_code ? "read as text" : claude_cfg ? (trusted ? "active" : "off until you trust this project's agent config") : "per the agent's own trust setting");
        jw_end_obj(w);
    }
    const char *home = getenv("HOME");
    static const char *const USER_SRC[][2] = { { ".claude/CLAUDE.md", "claude" }, { ".codex/AGENTS.md", "codex" }, { ".gemini/GEMINI.md", "gemini" } };
    for (size_t i = 0; home && *home == '/' && i < sizeof USER_SRC / sizeof *USER_SRC; i++) {
        char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", home, USER_SRC[i][0]); struct stat st;
        if (stat(full, &st)) continue;
        jw_obj(w); jw_kstr(w, "path", full); jw_kstr(w, "kind", "instructions"); jw_kstr(w, "read_by", USER_SRC[i][1]); jw_kstr(w, "scope", "user"); jw_kint(w, "bytes", (long long)st.st_size); jw_kstr(w, "state", "read as text"); jw_end_obj(w);
    }
    jw_end_arr(w);
    if (s) { /* what this session's agent gets */
        jw_key(w, "session"); jw_obj(w);
        jw_kstr(w, "agent", aj_str(s, "agent", "")); jw_kstr(w, "mode", aj_str(s, "mode", "ask"));
        jw_kstr(w, "setting_sources", trusted ? "user, project, local" : "user");
        jw_kstr(w, "mcp_servers", trusted ? "aer approval bridge + the project's" : "aer approval bridge only");
        jw_kstr(w, "denied_tools", aj_str(s, "deny_tools", ""));
        jw_end_obj(w);
    }
    return 0;
}

CMD(c_project_agent_config) {
    if (!c || c->session_id || !c->kind || (strcmp(c->kind, "cli") && strcmp(c->kind, "ui") && strcmp(c->kind, "sdk"))) FAIL(E_DENIED, "only a person at the host computer can trust a project's agent config");
    const char *pid = sarg(a, "project_id");
    aj *p = pid ? obj_get(h, AC_COLL_PROJECTS, pid) : NULL;
    if (!p) FAIL(E_NOT_FOUND, "project not found");
    bool on = aj_bool(a, "trusted", false);
    char hash[65]; cmd_agent_config_hash(aj_str(p, "path", ""), hash);
    if (on && (!sarg(a, "config_hash") || strcmp(sarg(a, "config_hash"), hash))) FAIL(E_CONFLICT, "trust what you reviewed: pass config_hash from instructions.sources (now %s)", hash);
    aj *np = aj_clone(p); aj_set_bool(np, "agent_config_trusted", on); aj_set_str(np, "agent_config_hash", on ? hash : ""); aa_host_put(h, AC_COLL_PROJECTS, pid, np);
    jw_kbool(w, "trusted", on);
    jw_kstr(w, "note", on ? "new runs load the project's hooks, MCP servers and settings" : "new runs use your user settings only");
    return 0;
}
