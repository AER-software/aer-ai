/* Command registry: every surface calls the same validated commands (spec §3 access, F090). */
#ifndef AA_CMD_H
#define AA_CMD_H
#include "host/host.h"

#define AA_RC_PENDING (-100) /* blocking command not yet satisfied; caller steps the host and retries */

typedef struct {
    const char *name;        /* canonical, e.g. "session.open" */
    const char *mcp;         /* Diri-compatible MCP tool name or NULL */
    const char *sdk;         /* SDK operation name or NULL */
    const char *summary;
    const char *schema;      /* JSON Schema of the arguments */
    bool mutating;
    int (*fn)(aa_host *h, const aa_caller *c, const aj *a, aa_jw *w, aa_buf *err);
} aa_cmd;

const aa_cmd *aa_cmds(size_t *n);
const aa_cmd *aa_cmd_find(const char *name_or_alias);
/* Validates args against the schema (types, required, enums, additionalProperties). */
int aa_cmd_validate(const aa_cmd *c, const aj *args, aa_buf *err);
#endif
