#ifndef AA_SERVER_H
#define AA_SERVER_H
#include "host/host.h"
#include <stddef.h>
/* Takes the state's host lock (waiting up to 3 s for a predecessor's idle exit): the fd, or -EEXIST.
 * Take it before aa_host_open, so nothing else (another host, `aer-ai data`) changes the state after it is read. */
int aa_host_lock(const char *dir);
/* Serves until stopped or idle for idle_exit_ms (-1 = never), owning lock_fd from aa_host_lock (closed on return). */
int aa_host_serve(aa_host *h, const char *dir, int idle_exit_ms, int tcp_fd, int lock_fd); /* tcp_fd: device listener or -1 */
int aa_sock_path(const char *dir, char *out, size_t n);
#endif
