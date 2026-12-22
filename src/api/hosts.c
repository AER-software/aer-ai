/* F092 host picker: SSH aliases from the person's ssh config and opt-in Tailscale devices are
 * listed only when asked (reading a local file or the local tailscale client; nothing on the
 * network). Hosts can be added by hand. The first verify shows the host key fingerprints; a person
 * pins one, and from then on ssh itself checks it against aer's own known_hosts file
 * (StrictHostKeyChecking=yes), so a changed host key blocks the connection. */
#include "cmd_int.h"
#include <ctype.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

static bool addr_ok(const char *s) {
    if (!s || !*s || *s == '-' || strlen(s) > 253) return false;
    for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '.' || *s == '-' || *s == ':' || *s == '_' || *s == '%')) return false;
    return true;
}
static bool user_ok(const char *s) { if (!s || !*s || *s == '-' || strlen(s) > 64) return false; for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '.' || *s == '-' || *s == '_')) return false; return true; }
static int port_of(const aj *x) { int p = (int)aj_num(x, "port", 22); return p > 0 && p < 65536 ? p : 22; }

/* ---- ssh config ---- */
static void flush(aa_jw *w, int *n, char names[16][128], int nn, const char *hn, const char *user, const char *port, const char *jump) {
    for (int i = 0; i < nn && *n < 500; i++) {
        jw_obj(w); jw_kstr(w, "alias", names[i]); jw_kstr(w, "address", *hn ? hn : names[i]);
        if (*user) jw_kstr(w, "user", user);
        jw_kint(w, "port", *port ? atoi(port) : 22);
        if (*jump) jw_kstr(w, "proxy_jump", jump);
        jw_kstr(w, "source", "ssh"); jw_end_obj(w); (*n)++;
    }
}
static void ssh_parse(const char *path, int depth, aa_jw *w, int *n) {
    if (depth > 4 || *n >= 500) return;
    FILE *f = fopen(path, "r"); if (!f) return;
    char line[1024]; char names[16][128]; int nn = 0; char hn[256] = "", user[65] = "", port[8] = "", jump[256] = "";
#define FLUSH() do { flush(w, n, names, nn, hn, user, port, jump); nn = 0; hn[0] = user[0] = port[0] = jump[0] = 0; } while (0)
    while (fgets(line, sizeof line, f)) {
        char *p = line; while (isspace((unsigned char)*p)) p++;
        if (!*p || *p == '#') continue;
        char *k = p; while (*p && !isspace((unsigned char)*p) && *p != '=') p++;
        size_t kl = (size_t)(p - k); while (*p && (isspace((unsigned char)*p) || *p == '=')) p++;
        char *v = p; size_t vl = strcspn(v, "\r\n"); while (vl && isspace((unsigned char)v[vl - 1])) vl--; v[vl] = 0;
        if (kl == 4 && !strncasecmp(k, "host", 4)) {
            FLUSH();
            for (char *t = strtok(v, " \t"); t && nn < 16; t = strtok(NULL, " \t"))
                if (!strpbrk(t, "*?!") && addr_ok(t)) snprintf(names[nn++], sizeof names[0], "%s", t);
        } else if (kl == 5 && !strncasecmp(k, "match", 5)) { FLUSH(); }
        else if (kl == 7 && !strncasecmp(k, "include", 7) && !nn) {
            char inc[PATH_MAX];
            if (*v == '/') snprintf(inc, sizeof inc, "%s", v);
            else if (v[0] == '~' && v[1] == '/') snprintf(inc, sizeof inc, "%s%s", getenv("HOME") ? getenv("HOME") : "", v + 1);
            else { char d[PATH_MAX]; snprintf(d, sizeof d, "%s", path); char *sl = strrchr(d, '/'); if (sl) *sl = 0; snprintf(inc, sizeof inc, "%s/%s", d, v); }
            if (!strpbrk(inc, "*?[")) ssh_parse(inc, depth + 1, w, n); /* shortcut: no glob includes, add glob() if people use them */
        }
        else if (!nn) continue;
        else if (kl == 8 && !strncasecmp(k, "hostname", 8) && addr_ok(v)) snprintf(hn, sizeof hn, "%s", v);
        else if (kl == 4 && !strncasecmp(k, "user", 4) && user_ok(v)) snprintf(user, sizeof user, "%s", v);
        else if (kl == 4 && !strncasecmp(k, "port", 4) && atoi(v) > 0 && atoi(v) < 65536) snprintf(port, sizeof port, "%d", atoi(v));
        else if (kl == 9 && !strncasecmp(k, "proxyjump", 9)) snprintf(jump, sizeof jump, "%.255s", v);
    }
    FLUSH();
#undef FLUSH
    fclose(f);
}

