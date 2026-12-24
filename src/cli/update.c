/* F015 checked updates from a local manifest and package (no network: the person brings both, e.g. from
 * an offline installer folder):
 *   update check MANIFEST           is it newer than this binary, and does the package match its SHA-256?
 *   update apply MANIFEST [--yes]   preview; with --yes keep this binary as <bin>.previous, then put the
 *                                   checked package in place with one rename (an interrupted update leaves
 *                                   the old binary where it was; a stale <bin>.new is replaced next time)
 *   update rollback [--yes]         put <bin>.previous back
 * The state format does not change between these versions, so the previous binary still reads the data.
 * shortcut: the manifest is not signed, so the hash proves the package is the one the manifest names, not who
 * made it; add a signature check (platform API, no custom crypto) before updates are fetched from a network. */
#include "update.h"
#include "core/json.h"
#include "platform/digest.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

static int read_file(const char *path, char **buf, size_t *n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > (1LL << 30)) { if (fd >= 0) close(fd); return -1; }
    *n = (size_t)st.st_size; *buf = malloc(*n ? *n : 1);
    size_t got = 0; ssize_t k;
    while (*buf && got < *n && (k = read(fd, *buf + got, *n - got)) > 0) got += (size_t)k;
    close(fd);
    if (!*buf || got != *n) { free(*buf); *buf = NULL; return -1; }
    return 0;
}
/* writes path (mode 0755) completely and durably, replacing a stale one */
static int write_exe(const char *path, const char *b, size_t n) {
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0755);
    if (fd < 0) return -1;
    size_t o = 0; ssize_t k;
    while (o < n && (k = write(fd, b + o, n - o)) > 0) o += (size_t)k;
    bool ok = o == n && !fsync(fd); close(fd);
    if (!ok) { unlink(path); return -1; }
    return 0;
}
static void sync_dir_of(const char *path) {
    char d[PATH_MAX]; snprintf(d, sizeof d, "%s", path); char *s = strrchr(d, '/'); if (s) *s = 0; else snprintf(d, sizeof d, ".");
    int fd = open(d, O_RDONLY | O_CLOEXEC); if (fd >= 0) { fsync(fd); close(fd); }
}
static int self_path(char *out, size_t cap) {
    char raw[PATH_MAX];
#ifdef __APPLE__
    uint32_t n = sizeof raw; if (_NSGetExecutablePath(raw, &n)) return -1;
#else
    ssize_t n = readlink("/proc/self/exe", raw, sizeof raw - 1); if (n <= 0) return -1; raw[n] = 0;
#endif
    char r[PATH_MAX]; if (!realpath(raw, r) || strlen(r) >= cap) return -1;
    snprintf(out, cap, "%s", r); return 0;
}
/* -1 malformed; otherwise major*1e6 + minor*1e3 + patch */
static long vnum(const char *v) {
    int a, b, c, used = 0;
    if (!v || sscanf(v, "%3d.%3d.%3d%n", &a, &b, &c, &used) != 3 || v[used] || a < 0 || b < 0 || c < 0) return -1;
    return (long)a * 1000000L + (long)b * 1000L + c;
}

