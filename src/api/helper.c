/* F093 per-user host helper on a trusted remote host: upload to a temporary file, verify its
 * SHA-256, ask the new binary what it speaks (capability negotiation), then switch one symlink
 * atomically under ~/.local/share/aer-ai (no root); health check through the link, roll back on
 * failure. A partial upload or an incompatible binary never touches the installed one. */
#include "cmd_int.h"
#include "platform/digest.h"
#include "platform/proc.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT ".local/share/aer-ai"          /* relative to the remote home (ssh starts there) */
#define LINK ROOT "/bin/aer-ai"
#define OUR_API 1

static bool version_ok(const char *v) {
    if (!v || !*v || strlen(v) > 40 || *v == '.' || *v == '-') return false;
    for (; *v; v++) if (!(isalnum((unsigned char)*v) || strchr("._-", *v))) return false;
    return true;
}

/* ssh to the host running a fixed shell line; optional stdin bytes; output into out */
/* merge: stderr joins out (messages); otherwise stdout alone is kept and stderr discarded (file bytes). Over cap: E_INVALID */
static int ssh_exec(aa_host *h, const char *host_id, const char *line, const void *in, size_t inn, aa_buf *out, size_t cap, bool merge, aa_buf *err) {
    aa_strv v = {0}; int rc = cmd_host_ssh_argv(h, host_id, &v, err); if (rc) { aa_strv_free(&v); return rc; }
    aa_strv_push(&v, line);
    signal(SIGPIPE, SIG_IGN); /* a host that hangs up mid-upload is an error, not a crash (the host server ignores it too) */
    aa_proc p; aa_spawn_opts o = { .argv = (const char *const *)v.v, .merge_stderr = merge }; bool over = false;
    if (aa_proc_spawn(&p, &o)) { aa_strv_free(&v); aa_buf_puts(err, "could not start ssh"); return E_UNAVAILABLE; }
    aa_strv_free(&v);
    size_t off = 0; int64_t end = aa_mono_ms() + 120000;
    if (!in || !inn) { close(p.in); p.in = -1; } else aa_set_nonblock(p.in);
    for (;;) { /* write stdin and drain output together, so neither side can block the other */
        struct pollfd pf[3] = { { p.out, POLLIN, 0 }, { p.in, POLLOUT, 0 }, { p.err, POLLIN, 0 } }; /* a closed end is -1, which poll skips */
        int64_t left = end - aa_mono_ms(); if (left <= 0) { aa_proc_stop(&p, 100, 100); aa_proc_close_fds(&p); aa_buf_puts(err, "the host did not answer in time"); return E_UNAVAILABLE; }
        if (poll(pf, 3, (int)left) < 0) continue;
        if (p.err >= 0 && (pf[2].revents & (POLLIN | POLLHUP | POLLERR))) { char b[4096]; if (read(p.err, b, sizeof b) <= 0) { close(p.err); p.err = -1; } } /* discarded, never left to fill */
        if (p.in >= 0 && (pf[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t k = write(p.in, (const char *)in + off, inn - off > 65536 ? 65536 : inn - off);
            if (k > 0) off += (size_t)k;
            if (k < 0 && errno != EAGAIN) off = inn;
            if (off >= inn) { close(p.in); p.in = -1; }
        }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char b[4096]; ssize_t k = read(p.out, b, sizeof b);
            if (k <= 0) break;
            if (out->n + (size_t)k <= cap) aa_buf_put(out, b, (size_t)k); else { over = true; if (!merge) break; } /* a file over the limit: stop reading */
        }
    }
    if (p.in >= 0) { close(p.in); p.in = -1; }
    if (over && !merge) { aa_proc_stop(&p, 100, 100); aa_proc_close_fds(&p); aa_buf_puts(err, "the file is larger than allowed"); return E_INVALID; }
    aa_proc_wait(&p, 10000); aa_proc_close_fds(&p);
    int code = aa_proc_exit_code(&p);
    return code ? -code : 0;
}
int cmd_ssh_run(aa_host *h, const char *host_id, const char *line, const void *in, size_t inn, aa_buf *out, aa_buf *err) {
    return ssh_exec(h, host_id, line, in, inn, out, 1u << 20, true, err);
}
int cmd_ssh_fetch(aa_host *h, const char *host_id, const char *line, aa_buf *out, size_t cap, aa_buf *err) {
    return ssh_exec(h, host_id, line, NULL, 0, out, cap, false, err);
}

/* `aer-ai --json version` through path on the host: 0 and fields, or <0 */
static int probe(aa_host *h, const char *host_id, const char *path, char ver[48], int *api, aa_buf *err) {
    char line[512]; snprintf(line, sizeof line, "'%s' --json version", path);
    aa_buf o = {0}; int r = cmd_ssh_run(h, host_id, line, NULL, 0, &o, err);
    const char *pe; aj *j = r ? NULL : aj_parse(o.p ? o.p : "", o.n, &pe); aa_buf_free(&o);
    if (!j) return -1;
    snprintf(ver, 48, "%s", aj_str(j, "version", "")); *api = (int)aj_num(j, "api", 0); aj_free(j);
    return 0;
}

CMD(c_hosts_install_helper) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer installs software on hosts");
    const char *id = sarg(a, "host_id"), *art = sarg(a, "artifact"), *ver = sarg(a, "version");
    if (!version_ok(ver)) FAIL(E_INVALID, "version: letters, digits, . _ - (the artifact's own version)");
    int fd = art ? open(art, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1; struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (256ll << 20)) { if (fd >= 0) close(fd); FAIL(E_INVALID, "artifact: a regular file up to 256 MiB"); }
    size_t n = (size_t)st.st_size; char *buf = malloc(n); size_t got = 0;
    while (buf && got < n) { ssize_t k = read(fd, buf + got, n - got); if (k <= 0) break; got += (size_t)k; }
    close(fd); if (!buf || got != n) { free(buf); FAIL(E_INTERNAL, "could not read the artifact"); }
    char sha[65]; aa_sha256_hex(buf, n, sha);
    if (sarg(a, "sha256") && strcmp(sarg(a, "sha256"), sha)) { free(buf); FAIL(E_INVALID, "the artifact does not match the expected sha256"); }
    unsigned char rb[8]; char tag[17]; aa_random(rb, sizeof rb); for (int i = 0; i < 8; i++) snprintf(tag + 2 * i, 3, "%02x", rb[i]);
    char inc[128]; snprintf(inc, sizeof inc, ROOT "/incoming/%s", tag);
    char line[1200]; aa_buf o = {0};
    /* 1 upload into a private temporary file */
    snprintf(line, sizeof line, "umask 077 && mkdir -p " ROOT "/incoming && cat > %s", inc);
    int r = cmd_ssh_run(h, id, line, buf, n, &o, err); free(buf);
    if (r > 0) { aa_buf_free(&o); return r; }
    if (r) { aa_buf_free(&o); FAIL(E_UNAVAILABLE, "the upload failed; the installed helper is unchanged"); }
    /* 2 verify what arrived */
    o.n = 0;
    snprintf(line, sizeof line, "(shasum -a 256 %s 2>/dev/null || sha256sum %s) | cut -c1-64", inc, inc);
    r = cmd_ssh_run(h, id, line, NULL, 0, &o, err);
    bool same = !r && o.n >= 64 && !memcmp(o.p, sha, 64);
    snprintf(line, sizeof line, "rm -f %s", inc);
    if (!same) { aa_buf o2 = {0}; cmd_ssh_run(h, id, line, NULL, 0, &o2, err); aa_buf_free(&o2); aa_buf_free(&o); FAIL(E_CONFLICT, "the uploaded file did not match (partial or changed upload); it was removed and the installed helper is unchanged"); }
    /* 3 capability negotiation with the new binary itself */
    snprintf(line, sizeof line, "chmod 700 %s", inc); o.n = 0; cmd_ssh_run(h, id, line, NULL, 0, &o, err);
    char nv[48] = ""; int api = 0;
    if (probe(h, id, inc, nv, &api, err) || api != OUR_API || strcmp(nv, ver)) {
        snprintf(line, sizeof line, "rm -f %s", inc); o.n = 0; cmd_ssh_run(h, id, line, NULL, 0, &o, err); aa_buf_free(&o);
        FAIL(E_CONFLICT, "the new helper is not compatible (it reports version '%s', api %d; this computer needs version %s, api %d); the installed helper is unchanged", nv, api, ver, OUR_API);
    }
    /* 4 install beside the others, then switch the link in one rename */
    const aj *x = obj_get(h, AC_COLL_HOSTS, id); char prev[48]; snprintf(prev, sizeof prev, "%s", aj_str(x, "helper_version", ""));
    snprintf(line, sizeof line, "mkdir -p " ROOT "/versions/%s " ROOT "/bin && mv -f %s " ROOT "/versions/%s/aer-ai && ln -sf ../versions/%s/aer-ai " ROOT "/bin/.aer-ai.%s && mv -f " ROOT "/bin/.aer-ai.%s " LINK,
             ver, inc, ver, ver, tag, tag);
    o.n = 0; r = cmd_ssh_run(h, id, line, NULL, 0, &o, err);
    if (r) { aa_buf_free(&o); FAIL(E_UNAVAILABLE, "installing failed before the switch; the installed helper is unchanged"); }
    /* 5 health check through the link; roll back if it fails */
    char hv[48] = ""; int hapi = 0;
    if (probe(h, id, LINK, hv, &hapi, err) || strcmp(hv, ver) || hapi != OUR_API) {
        if (*prev) { snprintf(line, sizeof line, "ln -sf ../versions/%s/aer-ai " ROOT "/bin/.aer-ai.%s && mv -f " ROOT "/bin/.aer-ai.%s " LINK, prev, tag, tag); o.n = 0; cmd_ssh_run(h, id, line, NULL, 0, &o, err); }
        aa_buf_free(&o); FAIL(E_CONFLICT, "the health check failed after the switch; %s", *prev ? "rolled back to the previous helper" : "no previous helper to roll back to");
    }
    aa_buf_free(&o);
    aj *x2 = aj_clone(x); aj_set_str(x2, "helper_version", ver); aj_set_str(x2, "helper_sha256", sha); aj_set_str(x2, "aer_path", LINK);
    if (*prev && strcmp(prev, ver)) aj_set_str(x2, "helper_previous", prev);
    aa_host_put(h, AC_COLL_HOSTS, id, x2);
    jw_kstr(w, "version", ver); jw_kstr(w, "sha256", sha); jw_kint(w, "api", api); jw_kstr(w, "path", LINK); if (*prev) jw_kstr(w, "previous", prev);
    return 0;
}