static const char *tailscale_exe(char *buf, size_t n) {
    const char *o = getenv("AER_AI_TAILSCALE"); /* tests: a stand-in client */
    if (o && *o) return o;
    return aa_which("tailscale", NULL, buf, n) ? NULL : buf;
}

CMD(c_hosts_discover) {
    if (!local_person(c)) FAIL(E_DENIED, "hosts are found by a person at this computer");
    const char *src = sarg(a, "source");
    jw_key(w, "candidates"); jw_arr(w);
    int n = 0;
    if (!strcmp(src, "ssh")) {
        char path[PATH_MAX];
        if (sarg(a, "config_path")) snprintf(path, sizeof path, "%s", sarg(a, "config_path"));
        else snprintf(path, sizeof path, "%s/.ssh/config", getenv("HOME") ? getenv("HOME") : "");
        ssh_parse(path, 0, w, &n);
    } else {
        char exe[PATH_MAX]; const char *ts = tailscale_exe(exe, sizeof exe);
        if (!ts) { jw_end_arr(w); FAIL(E_UNAVAILABLE, "tailscale is not installed here"); }
        static char out[1 << 20]; int code = -1;
        const char *argv[] = { ts, "status", "--json", NULL };
        if (aa_run_capture(argv, NULL, 10000, out, sizeof out, &code) || code) { jw_end_arr(w); FAIL(E_UNAVAILABLE, "tailscale status failed (is it signed in?)"); }
        const char *e; aj *j = aj_parse(out, strlen(out), &e);
        for (const aj *p = j && aj_get(j, "Peer") ? aj_get(j, "Peer")->child : NULL; p && n < 500; p = p->next, n++) {
            char dn[256]; snprintf(dn, sizeof dn, "%s", aj_str(p, "DNSName", "")); size_t L = strlen(dn); if (L && dn[L - 1] == '.') dn[L - 1] = 0;
            const aj *ips = aj_get(p, "TailscaleIPs"); const char *ip = ips && ips->child ? ips->child->s : "";
            const char *addr = addr_ok(dn) ? dn : ip;
            if (!addr_ok(addr)) continue;
            jw_obj(w); jw_kstr(w, "alias", aj_str(p, "HostName", addr)); jw_kstr(w, "address", addr); jw_kint(w, "port", 22);
            jw_kbool(w, "online", aj_bool(p, "Online", false)); jw_kstr(w, "os", aj_str(p, "OS", "")); jw_kstr(w, "source", "tailscale"); jw_end_obj(w);
        }
        aj_free(j);
    }
    jw_end_arr(w);
    jw_kstr(w, "note", "nothing was saved or contacted; add a host to use it");
    return 0;
}

