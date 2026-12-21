/* aer ai C SDK — stable C ABI over the host protocol (spec §4, F090).
 *
 * Every operation is a command name plus JSON arguments and returns a JSON object; the same
 * validated commands serve the native UI, CLI, MCP and this SDK. Names accept canonical
 * ("session.open"), Diri-compatible MCP ("diri_open_session") and SDK ("tasks.create") forms.
 *
 * Ownership: strings returned through `char **` are allocated by the library; free them with
 * aer_ai_free. Handles are opaque; one handle must not be used by two threads at once.
 * Cancellation: aer_ai_follow stops when the callback returns nonzero or the timeout elapses.
 * Versioning: check aer_ai_abi_version() == AER_AI_ABI_VERSION at runtime. */
#ifndef AER_AI_H
#define AER_AI_H
#ifdef __cplusplus
extern "C" {
#endif

#define AER_AI_ABI_VERSION 1

typedef struct aer_ai_client aer_ai_client;

typedef enum {
    AER_AI_OK = 0,
    AER_AI_E_INVALID = 1,      /* invalid_argument */
    AER_AI_E_NOT_FOUND = 2,
    AER_AI_E_DENIED = 3,       /* permission_denied */
    AER_AI_E_CONFLICT = 4,     /* stale revision, already resolved, busy */
    AER_AI_E_UNAVAILABLE = 5,
    AER_AI_E_INTERNAL = 6,
    AER_AI_E_TIMEOUT = 7,
    AER_AI_E_TRANSPORT = 8,    /* host unreachable or connection lost */
    AER_AI_E_NOMEM = 9
} aer_ai_status;

enum { AER_AI_CONNECT_AUTOSTART = 1 }; /* start the per-user host if it is not running */

int aer_ai_abi_version(void);
const char *aer_ai_status_name(aer_ai_status s);
/* state_dir NULL = default ($AER_AI_STATE, else ~/Library/Application Support/aer-ai or
 * $XDG_STATE_HOME/aer-ai). */
aer_ai_status aer_ai_connect(const char *state_dir, unsigned flags, aer_ai_client **out);
void aer_ai_disconnect(aer_ai_client *c);
/* Remote host (phones, tablets, other computers): url "http://ADDR:PORT" exactly as the host's
 * --listen names it; token from aer_ai_pair. Same commands, scoped by the device's grant. */
aer_ai_status aer_ai_connect_remote(const char *url, const char *token, aer_ai_client **out);
/* Exchanges a one-time pairing code (from `aer-ai devices pair`) for a device token. The token is
 * a credential: keep it in the platform keychain; free it with aer_ai_free. */
aer_ai_status aer_ai_pair(const char *url, const char *code, const char *device_name, char **token);
/* Calls a command. *result_json receives the full response object (also on command errors,
 * which carry {"ok":false,"error":{"code","message"}}). timeout_s bounds waiting commands. */
aer_ai_status aer_ai_call(aer_ai_client *c, const char *command, const char *args_json,
                          double timeout_s, char **result_json);
typedef int (*aer_ai_event_cb)(void *ctx, long long seq, const char *event_json);
/* Streams a session's events after `after` until the turn ends, the callback returns nonzero,
 * or timeout_s elapses. *cursor receives the last delivered sequence (resume from there). */
aer_ai_status aer_ai_follow(aer_ai_client *c, const char *session_id, long long after, double timeout_s,
                            aer_ai_event_cb cb, void *ctx, long long *cursor);
void aer_ai_free(void *p);

#ifdef __cplusplus
}
#endif
#endif
