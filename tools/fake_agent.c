/* aer-ai-fake-agent: deterministic C fixture agent (benchmark layer L0, CI adapter tests).
 * Speaks the aer fixture protocol: NDJSON events on stdout, NDJSON control on stdin.
 *   aer-ai-fake-agent [--scenario S] [--resume ID] [--model M] [--bytes N] [--file F --content C] -- task...
 * Scenarios: echo, reply (--content), edit, ask, exec (argv after --exec ... --), stream, hang, crash, multi.
 * Every edit and command is preceded by a permission request and is only performed if allowed. */
#include "core/json.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <spawn.h>
#include <unistd.h>

extern char **environ;
static char line[1 << 16];
static int perm_seq;

static void emit(const char *json) { fputs(json, stdout); fputc('\n', stdout); fflush(stdout); }
static void emit_text(const char *t) {
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "type", "text"); jw_kstr(&w, "text", t); jw_end_obj(&w);
    emit(aa_buf_cstr(&b)); aa_buf_free(&b);
}
/* reads control lines until one of type `want` with matching id; handles steer messages meanwhile */
static aj *wait_for(const char *want, const char *id) {
    while (fgets(line, sizeof line, stdin)) {
        const char *err; aj *v = aj_parse(line, strcspn(line, "\n"), &err);
        if (!v) { emit("{\"type\":\"error\",\"text\":\"bad control frame\"}"); continue; }
        const char *t = aj_str(v, "type", "");
        if (!strcmp(t, "user")) {
            aa_buf b = {0}; aa_buf_printf(&b, "steer received: %s", aj_str(v, "text", ""));
            emit_text(aa_buf_cstr(&b)); aa_buf_free(&b);
            if (!want) return v;
        } else if (want && !strcmp(t, want) && (!id || !strcmp(aj_str(v, "id", ""), id))) return v;
        aj_free(v);
    }
    return NULL; /* stdin closed: host went away */
}
static aa_buf linked; /* --add-dir values, echoed back; static so it stays reachable until exit */
static bool ask_permission(const char *op, const char *detail, char *const *argv) {
    char id[32]; snprintf(id, sizeof id, "perm-%d", ++perm_seq);
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "type", "permission"); jw_kstr(&w, "id", id); jw_kstr(&w, "op", op);
    jw_kstr(&w, "detail", detail);
    if (argv) { jw_key(&w, "argv"); jw_arr(&w); for (int i = 0; argv[i]; i++) jw_str(&w, argv[i]); jw_end_arr(&w); }
    jw_end_obj(&w); emit(aa_buf_cstr(&b)); aa_buf_free(&b);
    aj *r = wait_for("permission_response", id);
    bool ok = r && aj_bool(r, "allow", false);
    if (r && !ok) {
        aa_buf m = {0}; aa_buf_printf(&m, "permission denied for %s%s%s", op, *aj_str(r, "reason", "") ? ": " : "", aj_str(r, "reason", ""));
        emit_text(aa_buf_cstr(&m)); aa_buf_free(&m);
    }
    aj_free(r);
    return ok;
}
static void result(bool ok, const char *text) {
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "type", "usage"); jw_kint(&w, "input_tokens", 120); jw_kint(&w, "output_tokens", 40); jw_end_obj(&w);
    emit(aa_buf_cstr(&b)); b.n = 0;
    jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "type", "result"); jw_kbool(&w, "ok", ok); jw_kstr(&w, "text", text); jw_end_obj(&w);
    emit(aa_buf_cstr(&b)); aa_buf_free(&b);
}