CMD(c_hosts_add) {
    if (!local_person(c)) FAIL(E_DENIED, "hosts are added by a person at this computer");
    const char *name = sarg(a, "name"), *addr = sarg(a, "address");
    if (!name || !*name || strlen(name) > 80) FAIL(E_INVALID, "name is required");
    if (!addr_ok(addr)) FAIL(E_INVALID, "address: a host name or IP (letters, digits, . - : _ %%), not starting with -");
    if (sarg(a, "user") && !user_ok(sarg(a, "user"))) FAIL(E_INVALID, "user: letters, digits, . - _");
    int port = AJ_INT(int, a, "port", 22); if (port < 1 || port > 65535) FAIL(E_INVALID, "port is 1-65535");
    char id[48]; aa_host_new_id(h, "h", id);
    aj *x = aj_new(AJ_OBJ); aj_set_str(x, "name", name); aj_set_str(x, "address", addr); aj_set_num(x, "port", port);
    if (sarg(a, "user")) aj_set_str(x, "user", sarg(a, "user"));
    aj_set_str(x, "source", sarg(a, "source") ? sarg(a, "source") : "manual"); aj_set_str(x, "status", "unverified");
    aa_host_put(h, AC_COLL_HOSTS, id, x);
    jw_kstr(w, "host_id", id); jw_kstr(w, "status", "unverified");
    return 0;
}

/* the host's current keys: (line, fingerprint) pairs from ssh-keyscan and ssh-keygen -lf */
static int scan_keys(aa_host *h, const aj *x, aj **lines, aj **fps, aa_buf *err) {
    char ksb[PATH_MAX], kgb[PATH_MAX]; /* spawned without a PATH search: resolve both tools */
    const char *ks = getenv("AER_AI_SSH_KEYSCAN"); /* tests: a stand-in */
    if (!ks || !*ks) ks = aa_which("ssh-keyscan", NULL, ksb, sizeof ksb) ? NULL : ksb;
    if (!ks || aa_which("ssh-keygen", NULL, kgb, sizeof kgb)) { aa_buf_puts(err, "ssh-keyscan and ssh-keygen (OpenSSH) are needed to read host keys"); return -1; }
    char port[8]; snprintf(port, sizeof port, "%d", port_of(x));
    static char out[65536]; int code = -1;
    const char *argv[] = { ks, "-T", "5", "-p", port, aj_str(x, "address", ""), NULL };
    if (aa_run_capture(argv, NULL, 15000, out, sizeof out, &code) || !strstr(out, "ssh-")) { aa_buf_printf(err, "could not read %s's host key (unreachable, or no ssh server)", aj_str(x, "address", "")); return -1; }
    *lines = aj_new(AJ_ARR); *fps = aj_new(AJ_ARR);
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s/keyscan.XXXXXX", aa_host_dir(h));
    for (char *l = out, *nl; *l; l = nl ? nl + 1 : l + strlen(l)) {
        nl = strchr(l, '\n'); if (nl) *nl = 0;
        if (*l == '#' || (!strstr(l, " ssh-") && !strstr(l, " ecdsa-"))) continue;
        int fd = mkstemp(tmp); if (fd < 0) continue;
        size_t L = strlen(l); bool wr = write(fd, l, L) == (ssize_t)L && write(fd, "\n", 1) == 1; close(fd);
        static char fo[1024]; int c2 = -1; const char *kg[] = { kgb, "-l", "-E", "sha256", "-f", tmp, NULL };
        if (wr && !aa_run_capture(kg, NULL, 10000, fo, sizeof fo, &c2) && !c2) {
            char *fp = strstr(fo, "SHA256:"); if (fp) { fp[strcspn(fp, " \n")] = 0; aj_push(*fps, aj_new_str(fp)); aj_push(*lines, aj_new_str(l)); }
        }
        unlink(tmp); snprintf(tmp, sizeof tmp, "%s/keyscan.XXXXXX", aa_host_dir(h));
    }
    if (!(*fps)->len) { aj_free(*lines); aj_free(*fps); aa_buf_puts(err, "the host sent no usable keys"); return -1; }
    return 0;
}
/* aer's own known_hosts: pinned keys of trusted hosts only */
static void write_known(aa_host *h) {
    char p[PATH_MAX], t[PATH_MAX]; snprintf(p, sizeof p, "%s/ssh_known_hosts", aa_host_dir(h)); snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "w"); if (!f) return;
    aa_coll *hs = aa_host_coll(h, AC_COLL_HOSTS);
    for (size_t i = 0; i < hs->n; i++) if (!strcmp(aj_str(hs->o[i].v, "status", ""), "trusted")) {
        const aj *x = hs->o[i].v; const char *l = aj_str(x, "pinned_line", ""), *sp = strchr(l, ' ');
        if (!sp) continue;
        if (port_of(x) == 22) fprintf(f, "%s%s\n", aj_str(x, "address", ""), sp); else fprintf(f, "[%s]:%d%s\n", aj_str(x, "address", ""), port_of(x), sp);
    }
    fclose(f); chmod(t, 0600); rename(t, p);
}

