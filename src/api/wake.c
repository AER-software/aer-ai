/* F097 Wake-on-LAN for registered hosts: a person sets the host's MAC and broadcast address, and
 * a wake packet is sent only when someone asks (an offline host stays offline otherwise). Setup
 * diagnostics explain what is missing. Shutdown of a trusted host needs its exact name typed. */
#include "cmd_int.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static bool parse_mac(const char *s, unsigned char m[6]) {
    if (!s || strlen(s) != 17) return false;
    for (int i = 0; i < 6; i++) {
        if (!isxdigit((unsigned char)s[3 * i]) || !isxdigit((unsigned char)s[3 * i + 1]) || (i < 5 && s[3 * i + 2] != ':' && s[3 * i + 2] != '-')) return false;
        char b[3] = { s[3 * i], s[3 * i + 1], 0 }; m[i] = (unsigned char)strtoul(b, NULL, 16);
    }
    return true;
}

CMD(c_hosts_set_wake) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer sets up wake");
    const char *id = sarg(a, "host_id"); const aj *x0 = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x0) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    unsigned char m[6]; if (!parse_mac(sarg(a, "mac"), m)) FAIL(E_INVALID, "mac looks like aa:bb:cc:dd:ee:ff");
    const char *bc = sarg(a, "broadcast") ? sarg(a, "broadcast") : "255.255.255.255";
    struct in_addr ia; if (inet_pton(AF_INET, bc, &ia) != 1) FAIL(E_INVALID, "broadcast is an IPv4 address (the LAN's broadcast, e.g. 192.168.1.255)");
    int port = AJ_INT(int, a, "port", 9); if (port != 7 && port != 9 && !(port >= 1024 && port < 65536)) FAIL(E_INVALID, "port is 7, 9 or 1024-65535");
    aj *x = aj_clone(x0); aj_set_str(x, "wake_mac", sarg(a, "mac")); aj_set_str(x, "wake_broadcast", bc); aj_set_num(x, "wake_port", port);
    aa_host_put(h, AC_COLL_HOSTS, id, x);
    jw_kbool(w, "wake_ready", true);
    return 0;
}
CMD(c_hosts_wake) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer wakes hosts");
    const char *id = sarg(a, "host_id"); const aj *x = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    jw_key(w, "diagnostics"); jw_arr(w); /* what setup is missing, in order */
    bool ready = true; unsigned char m[6]; struct in_addr ia;
    if (!parse_mac(aj_str(x, "wake_mac", ""), m)) { jw_str(w, "no MAC address set (hosts.set_wake); find it on the host with `ifconfig` or `ip link`"); ready = false; }
    if (inet_pton(AF_INET, aj_str(x, "wake_broadcast", ""), &ia) != 1) { jw_str(w, "no broadcast address set"); ready = false; }
    if (ready) jw_str(w, "the host must have Wake-on-LAN enabled in its firmware/OS settings and be on the same network segment");
    jw_end_arr(w);
    if (!ready) FAIL(E_INVALID, "wake is not set up for this host");
    unsigned char pkt[102]; memset(pkt, 0xff, 6); for (int i = 0; i < 16; i++) memcpy(pkt + 6 + 6 * i, m, 6);
    int fd = socket(AF_INET, SOCK_DGRAM, 0); if (fd < 0) FAIL(E_INTERNAL, "no socket");
    int on = 1; setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);
    struct sockaddr_in sa = {0}; sa.sin_family = AF_INET; sa.sin_addr = ia; sa.sin_port = htons((uint16_t)aj_num(x, "wake_port", 9));
    ssize_t k = sendto(fd, pkt, sizeof pkt, 0, (struct sockaddr *)&sa, sizeof sa); close(fd);
    if (k != (ssize_t)sizeof pkt) FAIL(E_UNAVAILABLE, "the wake packet could not be sent to %s", aj_str(x, "wake_broadcast", ""));
    jw_kbool(w, "sent", true); jw_kstr(w, "note", "sent once; check the host with hosts.verify or hosts.details in a minute");
    return 0;
}
/* shuts down a trusted host over ssh; the host's exact name must be typed to confirm */
CMD(c_hosts_shutdown) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer shuts hosts down");
    const char *id = sarg(a, "host_id"); const aj *x = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    if (!sarg(a, "confirm_name") || strcmp(sarg(a, "confirm_name"), aj_str(x, "name", ""))) FAIL(E_INVALID, "type the host's name exactly in confirm_name to shut it down");
    aa_strv v = {0}; int r = cmd_host_ssh_argv(h, id, &v, err); if (r) { aa_strv_free(&v); return r; }
    aa_strv_push(&v, "shutdown -h now 2>&1 || sudo -n shutdown -h now 2>&1"); /* -n: never prompts; fails if a password is needed */
    static char out[4096]; int code = -1; int rr = aa_run_capture((const char *const *)v.v, NULL, 20000, out, sizeof out, &code); aa_strv_free(&v);
    jw_kbool(w, "requested", !rr && code == 0); if (rr || code) jw_kstr(w, "output", out);
    return 0;
}