int main(int argc, char **argv) {
    const char *scenario = "echo", *resume = NULL, *model = "fake-1", *file = NULL, *content = NULL;
    long bytes = 0; char **exec_argv = NULL;
    aa_buf task = {0};
    signal(SIGPIPE, SIG_IGN);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version")) { puts("aer-ai-fake-agent 1.0.0 (fixture)"); return 0; }
        else if (!strcmp(argv[i], "--scenario") && i + 1 < argc) scenario = argv[++i];
        else if (!strcmp(argv[i], "--resume") && i + 1 < argc) resume = argv[++i];
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) model = argv[++i];
        else if (!strcmp(argv[i], "--add-dir") && i + 1 < argc) { if (linked.n) aa_buf_putc(&linked, ','); aa_buf_puts(&linked, argv[++i]); }
        else if (!strcmp(argv[i], "--bytes") && i + 1 < argc) bytes = atol(argv[++i]);
        else if (!strcmp(argv[i], "--file") && i + 1 < argc) file = argv[++i];
        else if (!strcmp(argv[i], "--content") && i + 1 < argc) content = argv[++i];
        else if (!strcmp(argv[i], "--exec")) { exec_argv = argv + i + 1; while (i < argc && strcmp(argv[i], "--")) i++; if (i < argc) argv[i] = NULL; }
        else if (!strcmp(argv[i], "--")) { for (i++; i < argc; i++) { if (task.n) aa_buf_putc(&task, ' '); aa_buf_puts(&task, argv[i]); } }
        else { if (task.n) aa_buf_putc(&task, ' '); aa_buf_puts(&task, argv[i]); }
    }
    char sid[64];
    if (resume) snprintf(sid, sizeof sid, "%s", resume); else snprintf(sid, sizeof sid, "fake-%ld", (long)getpid());
    aa_buf b = {0}; aa_jw w; jw_init(&w, &b);
    jw_obj(&w); jw_kstr(&w, "type", "session"); jw_kstr(&w, "id", sid); jw_kstr(&w, "model", model); jw_kbool(&w, "resumed", resume != NULL); jw_end_obj(&w);
    emit(aa_buf_cstr(&b)); aa_buf_free(&b);

    if (!strcmp(scenario, "terminal")) { /* F017: the same conversation as an interactive terminal program */
        printf("fixture terminal: resumed %s\r\n> ", sid); fflush(stdout);
        char ln[1024];
        while (fgets(ln, sizeof ln, stdin)) {
            ln[strcspn(ln, "\r\n")] = 0;
            if (!strcmp(ln, "exit")) break;
            printf("got: %s\r\n> ", ln); fflush(stdout);
        }
        return 0;
    }
    else if (!strcmp(scenario, "reply")) { emit_text(content ? content : ""); result(true, content ? content : ""); } /* answers with --content */
    else if (!strcmp(scenario, "echo")) { aa_buf t = {0}; aa_buf_printf(&t, "You asked: %s", aa_buf_cstr(&task)); if (linked.n) aa_buf_printf(&t, " (linked: %s)", aa_buf_cstr(&linked)); emit_text(aa_buf_cstr(&t)); aa_buf_free(&t); result(true, "done"); }
    else if (!strcmp(scenario, "env")) { /* F033 tests: which endpoint settings arrived; secrets shown only as their length */
        static const char *const V[] = { "ANTHROPIC_BASE_URL", "ANTHROPIC_AUTH_TOKEN", "ANTHROPIC_API_KEY", "CLAUDE_CODE_USE_BEDROCK", "AWS_REGION", "AWS_PROFILE", "OPENAI_BASE_URL", "CLAUDE_CONFIG_DIR", NULL };
        aa_buf t = {0};
        for (int i = 0; V[i]; i++) { const char *v = getenv(V[i]); if (!v) continue;
            if (strstr(V[i], "TOKEN") || strstr(V[i], "KEY")) aa_buf_printf(&t, "%s=<%zu chars> ", V[i], strlen(v)); else aa_buf_printf(&t, "%s=%s ", V[i], v); }
        emit_text(aa_buf_cstr(&t)); aa_buf_free(&t); result(true, "done");
    }
    else if (!strcmp(scenario, "edit")) {
        if (!file || !content) { result(false, "edit needs --file and --content"); return 2; }
        if (ask_permission("write", file, NULL)) {
            int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            bool ok = fd >= 0 && write(fd, content, strlen(content)) == (ssize_t)strlen(content);
            if (fd >= 0) close(fd);
            emit(ok ? "{\"type\":\"tool\",\"name\":\"edit\",\"ok\":true}" : "{\"type\":\"tool\",\"name\":\"edit\",\"ok\":false}");
            result(ok, ok ? "edited" : "edit failed");
        } else result(false, "not edited");
    } else if (!strcmp(scenario, "ask")) {
        emit("{\"type\":\"question\",\"id\":\"q-1\",\"text\":\"Which approach?\",\"choices\":[\"Minimal\",\"Thorough\"]}");
        aj *r = wait_for("answer", "q-1");
        aa_buf t = {0}; aa_buf_printf(&t, "Going with: %s", r ? aj_str(r, "text", "?") : "(no answer)");
        emit_text(aa_buf_cstr(&t)); aa_buf_free(&t); aj_free(r);
        result(r != NULL, "answered");
    } else if (!strcmp(scenario, "exec")) {
        if (!exec_argv || !exec_argv[0]) { result(false, "exec needs --exec argv --"); return 2; }
        aa_buf d = {0}; for (int i = 0; exec_argv[i]; i++) { if (i) aa_buf_putc(&d, ' '); aa_buf_puts(&d, exec_argv[i]); }
        if (ask_permission("exec", aa_buf_cstr(&d), exec_argv)) {
            pid_t pid; int st = 0;
            int r = posix_spawnp(&pid, exec_argv[0], NULL, NULL, exec_argv, environ);
            if (!r) waitpid(pid, &st, 0);
            int code = r ? 127 : WIFEXITED(st) ? WEXITSTATUS(st) : 128;
            aa_buf t = {0}; aa_buf_printf(&t, "{\"type\":\"tool\",\"name\":\"exec\",\"exit\":%d}", code); emit(aa_buf_cstr(&t)); aa_buf_free(&t);
            result(code == 0, code == 0 ? "command passed" : "command failed");
        } else result(false, "command not run");
        aa_buf_free(&d);
    } else if (!strcmp(scenario, "stream")) {
        char chunk[1024]; memset(chunk, 'x', sizeof chunk - 1); chunk[sizeof chunk - 1] = 0;
        aa_buf t = {0}; jw_init(&w, &t);
        jw_obj(&w); jw_kstr(&w, "type", "text"); jw_kstr(&w, "text", chunk); jw_end_obj(&w);
        long frames = bytes / 1023 + 1;
        for (long i = 0; i < frames; i++) { fputs(aa_buf_cstr(&t), stdout); fputc('\n', stdout); }
        fflush(stdout); aa_buf_free(&t);
        result(true, "streamed");
    } else if (!strcmp(scenario, "hang")) {
        emit_text("working...");
        aj *v; while ((v = wait_for(NULL, NULL))) aj_free(v); /* until stdin closes or a signal */
        result(false, "stdin closed");
    } else if (!strcmp(scenario, "crash")) { emit_text("about to crash"); return 3; }
    else if (!strncmp(scenario, "limit", 5) || !strcmp(scenario, "auth")) { /* F031: limited until resumed */
        if (resume && strcmp(scenario, "limit_unknown")) { emit_text("continued after the limit"); result(true, "continued"); aa_buf_free(&task); return 0; }
        emit("{\"type\":\"tool\",\"name\":\"exec\",\"exit\":0}"); /* a side effect that must not run twice */
        char m[200];
        if (!strcmp(scenario, "limit")) snprintf(m, sizeof m, "Claude AI usage limit reached|%lld", (long long)time(NULL) + 2);
        else if (!strcmp(scenario, "limit_in")) snprintf(m, sizeof m, "You've hit your usage limit. Try again in 2 hours 5 minutes.");
        else if (!strcmp(scenario, "auth")) snprintf(m, sizeof m, "OAuth token has expired. Please run /login");
        else snprintf(m, sizeof m, "You've hit your usage limit.");
        aa_buf t = {0}; jw_init(&w, &t); jw_obj(&w); jw_kstr(&w, "type", "error"); jw_kstr(&w, "text", m); jw_end_obj(&w); emit(aa_buf_cstr(&t)); aa_buf_free(&t);
        result(false, m); aa_buf_free(&task); return 1;
    }
    else if (!strcmp(scenario, "multi")) {
        emit_text("step 1: reading");
        emit("{\"type\":\"tool\",\"name\":\"read\",\"path\":\"README.md\"}");
        emit_text("step 2: thinking");
        result(true, "multi done");
    } else { result(false, "unknown scenario"); return 2; }
    aa_buf_free(&task);
    return 0;
}