CMD(c_hosts_verify) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer verifies hosts");
    const char *id = sarg(a, "host_id"); const aj *x0 = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x0) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    aj *lines, *fps; if (scan_keys(h, x0, &lines, &fps, err)) return E_UNAVAILABLE;
    aj *x = aj_clone(x0); const char *st = aj_str(x, "status", "unverified");
    if (!strcmp(st, "trusted") || !strcmp(st, "key_changed")) {
        bool same = false; for (const aj *f = fps->child; f; f = f->next) if (!strcmp(f->s, aj_str(x, "fingerprint", ""))) same = true;
        aj_set_str(x, "status", same ? "trusted" : "key_changed");
        if (!same) { aj_set(x, "offered", fps); aj_set(x, "offered_lines", lines); } else { aj_free(fps); aj_free(lines); }
        jw_kstr(w, "status", same ? "trusted" : "key_changed");
        if (!same) { jw_kstr(w, "pinned", aj_str(x, "fingerprint", "")); jw_key(w, "presented"); jw_value(w, aj_get(x, "offered")); jw_kbool(w, "blocked", true);
            jw_kstr(w, "note", "the host key changed; connections are blocked until you check it and trust the new key with replace:true"); }
    } else {
        aj_set(x, "offered", fps); aj_set(x, "offered_lines", lines); aj_set_str(x, "status", "fingerprint_shown");
        jw_kstr(w, "status", "fingerprint_shown"); jw_kbool(w, "first_connect", true); jw_key(w, "fingerprints"); jw_value(w, aj_get(x, "offered"));
        jw_kstr(w, "note", "compare a fingerprint with the host (ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub), then trust it");
    }
    aa_host_put(h, AC_COLL_HOSTS, id, x); write_known(h);
    return 0;
}
CMD(c_hosts_trust) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer trusts hosts");
    const char *id = sarg(a, "host_id"), *fp = sarg(a, "fingerprint"); const aj *x0 = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x0) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    const char *st = aj_str(x0, "status", "");
    if (!strcmp(st, "key_changed") && !aj_bool(a, "replace", false)) FAIL(E_CONFLICT, "the host key changed; pass replace:true only after checking the new fingerprint");
    if (strcmp(st, "fingerprint_shown") && strcmp(st, "key_changed")) FAIL(E_CONFLICT, "verify the host first; its fingerprints are shown then");
    const aj *of = aj_get(x0, "offered"), *ol = aj_get(x0, "offered_lines"); const char *line = NULL;
    for (size_t i = 0; of && i < of->len; i++) if (fp && !strcmp(aj_at(of, i)->s, fp)) line = aj_at(ol, i)->s;
    if (!line) FAIL(E_INVALID, "that fingerprint is not one the host presented");
    aj *x = aj_clone(x0); aj_set_str(x, "fingerprint", fp); aj_set_str(x, "pinned_line", line); aj_set_str(x, "status", "trusted");
    aj_del(x, "offered"); aj_del(x, "offered_lines"); aj_set_num(x, "trusted_at", (double)aa_now_ms());
    aa_host_put(h, AC_COLL_HOSTS, id, x); write_known(h);
    jw_kstr(w, "status", "trusted"); jw_kstr(w, "fingerprint", fp);
    return 0;
}
/* ssh argv for a trusted host: aer's pinned keys only, no prompts, no agent or X forwarding */
int cmd_host_ssh_argv(aa_host *h, const char *id, aa_strv *v, aa_buf *err) {
    const aj *x = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x) { aa_buf_printf(err, "no host %s", id ? id : ""); return E_NOT_FOUND; }
    const char *st = aj_str(x, "status", "");
    if (!strcmp(st, "key_changed")) { aa_buf_puts(err, "blocked: the host key changed since you trusted it"); return E_CONFLICT; }
    if (strcmp(st, "trusted")) { aa_buf_puts(err, "verify and trust the host's key first"); return E_CONFLICT; }
    char kh[PATH_MAX + 32], port[8]; snprintf(kh, sizeof kh, "UserKnownHostsFile=%s/ssh_known_hosts", aa_host_dir(h)); snprintf(port, sizeof port, "%d", port_of(x));
    char sshp[PATH_MAX]; const char *ov = getenv("AER_AI_SSH"); /* test stand-in, like AER_AI_GH */
    if (ov && *ov) snprintf(sshp, sizeof sshp, "%s", ov);
    else if (aa_which("ssh", NULL, sshp, sizeof sshp)) { aa_buf_puts(err, "ssh (OpenSSH) is not installed"); return E_UNAVAILABLE; }
    const char *base[] = { sshp, "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes", "-o", kh, "-o", "GlobalKnownHostsFile=/dev/null", "-o", "ForwardAgent=no", "-o", "ForwardX11=no", "-o", "ConnectTimeout=10", "-p", port, NULL };
    for (int i = 0; base[i]; i++) aa_strv_push(v, base[i]);
    if (sarg(x, "user")) { aa_strv_push(v, "-l"); aa_strv_push(v, aj_str(x, "user", "")); }
    aa_strv_push(v, "--"); aa_strv_push(v, aj_str(x, "address", ""));
    return 0;
}
CMD(c_hosts_details) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer inspects hosts");
    aa_strv v = {0}; int r = cmd_host_ssh_argv(h, sarg(a, "host_id"), &v, err); if (r) { aa_strv_free(&v); return r; }
    aa_strv_push(&v, "uname -sm; getconf _NPROCESSORS_ONLN 2>/dev/null || nproc; (sysctl -n hw.memsize 2>/dev/null || awk '/MemTotal/{print $2*1024}' /proc/meminfo); df -Pk . | tail -1 | awk '{print $4*1024}'; for a in claude codex gemini opencode; do command -v $a >/dev/null && echo agent:$a; done");
    static char out[8192]; int code = -1;
    int rr = aa_run_capture((const char *const *)v.v, NULL, 20000, out, sizeof out, &code); aa_strv_free(&v);
    if (rr || code) { const aj *x = obj_get(h, AC_COLL_HOSTS, sarg(a, "host_id")); FAIL(E_UNAVAILABLE, "could not reach %s (ssh exit %d; a changed key also stops here)", aj_str(x, "address", ""), code); }
    char *l[4] = {0}; int n = 0;
    jw_kstr(w, "status", "connected"); jw_key(w, "agents"); jw_arr(w);
    for (char *p = strtok(out, "\n"); p; p = strtok(NULL, "\n")) { if (!strncmp(p, "agent:", 6)) jw_str(w, p + 6); else if (n < 4) l[n++] = p; }
    jw_end_arr(w);
    if (l[0]) jw_kstr(w, "os", l[0]);
    if (l[1]) jw_kint(w, "cpus", atoll(l[1]));
    if (l[2]) jw_kint(w, "memory_bytes", atoll(l[2]));
    if (l[3]) jw_kint(w, "disk_free_bytes", atoll(l[3]));
    return 0;
}
CMD(c_hosts_forget) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer forgets hosts");
    const char *id = sarg(a, "host_id"); if (!id || !obj_get(h, AC_COLL_HOSTS, id)) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    aa_host_del(h, AC_COLL_HOSTS, id); write_known(h); jw_kbool(w, "forgotten", true);
    jw_kstr(w, "note", "access removed; nothing on the host was changed");
    return 0;
}
