#include "fsm.h"
#include <string.h>

static const char *const SN[AA_ST__COUNT] = {
    "queued", "starting", "running", "waiting_approval", "waiting_reply", "waiting_child", "paused",
    "rate_limited", "cancel_pending", "completing", "succeeded", "failed", "cancelled", "interrupted",
    "uncertain",
};
static const char *const EN[AA_EV__COUNT] = {
    "start", "spawned", "spawn_failed", "ask_approval", "ask_question", "wait_child", "resolved",
    "pause", "resume", "rate_limit", "rate_reset", "finishing", "exit_ok", "exit_fail", "cancel",
    "cancel_done", "timeout", "host_crash", "reconciled_ok", "reconciled_fail",
};

#define X AA_ST_INVALID
/* Rows: state. Columns: event, in aa_event order. */
static const signed char T[AA_ST__COUNT][AA_EV__COUNT] = {
/*                 start          spawned        spawn_failed  ask_appr            ask_q             wait_child        resolved        pause         resume          rate_limit         rate_reset      finishing          exit_ok          exit_fail     cancel              cancel_done      timeout        host_crash         rec_ok           rec_fail */
/* queued     */ { AA_ST_STARTING, X,            X,            X,                  X,                X,                X,              AA_ST_PAUSED, X,              X,                 X,              X,                 X,               X,            AA_ST_CANCELLED,    X,               AA_ST_FAILED,  X,                 X,               X },
/* starting   */ { X,              AA_ST_RUNNING, AA_ST_FAILED, X,                 X,                X,                X,              X,            X,              X,                 X,              X,                 AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             AA_ST_FAILED,  AA_ST_INTERRUPTED, X,               X },
/* running    */ { X,              X,            X,            AA_ST_WAIT_APPROVAL, AA_ST_WAIT_REPLY, AA_ST_WAIT_CHILD, X,              AA_ST_PAUSED, X,              AA_ST_RATE_LIMITED, X,             AA_ST_COMPLETING,  AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             AA_ST_FAILED,  AA_ST_UNCERTAIN,   X,               X },
/* wait_appr  */ { X,              X,            X,            AA_ST_WAIT_APPROVAL, AA_ST_WAIT_REPLY, X,                AA_ST_RUNNING,  AA_ST_PAUSED, X,              X,                 X,              X,                 AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             AA_ST_RUNNING, AA_ST_INTERRUPTED, X,               X },
/* wait_reply */ { X,              X,            X,            AA_ST_WAIT_APPROVAL, AA_ST_WAIT_REPLY, X,                AA_ST_RUNNING,  AA_ST_PAUSED, X,              X,                 X,              X,                 AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             AA_ST_RUNNING, AA_ST_INTERRUPTED, X,               X },
/* wait_child */ { X,              X,            X,            AA_ST_WAIT_APPROVAL, AA_ST_WAIT_REPLY, AA_ST_WAIT_CHILD, AA_ST_RUNNING,  AA_ST_PAUSED, X,              X,                 X,              X,                 AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             AA_ST_RUNNING, AA_ST_INTERRUPTED, X,               X },
/* paused     */ { X,              X,            X,            X,                  X,                X,                X,              AA_ST_PAUSED, AA_ST_RUNNING,  X,                 X,              X,                 AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             X,             AA_ST_INTERRUPTED, X,               X },
/* rate_lim   */ { X,              X,            X,            X,                  X,                X,                X,              AA_ST_PAUSED, X,              AA_ST_RATE_LIMITED, AA_ST_RUNNING, X,                 AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             AA_ST_FAILED,  AA_ST_INTERRUPTED, X,               X },
/* cancel_pnd */ { X,              X,            X,            X,                  X,                X,                X,              X,            X,              X,                 X,              X,                 AA_ST_SUCCEEDED, AA_ST_CANCELLED, AA_ST_CANCEL_PENDING, AA_ST_CANCELLED, AA_ST_CANCELLED, AA_ST_UNCERTAIN, X,           X },
/* completing */ { X,              X,            X,            X,                  X,                X,                X,              X,            X,              X,                 X,              AA_ST_COMPLETING,  AA_ST_SUCCEEDED, AA_ST_FAILED, AA_ST_CANCEL_PENDING, X,             AA_ST_FAILED,  AA_ST_UNCERTAIN,   X,               X },
/* succeeded  */ { X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X },
/* failed     */ { X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X },
/* cancelled  */ { X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X },
/* interrupted*/ { X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, AA_ST_SUCCEEDED, AA_ST_FAILED },
/* uncertain  */ { X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, X, AA_ST_SUCCEEDED, AA_ST_FAILED },
};
#undef X

aa_state aa_fsm_next(aa_state s, aa_event e) {
    if ((int)s < 0 || s >= AA_ST__COUNT || (int)e < 0 || e >= AA_EV__COUNT) return AA_ST_INVALID;
    return (aa_state)T[s][e];
}
bool aa_state_terminal(aa_state s) { return s == AA_ST_SUCCEEDED || s == AA_ST_FAILED || s == AA_ST_CANCELLED; }
bool aa_state_waiting(aa_state s) { return s == AA_ST_WAIT_APPROVAL || s == AA_ST_WAIT_REPLY || s == AA_ST_WAIT_CHILD; }
const char *aa_state_name(aa_state s) { return (int)s >= 0 && s < AA_ST__COUNT ? SN[s] : "invalid"; }
const char *aa_event_name(aa_event e) { return (int)e >= 0 && e < AA_EV__COUNT ? EN[e] : "invalid"; }
int aa_state_parse(const char *s) {
    for (int i = 0; i < AA_ST__COUNT; i++) if (!strcmp(SN[i], s)) return i;
    return -1;
}