typedef struct { char version[32], pkg[PATH_MAX]; char *data; size_t len; } upd;
/* reads the manifest and its package and checks the hash; prints why when it fails */
static int load(const char *mpath, upd *u) {
    memset(u, 0, sizeof *u);
    char *mb = NULL; size_t ml = 0;
    if (read_file(mpath, &mb, &ml)) { fprintf(stderr, "aer-ai: cannot read %s\n", mpath); return -1; }
    const char *err; aj *m = aj_parse(mb, ml, &err); free(mb);
    const char *prod = aj_str(m, "product", ""), *ver = aj_str(m, "version", ""), *file = aj_str(m, "file", ""), *sha = aj_str(m, "sha256", "");
    int rc = -1;
    if (!m || strcmp(prod, "aer-ai")) fprintf(stderr, "aer-ai: %s is not an aer ai update manifest\n", mpath);
    else if (vnum(ver) < 0) fprintf(stderr, "aer-ai: the manifest's version is not MAJOR.MINOR.PATCH\n");
    else if (!*file || strchr(file, '/') || !strcmp(file, ".") || !strcmp(file, "..")) fprintf(stderr, "aer-ai: the manifest's file must be a name next to it\n");
    else if (strlen(sha) != 64) fprintf(stderr, "aer-ai: the manifest has no SHA-256\n");
    else {
        char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", mpath); char *s = strrchr(dir, '/'); if (s) *s = 0; else snprintf(dir, sizeof dir, ".");
        snprintf(u->version, sizeof u->version, "%s", ver); snprintf(u->pkg, sizeof u->pkg, "%s/%s", dir, file);
        char got[65] = "";
        if (read_file(u->pkg, &u->data, &u->len)) fprintf(stderr, "aer-ai: cannot read the package %s\n", u->pkg);
        else if (aa_sha256_hex(u->data, u->len, got), strcasecmp(got, sha)) fprintf(stderr, "aer-ai: the package %s does not match the manifest's SHA-256; nothing was changed\n", u->pkg);
        else rc = 0;
    }
    aj_free(m);
    if (rc) { free(u->data); u->data = NULL; }
    return rc;
}

int aa_update_cmd(int ac, char **av) {
    const char *sub = ac > 0 ? av[0] : "", *mpath = NULL; bool yes = false;
    for (int i = 1; i < ac; i++) { if (!strcmp(av[i], "--yes")) yes = true; else if (!mpath) mpath = av[i]; else { fprintf(stderr, "aer-ai: unexpected %s\n", av[i]); return 2; } }
    char bin[PATH_MAX], prev[PATH_MAX + 16], neu[PATH_MAX + 16];
    if (self_path(bin, sizeof bin)) { fprintf(stderr, "aer-ai: cannot find this program's own file\n"); return 1; }
    snprintf(prev, sizeof prev, "%s.previous", bin); snprintf(neu, sizeof neu, "%s.new", bin);
    if (!strcmp(sub, "rollback")) {
        struct stat st; if (stat(prev, &st) || !S_ISREG(st.st_mode)) { fprintf(stderr, "aer-ai: no previous version is kept next to %s\n", bin); return 1; }
        if (!yes) { printf("Would put back %s (the version before the last update). Run again with --yes.\n", prev); return 0; }
        if (rename(prev, bin)) { fprintf(stderr, "aer-ai: could not put the previous version back: %s\n", strerror(errno)); return 1; }
        sync_dir_of(bin); printf("Put the previous version back. Restart the host to use it.\n"); return 0;
    }
    if (strcmp(sub, "check") && strcmp(sub, "apply")) { fprintf(stderr, "usage: aer-ai update check MANIFEST | apply MANIFEST [--yes] | rollback [--yes]\n"); return 2; }
    if (!mpath) { fprintf(stderr, "aer-ai: name the update's manifest file\n"); return 2; }
    upd u; if (load(mpath, &u)) return 1;
    long cur = vnum(AA_VERSION), want = vnum(u.version);
    printf("This is aer-ai %s; the package is %s (%zu bytes, SHA-256 matches its manifest; the manifest is not signed).\n", AA_VERSION, u.version, u.len);
    int rc = 0;
    if (want <= cur) { printf("It is not newer. To go back to the version before an update, use: aer-ai update rollback\n"); rc = !strcmp(sub, "apply"); }
    else if (!strcmp(sub, "check")) printf("An update is available: aer-ai update apply %s\n", mpath);
    else if (!yes) printf("Would keep %s as %s and put %s in its place. Run again with --yes.\n", bin, prev, u.version);
    else {
        char *cb = NULL; size_t cl = 0;
        if (read_file(bin, &cb, &cl) || write_exe(neu, u.data, u.len) || write_exe(prev, cb, cl)) { fprintf(stderr, "aer-ai: could not stage the update; this version stays\n"); unlink(neu); rc = 1; }
        else if (rename(neu, bin)) { fprintf(stderr, "aer-ai: could not put the update in place: %s; this version stays\n", strerror(errno)); unlink(neu); rc = 1; }
        else { sync_dir_of(bin); printf("Updated to %s; the version before is kept as %s. Restart the host to use it.\n", u.version, prev); }
        free(cb);
    }
    free(u.data);
    return rc;
}