CMD(c_hosts_helper_rollback) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer manages host software");
    const char *id = sarg(a, "host_id"); const aj *x = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    char prev[48], cur[48]; snprintf(prev, sizeof prev, "%s", aj_str(x, "helper_previous", "")); snprintf(cur, sizeof cur, "%s", aj_str(x, "helper_version", ""));
    if (!*prev) FAIL(E_CONFLICT, "no previous helper version to roll back to");
    char line[600]; aa_buf o = {0};
    snprintf(line, sizeof line, "ln -sf ../versions/%s/aer-ai " ROOT "/bin/.aer-ai.rb && mv -f " ROOT "/bin/.aer-ai.rb " LINK, prev);
    int r = cmd_ssh_run(h, id, line, NULL, 0, &o, err); aa_buf_free(&o);
    if (r) FAIL(E_UNAVAILABLE, "could not switch back on the host");
    char hv[48] = ""; int api = 0;
    if (probe(h, id, LINK, hv, &api, err) || strcmp(hv, prev)) FAIL(E_CONFLICT, "the previous helper did not pass its health check");
    aj *x2 = aj_clone(x); aj_set_str(x2, "helper_version", prev); aj_set_str(x2, "helper_previous", cur); aa_host_put(h, AC_COLL_HOSTS, id, x2);
    jw_kstr(w, "version", prev);
    return 0;
}

CMD(c_hosts_helper_uninstall) {
    if (!local_person(c)) FAIL(E_DENIED, "a person at this computer manages host software");
    const char *id = sarg(a, "host_id"); const aj *x = id ? obj_get(h, AC_COLL_HOSTS, id) : NULL;
    if (!x) FAIL(E_NOT_FOUND, "no host %s", id ? id : "");
    if (!sarg(a, "confirm_name") || strcmp(sarg(a, "confirm_name"), aj_str(x, "address", ""))) FAIL(E_CONFLICT, "confirm_name must be the host's address: %s", aj_str(x, "address", ""));
    aa_buf o = {0};
    int r = cmd_ssh_run(h, id, "[ -x " LINK " ] && " LINK " host stop >/dev/null 2>&1; rm -rf " ROOT, NULL, 0, &o, err); aa_buf_free(&o);
    if (r) FAIL(E_UNAVAILABLE, "could not remove the helper on the host");
    aj *x2 = aj_clone(x); aj_del(x2, "helper_version"); aj_del(x2, "helper_previous"); aj_del(x2, "helper_sha256"); aj_del(x2, "aer_path");
    aa_host_put(h, AC_COLL_HOSTS, id, x2);
    jw_kbool(w, "removed", true);
    return 0;
}
