#ifndef AA_SERVER_H
#define AA_SERVER_H
#include "host/host.h"
#include <stddef.h>
/* Serves until stopped or idle for idle_exit_ms (-1 = never). -EEXIST if another host runs. */
int aa_host_serve(aa_host *h, const char *dir, int idle_exit_ms, int tcp_fd); /* tcp_fd: device listener or -1 */
int aa_sock_path(const char *dir, char *out, size_t n);
#endif
