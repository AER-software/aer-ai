/* Transport policy shared by the host listener and every client (desktop, phone, tablet). */
#include "remote.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>

bool aa_remote_private_addr(const struct sockaddr *sa, bool *loop) {
    *loop = false;
    if (sa->sa_family == AF_INET) {
        uint32_t a = ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr);
        if ((a >> 24) == 127) { *loop = true; return true; }
        return (a & 0xFFC00000u) == 0x64400000u; /* 100.64.0.0/10: Tailscale (WireGuard) */
    }
    if (sa->sa_family == AF_INET6) {
        const unsigned char *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
        static const unsigned char lo[16] = { [15] = 1 };
        if (!memcmp(b, lo, 16)) { *loop = true; return true; }
        static const unsigned char ts[6] = { 0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0 }; /* fd7a:115c:a1e0::/48 */
        return !memcmp(b, ts, 6);
    }
    return false;
}
