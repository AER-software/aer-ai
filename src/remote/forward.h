#ifndef AA_FORWARD_H
#define AA_FORWARD_H
/* F055: forward a held port to paired devices, on its own port beside the device listener */
#include "core/json.h"
#include <poll.h>
#include <stdbool.h>
typedef bool (*aa_fwd_ok_fn)(int port, bool listening, const char *device); /* still held by aer (and, when asked, listening), and the device that asked still paired with work scope ("" = the host computer) */
void aa_fwd_set_listener(int dev_fd, aa_fwd_ok_fn ok);
bool cmd_port_ok(int port, bool listening, const char *device); /* api/ports.c: the check the server passes in */
int aa_fwd_open(int target, const char *device, char *url, size_t un, aa_buf *err); /* the forward's port, or -1 with err */
void aa_fwd_close_target(int target);
void aa_fwd_shutdown(void);
int aa_fwd_pollfds(struct pollfd *pf, int max, int *timeout_ms);
void aa_fwd_process(struct pollfd *pf, int n);
#endif
