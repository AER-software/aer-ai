/* Command table: arbitrary JSON arguments to commands that do not start processes, as a person
 * and as an agent. Checks: no UB, always a well-formed reply, agents never get "ok" on people-only commands. */
#include "host/host.h"
#include "core/json.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
static const char *const cmds[] = { "notes.list", "notes.read", "notes.create", "notes.append", "notes.update_block",
    "notes.delete_block", "notes.replace", "schedule.create", "schedule.update", "schedule.list", "schedule.retrieve",
    "schedule.delete", "schedule.pause", "schedule.resume", "schedule.logs", "schedule.get_prompt", "schedule.set_prompt",
    "schedule.preview", "sources.list", "sources.connect", "routes.create", "routes.update", "routes.list", "routes.delete",
    "routes.runs", "events.log", "events.replay", "events.ingest", "inbox", "decision.resolve", "question.answer",
    "grants.list", "grants.revoke", "usage", "tasks.create", "tasks.list", "tasks.retrieve", "tasks.update", "tasks.delete",
    "tasks.statuses", "workspaces.list", "session.list", "session.read", "session.children", "whoami", "hosts.list",
    "projects.list", "organization.members", "device.list", "device.revoke" };
static aa_host *H;
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    if (n < 2) return 0;
    if (!H) {
        char t[] = "/tmp/aafc.XXXXXX"; const char *e;
        aa_host_opts o = { .durable = false, .fixture_only = true };
        H = aa_host_open(mkdtemp(t), &o, &e);
        if (!H) abort();
    }
    const char *cmd = cmds[d[0] % (sizeof cmds / sizeof *cmds)];
    bool agent = d[1] & 1;
    const char *e; aj *args = aj_parse((const char *)d + 2, n - 2, &e);
    if (!args || args->t != AJ_OBJ) { aj_free(args); return 0; }
    aa_caller c = agent ? (aa_caller){ "agent", "agent", "s_fuzz", "local-user", "" } : (aa_caller){ "cli", "cli", NULL, "local-user", "" };
    aa_buf out = { 0 };
    (void)aa_host_call(H, &c, cmd, args, &out);
    aj *r = aj_parse(out.p, out.n, &e);
    if (!r || !aj_get(r, "ok")) abort(); /* every reply is a JSON object with ok */
    if (agent && aj_bool(r, "ok", false) && (!strcmp(cmd, "decision.resolve") || !strcmp(cmd, "grants.revoke") || !strncmp(cmd, "device.", 7))) abort();
    aj_free(r); aj_free(args); aa_buf_free(&out);
    return 0;
}
