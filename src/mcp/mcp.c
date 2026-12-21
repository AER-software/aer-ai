/* MCP server over stdio (JSON-RPC 2.0, newline-delimited). Exposes the 36 Diri-compatible tool
 * names, every other command as aer_<name>, and approval_prompt for Claude's
 * --permission-prompt-tool. All calls go through the host's validated command registry; a
 * session's identity comes from its capability token (AER_AI_TOKEN), never from arguments. */
#include "mcp.h"
#include "api/cmd.h"
#include "aer_ai/aer_ai.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void aa_cmd_schema_json(const aa_cmd *c, aa_jw *w);

#define PROTO "2025-06-18"

static void send_msg(aa_buf *b) { fwrite(b->p, 1, b->n, stdout); fputc('\n', stdout); fflush(stdout); }
static void rpc_error(const aj *id, int code, const char *msg) {
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "jsonrpc", "2.0"); jw_key(&w, "id"); jw_value(&w, id);
    jw_key(&w, "error"); jw_obj(&w); jw_kint(&w, "code", code); jw_kstr(&w, "message", msg); jw_end_obj(&w);
    jw_end_obj(&w); send_msg(&b); aa_buf_free(&b);
}

static void tool_name(const aa_cmd *c, char *out, size_t n) {
    if (c->mcp) { snprintf(out, n, "%s", c->mcp); return; }
    snprintf(out, n, "aer_%s", c->name);
    for (char *p = out; *p; p++) if (*p == '.') *p = '_';
}
static const aa_cmd *find_tool(const char *name) {
    size_t n; const aa_cmd *t = aa_cmds(&n);
    char buf[96];
    for (size_t i = 0; i < n; i++) { tool_name(&t[i], buf, sizeof buf); if (!strcmp(buf, name)) return &t[i]; }
    return NULL;
}

static void list_tools(const aj *id) {
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "jsonrpc", "2.0"); jw_key(&w, "id"); jw_value(&w, id);
    jw_key(&w, "result"); jw_obj(&w); jw_key(&w, "tools"); jw_arr(&w);
    size_t n; const aa_cmd *t = aa_cmds(&n);
    char nm[96];
    for (size_t i = 0; i < n; i++) {
        if (!strcmp(t[i].name, "approval.request") || !strcmp(t[i].name, "decision.wait") || !strcmp(t[i].name, "events.ingest")) continue;
        tool_name(&t[i], nm, sizeof nm);
        jw_obj(&w); jw_kstr(&w, "name", nm); jw_kstr(&w, "description", t[i].summary);
        jw_key(&w, "inputSchema"); aa_cmd_schema_json(&t[i], &w);
        jw_key(&w, "annotations"); jw_obj(&w); jw_kbool(&w, "readOnlyHint", !t[i].mutating); jw_end_obj(&w);
        jw_end_obj(&w);
    }
    jw_obj(&w); jw_kstr(&w, "name", "approval_prompt"); jw_kstr(&w, "description", "Ask the aer ai user to approve a tool use (permission prompt bridge)");
    jw_key(&w, "inputSchema"); jw_raw(&w, "{\"type\":\"object\",\"properties\":{\"tool_name\":{\"type\":\"string\"},\"input\":{\"type\":\"object\"},\"tool_use_id\":{\"type\":\"string\"}},\"required\":[\"tool_name\"]}");
    jw_end_obj(&w);
    jw_end_arr(&w); jw_end_obj(&w); jw_end_obj(&w);
    send_msg(&b); aa_buf_free(&b);
}

static void tool_result(const aj *id, const char *text, bool is_error, const char *structured) {
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "jsonrpc", "2.0"); jw_key(&w, "id"); jw_value(&w, id);
    jw_key(&w, "result"); jw_obj(&w);
    jw_key(&w, "content"); jw_arr(&w); jw_obj(&w); jw_kstr(&w, "type", "text"); jw_kstr(&w, "text", text); jw_end_obj(&w); jw_end_arr(&w);
    if (structured) { jw_key(&w, "structuredContent"); jw_raw(&w, structured); }
    jw_kbool(&w, "isError", is_error);
    jw_end_obj(&w); jw_end_obj(&w);
    send_msg(&b); aa_buf_free(&b);
}

static void approval_prompt(aer_ai_client *cl, const aj *id, const aj *args) {
    char *args_json = aj_dump(args);
    char *res = NULL;
    aer_ai_status s = aer_ai_call(cl, "approval.request", args_json, 30, &res);
    free(args_json);
    const char *e; aj *r = res ? aj_parse(res, strlen(res), &e) : NULL;
    const char *state = aj_str(r, "state", "");
    char did[64]; snprintf(did, sizeof did, "%s", aj_str(r, "decision_id", ""));
    aer_ai_free(res);
    char reason[512] = "";
    if (s == AER_AI_OK && !strcmp(state, "pending")) {
        aa_buf a = {0}; aa_buf_printf(&a, "{\"decision_id\":\"%s\",\"timeout_s\":3600}", did);
        aj_free(r); r = NULL; res = NULL;
        s = aer_ai_call(cl, "decision.wait", a.p, 3605, &res);
        aa_buf_free(&a);
        r = res ? aj_parse(res, strlen(res), &e) : NULL;
        state = aj_str(r, "state", "");
        snprintf(reason, sizeof reason, "%s", aj_str(r, "reason", ""));
        aer_ai_free(res);
    }
    /* fail closed: anything but an explicit allow is a deny */
    aa_buf out = {0}; aa_jw w; jw_init(&w, &out);
    jw_obj(&w);
    if (s == AER_AI_OK && !strcmp(state, "allowed")) { jw_kstr(&w, "behavior", "allow"); jw_key(&w, "updatedInput"); jw_value(&w, aj_get(args, "input") ? aj_get(args, "input") : NULL); }
    else { jw_kstr(&w, "behavior", "deny"); char m[600]; snprintf(m, sizeof m, "Denied in aer ai%s%s", *reason ? ": " : "", reason); jw_kstr(&w, "message", m); }
    jw_end_obj(&w);
    tool_result(id, aa_buf_cstr(&out), false, NULL);
    aa_buf_free(&out); aj_free(r);
}

