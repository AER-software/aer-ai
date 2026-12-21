#include "journal.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Record frame (little endian): magic u32 | len u32 | seq u64 | crc u32 (over seq..payload) | payload */
#define REC_MAGIC 0x31524141u /* "AAR1" */
#define SNAP_MAGIC 0x31534141u /* "AAS1" */
#define HDR 20

struct aa_journal {
    int fd, dirfd;
    char path[PATH_MAX], snap[PATH_MAX], dir[PATH_MAX];
    uint64_t seq;
    bool durable;
    bool deferred, unsynced; /* group commit: one sync for many appends */
    uint64_t quarantined;
    long tear;
};

static uint32_t crc_tab[256];
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[i] = c;
    }
}
static uint32_t crc_upd(uint32_t c, const void *p, size_t n) {
    if (!crc_tab[1]) crc_init(); /* idempotent; benign if two threads race (same values) */
    const unsigned char *b = p;
    c = ~c;
    while (n--) c = crc_tab[(c ^ *b++) & 0xFF] ^ (c >> 8);
    return ~c;
}
uint32_t aa_crc32(const void *p, size_t n) { return crc_upd(0, p, n); }

static void put32(unsigned char *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i)); }
static void put64(unsigned char *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i)); }
static uint32_t get32(const unsigned char *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint64_t get64(const unsigned char *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }

static int dsync(int fd, bool durable) {
    if (!durable) return 0;
#ifdef F_FULLFSYNC
    if (fcntl(fd, F_FULLFSYNC) == 0) return 0; /* Darwin: fsync does not flush the drive cache */
#endif
    return fsync(fd);
}
static int write_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t k = write(fd, c, n);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        c += k; n -= (size_t)k;
    }
    return 0;
}
static int read_all(int fd, void *p, size_t n) {
    char *c = p; size_t got = 0;
    while (got < n) {
        ssize_t k = read(fd, c + got, n - got);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        if (k == 0) break;
        got += (size_t)k;
    }
    return (int)(got == n);
}

