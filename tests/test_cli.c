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
    snprintf(c, sizeof c, "rm -rf '%s'", root);
    if (system(c)) {}
    return T_DONE();
}
