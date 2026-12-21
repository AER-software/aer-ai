/* Attempt state machine (spec §3 "State machine"). Pure: no I/O. Every (state, event) pair has an
 * explicit entry; anything not listed is a forbidden edge and returns AA_ST_INVALID. Transport
 * disconnection is a separate flag on the session, not a state. A retry creates a new attempt. */
#ifndef AA_FSM_H
#define AA_FSM_H
#include <stdint.h>
#include <stdbool.h>

typedef enum {
    AA_ST_QUEUED, AA_ST_STARTING, AA_ST_RUNNING,
    AA_ST_WAIT_APPROVAL, AA_ST_WAIT_REPLY, AA_ST_WAIT_CHILD, AA_ST_PAUSED, AA_ST_RATE_LIMITED,
    AA_ST_CANCEL_PENDING, AA_ST_COMPLETING,
    AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCELLED, AA_ST_INTERRUPTED, AA_ST_UNCERTAIN,
    AA_ST__COUNT, AA_ST_INVALID = -1
} aa_state;

typedef enum {
    AA_EV_START, AA_EV_SPAWNED, AA_EV_SPAWN_FAILED,
    AA_EV_ASK_APPROVAL, AA_EV_ASK_QUESTION, AA_EV_WAIT_CHILD, AA_EV_RESOLVED, /* approval/question/child answered */
    AA_EV_PAUSE, AA_EV_RESUME, AA_EV_RATE_LIMIT, AA_EV_RATE_RESET,
    AA_EV_FINISHING, AA_EV_EXIT_OK, AA_EV_EXIT_FAIL,
    AA_EV_CANCEL, AA_EV_CANCEL_DONE, AA_EV_TIMEOUT,
    AA_EV_HOST_CRASH,      /* supervisor lost: outcome of in-flight side effects unknown */
    AA_EV_RECONCILED_OK, AA_EV_RECONCILED_FAIL,
    AA_EV__COUNT
} aa_event;

aa_state aa_fsm_next(aa_state s, aa_event e);
bool aa_state_terminal(aa_state s);
bool aa_state_waiting(aa_state s); /* needs a human or another job */
const char *aa_state_name(aa_state s);
const char *aa_event_name(aa_event e);
int aa_state_parse(const char *s); /* -1 if unknown */
#endif