aa_journal *aa_journal_open(const char *dir, bool durable, const char **err) {
    aa_journal *j = calloc(1, sizeof *j);
    if (!j) { *err = "out of memory"; return NULL; }
    j->durable = durable; j->tear = -1;
    if (mkdir(dir, 0700) && errno != EEXIST) { *err = "cannot create state directory"; free(j); return NULL; }
    if (snprintf(j->path, sizeof j->path, "%s/journal.aaj", dir) >= (int)sizeof j->path ||
        snprintf(j->snap, sizeof j->snap, "%s/checkpoint.aas", dir) >= (int)sizeof j->snap) { *err = "path too long"; free(j); return NULL; }
    snprintf(j->dir, sizeof j->dir, "%s", dir);
    j->dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    j->fd = open(j->path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (j->fd < 0 || j->dirfd < 0) { *err = "cannot open journal"; aa_journal_close(j); return NULL; }
    return j;
}
void aa_journal_close(aa_journal *j) {
    if (!j) return;
    if (j->fd >= 0) close(j->fd);
    if (j->dirfd >= 0) close(j->dirfd);
    free(j);
}
uint64_t aa_journal_last_seq(const aa_journal *j) { return j->seq; }
uint64_t aa_journal_quarantined(const aa_journal *j) { return j->quarantined; }
void aa_journal_inject_tear(aa_journal *j, long bytes) { j->tear = bytes; }
void aa_journal_defer(aa_journal *j, bool on) { j->deferred = on; }
bool aa_journal_pending(const aa_journal *j) { return j->unsynced; }
int aa_journal_sync(aa_journal *j) {
    if (!j->unsynced) return 0;
    int r = dsync(j->fd, j->durable);
    if (r == 0) j->unsynced = false; /* on failure stay unsynced so the next call retries */
    return r;
}

static int quarantine(aa_journal *j, off_t from) {
    off_t end = lseek(j->fd, 0, SEEK_END);
    if (end <= from) return 0;
    char q[PATH_MAX + 32];
    snprintf(q, sizeof q, "%s.corrupt.%llu", j->path, (unsigned long long)j->seq);
    int qfd = open(q, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (qfd < 0) return -1;
    char buf[65536];
    off_t at = from;
    while (at < end) {
        ssize_t k = pread(j->fd, buf, sizeof buf, at);
        if (k <= 0) break;
        if (write_all(qfd, buf, (size_t)k)) { close(qfd); return -1; }
        at += k;
    }
    dsync(qfd, j->durable); close(qfd);
    j->quarantined = (uint64_t)(end - from);
    if (ftruncate(j->fd, from)) return -1; /* tail is preserved in the quarantine file first */
    return dsync(j->fd, j->durable);
}

int aa_journal_replay(aa_journal *j, aa_journal_cb snap_cb, aa_journal_cb rec_cb, void *ctx) {
    j->quarantined = 0;
    uint64_t base = 0;
    int sfd = open(j->snap, O_RDONLY | O_CLOEXEC);
    if (sfd >= 0) {
        unsigned char h[HDR];
        if (read_all(sfd, h, HDR) == 1 && get32(h) == SNAP_MAGIC) {
            uint32_t len = get32(h + 4); uint64_t seq = get64(h + 8); uint32_t crc = get32(h + 16);
            char *p = len <= (64u << 20) ? malloc((size_t)len + 1) : NULL;
            if (p && read_all(sfd, p, len) == 1 && crc_upd(crc_upd(0, h + 8, 8), p, len) == crc) {
                p[len] = 0; base = seq;
                int r = snap_cb ? snap_cb(ctx, seq, p, len) : 0;
                free(p); close(sfd);
                if (r) return r;
                goto records;
            }
            free(p);
        }
        close(sfd);
        return -2; /* checkpoint exists but is invalid: refuse to guess, caller quarantines */
    }
records:
    j->seq = base;
    off_t at = 0;
    if (lseek(j->fd, 0, SEEK_SET) < 0) return -1;
    unsigned char h[HDR];
    char *p = NULL; size_t cap = 0;
    for (;;) {
        int r = read_all(j->fd, h, HDR);
        if (r != 1) break;
        uint32_t len = get32(h + 4); uint64_t seq = get64(h + 8); uint32_t crc = get32(h + 16);
        if (get32(h) != REC_MAGIC || len > AA_JOURNAL_MAX_RECORD) break;
        if (len + 1 > cap) { char *np = realloc(p, (size_t)len + 1); if (!np) { free(p); return -1; } p = np; cap = (size_t)len + 1; }
        if (read_all(j->fd, p, len) != 1) break;
        if (crc_upd(crc_upd(0, h + 8, 8), p, len) != crc) break;
        p[len] = 0;
        at += HDR + (off_t)len;
        if (seq <= base) continue;        /* already folded into the checkpoint */
        if (seq != j->seq + 1) break;     /* gap: everything after is untrusted */
        j->seq = seq;
        int rr = rec_cb ? rec_cb(ctx, seq, p, len) : 0;
        if (rr) { free(p); return rr; }
    }
    free(p);
    if (quarantine(j, at)) return -1;
    return lseek(j->fd, 0, SEEK_END) < 0 ? -1 : 0;
}

int aa_journal_append(aa_journal *j, const char *payload, size_t n, uint64_t *seq_out) {
    if (n > AA_JOURNAL_MAX_RECORD) return -EFBIG;
    uint64_t seq = j->seq + 1;
    size_t total = HDR + n;
    unsigned char *f = malloc(total);
    if (!f) return -ENOMEM;
    put32(f, REC_MAGIC); put32(f + 4, (uint32_t)n); put64(f + 8, seq);
    memcpy(f + HDR, payload, n);
    put32(f + 16, crc_upd(crc_upd(0, f + 8, 8), payload, n));
    off_t start = lseek(j->fd, 0, SEEK_END);
    size_t w = total;
    if (j->tear >= 0) { w = (size_t)j->tear < total ? (size_t)j->tear : total; j->tear = -1; }
    int r = write_all(j->fd, f, w);
    free(f);
    if (r == 0 && w < total) return -EIO; /* simulated crash mid-write: record not acknowledged */
    if (r || (!j->deferred && dsync(j->fd, j->durable))) {
        if (start >= 0 && ftruncate(j->fd, start) == 0) (void)0; /* drop our partial frame; not acknowledged */
        return -EIO;
    }
    j->seq = seq;
    if (j->deferred) j->unsynced = true;
    else j->unsynced = false; /* this sync covered every earlier deferred append */
    if (seq_out) *seq_out = seq;
    return 0;
}

int aa_journal_checkpoint(aa_journal *j, const char *snapshot, size_t n) {
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", j->snap);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    unsigned char h[HDR];
    put32(h, SNAP_MAGIC); put32(h + 4, (uint32_t)n); put64(h + 8, j->seq);
    put32(h + 16, crc_upd(crc_upd(0, h + 8, 8), snapshot, n));
    if (write_all(fd, h, HDR) || write_all(fd, snapshot, n) || dsync(fd, j->durable)) { close(fd); unlink(tmp); return -1; }
    close(fd);
    if (rename(tmp, j->snap) || dsync(j->dirfd, j->durable)) return -1;
    /* records up to seq are now covered; replay skips seq <= checkpoint, so truncation is safe
     * at any point after the rename */
    if (ftruncate(j->fd, 0) || dsync(j->fd, j->durable)) return -1;
    return 0;
}