int aa_mcp_serve_stdio(const char *state_dir) {
    aer_ai_client *cl = NULL;
    setenv("AER_AI_CLIENT_KIND", "mcp", 0);
    char *line = NULL; size_t cap = 0; ssize_t n;
    while ((n = getline(&line, &cap, stdin)) > 0) {
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n) continue;
        const char *e;
        aj *m = aj_parse(line, (size_t)n, &e);
        if (!m || m->t != AJ_OBJ) { aa_buf nb = {0}; aj *nullid = aj_new(AJ_NULL); rpc_error(nullid, -32700, "parse error"); aj_free(nullid); aj_free(m); aa_buf_free(&nb); continue; }
        const char *method = aj_str(m, "method", "");
        const aj *id = aj_get(m, "id");
        if (!id) { aj_free(m); continue; } /* notifications (initialized, cancelled): nothing to answer */
        if (!strcmp(method, "initialize")) {
            aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
            jw_obj(&w); jw_kstr(&w, "jsonrpc", "2.0"); jw_key(&w, "id"); jw_value(&w, id);
            jw_key(&w, "result"); jw_obj(&w); jw_kstr(&w, "protocolVersion", aj_str(aj_get(m, "params"), "protocolVersion", PROTO));
            jw_key(&w, "capabilities"); jw_obj(&w); jw_key(&w, "tools"); jw_obj(&w); jw_kbool(&w, "listChanged", false); jw_end_obj(&w); jw_end_obj(&w);
            jw_key(&w, "serverInfo"); jw_obj(&w); jw_kstr(&w, "name", "aer-ai"); jw_kstr(&w, "version", AA_VERSION); jw_end_obj(&w);
            jw_end_obj(&w); jw_end_obj(&w); send_msg(&b); aa_buf_free(&b);
        } else if (!strcmp(method, "ping")) {
            aa_buf b = {0}; aa_jw w; jw_init(&w, &b); jw_obj(&w); jw_kstr(&w, "jsonrpc", "2.0"); jw_key(&w, "id"); jw_value(&w, id); jw_key(&w, "result"); jw_obj(&w); jw_end_obj(&w); jw_end_obj(&w); send_msg(&b); aa_buf_free(&b);
        } else if (!strcmp(method, "tools/list")) list_tools(id);
        else if (!strcmp(method, "resources/list") || !strcmp(method, "prompts/list")) {
            aa_buf b = {0}; aa_jw w; jw_init(&w, &b); jw_obj(&w); jw_kstr(&w, "jsonrpc", "2.0"); jw_key(&w, "id"); jw_value(&w, id);
            jw_key(&w, "result"); jw_obj(&w); jw_key(&w, method[0] == 'r' ? "resources" : "prompts"); jw_arr(&w); jw_end_arr(&w); jw_end_obj(&w); jw_end_obj(&w); send_msg(&b); aa_buf_free(&b);
        } else if (!strcmp(method, "tools/call")) {
            const aj *p = aj_get(m, "params");
            const char *name = aj_str(p, "name", "");
            const aj *args = aj_get(p, "arguments");
            if (!cl && aer_ai_connect(state_dir, AER_AI_CONNECT_AUTOSTART, &cl) != AER_AI_OK) { cl = NULL; tool_result(id, "aer ai host is not reachable", true, NULL); aj_free(m); continue; }
            if (!strcmp(name, "approval_prompt")) { approval_prompt(cl, id, args); aj_free(m); continue; }
            const aa_cmd *c = find_tool(name);
            if (!c) { rpc_error(id, -32602, "unknown tool"); aj_free(m); continue; }
            char *aj_s = args ? aj_dump(args) : strdup("{}");
            double tmo = aj_num(args, "timeout_s", 300);
            char *res = NULL;
            aer_ai_status s = aer_ai_call(cl, c->name, aj_s, tmo, &res);
            free(aj_s);
            if (s == AER_AI_E_TRANSPORT) { aer_ai_disconnect(cl); cl = NULL; tool_result(id, "lost connection to the aer ai host; retry", true, NULL); }
            else tool_result(id, res ? res : "{}", s != AER_AI_OK, res && s == AER_AI_OK ? res : NULL);
            aer_ai_free(res);
        } else rpc_error(id, -32601, "method not found");
        aj_free(m);
    }
    free(line);
    aer_ai_disconnect(cl);
    return 0;
}
