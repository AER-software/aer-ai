/* End to end through the real binary: CLI exit codes, lazy host start over the unix socket,
 * MCP JSON-RPC on stdio (initialize, tools/list, tools/call), host stop. */
#include "t.h"
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static char out[1 << 20];
static int run(const char *cmd) {
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    size_t n = fread(out, 1, sizeof out - 1, p);
    out[n] = 0;
    int st = pclose(p);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(void) {
    const char *cli = getenv("AA_CLI"), *fa = getenv("AA_FAKE_AGENT");
    if (!cli || !fa) { fprintf(stderr, "AA_CLI/AA_FAKE_AGENT not set\n"); return 1; }
    char tmpl[] = "/tmp/aa_cli_XXXXXX";
    char *root = mkdtemp(tmpl);
    char c[4096], st[600];
    snprintf(st, sizeof st, "%s/state", root);
    /* version never starts a host */
    snprintf(c, sizeof c, "'%s' --state '%s' --json version", cli, st);
    CHECK(run(c) == 0); CHECK(strstr(out, "\"abi\":1") != NULL);
    struct stat sb; CHECK(stat(st, &sb) != 0);
    /* usage errors exit 2 */
    snprintf(c, sizeof c, "'%s' --state '%s' frobnicate 2>/dev/null", cli, st);
    CHECK(run(c) == 2);
    /* lazy host start + doctor */
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 AA_FAKE_AGENT='%s' '%s' --state '%s' --json doctor", fa, cli, st);
    CHECK(run(c) == 0); CHECK(strstr(out, "\"fixture\"") != NULL);
    CHECK(stat(st, &sb) == 0 && (sb.st_mode & 0777) == 0700);
    /* not found maps to exit 3 */
    snprintf(c, sizeof c, "'%s' --state '%s' inspect s_nope 2>/dev/null", cli, st);
    CHECK(run(c) == 3);
    /* MCP over stdio */
    char in[600]; snprintf(in, sizeof in, "%s/mcp.in", root);
    FILE *f = fopen(in, "w");
    fputs("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}\n"
          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
          "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"diri_list_sessions\",\"arguments\":{}}}\n"
          "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"diri_read_session\",\"arguments\":{\"session_id\":\"nope\"}}}\n"
          "not json\n"
          "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"bogus/method\"}\n", f);
    fclose(f);
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' mcp serve --stdio < '%s'", cli, st, in);
    CHECK(run(c) == 0);
    CHECK(strstr(out, "\"protocolVersion\":\"2025-06-18\"") != NULL);
    CHECK(strstr(out, "\"diri_wait_for_session\"") != NULL);
    CHECK(strstr(out, "\"approval_prompt\"") != NULL);
    CHECK(strstr(out, "\"id\":3,\"result\"") != NULL);
    CHECK(strstr(out, "\"isError\":true") != NULL);       /* not found is a tool error, not a crash */
    CHECK(strstr(out, "-32700") != NULL);                  /* parse error answered */
    CHECK(strstr(out, "-32601") != NULL);                  /* unknown method */
    int tools = 0; for (const char *p = out; (p = strstr(p, "\"inputSchema\"")); p++) tools++;
    CHECK(tools >= 37);
    /* host stop */
    snprintf(c, sizeof c, "'%s' --state '%s' host stop", cli, st);
    CHECK(run(c) == 0);
    usleep(300000);
    snprintf(c, sizeof c, "'%s' --state '%s' --json host status", cli, st);
    run(c); CHECK(strstr(out, "false") != NULL);
    /* F015 data: refuses while a host runs; backup, preview, restore with the old files kept; tamper check; removal */
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 AA_FAKE_AGENT='%s' '%s' --state '%s' doctor >/dev/null && '%s' --state '%s' data backup '%s/bk' 2>&1", fa, cli, st, cli, st, root);
    CHECK(run(c) == 1 && strstr(out, "host is running"));
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call sources.connect '{\"kind\":\"folder\",\"path\":\"%s\"}'", cli, st, root);
    CHECK(run(c) == 0);
    char src_id[64] = ""; { const char *q = strstr(out, "\"source_id\":\""); if (q) sscanf(q + 13, "%63[^\"]", src_id); } CHECK(src_id[0] != 0);
    /* F053: a script override cleared after the backup must not come back with the restore */
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call project.open '{\"path\":\"%s\"}'", cli, st, root); CHECK(run(c) == 0);
    char prj[64] = ""; { const char *q = strstr(out, "\"project_id\":\""); if (q) sscanf(q + 14, "%63[^\"]", prj); } CHECK(prj[0] != 0);
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call project.script '{\"action\":\"override\",\"project_id\":\"%s\",\"script\":\"run\",\"body\":\"echo old-override\"}'", cli, st, prj);
    CHECK(run(c) == 0 && strstr(out, "\"overridden\":true"));
    /* trust follows the scripts: A trusted at backup time, B trusted later; the restored A is not trusted by B's approval */
    snprintf(c, sizeof c, "mkdir -p '%s/.paradev' && printf '{\"run\":\"echo AAA\"}' > '%s/.paradev/config.json' && AER_AI_NO_FSYNC=1 '%s' --state '%s' call project.import '{\"project_id\":\"%s\",\"dry_run\":false}'", root, root, cli, st, prj);
    CHECK(run(c) == 0); char ha[72] = ""; { const char *q = strstr(out, "\"config_hash\":\""); if (q) sscanf(q + 15, "%64[0-9a-f]", ha); }
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call project.trust '{\"project_id\":\"%s\",\"config_hash\":\"%s\"}'", cli, st, prj, ha); CHECK(run(c) == 0 && strstr(out, "\"trusted\":true"));
    snprintf(c, sizeof c, "'%s' --state '%s' host stop >/dev/null; sleep 1; '%s' --state '%s' data backup '%s/bk'", cli, st, cli, st, root);
    CHECK(run(c) == 0 && strstr(out, "Backed up"));
    /* revoked after the backup: a restore must not bring it back */
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call project.script '{\"action\":\"override\",\"project_id\":\"%s\",\"script\":\"run\",\"body\":\"\"}'", cli, st, prj); CHECK(run(c) == 0);
    snprintf(c, sizeof c, "printf '{\"run\":\"echo BBB\"}' > '%s/.paradev/config.json' && AER_AI_NO_FSYNC=1 '%s' --state '%s' call project.import '{\"project_id\":\"%s\",\"dry_run\":false}'", root, cli, st, prj);
    CHECK(run(c) == 0); char hb[72] = ""; { const char *q = strstr(out, "\"config_hash\":\""); if (q) sscanf(q + 15, "%64[0-9a-f]", hb); }
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call project.trust '{\"project_id\":\"%s\",\"config_hash\":\"%s\"}'", cli, st, prj, hb); CHECK(run(c) == 0 && strstr(out, "\"trusted\":true"));
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call sources.disconnect '{\"source_id\":\"%s\"}' && '%s' --state '%s' host stop >/dev/null; sleep 1", cli, st, src_id, cli, st);
    CHECK(run(c) == 0);
    snprintf(c, sizeof c, "%s/bk/MANIFEST", root); CHECK(stat(c, &sb) == 0);
    snprintf(c, sizeof c, "'%s' --state '%s' data restore '%s/bk'", cli, st, root);
    CHECK(run(c) == 0 && strstr(out, "Nothing changed") && strstr(out, "What changes"));
    snprintf(c, sizeof c, "'%s' --state '%s' data restore '%s/bk' --yes", cli, st, root);
    CHECK(run(c) == 0 && strstr(out, "previous files are in") && strstr(out, "stay as they are now"));
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call sources.list; '%s' --state '%s' host stop >/dev/null; sleep 1", cli, st, cli, st);
    CHECK(run(c) == 0 && !strstr(out, src_id));
    snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 '%s' --state '%s' call projects.list; '%s' --state '%s' host stop >/dev/null; sleep 1", cli, st, cli, st);
    CHECK(run(c) == 0 && strstr(out, prj) && !strstr(out, "old-override"));
    CHECK(strstr(out, "echo AAA") && !strstr(out, "echo BBB") && !strstr(out, "\"trusted_hash\""));
    snprintf(c, sizeof c, "ls -d '%s'.before-restore-* >/dev/null", st); CHECK(run(c) == 0);
    /* a restore that stopped mid-swap: the host refuses to start; restoring again finishes it from the copy made before */
    snprintf(c, sizeof c, "A=$(ls -d '%s'.before-restore-* | head -1) && printf '%%s\\n' \"$A\" > '%s/RESTORING' && AER_AI_NO_FSYNC=1 '%s' --state '%s' host serve --idle-exit 100 2>&1; true", st, st, cli, st);
    CHECK(run(c) == 0 && strstr(out, "restore did not finish"));
    snprintf(c, sizeof c, "'%s' --state '%s' data backup '%s/bk2' 2>&1", cli, st, root); CHECK(run(c) == 1 && strstr(out, "did not finish"));
    snprintf(c, sizeof c, "'%s' --state '%s' data restore \"$(ls -d '%s'.before-restore-* | head -1)\" --yes 2>&1", cli, st, st);
    CHECK(run(c) == 0 && strstr(out, "did not finish") && strstr(out, "Restored"));
    snprintf(c, sizeof c, "%s/RESTORING", st); CHECK(stat(c, &sb) != 0);
    snprintf(c, sizeof c, "echo x >> '%s/bk/journal.aaj'; '%s' --state '%s' data restore '%s/bk' --yes 2>&1", root, cli, st, root);
    CHECK(run(c) == 1 && strstr(out, "did not check out"));
    snprintf(c, sizeof c, "'%s' --state '%s/nowhere' data remove --yes 2>&1", cli, root);
    CHECK(run(c) == 1 && strstr(out, "does not look like"));
    /* a managed copy with uncommitted work survives removal; a clean one does not */
    snprintf(c, sizeof c, "cd '%s' && mkdir -p worktrees && for w in dirty clean; do git init -q worktrees/$w && git -C worktrees/$w -c user.name=t -c user.email=t@t commit -q --allow-empty -m i; done && echo w > worktrees/dirty/f", st);
    CHECK(run(c) == 0);
    snprintf(c, sizeof c, "'%s' --state '%s' data remove", cli, st);
    CHECK(run(c) == 0 && strstr(out, "Nothing changed") && strstr(out, "worktrees/dirty"));
    snprintf(c, sizeof c, "%s/journal.aaj", st); CHECK(stat(c, &sb) == 0);
    snprintf(c, sizeof c, "'%s' --state '%s' data remove --yes", cli, st);
    CHECK(run(c) == 0);
    snprintf(c, sizeof c, "%s/journal.aaj", st); CHECK(stat(c, &sb) != 0);
    snprintf(c, sizeof c, "%s/worktrees/dirty/f", st); CHECK(stat(c, &sb) == 0);
    snprintf(c, sizeof c, "%s/worktrees/clean", st); CHECK(stat(c, &sb) != 0);
    { /* F015 updates from a local manifest and package, on a copy of this binary */
        char ub[700], up[700], st2[700]; snprintf(ub, sizeof ub, "%s/bin/aer-ai", root); snprintf(up, sizeof up, "%s/upd", root); snprintf(st2, sizeof st2, "%s/state2", root);
        snprintf(c, sizeof c, "mkdir -p '%s/bin' '%s' && cp '%s' '%s' && cp '%s' '%s/aer-ai-same' && "
                 "perl -0777 -pe 's/(\\naer-ai-version:)[0-9.]+\\n/${1}9.9.9\\n/' '%s' > '%s/aer-ai-pkg' && chmod 755 '%s/aer-ai-pkg' && "
                 "{ ! command -v codesign >/dev/null || codesign -f -s - '%s/aer-ai-pkg' 2>/dev/null; } && "
                 "cur=$('%s' --json version | sed 's/.*\"version\":\"\\([^\"]*\\)\".*/\\1/') && "
                 "h=$(sha256sum '%s/aer-ai-pkg' 2>/dev/null || shasum -a 256 '%s/aer-ai-pkg') && s=$(sha256sum '%s/aer-ai-same' 2>/dev/null || shasum -a 256 '%s/aer-ai-same') && "
                 "printf '{\"product\":\"aer-ai\",\"version\":\"9.9.9\",\"file\":\"aer-ai-pkg\",\"sha256\":\"%%s\"}' \"${h%%%% *}\" > '%s/new.json' && "
                 "printf '{\"product\":\"aer-ai\",\"version\":\"9.9.9\",\"file\":\"aer-ai-same\",\"sha256\":\"%%s\"}' \"${s%%%% *}\" > '%s/lie.json' && "
                 "printf '{\"product\":\"aer-ai\",\"version\":\"%%s\",\"file\":\"aer-ai-same\",\"sha256\":\"%%s\"}' \"$cur\" \"${s%%%% *}\" > '%s/old.json' && "
                 "printf '{\"product\":\"aer-ai\",\"version\":\"9.9.9\",\"file\":\"../bin/aer-ai\",\"sha256\":\"%%s\"}' \"${h%%%% *}\" > '%s/esc.json'",
                 root, up, cli, ub, cli, up, cli, up, up, up, cli, up, up, up, up, up, up, up, up);
        CHECK(run(c) == 0);
        snprintf(c, sizeof c, "'%s' update check '%s/lie.json' 2>&1", ub, up); CHECK(run(c) == 1 && strstr(out, "as its manifest claims")); /* the version comes from the file, not the manifest */
        snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 AA_FAKE_AGENT='%s' '%s' --state '%s' doctor >/dev/null && '%s' --state '%s' host stop >/dev/null", fa, ub, st2, ub, st2); CHECK(run(c) == 0);
        snprintf(c, sizeof c, "'%s' update check '%s/new.json'", ub, up); CHECK(run(c) == 0 && strstr(out, "update is available"));
        snprintf(c, sizeof c, "'%s' update apply '%s/new.json' --yes", ub, up); CHECK(run(c) == 1 && strstr(out, "cannot be shown") && strstr(out, "Not applied")); /* not signed by this program's developer: refused */
        snprintf(c, sizeof c, "%s.previous", ub); CHECK(stat(c, &sb) != 0);
        snprintf(c, sizeof c, "'%s' update apply '%s/new.json' --trust-unsigned", ub, up); CHECK(run(c) == 0 && strstr(out, "Would keep"));
        snprintf(c, sizeof c, "%s.previous", ub); CHECK(stat(c, &sb) != 0); /* a preview changes nothing */
        snprintf(c, sizeof c, "'%s' update check '%s/esc.json' 2>&1", ub, up); CHECK(run(c) == 1 && strstr(out, "a name next to it"));
        snprintf(c, sizeof c, "cp '%s/aer-ai-pkg' '%s/keep' && printf x >> '%s/aer-ai-pkg' && '%s' update apply '%s/new.json' --yes --trust-unsigned 2>&1; r=$?; mv '%s/keep' '%s/aer-ai-pkg'; exit $r", up, up, up, ub, up, up, up);
        CHECK(run(c) == 1 && strstr(out, "does not match")); /* a changed package is refused */
        snprintf(c, sizeof c, "%s.previous", ub); CHECK(stat(c, &sb) != 0);
        snprintf(c, sizeof c, "printf 'half' > '%s.new' && '%s' update apply '%s/new.json' --yes --trust-unsigned", ub, ub, up); /* an earlier update stopped half way */
        CHECK(run(c) == 0 && strstr(out, "Updated to 9.9.9"));
        snprintf(c, sizeof c, "%s.previous", ub); CHECK(stat(c, &sb) == 0 && (sb.st_mode & 0111));
        snprintf(c, sizeof c, "%s.new", ub); CHECK(stat(c, &sb) != 0);
        snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 AA_FAKE_AGENT='%s' '%s' --state '%s' --json doctor && '%s' --state '%s' host stop >/dev/null", fa, ub, st2, ub, st2); CHECK(run(c) == 0 && strstr(out, "\"fixture\""));
        snprintf(c, sizeof c, "'%s' update apply '%s/old.json' --yes", ub, up); CHECK(run(c) == 1 && strstr(out, "not newer"));
        snprintf(c, sizeof c, "'%s' update rollback --yes", ub); CHECK(run(c) == 0 && strstr(out, "Put the previous version back"));
        snprintf(c, sizeof c, "%s.previous", ub); CHECK(stat(c, &sb) != 0);
        snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 AA_FAKE_AGENT='%s' '%s' --state '%s' --json doctor && '%s' --state '%s' host stop >/dev/null", fa, ub, st2, ub, st2); CHECK(run(c) == 0 && strstr(out, "\"fixture\"")); /* the version before reads the same data */
        snprintf(c, sizeof c, "'%s' update rollback --yes 2>&1", ub); CHECK(run(c) == 1 && strstr(out, "no previous version"));
        /* uninstall: refuses while the host runs; keeps the data unless asked; never touches projects */
        snprintf(c, sizeof c, "AER_AI_NO_FSYNC=1 AA_FAKE_AGENT='%s' '%s' --state '%s' doctor >/dev/null && '%s' --state '%s' uninstall --yes 2>&1", fa, ub, st2, ub, st2);
        CHECK(run(c) == 1 && strstr(out, "host is running")); CHECK(stat(ub, &sb) == 0);
        snprintf(c, sizeof c, "'%s' --state '%s' host stop >/dev/null; sleep 1; mkdir -p '%s/proj9' && echo keep > '%s/proj9/f' && '%s' --state '%s' uninstall", ub, st2, root, root, ub, st2);
        CHECK(run(c) == 0 && strstr(out, "Keeps aer ai's data") && strstr(out, "never touched")); CHECK(stat(ub, &sb) == 0); /* a preview changes nothing */
        snprintf(c, sizeof c, "'%s' --state '%s' uninstall --yes", ub, st2); CHECK(run(c) == 0 && strstr(out, "data is kept"));
        CHECK(stat(ub, &sb) != 0);
        snprintf(c, sizeof c, "%s/journal.aaj", st2); CHECK(stat(c, &sb) == 0);
        snprintf(c, sizeof c, "cp '%s' '%s' && '%s' --state '%s' uninstall --yes --remove-data", cli, ub, ub, st2); CHECK(run(c) == 0);
        CHECK(stat(ub, &sb) != 0);
        snprintf(c, sizeof c, "%s/journal.aaj", st2); CHECK(stat(c, &sb) != 0);
        snprintf(c, sizeof c, "%s/proj9/f", root); CHECK(stat(c, &sb) == 0);
    }
    snprintf(c, sizeof c, "rm -rf '%s'.before-restore-*", st); if (system(c)) {}
    snprintf(c, sizeof c, "rm -rf '%s'", root);
    if (system(c)) {}
    return T_DONE();
}
