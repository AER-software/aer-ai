/* Portable UI core. Drawing follows the aer design system: flat layered surfaces, 1 px hairlines,
 * one accent for the current item, pill tabs, no motion, no controls without a working feature. */
#include "ui.h"
#include "aer_ai/aer_ai.h"
#include "core/json.h"
#include "policy/decision.h"
#include "remote/remote.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <ctype.h>
#include <strings.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#if !defined(__APPLE__)
#include <sys/random.h>
#endif

/* ---------- theme ---------- */
static aa_rgba hex(unsigned v) { return (aa_rgba){ ((v >> 16) & 255) / 255.0, ((v >> 8) & 255) / 255.0, (v & 255) / 255.0, 1.0 }; }
void aa_theme_init(aa_theme *t, bool dark) {
    if (dark) *t = (aa_theme){ hex(0x101114), hex(0x181A1F), hex(0x22242A), hex(0x343740), hex(0xF2F3F5), hex(0x9297A3), hex(0xFF3038), hex(0x101114), hex(0xDFE1E6), hex(0x7CCB7A), hex(0xFF6B6B), hex(0x2C2F37) };
    else *t = (aa_theme){ hex(0xF8F9FA), hex(0xE9EAED), hex(0xFFFFFF), hex(0xD5D8DE), hex(0x17181C), hex(0x626873), hex(0xD52B27), hex(0xFFFFFF), hex(0x17181C), hex(0x1A7F37), hex(0xC62828), hex(0xDDE0E5) };
}
static double lin(double c) { return c <= 0.03928 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
static double lum(aa_rgba c) { return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b); }
double aa_contrast(aa_rgba a, aa_rgba b) { double x = lum(a), y = lum(b); if (x < y) { double t = x; x = y; y = t; } return (x + 0.05) / (y + 0.05); }

/* ---------- model ---------- */
typedef struct { char id[48], title[128], agent[32], state[24], cwd[512], branch[96], mode[8], kind[16], surface[12], host[48], moved[48], setup[16], project[48]; bool needs, migrating, shared; } sess_t;
typedef struct {
    char id[48], session[48], kind[16], op[1024], detail[4096], cwd[1024], host[64], by[64], title[128], text[2048];
    char choices[6][64]; int nchoices, rev; bool destructive, cut; int64_t expires, seen_ms;
    int64_t drawn_since; int drawn_rev; unsigned drawn_frame; /* drawn unchanged in every frame since drawn_since (pointer grace period) */
    char rkind[32], req[8192]; /* the exact request (argv or canonical op), never the agent's own description */
} dec_t;
typedef struct { char key[48], value[96], source[16], choices[160], desc[200]; bool locked, user_ok, boolean; } set_t; /* one setting as the settings view shows it */

enum { V_WORK, V_INBOX, V_NEW, V_PAIR, V_CANVAS, V_SETTINGS, V_AUTO, V_DISC };
enum { H_WM = 100, H_TAB = 1, H_SESSION, H_ALLOW, H_DENY, H_CHOICE, H_NEW, H_SEND, H_PROJECT, H_AGENT, H_MODE, H_BACK, H_STOP, H_INPUT, H_CHANGES, H_FSTAGE, H_FUNSTAGE, H_REVIEW, H_COMMIT, H_PALBG, H_PALBOX, H_PALROW, H_TILE, H_PANE, H_PTAB, H_ADDDIR, H_SETUPRETRY, H_SRVOPEN, H_SRVSTOP, H_SRVREL, H_FROW, H_EDSAVE, H_EDCLOSE, H_STARTALL, H_NBLK, H_NCHECK, H_NADD, H_NTYPE, H_SREVIEW, H_STRUST, H_SCLOSE, H_TURN, H_TEDIT, H_TFORK, H_TQUOTE, H_BULK, H_FOPEN, H_HSTAGE, H_MODEL, H_EFFORT, H_MENTION, H_STEPS, H_STPAGE, H_STFAIL, H_STEP, H_HUNSTAGE, H_HDISCARD, H_GROUP, H_SETCHOICE, H_SETRESET, H_SETEDIT, H_HTOGGLE, H_GHEAD, H_RESOLVE, H_GCONT, H_OPENEXT, H_TERM, H_ROOT, H_PALDATE, H_SCHRUN, H_SCHPAUSE, H_ROUTEON, H_DISCON, H_DISCIMP, H_SURFACE, H_DSPLIT, H_HCOLLAPSE, H_SCOPE, H_LINK, H_MOVEBACK, H_ENV };
typedef struct { double x, y, w, h; int kind, idx; char ref[96]; int rev; } hit_t;
typedef struct { char agent[8], id[96], title[120], cwd[200], imported[48]; int64_t updated; bool busy; } disc_t; /* ref/rev: the object drawn */

#define MAXS 512
#define MAXD 128
struct aa_ui {
    aer_ai_client *cl; char dir[1024]; bool connected; char status[200];
    bool remote; char url[160], token[128], open_url[200]; bool open_ready; aa_ui_paired_fn on_paired; void *pctx;
    aa_theme th; bool dark, compact, touch;
    sess_t ss[MAXS]; int nss;
    dec_t ds[MAXD]; int nds;
    char sel[48];
    aj *events; bool truncated;
    int view; bool detail;
    char input[4096]; size_t in_len, caret;
    char projects[32][512]; int nproj, proj_sel; unsigned link_mask; /* F050: other projects the new session may also use */
    char agents[24][32]; int nag, ag_sel; int mode_sel;
    double list_scroll, tr_scroll;
    bool stale, shown_drawn, input_focus, wm; int wm_action;                     /* model changed since the last frame: no approval actions */
    unsigned frame; /* counts aa_ui_draw calls */
    char shown_dec[48]; int shown_rev; int64_t shown_since; /* approval panel drawn in the last frame */
    hit_t hits[400]; int nhits, hover, pressed;
    int root_lease; /* F054: 0 free, 1 this session tests in the root, 2 another session does */
    char git_op[8]; int64_t abort_armed; /* F063: a merge or rebase in progress; Abort waits for a second click */
    bool changes, dsplit; struct { char path[256]; bool staged, unstaged, untracked, conflict; } files[64]; int nfiles; bool files_more;
    char pv_id[24]; char *pv_diff; bool pv_empty;
    /* F008 palette */
    bool pal; char pq[128]; size_t pql; int psel, npr;
    struct { int kind, idx; char label[160], sub[160], ref[48]; long long seq; } pr[24];
    char prev_sel[48]; /* the session before the last jump ("Back") */
    char rest_sel[48]; int rest_view; bool rest_detail; /* where Escape returns to */
    long long focus_seq, focus_hl; /* jump target in the transcript; highlighted turn */
    struct { char action[16], key[8]; } binds[8]; int nbinds;
    int scope_ask; /* F003: paths outside the chosen project found at Start; the person keeps or removes them */
    char dscope[48]; /* F003: whose draft the composer holds ("" none, "new", or a session id) */ /* commit preview: exactly what Commit will contain */
    /* F012 canvas: world top-left, zoom, and the tiles the host sent for this viewport */
    double cvx, cvy, cvz; bool cv_fit; int ntl, cv_total; struct { char id[48], title[128], state[24], preview[164]; double x, y; bool match; } tl[256];
    /* F011 the workspace layout "main" (aer-terminal's layout engine on the host): rects in thousandths of the area */
    int npn, lfocus; struct { int id, x, y, w, h, nit, act; char kind[16], ref[200], ik[6][16], ir[6][200], body[1600]; } pn[16]; /* body: what a non-chat pane shows */ /* ik/ir: the stack's items (tabs) */
    long long redo_seq; int redo_kind; char redo_sid[48]; /* F027 composer sends an edit (1) or a fork (2) of the message at redo_seq */
    bool pdrag; double pa_x, pa_y, pa_w, pa_h;
    struct { char label[96], job[24]; int port; bool claim; } srv[8]; int nsrv; char terms[96]; /* F053: the session's project's named scripts, when trusted */ /* F053/F055: the selected session's running scripts and listening servers */
    char here[200]; /* F103: who is in the selected shared session now */
    char cache_dir[512]; bool offline, flushing; /* F101: companion offline cache and queued messages */
    /* F072: a file opened from a Files pane; saved only if still at the version read (the host refuses otherwise) */
    bool ed_open, ed_dirty, ed_ro; char ed_sid[48], ed_path[512], ed_ver[80], ed_text[65536]; size_t ed_len, ed_caret, ed_anc, ed_hcol; unsigned ed_frame; /* ed_anc: the selection's other end (ED_NOSEL none); ed_hcol: first column shown */ char fdir_sid[48], fdir[512]; /* F072: the folder a Files pane shows, inside the session folder */
    /* F070: the focused note's blocks, and the one being edited (saved only over the revision read) */
    char nt_id[48]; int nnb, ne_blk; unsigned ne_frame; bool nb_more, ne_dirty; struct { char id[24], type[20], text[1024]; int rev; bool checked, cut; } nb[64]; char ne_buf[1024], ne_id[24]; size_t ne_len; int ne_rev; /* the edit is bound to the block id and revision it started from */ /* the frame the editor was last drawn in */
    char proj_id[32][48]; signed char proj_cfg[32]; /* F052: 0 no scripts, 1 imported not trusted, 2 trusted, 3 found not imported */
    bool sc_open, sc_dry, sc_cut, sc_full; char sc_hash[72], sc_src[64], sc_body[16384]; /* the scripts under review, exactly as they would be trusted */
    bool path_mode; char stash[4096]; /* F050: the composer takes a folder path; the task typed so far waits in stash */
    int ttab, tdrop; bool ttab_moved; /* F011: a tab held (pane*8+item), the pane it would land in */ /* F011 a divider held between panes; where the panes area was drawn */
    /* F005 multi-select and F004 drag reorder in the session list */
    char mids[64][48]; int nm; int pmods; int drag_from, drag_to; double down_y, drag_y; bool dragging; int64_t down_ms;
    int tdrag; bool tdragging; double tdx, tdy, down_x; /* F012 a tile held on the canvas; tdx/tdy: the grab point inside it, in canvas units */
    /* F060 one file's unstaged hunks, open in the Changes panel */
    /* F022 steps: one page of the latest turn's steps, failing ones listed, one step opened */
    /* F035/F037 the terminal pane (the screen as the host keeps it) and its find bar (screen highlights, saved history matches) */
    bool term_on, find_on; int tmrows, tm_cx, tm_cy; char tm[48][256]; char fq[128]; int nfm; long long fm_total; struct { long long line; char text[200]; } fm[6];
    bool steps_on; int st_page, st_pages, st_total, nst, nsf, st_open; int sf[8];
    struct { int index; bool ok; char op[24], detail[160]; long tp, tf; } st[15]; char st_final[200], *st_out;
    /* F014 settings view: the effective value of each setting and where it came from; edits go to the user layer */
    /* F085/F087 the Automations view: schedules, routes (event -> agent) and the sources they listen to */
    int ndisc; bool disc_on; disc_t disc[24]; /* F009 */
    int nsch, nrt, nsrc; struct { char id[48], name[120], desc[200], next[64], last[48]; bool paused; } sch[16];
    struct { char id[48], desc[240]; bool on; } rt[16]; struct { char name[120], kind[16], problem[160]; bool working; } src[16];
    bool env_on; char env_buf[600], env_sid[48]; /* F053: the workspace-variables field, bound to the session it was opened for */
    int nset, set_edit; char set_buf[200]; double set_scroll; /* set_edit: the row whose value is being typed, -1 none */ set_t set[24];
    int ngcol; bool gcol_loaded; char gcol[16][512]; /* collapsed groups by key ("p:" prefix for a pinned run) */
    int grouped; int ngr; /* 0 in order, 1 by folder, 2 by host, 3 by parent */ struct { char key[512]; bool pinned; int count; } gr[32]; /* F004 the list by folder: runs in list order */
    bool hk_staged; char hk_confirm[80], hk_confirm_sid[48], hk_confirm_path[256]; int64_t hk_confirm_at; /* the discard armed by a first click: that hunk, session and file */ /* staged hunks shown; a discard waiting for its second click */
    char hk_path[256]; int nhk; bool hk_more; struct { char id[80]; char *text; } hk[32]; char hk_col[32][80]; int nhkcol; /* collapsed hunks, by id (kept across refreshes) */
    /* F018 model and reasoning-effort pickers in New: per-agent capabilities, the agent's enabled models */
    int agcap[24]; char models[16][96]; int nmod, model_sel, effort_sel, models_for;
    /* F024 @mention suggestions: names matching the word before the caret */
    char mc[8][200]; int nmc, mci; char mm_agent[32]; int nmm; char mm[16][64]; /* one agent's model names for @agent:model */
    char mf_sid[48], mf_dir[256]; bool mf_ok; int nmf; char mf[64][96]; /* one folder's entries, cached for @path suggestions */
     bool mc_loaded; double mc_x, mc_y; /* composer top-left the list sits above */ size_t mc_hide; /* caret+1 where Escape closed the list; 0 none */
    double W, H;
};

static void cache_wipe(aa_ui *u);
static aj *call_live(aa_ui *u, const char *cmd, const char *args, bool report) {
    if (!u->cl) {
        if (u->remote && !u->token[0]) return NULL; /* not paired yet */
        aer_ai_status cs = u->remote ? aer_ai_connect_remote(u->url, u->token, &u->cl) : aer_ai_connect(u->dir[0] ? u->dir : NULL, AER_AI_CONNECT_AUTOSTART, &u->cl);
        if (cs != AER_AI_OK) {
            u->cl = NULL; u->connected = false;
            if (u->remote && cs == AER_AI_E_DENIED) { cache_wipe(u); u->token[0] = 0; u->view = V_PAIR; snprintf(u->status, sizeof u->status, "This device was removed on the host. Pair it again."); }
            else snprintf(u->status, sizeof u->status, u->remote ? "Cannot reach %s. Is the host running and on your Tailscale network?" : "The aer ai host is not reachable.", u->url);
            return NULL;
        }
        u->connected = true;
    }
    char *out = NULL;
    aer_ai_status s = aer_ai_call(u->cl, cmd, args, 10, &out);
    if (s == AER_AI_E_TRANSPORT) { aer_ai_disconnect(u->cl); u->cl = NULL; u->connected = false; snprintf(u->status, sizeof u->status, "Lost the connection to the host; retrying on the next change."); aer_ai_free(out); return NULL; }
    const char *e; aj *v = out ? aj_parse(out, strlen(out), &e) : NULL;
    aer_ai_free(out);
    if (u->remote && v && !aj_bool(v, "ok", false) && !strcmp(aj_str(aj_get(v, "error"), "code", ""), "permission_denied")) {
        aer_ai_disconnect(u->cl); u->cl = NULL; /* a device removed while connected finds out here: reconnecting checks the token */
        aer_ai_status cs = aer_ai_connect_remote(u->url, u->token, &u->cl);
        if (cs == AER_AI_E_DENIED) { cache_wipe(u); u->cl = NULL; u->connected = false; u->token[0] = 0; u->view = V_PAIR; snprintf(u->status, sizeof u->status, "This device was removed on the host. Pair it again."); aj_free(v); return NULL; }
        if (cs != AER_AI_OK) { u->cl = NULL; u->connected = false; }
    }
    if (report) {
        if (v && !aj_bool(v, "ok", false)) snprintf(u->status, sizeof u->status, "%s", aj_str(aj_get(v, "error"), "message", "failed"));
        else u->status[0] = 0;
    }
    return v;
}
/* F101 offline cache: the last answer to each read the views make, one file per command and arguments
 * (FNV-1a of both), written whole (temp file, then rename), private to the app (0600 in a 0700 folder). */
static bool cacheable(const char *cmd) { return !strcmp(cmd, "session.list") || !strcmp(cmd, "session.read") || !strcmp(cmd, "inbox") || !strcmp(cmd, "layout.get") || !strcmp(cmd, "notes.read"); }
static void cache_path(const aa_ui *u, const char *cmd, const char *args, char *out, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (const char *p = cmd; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    h ^= 0; h *= 1099511628211ull;
    for (const char *p = args ? args : ""; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    h ^= 1; h *= 1099511628211ull;
    for (const char *p = u->url; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ull; } /* bound to the paired host */
    snprintf(out, n, "%s/c_%016llx.json", u->cache_dir, (unsigned long long)h);
}
static bool write_whole(const char *path, const char *data, size_t n, bool append) {
    char tmp[600]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (append) { int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600); if (fd < 0) return false; bool ok = write(fd, data, n) == (ssize_t)n; close(fd); return ok; }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600); if (fd < 0) return false;
    bool ok = write(fd, data, n) == (ssize_t)n; close(fd);
    if (!ok || rename(tmp, path)) { unlink(tmp); return false; }
    return true;
}
static char *read_whole(const char *path, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW); if (fd < 0) return NULL;
    char *b = malloc(cap + 1); size_t n = 0; ssize_t k;
    while (b && n < cap && (k = read(fd, b + n, cap - n)) > 0) n += (size_t)k;
    close(fd); if (b) b[n] = 0; return b;
}
static void outbox_path(const aa_ui *u, char *out, size_t n) { /* one queue per paired host: never sent to another */
    uint64_t h = 1469598103934665603ull; for (const char *p = u->url; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    snprintf(out, n, "%s/outbox_%016llx.jsonl", u->cache_dir, (unsigned long long)h);
}
static void cache_wipe(aa_ui *u) {
    if (!u->cache_dir[0]) return;
    DIR *d = opendir(u->cache_dir); struct dirent *e;
    while (d && (e = readdir(d)) != NULL) if (!strncmp(e->d_name, "c_", 2) || !strncmp(e->d_name, "outbox", 6)) { /* with any .tmp left by an interrupted write */ char p[800]; snprintf(p, sizeof p, "%s/%s", u->cache_dir, e->d_name); unlink(p); }
    if (d) closedir(d);
}
static void outbox_flush(aa_ui *u) { /* in order; stops at the first that cannot reach the host; a refused one is dropped and said */
    char ob[600]; outbox_path(u, ob, sizeof ob);
    char *all = read_whole(ob, 1 << 20); if (!all || !*all) { free(all); return; }
    u->flushing = true;
    char *p = all; int sent = 0, refused = 0;
    while (*p) {
        char *nl = strchr(p, '\n'); if (nl) *nl = 0;
        if (*p) { aj *r = call_live(u, "session.send", p, false); if (!r) { if (nl) *nl = '\n'; break; } if (aj_bool(r, "ok", false)) sent++; else refused++; aj_free(r); }
        p = nl ? nl + 1 : p + strlen(p);
    }
    if (u->view == V_PAIR || !u->token[0]) { u->flushing = false; free(all); return; } /* removed while sending: cache_wipe already ran; write nothing back */
    if (*p) write_whole(ob, p, strlen(p), false); else unlink(ob);
    if (sent || refused) snprintf(u->status, sizeof u->status, refused ? "Back online: %d queued message(s) sent, %d refused by the host." : "Back online: %d queued message(s) sent.", sent, refused);
    u->flushing = false; free(all);
}
static void offline_status(aa_ui *u) {
    char ob[600]; outbox_path(u, ob, sizeof ob); char *all = read_whole(ob, 1 << 20); int n = 0;
    for (const char *p = all; p && *p; p++) n += *p == '\n';
    free(all);
    if (n) snprintf(u->status, sizeof u->status, n == 1 ? "Offline: last copy shown; 1 message waits to send." : "Offline: last copy shown; %d messages wait to send.", n);
    else snprintf(u->status, sizeof u->status, "Offline: last copy shown; what you send waits.");
}
static int ui_random(unsigned char *p, size_t n) { /* the OS generator; the UI core links without the host's crypto library (phones) */
#if defined(__APPLE__)
    arc4random_buf(p, n); return 0;
#else
    while (n) { ssize_t k = getrandom(p, n, 0); if (k <= 0) return -1; p += k; n -= (size_t)k; }
    return 0;
#endif
}
static aj *call(aa_ui *u, const char *cmd, const char *args, bool report) {
    if (!u->cache_dir[0]) return call_live(u, cmd, args, report);
    char idargs[1 << 16]; /* a send carries an id from its first try, so a retry after an unclear failure is taken once (the host drops the copy) */
    if (!strcmp(cmd, "session.send") && args && strlen(args) + 64 < sizeof idargs && !strstr(args, "\"client_msg_id\"")) {
        const char *e; aj *o = aj_parse(args, strlen(args), &e); unsigned char rb[12]; char id[32];
        if (o && o->t == AJ_OBJ && !ui_random(rb, sizeof rb)) {
            for (int i = 0; i < 12; i++) snprintf(id + 2 * i, 3, "%02x", rb[i]);
            aj_set_str(o, "client_msg_id", id); char *d = aj_dump(o);
            if (d && strlen(d) < sizeof idargs) { memcpy(idargs, d, strlen(d) + 1); args = idargs; }
            free(d);
        }
        aj_free(o);
    }
    aj *v = call_live(u, cmd, args, report);
    if (v) {
        if (!u->flushing) { u->offline = false; outbox_flush(u); } /* back: what waited goes first */
        if (u->view == V_PAIR || !u->token[0]) { aj_free(v); return NULL; } /* removed meanwhile: nothing is kept */
        if (cacheable(cmd) && aj_bool(v, "ok", false)) { char *d = aj_dump(v); char cp[600]; cache_path(u, cmd, args, cp, sizeof cp); if (d && strlen(d) < (4u << 20)) write_whole(cp, d, strlen(d), false); free(d); }
        return v;
    }
    if (u->view == V_PAIR) return NULL; /* removed: nothing cached is shown */
    if (cacheable(cmd)) {
        char cp[600]; cache_path(u, cmd, args, cp, sizeof cp); char *d = read_whole(cp, 4u << 20);
        const char *e; aj *c = d ? aj_parse(d, strlen(d), &e) : NULL; free(d);
        if (c) { u->offline = true; offline_status(u); return c; }
    }
    if (!strcmp(cmd, "session.send") && args && !strchr(args, '\n')) { /* JSON from jesc has no raw newlines: one per line */
        char ob[600]; outbox_path(u, ob, sizeof ob); aa_buf b = {0}; aa_buf_puts(&b, args); aa_buf_putc(&b, '\n');
        bool ok = write_whole(ob, aa_buf_cstr(&b), b.n, true); aa_buf_free(&b);
        if (ok) { u->offline = true; offline_status(u); const char *e; static const char q[] = "{\"ok\":true,\"queued_offline\":true}"; return aj_parse(q, sizeof q - 1, &e); }
    }
    if (u->offline) offline_status(u); /* the reason stays on screen, not each failed read */
    return NULL;
}
void aa_ui_set_cache_dir(aa_ui *u, const char *dir) {
    if (!u || !dir || !*dir || strlen(dir) >= sizeof u->cache_dir - 40) return;
    mkdir(dir, 0700); struct stat st;
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode)) return; /* a link or a file there: no cache */
    snprintf(u->cache_dir, sizeof u->cache_dir, "%s", dir);
    if (!u->token[0]) cache_wipe(u); /* not paired: whatever is there belonged to an earlier pairing */
}
bool aa_ui_offline(const aa_ui *u) { return u && u->offline; }
#define ED_NOSEL ((size_t)-1)
static bool ed_sel(const aa_ui *u, size_t *a, size_t *b) {
    if (u->ed_anc == ED_NOSEL || u->ed_anc == u->ed_caret || u->ed_anc > u->ed_len) return false;
    *a = u->ed_anc < u->ed_caret ? u->ed_anc : u->ed_caret; *b = u->ed_anc < u->ed_caret ? u->ed_caret : u->ed_anc; return true;
}
static void ed_del_sel(aa_ui *u) {
    size_t a, b; if (!ed_sel(u, &a, &b)) { u->ed_anc = ED_NOSEL; return; }
    memmove(u->ed_text + a, u->ed_text + b, u->ed_len - b + 1); u->ed_len -= b - a; u->ed_caret = a; u->ed_anc = ED_NOSEL; u->ed_dirty = true;
}
bool aa_ui_selection(aa_ui *u, const char **p, size_t *n) { /* F072: the open file's selected text, for the platform clipboard */
    size_t a, b; if (!u || !u->ed_open || !ed_sel(u, &a, &b)) return false;
    *p = u->ed_text + a; *n = b - a; return true;
}
const char *aa_ui_take_open_url(aa_ui *u) { if (!u || !u->open_ready) return NULL; u->open_ready = false; return u->open_url; }
static void jesc(aa_buf *b, const char *s) { aa_json_escape(b, s ? s : "", strlen(s ? s : "")); }
static void cpy(char *d, size_t n, const char *s) { snprintf(d, n, "%s", s ? s : ""); }
static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
/* Copies text an approval depends on so that it cannot hide anything: C0/C1 controls and bidi
 * overrides become visible marks, newlines show as ↵. Returns true if it had to cut. */
static bool cpy_clean(char *d, size_t n, const char *s, bool keep_nl) {
    size_t k = 0; bool cut = false;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ) {
        const char *rep = NULL; size_t adv = 1;
        if (*p == '\n') rep = keep_nl ? "\n" : "↵ ";
        else if (*p < 0x20 || *p == 0x7f) rep = "�";
        else if (p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0x8E || p[2] == 0x8F || (p[2] >= 0xAA && p[2] <= 0xAE))) { rep = "�"; adv = 3; }
        else if (p[0] == 0xE2 && p[1] == 0x81 && p[2] >= 0xA6 && p[2] <= 0xA9) { rep = "�"; adv = 3; }
        else if (p[0] == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) { rep = "�"; adv = 2; }
        size_t len = rep ? strlen(rep) : 1;
        if (k + len + 1 > n) { cut = true; break; }
        if (rep) { memcpy(d + k, rep, len); k += len; } else d[k++] = (char)*p;
        p += adv;
    }
    if (cut) while (k > 0 && ((unsigned char)d[k] & 0xC0) == 0x80) k--; /* never end mid code point */
    d[k] = 0;
    return cut;
}
static bool cpy_shown(char *d, size_t n, const char *s) { return cpy_clean(d, n, s, false); }

static sess_t *sel_sess(aa_ui *u) { for (int i = 0; i < u->nss; i++) if (!strcmp(u->ss[i].id, u->sel)) return &u->ss[i]; return NULL; }
static dec_t *dec_for(aa_ui *u, const char *sid) { for (int i = 0; i < u->nds; i++) if (!strcmp(u->ds[i].session, sid)) return &u->ds[i]; return NULL; }

/* F003: on leaving a scope its text is kept on the host (empty clears it); on arriving, its kept
 * text comes back. Changing project, agent or mode inside one scope never touches the text. */
static void draft_save(aa_ui *u) {
    if (!u->dscope[0]) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"scope\":"); jesc(&a, u->dscope); aa_buf_puts(&a, ",\"text\":"); aa_json_escape(&a, u->input, u->in_len); aa_buf_putc(&a, '}');
    aj_free(call(u, "draft.set", a.p, false)); aa_buf_free(&a);
}
static void sync_draft(aa_ui *u) {
    char want[48] = "";
    if (u->view == V_NEW) cpy(want, sizeof want, "new");
    else if (u->view == V_WORK && u->sel[0]) cpy(want, sizeof want, u->sel);
    if (!strcmp(want, u->dscope)) return;
    draft_save(u);
    cpy(u->dscope, sizeof u->dscope, want);
    u->in_len = u->caret = 0; u->input[0] = 0;
    if (!want[0]) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"scope\":"); jesc(&a, want); aa_buf_putc(&a, '}');
    aj *r = call(u, "draft.get", a.p, false); aa_buf_free(&a);
    const char *t = aj_str(r, "text", "");
    size_t n = strlen(t); if (n >= sizeof u->input) n = sizeof u->input - 1;
    memcpy(u->input, t, n); u->input[n] = 0; u->in_len = u->caret = n;
    aj_free(r);
}
static void hunks_clear(aa_ui *u);
static int out_paths(const aa_ui *u, const char *proj, size_t *at, size_t *len);
static void pick_project(aa_ui *u, int k);
static bool hunk_armed(const aa_ui *u, int k);
static void term_load(aa_ui *u);
static void term_panel(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h);
static void hunks_load(aa_ui *u);
static void canvas_fetch(aa_ui *u);
/* F011 the host's layout (thousandths of the panes area); the focused pane's session becomes the selection when focus moved */
static bool cpy_clean(char *d, size_t n, const char *s, bool keep_nl);
/* F011: a terminal, note, diff, file list or preview in a pane shows its content, read from the host when the layout arrives */
static void pane_body(aa_ui *u, int i) {
    char *b = u->pn[i].body, a[400]; const char *k = u->pn[i].kind; aa_buf r0 = {0}; aj *r = NULL; b[0] = 0;
    jesc(&r0, u->pn[i].ref);
    if (!strcmp(k, "terminal")) { snprintf(a, sizeof a, "{\"session_id\":%s,\"cols\":100,\"rows\":24}", aa_buf_cstr(&r0)); r = call(u, "terminal.screen", a, false); }
    else if (!strcmp(k, "note")) { snprintf(a, sizeof a, "{\"note_id\":%s}", aa_buf_cstr(&r0)); r = call(u, "notes.read", a, false); }
    else if (!strcmp(k, "diff")) { snprintf(a, sizeof a, "{\"session_id\":%s,\"stat\":true}", aa_buf_cstr(&r0)); r = call(u, "session.diff", a, false); }
    else if (!strcmp(k, "files")) {
        aa_buf q = {0}; aa_buf_printf(&q, "{\"session_id\":%s", aa_buf_cstr(&r0));
        if (u->fdir[0] && !strcmp(u->fdir_sid, u->pn[i].ref)) { aa_buf_puts(&q, ",\"path\":"); jesc(&q, u->fdir); }
        aa_buf_putc(&q, '}'); r = call(u, "files.list", aa_buf_cstr(&q), false); aa_buf_free(&q);
    }
    aa_buf_free(&r0);
    aa_buf t = {0};
    if (r && aj_bool(r, "ok", false)) {
        if (!strcmp(k, "terminal")) { /* the screen without its blank tail */
            const aj *ln = aj_get(r, "lines"); size_t last = 0, n = 0;
            for (const aj *x = ln ? ln->child : NULL; x; x = x->next) { n++; if (x->s && x->s[strspn(x->s, " ")]) last = n; }
            n = 0; for (const aj *x = ln ? ln->child : NULL; x && n < last; x = x->next, n++) { aa_buf_puts(&t, x->s ? x->s : ""); aa_buf_putc(&t, '\n'); }
        } else if (!strcmp(k, "note")) {
            const aj *nt = aj_get(r, "note"); aa_buf_printf(&t, "%s\n\n%s", aj_str(nt, "title", ""), aj_str(nt, "markdown", ""));
            if (u->pn[i].id == u->lfocus) { /* F070: the focused note's blocks, for editing */
                if (strcmp(u->nt_id, u->pn[i].ref)) { u->ne_blk = -1; cpy(u->nt_id, sizeof u->nt_id, u->pn[i].ref); }
                u->nnb = 0; u->nb_more = aj_get(nt, "blocks") && aj_get(nt, "blocks")->len > 64;
                for (const aj *bk = aj_get(nt, "blocks") ? aj_get(nt, "blocks")->child : NULL; bk && u->nnb < 64; bk = bk->next) {
                    cpy(u->nb[u->nnb].id, sizeof u->nb[0].id, aj_str(bk, "id", "")); cpy(u->nb[u->nnb].type, sizeof u->nb[0].type, aj_str(bk, "type", "paragraph"));
                    cpy(u->nb[u->nnb].text, sizeof u->nb[0].text, aj_str(bk, "text", "")); u->nb[u->nnb].rev = (int)aj_num(bk, "rev", 0); u->nb[u->nnb].checked = aj_bool(bk, "checked", false);
                    u->nb[u->nnb].cut = strlen(aj_str(bk, "text", "")) >= sizeof u->nb[0].text; /* shown cut; never written back from here */
                    u->nnb++;
                }
                if (u->ne_blk >= 0) { /* the block being edited, found again by its id: never another block that moved into its place */
                    int at = -1; for (int k2 = 0; k2 < u->nnb; k2++) if (!strcmp(u->nb[k2].id, u->ne_id)) at = k2;
                    if (at < 0) { u->ne_blk = -1; snprintf(u->status, sizeof u->status, "The block you were editing was removed elsewhere; your text was not saved."); }
                    else u->ne_blk = at;
                }
            }
        }
        else if (!strcmp(k, "diff")) aa_buf_puts(&t, *aj_str(r, "stat", "") ? aj_str(r, "stat", "") : "No changes.");
        else if (u->fdir[0] && !strcmp(u->fdir_sid, u->pn[i].ref)) aa_buf_puts(&t, "../\n"); /* back up a folder */
        if (!strcmp(k, "files") && r && aj_bool(r, "ok", false)) for (const aj *x = aj_get(r, "entries") ? aj_get(r, "entries")->child : NULL; x; x = x->next) aa_buf_printf(&t, "%s%s\n", aj_str(x, "name", ""), !strcmp(aj_str(x, "type", ""), "folder") ? "/" : "");
    } else if (!strcmp(k, "preview") || !strcmp(k, "browser")) aa_buf_printf(&t, "Opens %s in the preview window.", u->pn[i].ref);
    else aa_buf_puts(&t, r ? aj_str(aj_get(r, "error"), "message", "Not available.") : "Not available.");
    cpy_clean(b, sizeof u->pn[0].body, aa_buf_cstr(&t), true); /* host and agent text: no bidi overrides or control characters on screen */
    aa_buf_free(&t); aj_free(r);
}
static void layout_take(aa_ui *u, aj *lv) {
    if (!lv) { u->npn = 0; return; }
    int prevf = u->lfocus; u->npn = 0; u->lfocus = (int)aj_num(lv, "focus", -1);
    for (const aj *x = lv && aj_get(lv, "panes") ? aj_get(lv, "panes")->child : NULL; x && u->npn < 16; x = x->next) {
        const aj *its = aj_get(x, "items"); const aj *it = its && its->len ? aj_at(its, (size_t)aj_num(x, "active", 0) < its->len ? (size_t)aj_num(x, "active", 0) : 0) : NULL;
        u->pn[u->npn].id = (int)aj_num(x, "pane", 0); u->pn[u->npn].x = (int)aj_num(x, "x", 0); u->pn[u->npn].y = (int)aj_num(x, "y", 0);
        u->pn[u->npn].w = (int)aj_num(x, "w", 0); u->pn[u->npn].h = (int)aj_num(x, "h", 0);
        cpy(u->pn[u->npn].kind, sizeof u->pn[0].kind, aj_str(it, "kind", "")); cpy(u->pn[u->npn].ref, sizeof u->pn[0].ref, aj_str(it, "ref", ""));
        u->pn[u->npn].nit = 0; u->pn[u->npn].act = (int)aj_num(x, "active", 0);
        for (const aj *t = its ? its->child : NULL; t && u->pn[u->npn].nit < 6; t = t->next, u->pn[u->npn].nit++) {
            cpy(u->pn[u->npn].ik[u->pn[u->npn].nit], sizeof u->pn[0].ik[0], aj_str(t, "kind", "")); cpy(u->pn[u->npn].ir[u->pn[u->npn].nit], sizeof u->pn[0].ir[0], aj_str(t, "ref", ""));
        }
        if (strcmp(u->pn[u->npn].kind, "chat")) pane_body(u, u->npn); /* shortcut: refetched on every layout read, fine for 16 panes; push updates if it shows in profiles */
        if (u->lfocus == u->pn[u->npn].id && u->lfocus != prevf && !strcmp(u->pn[u->npn].kind, "chat") && *u->pn[u->npn].ref) cpy(u->sel, sizeof u->sel, u->pn[u->npn].ref);
        u->npn++;
    }
    aj_free(lv);
}
void aa_ui_refresh(aa_ui *u) {
    u->stale = true;
    if (u->view == V_PAIR) return;
    if (!u->gcol_loaded) { /* collapsed groups are kept for the person by the host, like a draft */
        u->gcol_loaded = true; u->ngcol = 0;
        aj *g = call(u, "draft.get", "{\"scope\":\"ui-collapsed\"}", false);
        for (const char *t = g ? aj_str(g, "text", "") : ""; *t && u->ngcol < 16; ) { size_t n = strcspn(t, "\n"); if (n && n < sizeof u->gcol[0]) snprintf(u->gcol[u->ngcol++], sizeof u->gcol[0], "%.*s", (int)n, t); t += n; if (*t) t++; }
        aj_free(g);
    }
    aj *v = call(u, "session.list", u->grouped == 1 ? "{\"sort\":\"order\",\"group_by\":\"folder\"}" : u->grouped == 2 ? "{\"sort\":\"order\",\"group_by\":\"host\"}" : u->grouped == 3 ? "{\"sort\":\"order\",\"group_by\":\"parent\"}" : "{\"sort\":\"order\"}", false); /* a person's order where set, else most recent */
    if (v) {
        u->nss = 0; u->ngr = 0;
        for (aj *g = u->grouped && aj_get(v, "groups") ? aj_get(v, "groups")->child : NULL; g && u->ngr < 32; g = g->next) {
            cpy_shown(u->gr[u->ngr].key, sizeof u->gr[0].key, aj_str(g, "key", "")); u->gr[u->ngr].pinned = aj_bool(g, "pinned", false); u->gr[u->ngr].count = AJ_INT(int, g, "count", 0); u->ngr++;
        }
        for (aj *s = aj_get(v, "sessions") ? aj_get(v, "sessions")->child : NULL; s && u->nss < MAXS; s = s->next) {
            sess_t *x = &u->ss[u->nss++];
            cpy(x->id, sizeof x->id, aj_str(s, "id", "")); cpy(x->title, sizeof x->title, aj_str(s, "title", "")); cpy(x->agent, sizeof x->agent, aj_str(s, "agent", ""));
            cpy(x->state, sizeof x->state, aj_str(s, "state", "")); cpy(x->cwd, sizeof x->cwd, aj_str(s, "cwd", "")); cpy(x->branch, sizeof x->branch, aj_str(s, "branch", "")); cpy(x->host, sizeof x->host, aj_str(s, "host", "local")); cpy(x->moved, sizeof x->moved, aj_str(s, "moved_to_host", "")); x->migrating = aj_bool(s, "migrating", false);
            cpy(x->mode, sizeof x->mode, aj_str(s, "mode", "")); x->needs = aj_bool(s, "needs_you", false); cpy(x->kind, sizeof x->kind, aj_str(s, "kind", "")); cpy(x->surface, sizeof x->surface, aj_str(s, "surface", ""));
            cpy(x->setup, sizeof x->setup, aj_str(s, "setup_state", "")); cpy(x->project, sizeof x->project, aj_str(s, "project", "")); x->shared = aj_bool(s, "shared", false);
        }
        aj_free(v);
        if (!u->sel[0] && u->nss && !u->compact) cpy(u->sel, sizeof u->sel, u->ss[0].id);
        if (u->sel[0] && !sel_sess(u) && u->nss < MAXS) { /* an archived session opened from the palette or a link */
            aj *av = call(u, "session.list", "{\"include_archived\":true}", false);
            for (aj *s = aj_get(av, "sessions") ? aj_get(av, "sessions")->child : NULL; s; s = s->next) if (!strcmp(aj_str(s, "id", ""), u->sel)) {
                sess_t *x = &u->ss[u->nss++];
                cpy(x->id, sizeof x->id, u->sel); cpy(x->title, sizeof x->title, aj_str(s, "title", "")); cpy(x->agent, sizeof x->agent, aj_str(s, "agent", ""));
                cpy(x->state, sizeof x->state, aj_str(s, "state", "")); cpy(x->cwd, sizeof x->cwd, aj_str(s, "cwd", "")); cpy(x->branch, sizeof x->branch, aj_str(s, "branch", "")); cpy(x->host, sizeof x->host, aj_str(s, "host", "local")); cpy(x->moved, sizeof x->moved, aj_str(s, "moved_to_host", "")); x->migrating = aj_bool(s, "migrating", false);
                cpy(x->mode, sizeof x->mode, aj_str(s, "mode", "")); x->needs = false; cpy(x->kind, sizeof x->kind, aj_str(s, "kind", "")); cpy(x->surface, sizeof x->surface, aj_str(s, "surface", ""));
                break;
            }
            aj_free(av);
        }
    }
    if (u->view == V_WORK && !u->compact) { /* F011: the panes, and the focused pane's session becomes the selection when focus moved */
        layout_take(u, call(u, "layout.get", "{\"name\":\"main\",\"w\":1000,\"h\":1000,\"gap\":0}", false));
    }
    v = call(u, "inbox", "{\"sessions\":false}", false);
    if (v) {
        char prev_ids[MAXD][48]; int64_t prev_seen[MAXD], prev_ds[MAXD]; int prev_dr[MAXD]; unsigned prev_df[MAXD]; int prev_n = u->nds;
        for (int k = 0; k < prev_n; k++) { cpy(prev_ids[k], 48, u->ds[k].id); prev_seen[k] = u->ds[k].seen_ms; prev_ds[k] = u->ds[k].drawn_since; prev_dr[k] = u->ds[k].drawn_rev; prev_df[k] = u->ds[k].drawn_frame; }
        u->nds = 0;
        for (aj *d = aj_get(v, "decisions") ? aj_get(v, "decisions")->child : NULL; d && u->nds < MAXD; d = d->next) {
            dec_t *x = &u->ds[u->nds++];
            int64_t seen = 0; int pk = -1; /* keep first-seen and drawn times across refreshes (grace periods) */
            for (int k = 0; k < prev_n && pk < 0; k++) if (!strcmp(prev_ids[k], aj_str(d, "id", ""))) { seen = prev_seen[k]; pk = k; }
            memset(x, 0, sizeof *x); x->seen_ms = seen ? seen : now_ms();
            if (pk >= 0) { x->drawn_since = prev_ds[pk]; x->drawn_rev = prev_dr[pk]; x->drawn_frame = prev_df[pk]; }
            cpy(x->id, sizeof x->id, aj_str(d, "id", "")); cpy(x->session, sizeof x->session, aj_str(d, "session", "")); cpy(x->kind, sizeof x->kind, aj_str(d, "kind", ""));
            x->cut |= cpy_shown(x->op, sizeof x->op, aj_str(d, "op", "")); x->cut |= cpy_shown(x->detail, sizeof x->detail, aj_str(d, "detail", ""));
            x->cut |= cpy_shown(x->cwd, sizeof x->cwd, aj_str(d, "cwd", "")); x->cut |= cpy_shown(x->host, sizeof x->host, aj_str(d, "host", ""));
            x->cut |= cpy_shown(x->by, sizeof x->by, aj_str(d, "requested_by", "")); cpy_shown(x->title, sizeof x->title, aj_str(d, "session_title", ""));
            x->cut |= cpy_shown(x->text, sizeof x->text, aj_str(d, "text", ""));
            if (strcmp(x->kind, "question")) {
                aa_buf rq = {0};
                if (!aa_dec_shown_request(d, &rq)) x->cut = true;
                const char *tab = memchr(rq.p ? rq.p : "", '\t', rq.n);
                if (!tab) x->cut = true;
                else { char k[32]; snprintf(k, sizeof k, "%.*s", (int)(tab - rq.p), rq.p); x->cut |= cpy_shown(x->rkind, sizeof x->rkind, k); x->cut |= cpy_shown(x->req, sizeof x->req, tab + 1); }
                aa_buf_free(&rq);
            } x->rev = AJ_INT(int, d, "revision", 1); x->destructive = aj_bool(d, "destructive", false);
            x->expires = aj_get(d, "expires_in_ms") ? (int64_t)time(NULL) * 1000 + AJ_INT(int64_t, d, "expires_in_ms", 0) : 0;
            for (aj *c = aj_get(d, "choices") ? aj_get(d, "choices")->child : NULL; c && x->nchoices < 6; c = c->next)
                x->cut |= cpy_shown(x->choices[x->nchoices++], 64, c->t == AJ_STR ? c->s : aj_str(c, "label", ""));
        }
        aj_free(v);
    }
    aj_free(u->events); u->events = NULL;
    if (u->sel[0]) {
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"last_n\":400}");
        aj *r = call(u, "session.read", a.p, false);
        aa_buf_free(&a);
        if (r) { u->events = aj_clone(aj_get(r, "events")); u->truncated = aj_bool(r, "truncated", false); aj_free(r); }
    }
    if (u->changes && u->sel[0]) {
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_putc(&a, '}');
        aj *r = call(u, "git.status", a.p, false);
        aa_buf_free(&a);
        { aa_buf ra = {0}; aa_buf_puts(&ra, "{\"session_id\":"); jesc(&ra, u->sel); aa_buf_putc(&ra, '}');
          aj *rs = call(u, "root.status", ra.p, false); aa_buf_free(&ra); const aj *l = rs ? aj_get(rs, "lease") : NULL;
          u->root_lease = !l ? 0 : !strcmp(aj_str(l, "session", ""), u->sel) ? 1 : 2; aj_free(rs); }
        u->nfiles = 0; u->files_more = false; cpy(u->git_op, sizeof u->git_op, r ? aj_str(r, "in_progress", "") : "");
        for (aj *f = r && aj_get(r, "files") ? aj_get(r, "files")->child : NULL; f; f = f->next) {
            if (u->nfiles >= 64) { u->files_more = true; break; }
            cpy_shown(u->files[u->nfiles].path, sizeof u->files[0].path, aj_str(f, "path", ""));
            u->files[u->nfiles].staged = aj_bool(f, "staged", false); u->files[u->nfiles].unstaged = aj_bool(f, "unstaged", false);
            u->files[u->nfiles].untracked = aj_bool(f, "untracked", false); u->files[u->nfiles].conflict = aj_bool(f, "conflict", false);
            u->nfiles++;
        }
        aj_free(r);
    }
    if (u->changes && u->hk_path[0]) hunks_load(u); else hunks_clear(u);
    bool as_term = false; for (int i = 0; i < u->nss; i++) if (!strcmp(u->ss[i].id, u->sel)) as_term = !strcmp(u->ss[i].surface, "terminal");
    if ((u->term_on || as_term) && u->sel[0]) term_load(u);
    u->nsrv = 0; u->here[0] = 0;
    bool shared = false; for (int i = 0; i < u->nss; i++) if (!strcmp(u->ss[i].id, u->sel)) shared = u->ss[i].shared;
    if (shared && u->view == V_WORK) { /* F103 presence */
        aa_buf q = {0}; aa_buf_puts(&q, "{\"session_id\":"); jesc(&q, u->sel); aa_buf_putc(&q, '}');
        aj *r = call(u, "session.members", aa_buf_cstr(&q), false); aa_buf_free(&q);
        if (r && aj_bool(r, "ok", false)) {
            aa_buf b = {0}; int n = 0, here = 0;
            if (aj_bool(r, "owner_here", false)) { aa_buf_puts(&b, aj_str(r, "owner", "")); here++; }
            for (aj *m = aj_get(r, "members") ? aj_get(r, "members")->child : NULL; m; m = m->next) { n++; if (aj_bool(m, "here", false)) { if (here++) aa_buf_puts(&b, ", "); aa_buf_puts(&b, aj_str(m, "principal", "")); } }
            char raw[200]; snprintf(raw, sizeof raw, "Shared with %d · here now: %s", n, here ? aa_buf_cstr(&b) : "nobody");
            cpy_clean(u->here, sizeof u->here, raw, true); aa_buf_free(&b);
        }
        aj_free(r);
    }
    if (u->sel[0] && u->view == V_WORK) { /* F053/F055 */
        u->terms[0] = 0;
        const sess_t *ss = NULL; for (int k = 0; k < u->nss; k++) if (!strcmp(u->ss[k].id, u->sel)) ss = &u->ss[k];
        if (ss) { /* F053: offer Start all when the project names terminals and its scripts are trusted */
            aj *pr = call(u, "projects.list", "{}", false);
            for (aj *x = pr && aj_get(pr, "projects") ? aj_get(pr, "projects")->child : NULL; x; x = x->next) {
                const char *xp = aj_str(x, "path", ""); /* a session names its project by id or by folder */
                if ((strcmp(aj_str(x, "id", ""), ss->project) && strcmp(xp, ss->project) && strcmp(xp, ss->cwd)) || !*aj_str(x, "config_hash", "") || strcmp(aj_str(x, "config_hash", ""), aj_str(x, "trusted_hash", ""))) continue;
                aa_buf b = {0}; int n = 0;
                for (const aj *t = aj_get(aj_get(x, "config"), "terminals") ? aj_get(aj_get(x, "config"), "terminals")->child : NULL; t; t = t->next) { if (n++) aa_buf_puts(&b, ", "); aa_buf_puts(&b, aj_str(t, "name", "")); }
                if (n) { char raw[120]; snprintf(raw, sizeof raw, "Project scripts: %s", aa_buf_cstr(&b)); cpy_clean(u->terms, sizeof u->terms, raw, true); }
                aa_buf_free(&b);
            }
            aj_free(pr);
        }
        aj *r = call(u, "project.script", "{\"action\":\"list\"}", false);
        for (aj *j = r && aj_get(r, "jobs") ? aj_get(r, "jobs")->child : NULL; j && u->nsrv < 8; j = j->next)
            if (!strcmp(aj_str(j, "session_id", ""), u->sel) && (!strcmp(aj_str(j, "state", ""), "running") || !strcmp(aj_str(j, "state", ""), "waiting"))) {
                snprintf(u->srv[u->nsrv].label, sizeof u->srv[0].label, !strcmp(aj_str(j, "state", ""), "waiting") ? "Project script \"%.24s\" waits for the one before it" : "Project script \"%.24s\" is running", !strncmp(aj_str(j, "script", ""), "terminal:", 9) ? aj_str(j, "script", "") + 9 : aj_str(j, "script", ""));
                cpy(u->srv[u->nsrv].job, sizeof u->srv[0].job, aj_str(j, "job_id", "")); u->srv[u->nsrv].port = 0; u->srv[u->nsrv++].claim = false;
            }
        aj_free(r);
        r = call(u, "ports.list", "{}", false);
        for (aj *x = r && aj_get(r, "ports") ? aj_get(r, "ports")->child : NULL; x && u->nsrv < 8; x = x->next)
            if (!strcmp(aj_str(x, "session_id", ""), u->sel) && aj_bool(x, "listening", false)) {
                int pt = AJ_INT(int, x, "port", 0);
                snprintf(u->srv[u->nsrv].label, sizeof u->srv[0].label, "Port %d: %.40s is listening", pt, aj_str(x, "name", "server"));
                u->srv[u->nsrv].job[0] = 0; u->srv[u->nsrv].port = pt; u->srv[u->nsrv++].claim = !strncmp(aj_str(x, "owner", ""), "claim:", 6);
            }
        aj_free(r);
    }
    if (u->view == V_NEW && !u->nproj) {
        u->link_mask = 0; /* indices change with the list */
        aj *p = call(u, "projects.list", "{}", false);
        for (aj *x = p && aj_get(p, "projects") ? aj_get(p, "projects")->child : NULL; x && u->nproj < 32; x = x->next) {
            int k = u->nproj++; cpy(u->projects[k], 512, aj_str(x, "path", "")); cpy(u->proj_id[k], sizeof u->proj_id[0], aj_str(x, "id", ""));
            const char *hs = aj_str(x, "config_hash", ""); u->proj_cfg[k] = (signed char)(!*hs ? 0 : strcmp(aj_str(x, "trusted_hash", ""), hs) ? 1 : 2);
            if (!*hs && k < 8 && u->proj_id[k][0]) { /* setup files there but never imported: worth a review */
                char q[120]; snprintf(q, sizeof q, "{\"project_id\":\"%s\",\"dry_run\":true}", u->proj_id[k]);
                aj *d = call(u, "project.import", q, false); if (d && aj_bool(d, "ok", false) && *aj_str(d, "config_hash", "")) u->proj_cfg[k] = 3; aj_free(d);
            }
        }
        aj_free(p);
        for (int i = 0; i < u->nss && u->nproj < 32; i++) { /* folders sessions ran in, after the registered ones */
            bool dup = false; for (int k = 0; k < u->nproj; k++) dup |= !strcmp(u->projects[k], u->ss[i].cwd);
            if (!dup && u->ss[i].cwd[0]) { u->proj_id[u->nproj][0] = 0; u->proj_cfg[u->nproj] = 0; cpy(u->projects[u->nproj++], 512, u->ss[i].cwd); }
        }
        aj *ag = call(u, "agents.list", "{\"probe\":true}", false);
        u->nag = 0;
        for (aj *x = ag && aj_get(ag, "agents") ? aj_get(ag, "agents")->child : NULL; x && u->nag < 24; x = x->next)
            if (!strcmp(aj_str(aj_get(x, "probe"), "status", aj_str(x, "status", "")), "ready")) {
                int cp = 0; for (const aj *k = aj_get(x, "capabilities") ? aj_get(x, "capabilities")->child : NULL; k; k = k->next) { if (k->t == AJ_STR && !strcmp(k->s, "model")) cp |= 1; if (k->t == AJ_STR && !strcmp(k->s, "effort")) cp |= 2; }
                u->agcap[u->nag] = cp; cpy(u->agents[u->nag++], 32, aj_str(x, "id", ""));
            }
        u->models_for = -1;
        aj_free(ag);
    }
    sync_draft(u);
    if (u->view == V_CANVAS && !u->tdragging) canvas_fetch(u); /* F012 live tiles: the host changed, the visible tiles are fetched again (never mid-drag) */
}

aa_ui *aa_ui_new_remote(const char *url, const char *token, bool dark, bool compact, bool touch, aa_ui_paired_fn on_paired, void *ctx) {
    aa_ui *u = calloc(1, sizeof *u);
    if (!u) return NULL;
    u->remote = true; u->on_paired = on_paired; u->pctx = ctx;
    cpy(u->url, sizeof u->url, url); cpy(u->token, sizeof u->token, token);
    u->tdrag = -1; u->ttab = u->tdrop = -1; u->set_edit = -1; u->ne_blk = -1; u->dark = dark; u->compact = compact; u->touch = touch; u->hover = u->pressed = -1; u->mode_sel = 1; u->focus_seq = u->focus_hl = -1; u->lfocus = -2; u->drag_from = u->drag_to = -1; u->models_for = -1;
    aa_theme_init(&u->th, dark);
    u->view = u->url[0] && u->token[0] ? V_WORK : V_PAIR;
    if (u->view == V_WORK) aa_ui_refresh(u);
    return u;
}
void aa_ui_watch_target(const aa_ui *u, aa_ui_watch *w) {
    cpy(w->url, sizeof w->url, u->remote ? u->url : ""); cpy(w->token, sizeof w->token, u->remote ? u->token : "");
}
aa_ui *aa_ui_new(const char *state_dir, bool dark, bool compact, bool touch) {
    aa_ui *u = calloc(1, sizeof *u);
    if (!u) return NULL;
    cpy(u->dir, sizeof u->dir, state_dir);
    u->tdrag = -1; u->ttab = u->tdrop = -1; u->set_edit = -1; u->ne_blk = -1; u->drag_from = u->drag_to = -1; u->models_for = -1; /* same start as aa_ui_new_remote: nothing held */
    u->dark = dark; u->compact = compact; u->touch = touch; u->hover = u->pressed = -1; u->mode_sel = 1; u->focus_seq = u->focus_hl = -1; u->lfocus = -2;
    aa_theme_init(&u->th, dark);
    aa_ui_refresh(u);
    return u;
}
void aa_ui_free(aa_ui *u) { if (!u) return; hunks_clear(u); free(u->st_out); if (u->connected && u->view != V_PAIR) draft_save(u); aj_free(u->events); free(u->pv_diff); aer_ai_disconnect(u->cl); memset(u->token, 0, sizeof u->token); free(u); }
bool aa_ui_connected(const aa_ui *u) { return u->connected; }
const char *aa_ui_status(const aa_ui *u) { return u->status; }
void aa_ui_set_dark(aa_ui *u, bool dark) { u->dark = dark; aa_theme_init(&u->th, dark); }
void aa_ui_set_compact(aa_ui *u, bool c) { u->compact = c; }

/* ---------- drawing helpers ---------- */
static void hit_ref(aa_ui *u, double x, double y, double w, double h, int kind, int idx, const char *ref, int rev) {
    if (u->nhits >= (int)(sizeof u->hits / sizeof *u->hits)) return;
    hit_t *t = &u->hits[u->nhits++]; *t = (hit_t){ x, y, w, h, kind, idx, "", rev };
    cpy(t->ref, sizeof t->ref, ref);
}
static void hit(aa_ui *u, double x, double y, double w, double h, int kind, int idx) { hit_ref(u, x, y, w, h, kind, idx, "", 0); }
static bool hovered(aa_ui *u, int kind, int idx) { return u->hover >= 0 && u->hits[u->hover].kind == kind && u->hits[u->hover].idx == idx; }
static double tx(aa_canvas *cv, double x, double y, const char *s, int font, aa_rgba c) { return cv->text(cv->ctx, x, y, s, strlen(s), font, c); }
static double ms(aa_canvas *cv, const char *s, int font) { return cv->measure(cv->ctx, s, strlen(s), font); }
/* draws s clipped to max width with an ellipsis */
static void tx_fit(aa_canvas *cv, double x, double y, double maxw, const char *s, int font, aa_rgba c) {
    size_t n = strlen(s);
    if (cv->measure(cv->ctx, s, n, font) <= maxw) { cv->text(cv->ctx, x, y, s, n, font, c); return; }
    double ell = ms(cv, "…", font);
    while (n > 0 && cv->measure(cv->ctx, s, n, font) + ell > maxw) { n--; while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--; }
    double a = cv->text(cv->ctx, x, y, s, n, font, c);
    cv->text(cv->ctx, x + a, y, "…", strlen("…"), font, c);
}
/* word wrap; draws when cv->text is used (draw=true); returns the height */
static double wrap(aa_canvas *cv, double x, double y, double w, const char *s, size_t n, int font, aa_rgba c, bool draw) {
    double line = cv->line, h = 0;
    size_t i = 0;
    while (i < n) {
        size_t nl = i; while (nl < n && s[nl] != '\n') nl++;
        size_t ls = i;
        if (ls == nl) { h += line; i = nl + 1; continue; }
        while (ls < nl) {
            size_t end = ls, lastsp = 0;
            /* grow by words while it fits */
            while (end < nl) {
                size_t we = end; while (we < nl && s[we] != ' ') we++;
                if (cv->measure(cv->ctx, s + ls, we - ls, font) > w && end > ls) break;
                lastsp = we; end = we < nl ? we + 1 : we;
                if (cv->measure(cv->ctx, s + ls, lastsp - ls, font) > w) break;
            }
            if (end == ls) end = nl;
            size_t take = end - ls;
            if (cv->measure(cv->ctx, s + ls, take, font) > w) { /* one long word: break by characters */
                take = 1; while (ls + take < nl && cv->measure(cv->ctx, s + ls, take + 1, font) <= w) take++;
                while (ls + take < nl && ((unsigned char)s[ls + take] & 0xC0) == 0x80) take++;
            }
            if (draw) cv->text(cv->ctx, x, y + h + cv->ascent, s + ls, take, font, c);
            h += line; ls += take;
            while (ls < nl && s[ls] == ' ') ls++;
        }
        i = nl + 1;
    }
    return h;
}
static void pill(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h, const char *label, bool current, bool hov, int kind, int idx) {
    aa_rgba bgc = current ? u->th.accent : hov ? u->th.selection : u->th.raised;
    cv->fill(cv->ctx, x, y, w, h, h / 2, bgc);
    double lw = ms(cv, label, AA_FONT_UI);
    tx(cv, x + (w - lw) / 2, y + (h - cv->line) / 2 + cv->ascent, label, AA_FONT_UI, current ? u->th.accent_text : hov ? u->th.text : u->th.muted);
    hit(u, x, y, w, h, kind, idx);
}
static double button_ref(aa_ui *u, aa_canvas *cv, double x, double y, const char *label, bool primary, int kind, int idx, const char *ref, int rev);
static double button(aa_ui *u, aa_canvas *cv, double x, double y, const char *label, bool primary, int kind, int idx) { return button_ref(u, cv, x, y, label, primary, kind, idx, "", 0); }
static double button_ref(aa_ui *u, aa_canvas *cv, double x, double y, const char *label, bool primary, int kind, int idx, const char *ref, int rev) {
    double pad = 12, h = u->touch ? 44 : 28, w = ms(cv, label, AA_FONT_UI) + 2 * pad;
    bool hov = hovered(u, kind, idx);
    cv->fill(cv->ctx, x, y, w, h, 6, primary ? u->th.accent : hov ? u->th.selection : u->th.raised);
    if (!primary) cv->stroke(cv->ctx, x + 0.5, y + 0.5, w - 1, h - 1, 6, 1, u->th.border);
    tx(cv, x + pad, y + (h - cv->line) / 2 + cv->ascent, label, AA_FONT_UI, primary ? u->th.accent_text : u->th.text);
    hit_ref(u, x, y, w, h, kind, idx, ref, rev);
    return w;
}
/* state glyph per design: running accent dot, waiting outlined dot, done check, failed cross */
static void glyph(aa_ui *u, aa_canvas *cv, double cx, double cy, const char *st) {
    double r = 4;
    if (!strcmp(st, "running") || !strcmp(st, "starting") || !strcmp(st, "completing")) cv->fill(cv->ctx, cx - r, cy - r, 2 * r, 2 * r, r, u->th.accent);
    else if (!strncmp(st, "waiting_", 8)) cv->stroke(cv->ctx, cx - r, cy - r, 2 * r, 2 * r, r, 1.5, u->th.accent);
    else if (!strcmp(st, "succeeded")) { cv->seg(cv->ctx, cx - 4, cy, cx - 1, cy + 3, 1.5, u->th.text); cv->seg(cv->ctx, cx - 1, cy + 3, cx + 4, cy - 3, 1.5, u->th.text); }
    else if (!strcmp(st, "failed") || !strcmp(st, "cancelled")) { cv->seg(cv->ctx, cx - 3, cy - 3, cx + 3, cy + 3, 1.5, u->th.muted); cv->seg(cv->ctx, cx + 3, cy - 3, cx - 3, cy + 3, 1.5, u->th.muted); }
    else if (!strcmp(st, "uncertain") || !strcmp(st, "interrupted")) cv->stroke(cv->ctx, cx - r, cy - r, 2 * r, 2 * r, 2, 1.2, u->th.muted);
    else cv->stroke(cv->ctx, cx - 3, cy - 3, 6, 6, 3, 1, u->th.muted);
}
static const char *state_label(const char *st) {
    static const char *const m[][2] = { { "waiting_approval", "needs approval" }, { "waiting_reply", "has a question" }, { "waiting_child", "waiting on sub-agent" },
        { "succeeded", "done" }, { "cancel_pending", "stopping" }, { "rate_limited", "rate limited" }, { "uncertain", "outcome unknown" } };
    for (size_t i = 0; i < sizeof m / sizeof *m; i++) if (!strcmp(st, m[i][0])) return m[i][1];
    return st;
}

/* ---------- surfaces ---------- */
static double titlebar(aa_ui *u, aa_canvas *cv, double w) {
    double h = 36;
    cv->fill(cv->ctx, 0, 0, w, h, 0, u->th.surface);
    double x = u->compact || u->touch || u->wm ? 12 : 84; /* macOS window buttons sit at the far left */
    char lab[64];
    int waiting = u->nds;
    const char *names[2] = { "Sessions", "Inbox" };
    for (int i = 0; i < 2; i++) {
        if (i == 1 && waiting) snprintf(lab, sizeof lab, "%d  %s %d", i + 1, names[i], waiting); else snprintf(lab, sizeof lab, "%d  %s", i + 1, names[i]);
        double pw = ms(cv, lab, AA_FONT_UI) + 32; if (pw < 96) pw = 96; if (pw > 220) pw = 220;
        pill(u, cv, x, 6, pw, 24, lab, u->view == i, hovered(u, H_TAB, i), H_TAB, i);
        x += pw + 3;
    }
    { double pw = ms(cv, "3  Canvas", AA_FONT_UI) + 32; if (pw < 96) pw = 96; pill(u, cv, x, 6, pw, 24, "3  Canvas", u->view == V_CANVAS, hovered(u, H_TAB, V_CANVAS), H_TAB, V_CANVAS); x += pw + 3; }
    pill(u, cv, x, 6, 28, 24, "+", u->view == V_NEW, hovered(u, H_NEW, 0), H_NEW, 0);
    double right = w;
    if (u->wm) { /* window buttons: 40 wide each, geometric 1.2 px strokes, close turns accent on hover */
        for (int i = 0; i < 3; i++) {
            double bx = w - 40.0 * (3 - i), cy = h / 2;
            bool hov = hovered(u, H_WM, i + 1);
            if (hov) cv->fill(cv->ctx, bx, 0, 40, h, 0, i == 2 ? u->th.accent : u->th.raised);
            aa_rgba k = hov && i == 2 ? u->th.accent_text : u->th.text;
            double mx = bx + 20;
            if (i == 0) cv->seg(cv->ctx, mx - 5, cy, mx + 5, cy, 1.2, k);
            else if (i == 1) cv->stroke(cv->ctx, mx - 5, cy - 5, 10, 10, 1, 1.2, k);
            else { cv->seg(cv->ctx, mx - 5, cy - 5, mx + 5, cy + 5, 1.2, k); cv->seg(cv->ctx, mx + 5, cy - 5, mx - 5, cy + 5, 1.2, k); }
            hit(u, bx, 0, 40, h, H_WM, i + 1);
        }
        right = w - 120;
    }
    bool fits = u->status[0] && ms(cv, u->status, AA_FONT_UI) <= right - x - 52;
    if (u->status[0] && (u->offline || (u->compact && !fits))) { /* F101: on a phone the bar has no room; being offline is never a cut-off word */
        double bh = cv->line + 12;
        cv->fill(cv->ctx, 0, h, w, bh, 0, u->offline ? u->th.raised : u->th.surface);
        tx_fit(cv, 12, h + 6 + cv->ascent, w - 24, u->status, AA_FONT_UI, u->offline ? u->th.text : u->th.muted);
        h += bh;
    } else if (u->status[0]) tx_fit(cv, x + 40, 6 + (24 - cv->line) / 2 + cv->ascent, right - x - 52, u->status, AA_FONT_UI, u->th.muted);
    return h;
}

static int msel_has(const aa_ui *u, const char *id) { for (int i = 0; i < u->nm; i++) if (!strcmp(u->mids[i], id)) return i; return -1; }
static void msel_add(aa_ui *u, const char *id) { if (msel_has(u, id) < 0 && u->nm < 64) cpy(u->mids[u->nm++], 48, id); }
static void msel_toggle(aa_ui *u, const char *id) { int k = msel_has(u, id); if (k < 0) msel_add(u, id); else { memmove(u->mids[k], u->mids[k + 1], (size_t)(u->nm - k - 1) * 48); u->nm--; } }
static void bulk(aa_ui *u, int what) { /* one session.update_many for all selected */
    if (what == 3) { u->nm = 0; return; }
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_ids\":[");
    for (int i = 0; i < u->nm; i++) { if (i) aa_buf_putc(&a, ','); jesc(&a, u->mids[i]); }
    if (what == 4 || what == 5) { /* snooze: an hour from now, or tomorrow at 9:00 local time; a new question still brings a row back (host) */
        time_t now = time(NULL), until = now + 3600;
        if (what == 5) { struct tm tm; localtime_r(&now, &tm); tm.tm_mday += 1; tm.tm_hour = 9; tm.tm_min = tm.tm_sec = 0; tm.tm_isdst = -1; until = mktime(&tm); }
        aa_buf_printf(&a, "],\"snooze_until\":%lld}", (long long)until * 1000);
    } else aa_buf_puts(&a, what == 0 ? "],\"pinned\":true}" : what == 1 ? "],\"archived\":true}" : "],\"settled\":true}");
    aj_free(call(u, "session.update_many", a.p, true)); aa_buf_free(&a);
    u->nm = 0; aa_ui_refresh(u);
}
/* F004: dropping row `from` at row `to` writes the order of the rows up to the larger index; later rows keep no order and follow by recency */
static void reorder(aa_ui *u, int from, int to) {
    if (from < 0 || to < 0 || from >= u->nss || to >= u->nss || from == to) return;
    char ids[MAXS][48]; int n = 0, top = from > to ? from : to;
    for (int i = 0; i <= top; i++) if (i != from) cpy(ids[n++], 48, u->ss[i].id);
    memmove(ids[to + 1], ids[to], (size_t)(n - to) * 48); cpy(ids[to], 48, u->ss[from].id); n++;
    for (int i = 0; i < n; i++) { char a[160]; snprintf(a, sizeof a, "{\"session_id\":\"%s\",\"order\":%d}", ids[i], (i + 1) * 10); aj_free(call(u, "session.update", a, true)); }
    aa_ui_refresh(u);
}
void aa_ui_set_pointer_mods(aa_ui *u, int mods) { u->pmods = mods; }
static void gcol_key(const aa_ui *u, int g, char *out, size_t n) { snprintf(out, n, "%d%s:%s", u->grouped, u->gr[g].pinned ? "p" : "", u->gr[g].key); }
static int gcol_find(const aa_ui *u, int g) { char k[540]; gcol_key(u, g, k, sizeof k); for (int i = 0; i < u->ngcol; i++) if (!strncmp(u->gcol[i], k, sizeof u->gcol[0] - 1)) return i; return -1; }
static void session_list(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.surface);
    cv->clip(cv->ctx, x, y, w, h);
    double rh = cv->line * 2 + 16; if (u->touch && rh < 56) rh = 56;
    double yy = y + 8 - u->list_scroll;
    tx(cv, x + 16, yy + cv->ascent + 4, u->nss ? "Sessions" : "No sessions yet", AA_FONT_UI, u->th.muted);
    if (u->nss) { const char *gl = u->grouped == 1 ? "By host" : u->grouped == 2 ? "By parent" : u->grouped == 3 ? "In order" : "By folder"; /* what a click switches to */ double gw = ms(cv, gl, AA_FONT_UI) + 16;
        tx(cv, x + w - 16 - gw + 8, yy + cv->ascent + 4, gl, AA_FONT_UI, u->th.accent); hit(u, x + w - 16 - gw, yy, gw, cv->line + 8, H_GROUP, 0); }
    yy += cv->line + 12;
    int gi = 0, gleft = u->ngr ? u->gr[0].count : 0; bool ghead = u->ngr > 0;
    if (!u->nss) wrap(cv, x + 16, yy, w - 32, "Press + to start one in a project folder.", strlen("Press + to start one in a project folder."), AA_FONT_UI, u->th.muted, true);
    for (int i = 0; i < u->nss; i++, yy += rh + 2) {
        if (u->ngr) { /* a header before each folder's run: its name and count */
            while (gleft == 0 && gi + 1 < u->ngr) { gi++; gleft = u->gr[gi].count; ghead = true; }
            if (ghead) {
                const char *k = u->gr[gi].key, *b = u->grouped == 2 ? NULL : strrchr(k, '/'); b = b && b[1] ? b + 1 : (*k ? k : u->grouped == 2 ? "This computer" : "No folder");
                if (u->grouped == 2 && !strcmp(k, "local")) b = "This computer";
                char from[150];
                if (u->grouped == 3) { /* the key is the parent's id: show its title */
                    b = "Started on their own";
                    if (*k) { const char *t = "another session"; for (int j = 0; j < u->nss; j++) if (!strcmp(u->ss[j].id, k)) t = u->ss[j].title; snprintf(from, sizeof from, "From %s", t); b = from; }
                }
                bool shut = gcol_find(u, gi) >= 0;
                char gh[300]; snprintf(gh, sizeof gh, "%s %s%s · %d", shut ? "▸" : "▾", u->gr[gi].pinned ? "Pinned · " : "", b, u->gr[gi].count);
                if (yy + cv->line > y && yy < y + h) { tx_fit(cv, x + 16, yy + 6 + cv->ascent, w - 32, gh, AA_FONT_BOLD, u->th.muted); hit(u, x + 8, yy, w - 16, cv->line + 12, H_GHEAD, gi); }
                yy += cv->line + 12; ghead = false;
            }
            gleft--;
            if (gcol_find(u, gi) >= 0) { yy -= rh + 2; continue; } /* a collapsed group: its rows take no space */
        }
        if (yy + rh < y || yy > y + h) { continue; }
        sess_t *s = &u->ss[i];
        bool cur = !strcmp(s->id, u->sel) && !u->compact, hov = hovered(u, H_SESSION, i), picked = msel_has(u, s->id) >= 0;
        if (cur || hov || picked) cv->fill(cv->ctx, x + 8, yy, w - 16, rh, 8, u->th.raised);
        if (picked) { cv->stroke(cv->ctx, x + 8.5, yy + 0.5, w - 17, rh - 1, 8, 1.5, u->th.accent); }
        if (u->dragging && u->drag_y >= yy && u->drag_y < yy + rh + 2) { u->drag_to = i; cv->fill(cv->ctx, x + 8, (i > u->drag_from ? yy + rh : yy) - 1, w - 16, 2, 1, u->th.accent); }
        if (cur) cv->fill(cv->ctx, x + 8, yy + 8, 3, rh - 16, 1.5, u->th.accent);
        glyph(u, cv, x + 26, yy + 8 + cv->line / 2, s->state);
        tx_fit(cv, x + 40, yy + 8 + cv->ascent, w - 56, s->title[0] ? s->title : s->id, AA_FONT_UI, u->th.text);
        char sub[256]; snprintf(sub, sizeof sub, "%s · %s%s%s", s->agent, state_label(s->state), s->branch[0] ? " · " : "", s->branch);
        tx_fit(cv, x + 40, yy + 8 + cv->line + cv->ascent, w - 56, sub, AA_FONT_UI, s->needs ? u->th.text : u->th.muted); /* one accent: only the current item */
        hit_ref(u, x + 8, yy, w - 16, rh, H_SESSION, i, s->id, 0);
    }
    if (u->nm) { /* the bar for what is selected: the count, then the actions, wrapping to stay inside the list */
        static const char *const B[] = { "Pin", "Archive", "Settle", "Snooze 1 h", "Until tomorrow", "Clear" };
        static const int BI[] = { 0, 1, 2, 4, 5, 3 }; /* bulk() actions */
        double bth = u->touch ? 44 : 28, line_h = bth + 6, bx = x + 12; int lines = 1;
        for (int k = 0; k < 6; k++) { double bw = ms(cv, B[k], AA_FONT_UI) + 24; if (bx + bw > x + w - 8 && bx > x + 12) { lines++; bx = x + 12; } bx += bw + 6; }
        double bh = cv->line + 12 + lines * line_h + 4, by = y + h - bh;
        cv->fill(cv->ctx, x, by, w, bh, 0, u->th.raised); cv->seg(cv->ctx, x, by, x + w, by, 1, u->th.border);
        hit(u, x, by, w, bh, H_PALBOX, 0); /* the bar takes the clicks it covers, not the rows under it */
        char n[32]; snprintf(n, sizeof n, "%d selected", u->nm);
        tx(cv, x + 12, by + 8 + cv->ascent, n, AA_FONT_UI, u->th.text);
        bx = x + 12; double ry = by + cv->line + 12;
        for (int k = 0; k < 6; k++) {
            double bw = ms(cv, B[k], AA_FONT_UI) + 24;
            if (bx + bw > x + w - 8 && bx > x + 12) { bx = x + 12; ry += line_h; }
            bx += button(u, cv, bx, ry, B[k], false, H_BULK, BI[k]) + 6;
        }
    }
    cv->unclip(cv->ctx);
}

static const char *ev_text(const aj *e, char *buf, size_t n, int *font, int *tone) {
    const char *k = aj_str(e, "k", "");
    *font = AA_FONT_UI; *tone = 0; /* 0 text, 1 muted, 2 accent, 3 green, 4 red */
    if (!strcmp(k, "user")) { snprintf(buf, n, "%s", aj_str(e, "t", "")); *tone = 5; return buf; }
    if (!strcmp(k, "text")) return aj_str(e, "t", "");
    if (!strcmp(k, "tool")) { snprintf(buf, n, "%s %s%s", aj_str(e, "op", ""), aj_str(e, "detail", ""), aj_bool(e, "ok", true) ? "" : "  (failed)"); *font = AA_FONT_MONO; *tone = 1; return buf; }
    if (!strcmp(k, "approval")) { const char *op = aj_str(e, "op", ""), *c = strchr(op, ':'); snprintf(buf, n, "Asked to %.*s%s%s", c ? (int)(c - op) : (int)strlen(op), op, c ? ": " : "", c ? c + 1 : ""); *tone = 1; return buf; }
    if (!strcmp(k, "decision")) { snprintf(buf, n, "%s%s%s", aj_str(e, "outcome", ""), *aj_str(e, "t", "") ? ": " : "", aj_str(e, "t", "")); *tone = !strcmp(aj_str(e, "outcome", ""), "allowed") ? 3 : 4; return buf; }
    if (!strcmp(k, "question")) { snprintf(buf, n, "Asked: %s", aj_str(e, "t", "")); *tone = 1; return buf; }
    if (!strcmp(k, "answer")) { snprintf(buf, n, "Answered: %s", aj_str(e, "t", "")); *tone = 1; return buf; }
    if (!strcmp(k, "result")) {
        bool okr = aj_bool(e, "ok", false); const char *rt = aj_str(e, "t", ""), *lab = okr ? "Done" : "Failed";
        if (!*rt || !strcasecmp(rt, lab) || !strcasecmp(rt, okr ? "done" : "failed")) snprintf(buf, n, "%s", lab); /* no "Done  done" */
        else snprintf(buf, n, "%s  %s", lab, rt);
        *tone = okr ? 3 : 4; return buf;
    }
    if (!strcmp(k, "pty")) { *font = AA_FONT_MONO; return aj_str(e, "t", ""); }
    if (!strcmp(k, "rate_limit")) { snprintf(buf, n, "Usage limit: %s", aj_str(e, "t", "")); *tone = 4; return buf; }
    if (!strcmp(k, "status") || !strcmp(k, "setup") || !strcmp(k, "refused") || !strcmp(k, "error") || !strcmp(k, "gap")) { snprintf(buf, n, "%s", aj_str(e, "t", "")); *tone = !strcmp(k, "status") ? 1 : 4; return buf; }
    if (!strcmp(k, "child_result")) { snprintf(buf, n, "%s (%s): %s", aj_str(e, "agent", ""), aj_str(e, "state", ""), aj_str(e, "t", "")); *tone = 1; return buf; }
    if (!strcmp(k, "replay")) { snprintf(buf, n, "\xE2\x86\xB3 %s", aj_str(e, "t", "Summarized replay")); *tone = 2; return buf; } /* F027: never looks like the original conversation */
    if (!strcmp(k, "revert")) { snprintf(buf, n, "Files reverted to %.10s", aj_str(e, "to", "")); *tone = 1; return buf; }
    return NULL;
}

static double approval_panel(aa_ui *u, aa_canvas *cv, double x, double bottom, double w, dec_t *d, int di) {
    bool q = !strcmp(d->kind, "question");
    if (x > -5000) { /* on screen (not the offscreen measuring pass): restart the clock unless it was drawn unchanged last frame too */
        if (!d->drawn_frame || d->drawn_frame + 1 < u->frame || d->drawn_rev != d->rev) { d->drawn_since = now_ms(); d->drawn_rev = d->rev; }
        d->drawn_frame = u->frame;
    }
    double pad = 16, inner = w - 2 * pad;
    static char head[8192], meta[4096]; /* large enough for every field; overflow below marks the decision cut */

    int hk = q ? snprintf(head, sizeof head, "%s", d->text[0] ? d->text : d->detail)
               : snprintf(head, sizeof head, "Wants to %s: %s", d->rkind, d->req);
    if (hk < 0 || (size_t)hk >= sizeof head) d->cut = true; /* what is drawn must be all there is */
    long mins = d->expires ? (long)((d->expires - (int64_t)time(NULL) * 1000) / 60000) : 0;
    int mk = q ? snprintf(meta, sizeof meta, "%s%s", d->by[0] ? "Asked by " : "The agent waits for your answer", d->by)
               : snprintf(meta, sizeof meta, "in %s · on %s · requested by %s%s", d->cwd, d->host, d->by, mins > 0 ? " · denies itself in " : "");
    if (mk < 0 || (size_t)mk >= sizeof meta - 200) d->cut = true; /* keep room for the suffixes below */
    if (!q && mins > 0) { size_t l = strlen(meta); snprintf(meta + l, sizeof meta - l, "%ld min", mins); }
    if (!q && d->destructive) { size_t l = strlen(meta); snprintf(meta + l, sizeof meta - l, " · cannot be remembered"); }
    if (!q && d->detail[0] && strcmp(d->detail, d->req)) { size_t l = strlen(meta); snprintf(meta + l, sizeof meta - l, " · the agent's note (not checked): %.300s%s", d->detail, strlen(d->detail) > 300 ? "…" : ""); }
    if (d->cut) { size_t l = strlen(meta); snprintf(meta + l, sizeof meta - l, " · TOO LONG TO SHOW IN FULL: review it with `aer-ai inspect %s` before allowing", d->session); }
    double hh = wrap(cv, 0, 0, inner, head, strlen(head), AA_FONT_BOLD, u->th.text, false);
    double mh = wrap(cv, 0, 0, inner, meta, strlen(meta), AA_FONT_UI, u->th.muted, false);
    double bh = u->touch ? 44 : 28;
    double ph = pad + hh + 6 + mh + 12 + bh + pad;
    double y = bottom - ph;
    cv->fill(cv->ctx, x, y, w, ph, 8, u->th.raised);
    cv->stroke(cv->ctx, x + 0.5, y + 0.5, w - 1, ph - 1, 8, 1, u->th.border);
    cv->fill(cv->ctx, x, y + 12, 3, ph - 24, 1.5, u->th.accent);
    wrap(cv, x + pad, y + pad, inner, head, strlen(head), AA_FONT_BOLD, u->th.text, true);
    wrap(cv, x + pad, y + pad + hh + 6, inner, meta, strlen(meta), AA_FONT_UI, u->th.muted, true);
    double bx = x + pad, by = y + pad + hh + 6 + mh + 12;
    if (q) {
        for (int i = 0; i < d->nchoices; i++) { char l[80]; snprintf(l, sizeof l, "%d  %s", i + 1, d->choices[i]); bx += button_ref(u, cv, bx, by, l, false, H_CHOICE, i, d->id, d->rev) + 8; }
        if (!d->nchoices) tx(cv, bx, by + (bh - cv->line) / 2 + cv->ascent, "Type an answer below", AA_FONT_UI, u->th.muted);
    } else {
        if (!d->cut) bx += button_ref(u, cv, bx, by, u->compact || u->touch ? "Allow once" : "Allow once  ⌘↩", true, H_ALLOW, di, d->id, d->rev) + 8; /* no one-click allow for text we could not show */
        button_ref(u, cv, bx, by, u->compact || u->touch ? "Deny" : "Deny  ⌘⌫", false, H_DENY, di, d->id, d->rev);
    }
    return ph;
}

/* the "@name" being typed: the '@' at a word start before the caret, then name characters up to the caret */
static bool mention_at(const aa_ui *u, size_t *at) {
    size_t i = u->caret;
    while (i > 0 && (isalnum((unsigned char)u->input[i - 1]) || u->input[i - 1] == '-' || u->input[i - 1] == '_' || u->input[i - 1] == '.' || u->input[i - 1] == '/' || u->input[i - 1] == ':')) i--;
    if (i == 0 || u->input[i - 1] != '@') return false;
    if (i >= 2 && !(u->input[i - 2] == ' ' || u->input[i - 2] == '\n' || u->input[i - 2] == '(')) return false;
    *at = i; return true;
}
static void mention_update(aa_ui *u) {
    u->nmc = 0; size_t at;
    if (u->view != V_WORK || !mention_at(u, &at)) { u->mci = 0; u->mc_hide = 0; u->mf_ok = false; u->mm_agent[0] = 0; return; } /* the next mention reads folders afresh */
    if (u->mc_hide == u->caret + 1) return; /* closed here; typing moves the caret and opens it again */
    if (!u->mc_loaded) { /* the agents that can be tagged: ready ones, loaded once */
        aj *ag = call(u, "agents.list", "{\"probe\":true}", false); u->nag = 0;
        for (aj *x = ag && aj_get(ag, "agents") ? aj_get(ag, "agents")->child : NULL; x && u->nag < 24; x = x->next)
            if (!strcmp(aj_str(aj_get(x, "probe"), "status", aj_str(x, "status", "")), "ready")) { u->agcap[u->nag] = 0; cpy(u->agents[u->nag++], 32, aj_str(x, "id", "")); }
        aj_free(ag); u->mc_loaded = true; u->models_for = -1;
    }
    size_t pl = u->caret - at;
    const char *colon = memchr(u->input + at, ':', pl);
    if (colon) { /* @agent:model: the agent's enabled models, by alias where one is set */
        char ag[32]; snprintf(ag, sizeof ag, "%.*s", (int)(colon - (u->input + at)), u->input + at);
        bool known = false; for (int i = 0; i < u->nag; i++) if (!strcmp(u->agents[i], ag)) known = true;
        if (!known) { u->mci = 0; return; }
        if (strcmp(u->mm_agent, ag)) {
            cpy(u->mm_agent, sizeof u->mm_agent, ag); u->nmm = 0;
            aa_buf a = {0}; aa_buf_puts(&a, "{\"agent\":"); jesc(&a, ag); aa_buf_putc(&a, '}');
            aj *r = call(u, "models.list", a.p, false); aa_buf_free(&a);
            for (const aj *g = r && aj_get(r, "agents") ? aj_get(r, "agents")->child : NULL; g; g = g->next)
                for (const aj *m = aj_get(g, "models") ? aj_get(g, "models")->child : NULL; m && u->nmm < 16; m = m->next) {
                    if (!aj_bool(m, "enabled", true) || aj_bool(m, "removed", false)) continue;
                    const char *nm = *aj_str(m, "alias", "") ? aj_str(m, "alias", "") : aj_str(m, "id", ""); size_t nl = strlen(nm); bool safe = nl > 0 && nl < 60 && nm[nl - 1] != '.';
                    for (const char *c = nm; *c && safe; c++) safe = isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == '_'; /* one token, nothing hidden */
                    if (safe) cpy(u->mm[u->nmm++], sizeof u->mm[0], nm);
                }
            aj_free(r);
        }
        const char *pre = colon + 1; size_t prl = pl - (size_t)(pre - (u->input + at));
        for (int i = 0; i < u->nmm && u->nmc < 8; i++) if (!strncasecmp(u->mm[i], pre, prl) && strlen(u->mm[i]) != prl) snprintf(u->mc[u->nmc++], sizeof u->mc[0], "%s:%s", ag, u->mm[i]);
        if (u->mci >= u->nmc) u->mci = 0;
        return;
    }
    for (int i = 0; i <= u->nag && u->nmc < 8; i++) {
        const char *nm = i < u->nag ? u->agents[i] : "owner"; /* @owner answers the asking session's owner */
        if (strlen(nm) >= pl && !strncasecmp(nm, u->input + at, pl) && strlen(nm) != pl) cpy(u->mc[u->nmc++], sizeof u->mc[0], nm);
    }
    /* @path: entries of the typed folder inside the session's folder (the host refuses paths outside it) */
    const char *part = u->input + at, *sl = NULL;
    for (size_t i = 0; i < pl; i++) if (part[i] == '/') sl = part + i;
    char dir[256]; snprintf(dir, sizeof dir, "%.*s", sl ? (int)(sl - part) : 0, part);
    const char *pre = sl ? sl + 1 : part; size_t prl = pl - (size_t)(pre - part);
    if (strstr(dir, "..") == NULL && u->sel[0] && (sl || prl >= 1)) {
        if (!u->mf_ok || strcmp(u->mf_sid, u->sel) || strcmp(u->mf_dir, dir)) {
            u->nmf = 0; u->mf_ok = true; cpy(u->mf_sid, sizeof u->mf_sid, u->sel); cpy(u->mf_dir, sizeof u->mf_dir, dir);
            aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); if (dir[0]) { aa_buf_puts(&a, ",\"path\":"); jesc(&a, dir); } aa_buf_putc(&a, '}');
            aj *r = call(u, "files.list", a.p, false); aa_buf_free(&a);
            for (aj *x = r && aj_get(r, "entries") ? aj_get(r, "entries")->child : NULL; x && u->nmf < 64; x = x->next) {
                const char *nm = aj_str(x, "name", ""); size_t nl = strlen(nm); bool safe = nl > 0 && nl < 90 && nm[0] != '.' && nm[nl - 1] != '.';
                for (const char *c = nm; *c && safe; c++) safe = isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == '_'; /* one token the host reads as this file: no spaces, punctuation it splits on, controls or bidi */
                if (!safe) continue;
                snprintf(u->mf[u->nmf++], sizeof u->mf[0], "%s%s", nm, !strcmp(aj_str(x, "type", ""), "folder") ? "/" : "");
            }
            aj_free(r);
        }
        for (int i = 0; i < u->nmf && u->nmc < 8; i++) if (!strncasecmp(u->mf[i], pre, prl) && strlen(u->mf[i]) != prl) {
            /* a top-level file with no dot would read as an agent's name: "./name" keeps it a file */
            bool bare = !dir[0] && !strchr(u->mf[i], '.') && !strchr(u->mf[i], '/');
            int k = snprintf(u->mc[u->nmc], sizeof u->mc[0], "%s%s%s%s", bare ? "./" : "", dir, dir[0] ? "/" : "", u->mf[i]);
            if (k > 0 && (size_t)k < sizeof u->mc[0]) u->nmc++; /* never a cut name */
        }
    }
    if (u->mci >= u->nmc) u->mci = 0;
}
static void mention_take(aa_ui *u, int k) { /* replace the partial name with the whole one and a space (a folder keeps going: no space) */
    size_t at; if (k < 0 || k >= u->nmc || !mention_at(u, &at)) return;
    const char *nm = u->mc[k]; size_t nl = strlen(nm), old = u->caret - at, sp = nm[nl - 1] == '/' ? 0 : 1;
    if (u->in_len - old + nl + sp >= sizeof u->input) return;
    memmove(u->input + at + nl + sp, u->input + u->caret, u->in_len - u->caret);
    memcpy(u->input + at, nm, nl); if (sp) u->input[at + nl] = ' ';
    u->in_len = u->in_len - old + nl + sp; u->caret = at + nl + sp; u->input[u->in_len] = 0;
    u->nmc = 0; u->mci = 0;
}
static void composer(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h, const char *placeholder) {
    cv->fill(cv->ctx, x, y, w, h, 8, u->th.raised);
    cv->stroke(cv->ctx, x + 0.5, y + 0.5, w - 1, h - 1, 8, 1, u->th.border);
    double pad = 12;
    cv->clip(cv->ctx, x + pad, y, w - 2 * pad, h);
    if (!u->in_len) tx(cv, x + pad, y + pad + cv->ascent, placeholder, AA_FONT_UI, u->th.muted);
    else wrap(cv, x + pad, y + pad, w - 2 * pad, u->input, u->in_len, AA_FONT_UI, u->th.text, true);
    /* caret: on the last line only (single-line editing model) */
    double cx = x + pad + cv->measure(cv->ctx, u->input, u->caret, AA_FONT_UI);
    if (cx > x + w - pad) cx = x + w - pad;
    cv->fill(cv->ctx, cx, y + pad, 1.5, cv->line, 0, u->th.accent);
    cv->unclip(cv->ctx);
    hit(u, x, y, w, h, H_INPUT, 0);
    mention_update(u); u->mc_x = x; u->mc_y = y; /* drawn on top of everything by mention_overlay */
}
static void mention_overlay(aa_ui *u, aa_canvas *cv) {
    if (!u->nmc) return;
    {
        double x = u->mc_x, y = u->mc_y;
        double rh = u->touch ? 44 : cv->line + 10, pw = 260, ph = rh * u->nmc + 8, py = y - ph - 4;
        cv->fill(cv->ctx, x, py, pw, ph, 8, u->th.surface); cv->stroke(cv->ctx, x + 0.5, py + 0.5, pw - 1, ph - 1, 8, 1, u->th.border);
        for (int i = 0; i < u->nmc; i++) {
            double ry = py + 4 + i * rh;
            if (i == u->mci) cv->fill(cv->ctx, x + 4, ry, pw - 8, rh, 6, u->th.raised);
            size_t ml = strlen(u->mc[i]); bool model = strchr(u->mc[i], ':') != NULL, path = !model && (strchr(u->mc[i], '/') || strchr(u->mc[i], '.'));
            char lab[230]; snprintf(lab, sizeof lab, "@%s%s", u->mc[i], model ? "  · model" : !path ? "" : u->mc[i][ml - 1] == '/' ? "  · folder" : "  · file");
            tx_fit(cv, x + 14, ry + (rh - cv->line) / 2 + cv->ascent, pw - 28, lab, AA_FONT_MONO, i == u->mci ? u->th.accent : u->th.text);
            hit(u, x + 4, ry, pw - 8, rh, H_MENTION, i);
        }
    }
}

/* F060/F063 in the app: per-file stage/unstage and a commit that contains exactly the reviewed diff */
enum { ST_PAGE = 15 };
static void steps_load(aa_ui *u) {
    u->nst = u->nsf = 0; u->st_total = 0; u->st_final[0] = 0;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_printf(&a, ",\"page\":%d,\"page_size\":%d}", u->st_page, ST_PAGE);
    aj *r = call(u, "session.steps", a.p, false); aa_buf_free(&a);
    if (!r || !aj_bool(r, "ok", false)) { aj_free(r); return; }
    u->st_total = AJ_INT(int, r, "total_steps", 0); u->st_pages = AJ_INT(int, r, "pages", 1);
    for (aj *x = aj_get(r, "steps") ? aj_get(r, "steps")->child : NULL; x && u->nst < ST_PAGE; x = x->next) {
        u->st[u->nst].index = AJ_INT(int, x, "index", 0); u->st[u->nst].ok = aj_bool(x, "ok", true); u->st[u->nst].tp = u->st[u->nst].tf = -1;
        cpy_shown(u->st[u->nst].op, sizeof u->st[0].op, aj_str(x, "op", "")); cpy_shown(u->st[u->nst].detail, sizeof u->st[0].detail, aj_str(x, "detail", "")); u->nst++;
    }
    const aj *sm = aj_get(r, "summary");
    for (aj *x = aj_get(sm, "failed_steps") ? aj_get(sm, "failed_steps")->child : NULL; x && u->nsf < 8; x = x->next) u->sf[u->nsf++] = (int)x->num;
    cpy_shown(u->st_final, sizeof u->st_final, aj_str(sm, "final_answer", ""));
    for (aj *x = aj_get(sm, "test_runs") ? aj_get(sm, "test_runs")->child : NULL; x; x = x->next) /* test counts read from the step's output */
        for (int i = 0; i < u->nst; i++) if (u->st[i].index == AJ_INT(int, x, "step", -1)) { u->st[i].tp = AJ_INT(long, x, "passed", 0); u->st[i].tf = AJ_INT(long, x, "failed", 0); }
    aj_free(r);
}
static void step_open(aa_ui *u, int idx) {
    free(u->st_out); u->st_out = NULL; u->st_open = idx;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_printf(&a, ",\"index\":%d}", idx);
    aj *r = call(u, "session.step", a.p, false); aa_buf_free(&a);
    if (!r || !aj_bool(r, "ok", false)) { aj_free(r); return; }
    aa_buf o = {0}; const aj *st = aj_get(r, "step");
    aa_buf_printf(&o, "Step %d · %s%s\n", idx, aj_str(st, "op", ""), aj_bool(st, "ok", true) ? "" : " · failed");
    if (*aj_str(st, "detail", "")) aa_buf_printf(&o, "%s\n", aj_str(st, "detail", ""));
    if (aj_get(r, "tests")) aa_buf_printf(&o, "Tests: %d passed, %d failed\n", (int)aj_num(aj_get(r, "tests"), "passed", 0), (int)aj_num(aj_get(r, "tests"), "failed", 0));
    for (aj *x = aj_get(r, "output") ? aj_get(r, "output")->child : NULL; x; x = x->next) aa_buf_printf(&o, "%s\n", aj_str(x, "t", ""));
    if (aj_num(r, "output_more", 0) > 0) aa_buf_printf(&o, "(%d more output lines)\n", (int)aj_num(r, "output_more", 0));
    if (*aj_str(r, "related_patch", "")) aa_buf_printf(&o, "\nPatch (%s):\n%s", aj_str(r, "patch_scope", ""), aj_str(r, "related_patch", ""));
    else if (*aj_str(r, "patch_note", "")) aa_buf_printf(&o, "\n%s", aj_str(r, "patch_note", ""));
    aj_free(r);
    /* each line made safe to show (controls and bidi visible), the line breaks kept */
    size_t cap = 16384; u->st_out = malloc(cap); size_t n = 0; const char *t = aa_buf_cstr(&o);
    while (u->st_out && *t && n + 2 < cap) {
        size_t L = strcspn(t, "\n"); char line[1024]; snprintf(line, sizeof line, "%.*s", (int)(L < 1000 ? L : 1000), t);
        char shown[2048]; cpy_shown(shown, sizeof shown, line);
        int k = snprintf(u->st_out + n, cap - n, "%s\n", shown); if (k < 0 || (size_t)k >= cap - n) break;
        n += (size_t)k; t += L + (t[L] == '\n');
    }
    if (u->st_out) u->st_out[n] = 0;
    aa_buf_free(&o);
}
static void steps_panel(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->clip(cv->ctx, x, y, w, h);
    double yy = y;
    char hd[96]; snprintf(hd, sizeof hd, "%d step%s · page %d of %d", u->st_total, u->st_total == 1 ? "" : "s", u->st_page + 1, u->st_pages ? u->st_pages : 1);
    tx(cv, x, yy + 6 + cv->ascent, hd, AA_FONT_UI, u->th.muted);
    double bx = x + ms(cv, hd, AA_FONT_UI) + 16;
    if (u->st_page > 0) bx += button(u, cv, bx, yy, "‹ Prev", false, H_STPAGE, -1) + 8;
    if (u->st_page + 1 < u->st_pages) bx += button(u, cv, bx, yy, "Next ›", false, H_STPAGE, 1) + 8;
    yy += (u->touch ? 44 : 28) + 8;
    if (u->nsf) { /* the summary: jump to a failing step */
        tx(cv, x, yy + 6 + cv->ascent, "Failed:", AA_FONT_UI, u->th.red); double fx = x + ms(cv, "Failed:", AA_FONT_UI) + 10;
        for (int i = 0; i < u->nsf; i++) { char lb[24]; snprintf(lb, sizeof lb, "Step %d", u->sf[i]); fx += button(u, cv, fx, yy, lb, false, H_STFAIL, u->sf[i]) + 8; }
        yy += (u->touch ? 44 : 28) + 8;
    }
    if (u->st_final[0]) { char fa[240]; snprintf(fa, sizeof fa, "Final answer: %s", u->st_final); tx_fit(cv, x, yy + cv->ascent, w, fa, AA_FONT_UI, u->th.text); yy += cv->line + 8; }
    double rh = u->touch ? 44 : cv->line + 8;
    for (int i = 0; i < u->nst; i++, yy += rh) {
        bool open = u->st[i].index == u->st_open;
        if (open) cv->fill(cv->ctx, x, yy, w, rh, 6, u->th.raised);
        char tests[64] = ""; if (u->st[i].tp >= 0) snprintf(tests, sizeof tests, "  · tests: %ld passed, %ld failed", u->st[i].tp, u->st[i].tf);
        char row[300]; snprintf(row, sizeof row, "%4d  %s %-6s  %s%s", u->st[i].index, u->st[i].ok ? " " : "✕", u->st[i].op, u->st[i].detail, tests); /* ✕ as well as colour */
        tx_fit(cv, x + 8, yy + (rh - cv->line) / 2 + cv->ascent, w - 16, row, AA_FONT_MONO, u->st[i].ok ? u->th.text : u->th.red);
        hit(u, x, yy, w, rh, H_STEP, u->st[i].index);
    }
    if (u->st_out && yy + 8 < y + h) {
        yy += 8; cv->seg(cv->ctx, x, yy, x + w, yy, 1, u->th.border); yy += 8;
        wrap(cv, x, yy, w, u->st_out, strlen(u->st_out), AA_FONT_MONO, u->th.text, true);
    }
    cv->unclip(cv->ctx);
}
/* F059 syntax colours for diff lines, by file extension. A line's start state carries a block comment
 * or a multi-line string over from the line before (old and new sides kept apart).
 * shortcut: a hunk starts in the normal state, so one that opens inside a comment begun above it is coloured as code until the comment ends; heredocs are not tracked. */
enum { LG_NONE, LG_C, LG_PY, LG_SH };
enum { LS_CODE, LS_BLOCK, LS_TRI2, LS_TRI1, LS_TICK }; /* inside: nothing, a block comment, a triple-quoted string (double or single), a `template` */
static int diff_lang(const char *path) {
    const char *d = strrchr(path, '.'); if (!d || strchr(d, '/')) return LG_NONE; d++;
    static const char *const cl[] = { "c", "h", "cc", "cpp", "hpp", "m", "js", "jsx", "ts", "tsx", "go", "rs", "java", "kt", "swift", "cs", "zig", NULL };
    for (int i = 0; cl[i]; i++) if (!strcmp(d, cl[i])) return LG_C;
    if (!strcmp(d, "py") || !strcmp(d, "rb")) return LG_PY;
    if (!strcmp(d, "sh") || !strcmp(d, "bash") || !strcmp(d, "zsh") || !strcmp(d, "yml") || !strcmp(d, "yaml") || !strcmp(d, "toml")) return LG_SH;
    return LG_NONE;
}
static bool is_kw(int lg, const char *w, size_t n) {
    static const char *const kc[] = { "if", "else", "for", "while", "do", "return", "switch", "case", "default", "break", "continue", "struct", "enum", "union", "typedef", "static", "const", "void", "int", "char", "bool", "double", "float", "long", "unsigned", "sizeof", "true", "false", "NULL", "null", "nil", "fn", "func", "let", "var", "mut", "pub", "use", "impl", "match", "import", "export", "from", "class", "function", "new", "this", "self", "async", "await", "try", "catch", "throw", "package", "interface", "type", "goto", "extern", "inline", "undefined", NULL };
    static const char *const kp[] = { "def", "class", "return", "if", "elif", "else", "for", "while", "in", "not", "and", "or", "import", "from", "as", "with", "try", "except", "finally", "raise", "None", "True", "False", "lambda", "yield", "pass", "end", "do", "self", NULL };
    static const char *const ks[] = { "if", "then", "else", "elif", "fi", "for", "in", "do", "done", "case", "esac", "function", "return", "export", "local", "true", "false", NULL };
    const char *const *k = lg == LG_C ? kc : lg == LG_PY ? kp : ks;
    for (; *k; k++) if (strlen(*k) == n && !strncmp(*k, w, n)) return true;
    return false;
}
/* where a state that started before p ends: the first byte after its closer, or NULL when it runs past the line */
static const char *ls_close(const char *p, int st) {
    if (st == LS_TICK) { const char *e = p; while (*e && *e != '`') e += (*e == '\\' && e[1]) ? 2 : 1; return *e ? e + 1 : NULL; }
    const char *e = st == LS_BLOCK ? strstr(p, "*/") : st == LS_TRI2 ? strstr(p, "\"\"\"") : strstr(p, "'''");
    return e ? e + (st == LS_BLOCK ? 2 : 3) : NULL;
}
/* the comment or string token at p in the normal state: its end (and *open, the state the line continues in when it
 * does not close here), or NULL when p starts neither */
static const char *ls_token(const char *p, int lg, int *open) {
    *open = LS_CODE;
    if (lg == LG_C && p[0] == '/' && p[1] == '/') return p + strlen(p);
    if (lg == LG_C && p[0] == '/' && p[1] == '*') { const char *e = ls_close(p + 2, LS_BLOCK); if (!e) { *open = LS_BLOCK; return p + strlen(p); } return e; }
    if (lg != LG_C && p[0] == '#') return p + strlen(p);
    if (lg == LG_PY && (p[0] == '"' || p[0] == '\'') && p[1] == p[0] && p[2] == p[0]) { int t = p[0] == '"' ? LS_TRI2 : LS_TRI1; const char *e = ls_close(p + 3, t); if (!e) { *open = t; return p + strlen(p); } return e; }
    if (lg == LG_C && p[0] == '`') { const char *e = ls_close(p + 1, LS_TICK); if (!e) { *open = LS_TICK; return p + strlen(p); } return e; }
    if (*p == '"' || *p == '\'' || *p == '`') { char e = *p; const char *q = p + 1; while (*q && *q != e) q += (*q == '\\' && q[1]) ? 2 : 1; return *q ? q + 1 : q; }
    return NULL;
}
/* the state after a line (without its +/- marker) that started in st */
static int lex_state(const char *s, int lg, int st) {
    const char *p = s;
    if (st != LS_CODE) { p = ls_close(p, st); if (!p) return st; }
    while (*p) { int open; const char *e = ls_token(p, lg, &open); if (!e) { p++; continue; } if (open) return open; p = e; }
    return LS_CODE;
}
static aa_rgba mix(aa_rgba a, aa_rgba b, double t) { return (aa_rgba){ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t }; }
/* draws one diff line: + and - rows get a tinted background and a coloured marker; the code is coloured by token */
static void hl_line(aa_ui *u, aa_canvas *cv, double x, double y, double maxw, const char *s, int lg, int st) {
    char m = s[0]; bool add = m == '+', del = m == '-';
    if (add || del) { aa_rgba t = add ? u->th.green : u->th.red; t.a = 0.14; cv->fill(cv->ctx, x - 4, y, maxw + 4, cv->line, 0, t); }
    double bx = y + cv->ascent, px = x, lim = x + maxw;
    char mk[2] = { m ? m : ' ', 0 }; px += tx(cv, px, bx, mk, AA_FONT_MONO, add ? u->th.green : del ? u->th.red : u->th.muted);
    aa_rgba base = add || del ? u->th.text : u->th.muted, kw = u->th.accent, str = mix(u->th.text, u->th.green, 0.55), num = mix(u->th.text, u->th.accent, 0.5), com = u->th.muted;
    const char *p = m ? s + 1 : s;
    bool first = st != LS_CODE; /* the rest of a comment or string from the line before */
    while (*p && px < lim) {
        const char *q = p, *t; aa_rgba c = base; int open;
        if (first) { first = false; q = ls_close(p, st); if (!q) q = p + strlen(p); c = st == LS_BLOCK ? com : str; }
        else if ((t = ls_token(p, lg, &open)) != NULL) { q = t; c = (p[0] == '/' || p[0] == '#') ? com : str; }
        else if (isdigit((unsigned char)*p)) { while (isalnum((unsigned char)*q) || *q == '.' || *q == '_') q++; c = num; }
        else if (isalpha((unsigned char)*p) || *p == '_') { while (isalnum((unsigned char)*q) || *q == '_') q++; if (is_kw(lg, p, (size_t)(q - p))) c = kw; }
        else { while (*q && !isalnum((unsigned char)*q) && *q != '_' && *q != '"' && *q != '\'' && *q != '`' && *q != '#' && !(q[0] == '/' && (q[1] == '/' || q[1] == '*'))) q++; if (q == p) q++; }
        if (q == p) q++;
        size_t n = (size_t)(q - p); double wd = cv->measure(cv->ctx, p, n, AA_FONT_MONO);
        if (px + wd > lim) { char t2[400]; snprintf(t2, sizeof t2, "%.*s", (int)(n < 399 ? n : 399), p); tx_fit(cv, px, bx, lim - px, t2, AA_FONT_MONO, c); break; }
        px += cv->text(cv->ctx, px, bx, p, n, AA_FONT_MONO, c);
        p = q;
    }
}
/* F059 split rows: old on the left, new on the right; a run of deletions is paired row by row with the
 * additions that follow it, context lines appear on both sides, @@ headers span the width */
static double split_hunk(aa_ui *u, aa_canvas *cv, double x, double yy, double w, double bottom, const char *t, int lg) {
    enum { MAXL = 400 }; const char *ls[MAXL]; size_t ln[MAXL]; int n = 0;
    for (const char *l = t; *l && n < MAXL;) { const char *e = strchr(l, '\n'); ls[n] = l; ln[n] = e ? (size_t)(e - l) : strlen(l); n++; l += ln[n - 1] + (e ? 1 : 0); }
    double half = (w - 12) / 2, rx = x + half + 12;
    char a[400], b[400]; int so = LS_CODE, sn = LS_CODE; /* old and new sides carry their own state */
    for (int i = 0; i < n && yy < bottom;) {
        char c = ls[i][0];
        if (c == '-' || c == '+') {
            int d0 = i; while (i < n && ls[i][0] == '-') i++;
            int a0 = i; while (i < n && ls[i][0] == '+') i++;
            int nd = a0 - d0, na = i - a0, rows = nd > na ? nd : na;
            for (int r = 0; r < rows && yy < bottom; r++, yy += cv->line) {
                if (r < nd) { snprintf(a, sizeof a, "%.*s", (int)(ln[d0 + r] < 399 ? ln[d0 + r] : 399), ls[d0 + r]); if (lg) { hl_line(u, cv, x, yy, half, a, lg, so); so = lex_state(a + 1, lg, so); } else tx_fit(cv, x, yy + cv->ascent, half, a, AA_FONT_MONO, u->th.red); }
                if (r < na) { snprintf(b, sizeof b, "%.*s", (int)(ln[a0 + r] < 399 ? ln[a0 + r] : 399), ls[a0 + r]); if (lg) { hl_line(u, cv, rx, yy, half, b, lg, sn); sn = lex_state(b + 1, lg, sn); } else tx_fit(cv, rx, yy + cv->ascent, half, b, AA_FONT_MONO, u->th.green); }
                cv->seg(cv->ctx, x + half + 6, yy, x + half + 6, yy + cv->line, 1, u->th.border);
            }
            continue;
        }
        snprintf(a, sizeof a, "%.*s", (int)(ln[i] < 399 ? ln[i] : 399), ls[i]);
        if (c == '@') tx_fit(cv, x, yy + cv->ascent, w, a, AA_FONT_MONO, u->th.accent);
        else if (lg) { hl_line(u, cv, x, yy, half, a, lg, so); hl_line(u, cv, rx, yy, half, a, lg, sn); so = lex_state(a[0] ? a + 1 : a, lg, so); sn = lex_state(a[0] ? a + 1 : a, lg, sn);
               cv->seg(cv->ctx, x + half + 6, yy, x + half + 6, yy + cv->line, 1, u->th.border); }
        else { tx_fit(cv, x, yy + cv->ascent, half, a, AA_FONT_MONO, u->th.muted); tx_fit(cv, rx, yy + cv->ascent, half, a, AA_FONT_MONO, u->th.muted);
               cv->seg(cv->ctx, x + half + 6, yy, x + half + 6, yy + cv->line, 1, u->th.border); }
        yy += cv->line; i++;
    }
    return yy;
}
static bool hunk_collapsed(const aa_ui *u, const char *id) { for (int i = 0; i < u->nhkcol; i++) if (!strcmp(u->hk_col[i], id)) return true; return false; }
static void changes_panel(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->clip(cv->ctx, x, y, w, h);
    double yy = y, rh = u->touch ? 44 : 28;
    if (u->pv_diff) { /* review step */
        tx(cv, x, yy + cv->ascent, u->pv_empty ? "Nothing is staged." : "This commit will contain exactly:", AA_FONT_BOLD, u->th.text);
        double bw = ms(cv, "Back", AA_FONT_UI) + 24, cw = ms(cv, "Commit", AA_FONT_UI) + 24;
        button(u, cv, x + w - bw, yy, "Back", false, H_REVIEW, 1);
        if (!u->pv_empty) button(u, cv, x + w - bw - 8 - cw, yy, "Commit", true, H_COMMIT, 0);
        yy += rh + 12;
        static char clean[65536]; cpy_clean(clean, sizeof clean, u->pv_diff, true);
        wrap(cv, x, yy, w, clean, strlen(clean), AA_FONT_MONO, u->th.muted, true);
        cv->unclip(cv->ctx);
        return;
    }
    char hd[96]; snprintf(hd, sizeof hd, "%d changed file%s%s", u->nfiles, u->nfiles == 1 ? "" : "s", u->files_more ? " (first 64)" : "");
    tx(cv, x, yy + cv->ascent + 4, u->nfiles ? hd : "No changes.", AA_FONT_UI, u->th.muted);
    bool any_staged = false; for (int i = 0; i < u->nfiles; i++) any_staged |= u->files[i].staged;
    if (u->git_op[0]) any_staged = false; /* a commit here is the merge's own */
    { double ow = ms(cv, "Open in editor", AA_FONT_UI) + 24; /* the folder in the person's editor (editor.preferred) */
      button_ref(u, cv, x + w - ow - (any_staged ? ms(cv, "Review commit", AA_FONT_UI) + 32 : 0), yy, "Open in editor", false, H_OPENEXT, -1, ".", 0); }
    if (u->git_op[0]) { /* F063: a merge or rebase stopped here: resolve each file, then Continue (or Abort) */
        int nc = 0; for (int i = 0; i < u->nfiles; i++) nc += u->files[i].conflict;
        yy += rh + 8;
        char bn[120]; snprintf(bn, sizeof bn, "%s in progress · %d conflict%s", !strcmp(u->git_op, "merge") ? "Merge" : "Rebase", nc, nc == 1 ? "" : "s");
        tx(cv, x, yy + cv->ascent + 4, bn, AA_FONT_BOLD, nc ? u->th.red : u->th.text);
        bool armed = u->abort_armed && now_ms() - u->abort_armed < 5000;
        double aw = ms(cv, "Confirm abort", AA_FONT_UI) + 24, cw2 = ms(cv, "Continue", AA_FONT_UI) + 24;
        button(u, cv, x + w - aw, yy, armed ? "Confirm abort" : "Abort", armed, H_GCONT, 1);
        if (!nc) button(u, cv, x + w - aw - 8 - cw2, yy, "Continue", true, H_GCONT, 0);
        any_staged = false; /* a commit here is the merge's own */
    }
    if (any_staged) button(u, cv, x + w - ms(cv, "Review commit", AA_FONT_UI) - 24, yy, "Review commit", true, H_REVIEW, 0);
    yy += rh + 12;
    { /* F054 root test mode: the repository's main folder on this session's commit, under a lease */
        double ry = yy;
        const char *rl = u->root_lease == 1 ? "Testing in the root folder" : u->root_lease == 2 ? "The root folder is being tested by another session" : "Run this session's commit in the root folder";
        tx(cv, x, ry + cv->ascent + 4, rl, AA_FONT_UI, u->root_lease == 1 ? u->th.accent : u->th.muted);
        if (u->root_lease != 2) { const char *bl = u->root_lease == 1 ? "Release root" : "Test in root"; double bw2 = ms(cv, bl, AA_FONT_UI) + 24; button(u, cv, x + w - bw2, ry, bl, u->root_lease == 1, H_ROOT, u->root_lease);
            if (!u->root_lease) button(u, cv, x + w - bw2 - 8 - ms(cv, "Test with my changes", AA_FONT_UI) - 24, ry, "Test with my changes", false, H_ROOT, 3); } /* carry: the uncommitted changes too */
        yy = ry + rh + 12;
    }
    /* fixed columns: Unstage at the right edge, Stage left of it */
    double uw = ms(cv, "Unstage", AA_FONT_UI) + 24, sw = ms(cv, "Stage", AA_FONT_UI) + 24;
    for (int i = 0; i < u->nfiles && yy < y + h; i++) {
        const char *mark = u->files[i].conflict ? "!" : u->files[i].untracked ? "?" : u->files[i].staged && u->files[i].unstaged ? "±" : u->files[i].staged ? "+" : "~";
        tx(cv, x, yy + cv->ascent + 4, mark, AA_FONT_MONO, u->files[i].conflict ? u->th.red : u->files[i].staged ? u->th.green : u->th.muted);
        bool open = !strcmp(u->files[i].path, u->hk_path);
        tx_fit(cv, x + 20, yy + cv->ascent + 4, w - 20 - uw - sw - 24, u->files[i].path, AA_FONT_MONO, open ? u->th.accent : u->th.text);
        if (u->files[i].conflict) { /* bound to this file: the list can change between draw and click */
            static const char *const lab[3] = { "Take mine", "Take theirs", "Mark resolved" };
            double bx = x + w;
            { double opw = 0; for (int k = 0; k < 3; k++) opw += ms(cv, lab[k], AA_FONT_UI) + 30; /* edit it by hand, then Mark resolved */
              button_ref(u, cv, bx - opw - ms(cv, "Open", AA_FONT_UI) - 24, yy, "Open", false, H_OPENEXT, i, u->files[i].path, 0); }
            for (int k = 2; k >= 0; k--) { bx -= ms(cv, lab[k], AA_FONT_UI) + 24; button_ref(u, cv, bx, yy, lab[k], false, H_RESOLVE, i * 3 + k, u->files[i].path, 0); bx -= 6; }
            yy += rh + 4; continue;
        }
        if ((u->files[i].unstaged || u->files[i].staged) && !u->files[i].untracked) hit_ref(u, x, yy, w - uw - sw - 24, rh, H_FOPEN, i, "", 0); /* opens its hunks (unstaged ones first) */
        if (u->files[i].unstaged || u->files[i].untracked) button(u, cv, x + w - uw - 8 - sw, yy, "Stage", false, H_FSTAGE, i);
        if (u->files[i].staged) button(u, cv, x + w - uw, yy, "Unstage", false, H_FUNSTAGE, i);
        yy += rh + 4;
        bool both = open && u->files[i].staged && u->files[i].unstaged, wide = w >= 640;
        if (both || (open && u->nhk && wide)) { /* both kinds: switch between the two hunk lists; wide: unified or side by side */
            double bx = x + 20;
            if (both) bx += button(u, cv, bx, yy, u->hk_staged ? "Show unstaged hunks" : "Show staged hunks", false, H_HTOGGLE, i) + 8;
            if (wide) button(u, cv, bx, yy, u->dsplit ? "Unified" : "Side by side", u->dsplit, H_DSPLIT, 0);
            yy += (u->touch ? 44 : 28) + 6;
        }
        for (int k = 0; open && k < u->nhk && yy < y + h; k++) { /* the diff, one line per row: + green, - red, @@ accent */
            double hw = ms(cv, "Confirm discard", AA_FONT_UI) + 24;
            if (u->hk_staged) button_ref(u, cv, x + w - hw, yy, "Unstage hunk", false, H_HUNSTAGE, k, u->hk[k].id, 0);
            else {
                button_ref(u, cv, x + w - hw, yy, "Stage hunk", false, H_HSTAGE, k, u->hk[k].id, 0);
                bool armed = hunk_armed(u, k); /* destructive: a second click on the same hunk confirms */
                button_ref(u, cv, x + w - hw, yy + (u->touch ? 44 : 28) + 6, armed ? "Confirm discard" : "Discard", armed, H_HDISCARD, k, u->hk[k].id, 0);
            }
            { /* F059 collapse: the @@ header toggles; a collapsed hunk shows only its header */
                bool col = hunk_collapsed(u, u->hk[k].id);
                size_t hn = strcspn(u->hk[k].text, "\n"); char hd2[420];
                snprintf(hd2, sizeof hd2, "%s %.*s", col ? "▸" : "▾", (int)(hn < 399 ? hn : 399), u->hk[k].text);
                tx_fit(cv, x + 20, yy + cv->ascent, w - 40 - hw, hd2, AA_FONT_MONO, u->th.accent);
                hit_ref(u, x + 20, yy, w - 40 - hw, cv->line, H_HCOLLAPSE, k, u->hk[k].id, 0);
                yy += cv->line;
                if (col) { double rb = u->touch ? 44 : 28, need = (u->hk_staged ? rb : 2 * rb + 6) + 12 - cv->line; yy += need > 8 ? need : 8; continue; } /* room for the hunk's buttons */
            }
            const char *body = strchr(u->hk[k].text, '\n'); body = body ? body + 1 : "";
            if (u->dsplit && w >= 640) { yy = split_hunk(u, cv, x + 20, yy, w - 40 - hw, y + h, body, diff_lang(u->hk_path)) + 8; continue; }
            int so = LS_CODE, sn = LS_CODE; /* old and new sides carry their own state */
            for (const char *l = body; *l && yy < y + h;) {
                const char *e = strchr(l, '\n'); size_t n = e ? (size_t)(e - l) : strlen(l);
                char line[400]; snprintf(line, sizeof line, "%.*s", (int)(n < 399 ? n : 399), l);
                aa_rgba c = line[0] == '+' ? u->th.green : line[0] == '-' ? u->th.red : line[0] == '@' ? u->th.accent : u->th.muted;
                int lg = diff_lang(u->hk_path);
                if (lg && line[0] != '@' && line[0] != '\\') {
                    hl_line(u, cv, x + 20, yy, w - 40 - hw, line, lg, line[0] == '-' ? so : sn);
                    const char *code = line[0] ? line + 1 : line;
                    if (line[0] != '+') so = lex_state(code, lg, so);
                    if (line[0] != '-') sn = lex_state(code, lg, sn);
                }
                else tx_fit(cv, x + 20, yy + cv->ascent, w - 40 - hw, line, AA_FONT_MONO, c);
                yy += cv->line; l += n + (e ? 1 : 0);
            }
            yy += 8;
        }
        if (open && u->hk_more && yy < y + h) { tx(cv, x + 20, yy + cv->ascent, "More hunks than shown; stage the whole file or use git.", AA_FONT_UI, u->th.muted); yy += cv->line + 4; }
    }
    cv->unclip(cv->ctx);
}
static bool hunk_armed(const aa_ui *u, int k) {
    return k >= 0 && k < u->nhk && u->hk_confirm[0] && !strcmp(u->hk_confirm, u->hk[k].id) && !strcmp(u->hk_confirm_sid, u->sel) && !strcmp(u->hk_confirm_path, u->hk_path) && now_ms() - u->hk_confirm_at < 4000;
}
static void hunks_clear(aa_ui *u) { for (int i = 0; i < u->nhk; i++) free(u->hk[i].text); u->nhk = 0; u->hk_more = false; }
static void hunks_load(aa_ui *u) { /* the open file's unstaged hunks, ids from the host (each re-checked against the file when staged) */
    hunks_clear(u);
    if (!u->hk_path[0]) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"path\":"); jesc(&a, u->hk_path); aa_buf_puts(&a, u->hk_staged ? ",\"staged\":true}" : "}");
    aj *r = call(u, "git.hunks", a.p, false); aa_buf_free(&a);
    for (const aj *x = r && aj_get(r, "hunks") ? aj_get(r, "hunks")->child : NULL; x; x = x->next) {
        if (u->nhk >= 32) { u->hk_more = true; break; }
        cpy(u->hk[u->nhk].id, sizeof u->hk[0].id, aj_str(x, "hunk_id", ""));
        const char *t = aj_str(x, "text", ""); size_t n = strlen(t) < 16384 ? strlen(t) + 1 : 16384;
        u->hk[u->nhk].text = malloc(n); if (!u->hk[u->nhk].text) break;
        cpy_clean(u->hk[u->nhk].text, n, t, true); u->nhk++;
    }
    if (r && aj_bool(r, "truncated", false)) u->hk_more = true;
    aj_free(r);
}
static void git_file(aa_ui *u, const char *cmd, int i) {
    if (i < 0 || i >= u->nfiles) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"path\":"); jesc(&a, u->files[i].path); aa_buf_putc(&a, '}');
    aj_free(call(u, cmd, a.p, true)); aa_buf_free(&a);
    aa_ui_refresh(u);
}
static void review(aa_ui *u, bool open) {
    free(u->pv_diff); u->pv_diff = NULL; u->pv_id[0] = 0;
    if (!open) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_putc(&a, '}');
    aj *r = call(u, "git.commit_preview", a.p, true); aa_buf_free(&a);
    if (r && aj_bool(r, "ok", false)) {
        u->pv_diff = strdup(aj_str(r, "diff", "")); u->pv_empty = aj_bool(r, "empty", true);
        cpy(u->pv_id, sizeof u->pv_id, aj_str(r, "preview_id", ""));
    }
    aj_free(r);
}
static void commit(aa_ui *u) {
    if (!u->pv_id[0]) return;
    if (!u->in_len) { snprintf(u->status, sizeof u->status, "Write a commit message in the box first."); return; }
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel);
    aa_buf_puts(&a, ",\"preview_id\":"); jesc(&a, u->pv_id);
    aa_buf_puts(&a, ",\"message\":"); aa_json_escape(&a, u->input, u->in_len); aa_buf_putc(&a, '}');
    aj *r = call(u, "git.commit", a.p, true); aa_buf_free(&a);
    if (r && aj_bool(r, "ok", false)) { snprintf(u->status, sizeof u->status, "Committed %.12s.", aj_str(r, "commit", "")); u->in_len = u->caret = 0; u->input[0] = 0; review(u, false); }
    else review(u, true); /* staged changes moved: show the new preview */
    aj_free(r);
    aa_ui_refresh(u);
}
static void transcript(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->clip(cv->ctx, x, y, w, h);
    double yb = y + h + u->tr_scroll; /* draw bottom-up; only visible events are measured */
    int n = u->events ? (int)u->events->len : 0;
    for (int i = n - 1; i >= 0 && (yb > y || u->focus_seq >= 0); i--) {
        const aj *e = aj_at(u->events, (size_t)i);
        long long eseq = (long long)aj_num(e, "seq", -2);
        char buf[4200]; int font, tone;
        const char *t = ev_text(e, buf, sizeof buf, &font, &tone);
        if (!t || !*t) continue;
        static char clean[4200]; /* agent text is untrusted: no bidi overrides or control characters on screen */
        bool cut = cpy_clean(clean, sizeof clean, t, true); t = clean;
        size_t len = strlen(t);
        aa_rgba col = tone == 1 ? u->th.muted : tone == 2 ? u->th.accent : tone == 3 ? u->th.green : tone == 4 ? u->th.red : u->th.text;
        bool user = tone == 5; if (user) col = u->th.text;
        double iw = user ? w * 0.75 : w;
        double eh = wrap(cv, 0, 0, iw - (user ? 24 : 0), t, len, font, col, false) + (cut ? cv->line : 0);
        double top = yb - eh - (user ? 16 : 6);
        if (eseq == u->focus_seq) { /* jump: bring this turn into view on the next frame */
            if (top < y) { u->tr_scroll += (y - top) + 24; u->stale = true; }
            u->focus_seq = -1;
        }
        if (eseq == u->focus_hl && top < y + h && yb > y) cv->fill(cv->ctx, x - 12, top, 3, eh + (user ? 12 : 0), 1.5, u->th.accent);
        if (top < y + h && yb > y) {
            bool text = !strcmp(aj_str(e, "k", ""), "text"), near = hovered(u, H_TURN, i) || hovered(u, H_TEDIT, i) || hovered(u, H_TFORK, i) || hovered(u, H_TQUOTE, i);
            if (user) {
                double bx = x + w - iw;
                cv->fill(cv->ctx, bx, top, iw, eh + 12, 8, u->th.raised);
                wrap(cv, bx + 12, top + 6, iw - 24, t, len, font, col, true);
                { double ht = fmax(top, y), hb = fmin(top + eh + 12, y + h); if (hb > ht) hit(u, bx, ht, iw, hb - ht, H_TURN, i); } /* targets stay inside the transcript */
                if ((near || u->touch) && eseq > 0 && bx - x > 130 && top >= y && top + cv->line + 12 <= y + h) { /* F027: change this message (a fork with the new text) or start over from here */
                    double ex = bx - 8 - ms(cv, "Edit", AA_FONT_UI) - 24 - 6 - ms(cv, "Fork", AA_FONT_UI) - 24;
                    ex += button(u, cv, ex, top, "Edit", false, H_TEDIT, i) + 6; button(u, cv, ex, top, "Fork", false, H_TFORK, i);
                }
            } else {
                wrap(cv, x, top, iw, t, len, font, col, true);
                if (cut) tx(cv, x, top + eh - cv->line + cv->ascent, "… (longer output in the full transcript)", AA_FONT_UI, u->th.muted);
                if (text) { double ht = fmax(top, y), hb = fmin(top + eh, y + h); if (hb > ht) hit(u, x, ht, iw, hb - ht, H_TURN, i);
                            if (near && top >= y && top + cv->line + 12 <= y + h) button(u, cv, x + w - ms(cv, "Quote", AA_FONT_UI) - 24, top, "Quote", false, H_TQUOTE, i); }
            }
        }
        yb = top - 6;
    }
    if (u->focus_seq >= 0) { snprintf(u->status, sizeof u->status, "That turn is older than the part of the transcript loaded here; use Export for the full text."); u->focus_seq = -1; }
    if (!n) tx(cv, x, y + 16 + cv->ascent, "No messages yet.", AA_FONT_UI, u->th.muted);
    cv->unclip(cv->ctx);
}

static void workspace_main(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    sess_t *s = sel_sess(u);
    double pad = 24;
    if (!s) {
        const char *m = u->connected ? "Select a session, or press + to start one." : (u->status[0] ? u->status : "Connecting…");
        tx(cv, x + pad, y + pad + cv->ascent, m, AA_FONT_UI, u->th.muted);
        return;
    }
    double yy = y + 16;
    if (u->compact) { button(u, cv, x + 12, yy, "‹ Sessions", false, H_BACK, 0); yy += (u->touch ? 44 : 28) + 12; }
    bool stoppable = !strcmp(s->state, "running") || !strncmp(s->state, "waiting_", 8) || !strcmp(s->state, "queued") || !strcmp(s->state, "starting");
    bool agent_s = s->agent[0] && strcmp(s->kind, "terminal") && strcmp(s->kind, "shell") && strcmp(s->kind, "browser") && strcmp(s->kind, "note") && strcmp(s->kind, "workspace");
    bool as_term = agent_s && !strcmp(s->surface, "terminal"); /* F017: the conversation runs in the agent's own terminal */
    bool sfb = agent_s && (as_term || w >= 640); /* narrow panes keep room for the title; the palette has it too */
    double bl = x + w - pad - (stoppable ? 64 + 8 : 0) - (s->branch[0] ? 86 + 8 : 0) - 64 - (!strcmp(s->kind, "terminal") ? 8 + 86 : sfb ? 8 + 104 : 0); /* left edge of the header buttons */
    tx_fit(cv, x + pad, yy + cv->ascent, bl - x - pad - 12, s->title[0] ? s->title : s->id, AA_FONT_BOLD, u->th.text);
    if (stoppable) button(u, cv, x + w - pad - 64, yy - 6, "Stop", false, H_STOP, 0);
    if (s->branch[0]) button(u, cv, x + w - pad - (stoppable ? 64 + 8 : 0) - 86, yy - 6, u->changes ? "Transcript" : "Changes", u->changes, H_CHANGES, 0);
    button(u, cv, x + w - pad - (stoppable ? 64 + 8 : 0) - (s->branch[0] ? 86 + 8 : 0) - 64, yy - 6, u->steps_on ? "Chat" : "Steps", u->steps_on, H_STEPS, 0);
    if (!strcmp(s->kind, "terminal")) button(u, cv, x + w - pad - (stoppable ? 64 + 8 : 0) - (s->branch[0] ? 86 + 8 : 0) - 64 - 8 - 86, yy - 6, u->term_on ? "Chat" : "Terminal", u->term_on, H_TERM, 0);
    else if (sfb) button_ref(u, cv, x + w - pad - (stoppable ? 64 + 8 : 0) - (s->branch[0] ? 86 + 8 : 0) - 64 - 8 - 104, yy - 6, as_term ? "As chat" : "As terminal", as_term, H_SURFACE, 0, s->id, as_term);
    yy += cv->line + 2;
    char sub[700]; snprintf(sub, sizeof sub, "%s · %s · %s%s%s", s->agent, s->mode, state_label(s->state), s->cwd[0] ? " · " : "", s->cwd);
    tx_fit(cv, x + pad, yy + cv->ascent, u->touch ? bl - x - pad - 12 : w - 2 * pad, sub, AA_FONT_UI, u->th.muted); /* touch buttons are tall enough to reach this line */
    yy += cv->line + 12;
    if (s->moved[0] || s->migrating) { /* F096: it runs on another machine now (restart-based); this one is read-only */
        char mm[200]; snprintf(mm, sizeof mm, s->migrating ? "Moving between machines…" : "Running on %s since a move; here it is read-only.", s->moved);
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - 180, mm, AA_FONT_UI, u->th.text);
        if (!s->migrating) button_ref(u, cv, x + w - pad - 170, yy - 6, "Bring it back here", false, H_MOVEBACK, 0, s->id, 0);
        yy += (u->touch ? 44 : 28) + 8;
    }
    if (!strcmp(s->setup, "failed") || !strcmp(s->setup, "cancelled") || !strcmp(s->setup, "needs_person") || !strcmp(s->setup, "running")) { /* F052 */
        const char *m = !strcmp(s->setup, "running") ? "Project setup is running; messages wait for it." : !strcmp(s->setup, "needs_person") ? "Project setup did not run by itself here (it needs a person or auto mode)."
                      : !strcmp(s->setup, "failed") ? "Project setup failed; your task was kept, not sent." : "Project setup was stopped; your task was kept, not sent.";
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - 150, m, AA_FONT_UI, u->th.text);
        if (strcmp(s->setup, "running")) button_ref(u, cv, x + w - pad - 130, yy - 6, strcmp(s->setup, "needs_person") ? "Retry setup" : "Run setup", false, H_SETUPRETRY, 0, s->id, 0);
        yy += (u->touch ? 44 : 28) + 8;
    }
    if (u->here[0]) { tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad, u->here, AA_FONT_UI, u->th.muted); yy += cv->line + 8; }
    if (u->terms[0]) { /* F053: start every named script, in order, bound to the session drawn */
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - 110, u->terms, AA_FONT_UI, u->th.muted);
        button_ref(u, cv, x + w - pad - 90, yy - 6, "Start all", false, H_STARTALL, 0, s->id, 0);
        if (!u->remote) button_ref(u, cv, x + w - pad - 200, yy - 6, "Variables", false, H_ENV, 0, s->id, 0); /* phones read them; only the host computer changes them */
        yy += (u->touch ? 44 : 28) + 4;
    }
    if (u->env_on && !strcmp(u->env_sid, s->id)) { /* one line of NAME=value pairs; Return saves (the host checks names), Escape cancels */
        double bh = u->touch ? 44 : 28, fw = w - 2 * pad - 90;
        cv->fill(cv->ctx, x + pad, yy, fw, bh, 6, u->th.raised); cv->stroke(cv->ctx, x + pad + 0.5, yy + 0.5, fw - 1, bh - 1, 6, 1, u->th.accent);
        const char *v = u->env_buf[0] ? u->env_buf : "NAME=value NAME2=value";
        tx_fit(cv, x + pad + 10, yy + (bh - cv->line) / 2 + cv->ascent, fw - 20, v, AA_FONT_MONO, u->env_buf[0] ? u->th.text : u->th.muted);
        if (u->env_buf[0]) { double cx = x + pad + 10 + ms(cv, u->env_buf, AA_FONT_MONO); if (cx > x + pad + fw - 8) cx = x + pad + fw - 8; cv->fill(cv->ctx, cx, yy + 6, 1.5, bh - 12, 0, u->th.accent); }
        button_ref(u, cv, x + w - pad - 70, yy, "Save", true, H_ENV, 1, s->id, 0);
        yy += bh + 8;
    }
    for (int i = 0; i < u->nsrv; i++) { /* F053/F055: scripts and servers of this session */
        char lb[96]; cpy_clean(lb, sizeof lb, u->srv[i].label, true);
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - 200, lb, AA_FONT_UI, u->th.text);
        double bx = x + w - pad;
        if (u->srv[i].job[0]) { bx -= 64; button_ref(u, cv, bx, yy - 6, "Stop", false, H_SRVSTOP, i, u->srv[i].job, 0); }
        else { /* bound to the port drawn, not to a row that may have changed by the click */
            if (u->srv[i].claim) { bx -= 80; button_ref(u, cv, bx, yy - 6, "Release", false, H_SRVREL, i, "", u->srv[i].port); bx -= 8; }
            bx -= 64; button_ref(u, cv, bx, yy - 6, "Open", false, H_SRVOPEN, i, "", u->srv[i].port);
        }
        yy += (u->touch ? 44 : 28) + 4;
    }
    cv->seg(cv->ctx, x, yy, x + w, yy, 1, u->th.border);
    double ch = cv->line * 2 + 24;
    double bottom = y + h - 16 - ch;
    composer(u, cv, x + pad, bottom, w - 2 * pad, ch, u->pv_diff && !u->pv_empty ? "Commit message… (then press Commit above)" : !strcmp(s->state, "waiting_reply") ? "Type an answer…" : "Message the agent… (Return sends; while running it queues)");
    bottom -= 12;
    dec_t *d = dec_for(u, s->id);
    if (d) {
        bottom -= approval_panel(u, cv, x + pad, bottom, w - 2 * pad, d, (int)(d - u->ds)) + 12;
        if (strcmp(u->shown_dec, d->id) || u->shown_rev != d->rev) { cpy(u->shown_dec, sizeof u->shown_dec, d->id); u->shown_rev = d->rev; u->shown_since = now_ms(); }
        u->shown_drawn = true;
    }
    if (u->steps_on) steps_panel(u, cv, x + pad, yy + 8, w - 2 * pad, bottom - yy - 8);
    else if ((u->term_on && !strcmp(s->kind, "terminal")) || (as_term && !u->steps_on && !u->changes)) term_panel(u, cv, x + pad, yy + 8, w - 2 * pad, bottom - yy - 8);
    else if (u->changes && s->branch[0]) changes_panel(u, cv, x + pad, yy + 8, w - 2 * pad, bottom - yy - 8);
    else transcript(u, cv, x + pad, yy + 8, w - 2 * pad, bottom - yy - 8);
}

static void term_load(aa_ui *u) {
    u->tmrows = 0;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"cols\":120,\"rows\":40}");
    aj *r = call(u, "terminal.screen", a.p, false); aa_buf_free(&a);
    for (const aj *l = r && aj_get(r, "lines") ? aj_get(r, "lines")->child : NULL; l && u->tmrows < 48; l = l->next) cpy_shown(u->tm[u->tmrows++], sizeof u->tm[0], l->s ? l->s : "");
    while (u->tmrows && !u->tm[u->tmrows - 1][0]) u->tmrows--; /* trailing blank rows */
    const aj *cu = r ? aj_get(r, "cursor") : NULL; u->tm_cx = (int)aj_num(cu, "x", 0); u->tm_cy = (int)aj_num(cu, "y", 0);
    aj_free(r);
}
static void find_run(aa_ui *u) { /* the saved history, newest first */
    u->nfm = 0; u->fm_total = 0;
    if (!u->fq[0]) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"query\":"); jesc(&a, u->fq); aa_buf_puts(&a, ",\"newest_first\":true,\"max_results\":6}");
    aj *r = call(u, "terminal.search", a.p, false); aa_buf_free(&a);
    u->fm_total = (long long)aj_num(r, "total_matches", 0);
    for (const aj *m = r && aj_get(r, "matches") ? aj_get(r, "matches")->child : NULL; m && u->nfm < 6; m = m->next) {
        u->fm[u->nfm].line = (long long)aj_num(m, "line", 0); cpy_shown(u->fm[u->nfm].text, sizeof u->fm[0].text, aj_str(m, "text", "")); u->nfm++;
    }
    aj_free(r);
}
static void term_panel(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->clip(cv->ctx, x, y, w, h);
    double yy = y;
    if (u->find_on) {
        double fh = u->touch ? 44 : 30;
        cv->fill(cv->ctx, x, yy, w, fh, 6, u->th.raised); cv->stroke(cv->ctx, x + 0.5, yy + 0.5, w - 1, fh - 1, 6, 1, u->th.accent);
        char fl[200]; snprintf(fl, sizeof fl, "Find: %s", u->fq);
        tx_fit(cv, x + 10, yy + (fh - cv->line) / 2 + cv->ascent, w * 0.6, fl, AA_FONT_MONO, u->th.text);
        int on = 0; size_t ql = strlen(u->fq); for (int i = 0; ql && i < u->tmrows; i++) for (const char *p = strstr(u->tm[i], u->fq); p; p = strstr(p + ql, u->fq)) on++;
        char cnt[120]; if (u->fq[0]) snprintf(cnt, sizeof cnt, "%d on screen · %lld in history (Return)", on, u->fm_total); else snprintf(cnt, sizeof cnt, "Type to find · Esc closes");
        tx(cv, x + w - ms(cv, cnt, AA_FONT_UI) - 10, yy + (fh - cv->line) / 2 + cv->ascent, cnt, AA_FONT_UI, u->th.muted);
        yy += fh + 6;
        for (int i = 0; i < u->nfm; i++) { char ln[260]; snprintf(ln, sizeof ln, "line %lld: %s", u->fm[i].line, u->fm[i].text); tx_fit(cv, x + 10, yy + cv->ascent, w - 20, ln, AA_FONT_MONO, u->th.muted); yy += cv->line + 2; }
        if (u->nfm) yy += 6;
    }
    cv->fill(cv->ctx, x, yy, w, y + h - yy, 6, u->th.raised);
    yy += 8;
    if (!u->tmrows) tx(cv, x + 10, yy + cv->ascent, "No terminal output yet.", AA_FONT_UI, u->th.muted);
    size_t ql = strlen(u->fq);
    for (int i = 0; i < u->tmrows && yy + cv->line < y + h; i++) {
        if (u->find_on && ql) for (const char *p = strstr(u->tm[i], u->fq); p; p = strstr(p + ql, u->fq)) { /* highlight each match */
            char pre[256]; snprintf(pre, sizeof pre, "%.*s", (int)(p - u->tm[i]), u->tm[i]);
            double mx = x + 10 + ms(cv, pre, AA_FONT_MONO), mw = ms(cv, u->fq, AA_FONT_MONO);
            cv->fill(cv->ctx, mx - 1, yy, mw + 2, cv->line, 2, u->th.accent);
        }
        tx_fit(cv, x + 10, yy + cv->ascent, w - 20, u->tm[i], AA_FONT_MONO, u->th.text);
        yy += cv->line;
    }
    cv->unclip(cv->ctx);
}
static void auto_load(aa_ui *u) {
    u->nsch = u->nrt = u->nsrc = 0;
    aj *r = call(u, "schedule.list", "{}", false);
    for (const aj *x = r && aj_get(r, "schedules") ? aj_get(r, "schedules")->child : NULL; x && u->nsch < 16; x = x->next) {
        cpy(u->sch[u->nsch].id, sizeof u->sch[0].id, aj_str(x, "id", "")); cpy_shown(u->sch[u->nsch].name, sizeof u->sch[0].name, aj_str(x, "name", aj_str(x, "prompt", "")));
        cpy_shown(u->sch[u->nsch].desc, sizeof u->sch[0].desc, aj_str(x, "description", "")); cpy_shown(u->sch[u->nsch].next, sizeof u->sch[0].next, aj_str(x, "next_run_text", ""));
        const aj *rr = aj_get(x, "recent_runs"); const aj *lr = rr && rr->len ? aj_at(rr, rr->len - 1) : NULL;
        cpy_shown(u->sch[u->nsch].last, sizeof u->sch[0].last, lr ? aj_str(lr, "outcome", aj_str(lr, "state", "")) : "");
        u->sch[u->nsch].paused = aj_bool(x, "paused", false); u->nsch++;
    }
    aj_free(r);
    r = call(u, "routes.list", "{}", false);
    for (const aj *x = r && aj_get(r, "routes") ? aj_get(r, "routes")->child : NULL; x && u->nrt < 16; x = x->next) {
        cpy(u->rt[u->nrt].id, sizeof u->rt[0].id, aj_str(x, "id", "")); cpy_shown(u->rt[u->nrt].desc, sizeof u->rt[0].desc, aj_str(x, "description", "")); u->rt[u->nrt].on = aj_bool(x, "on", true); u->nrt++;
    }
    aj_free(r);
    r = call(u, "sources.list", "{}", false);
    for (const aj *x = r && aj_get(r, "sources") ? aj_get(r, "sources")->child : NULL; x && u->nsrc < 16; x = x->next) {
        cpy_shown(u->src[u->nsrc].name, sizeof u->src[0].name, aj_str(x, "name", "")); cpy_shown(u->src[u->nsrc].kind, sizeof u->src[0].kind, aj_str(x, "kind", ""));
        cpy_shown(u->src[u->nsrc].problem, sizeof u->src[0].problem, aj_str(x, "problem", "")); u->src[u->nsrc].working = aj_bool(x, "working", false); u->nsrc++;
    }
    aj_free(r);
}
static void auto_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    cv->clip(cv->ctx, x, y, w, h);
    double pad = 24, yy = y + 16, bh = u->touch ? 44 : 28;
    tx(cv, x + pad, yy + cv->ascent, "Schedules", AA_FONT_BOLD, u->th.text); yy += cv->line + 10;
    if (!u->nsch) { tx(cv, x + pad, yy + cv->ascent, "No schedules.", AA_FONT_UI, u->th.muted); yy += cv->line + 10; }
    for (int i = 0; i < u->nsch; i++) {
        double rw = ms(cv, "Run now", AA_FONT_UI) + 24, pw2 = ms(cv, "Resume", AA_FONT_UI) + 24;
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - rw - pw2 - 24, u->sch[i].name, AA_FONT_UI, u->th.text);
        button_ref(u, cv, x + w - pad - rw, yy - 4, "Run now", false, H_SCHRUN, i, u->sch[i].id, 0);
        button_ref(u, cv, x + w - pad - rw - 8 - pw2, yy - 4, u->sch[i].paused ? "Resume" : "Pause", false, H_SCHPAUSE, i, u->sch[i].id, u->sch[i].paused);
        yy += cv->line + 4;
        char sub[400]; snprintf(sub, sizeof sub, "%s%s%s%s%s", u->sch[i].paused ? "Paused · " : "", u->sch[i].desc, u->sch[i].next[0] && !u->sch[i].paused ? " · next " : "", u->sch[i].paused ? "" : u->sch[i].next, u->sch[i].last[0] ? " · last: " : "");
        if (u->sch[i].last[0]) { size_t L = strlen(sub); snprintf(sub + L, sizeof sub - L, "%s", u->sch[i].last); }
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - rw - pw2 - 24, sub, AA_FONT_UI, u->th.muted);
        yy += cv->line + bh / 2 + 8;
    }
    yy += 8; tx(cv, x + pad, yy + cv->ascent, "Routes", AA_FONT_BOLD, u->th.text); yy += cv->line + 10;
    if (!u->nrt) { tx(cv, x + pad, yy + cv->ascent, "No routes: events start no agents.", AA_FONT_UI, u->th.muted); yy += cv->line + 10; }
    for (int i = 0; i < u->nrt; i++) {
        double ow = ms(cv, "Off", AA_FONT_UI) + 24;
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - ow - 16, u->rt[i].desc, AA_FONT_UI, u->rt[i].on ? u->th.text : u->th.muted);
        button_ref(u, cv, x + w - pad - ow, yy - 4, u->rt[i].on ? "On" : "Off", u->rt[i].on, H_ROUTEON, i, u->rt[i].id, u->rt[i].on);
        yy += cv->line + bh / 2 + 8;
    }
    yy += 8; tx(cv, x + pad, yy + cv->ascent, "Sources", AA_FONT_BOLD, u->th.text); yy += cv->line + 10;
    if (!u->nsrc) { tx(cv, x + pad, yy + cv->ascent, "No sources connected.", AA_FONT_UI, u->th.muted); yy += cv->line + 10; }
    for (int i = 0; i < u->nsrc; i++) {
        char ln[400]; snprintf(ln, sizeof ln, "%s · %s · %s%s%s", u->src[i].name, u->src[i].kind, u->src[i].working ? "working" : "not working", u->src[i].problem[0] ? ": " : "", u->src[i].problem);
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad, ln, AA_FONT_UI, u->src[i].working ? u->th.text : u->th.red); yy += cv->line + 8;
    }
    cv->unclip(cv->ctx);
}
/* F009 Claude Code and Codex sessions kept on this computer (opt-in; the host scans nothing while off) */
static void disc_load(aa_ui *u) {
    u->ndisc = 0; u->disc_on = false;
    aj *r = call(u, "sessions.discover", "{\"limit\":24}", false);
    u->disc_on = r && aj_bool(r, "enabled", false);
    for (const aj *x = r && aj_get(r, "sessions") ? aj_get(r, "sessions")->child : NULL; x && u->ndisc < 24; x = x->next) {
        disc_t *d = &u->disc[u->ndisc++];
        cpy(d->agent, sizeof d->agent, aj_str(x, "agent", "")); cpy(d->id, sizeof d->id, aj_str(x, "native_id", ""));
        cpy_shown(d->title, sizeof d->title, aj_str(x, "title", "")); cpy_shown(d->cwd, sizeof d->cwd, aj_str(x, "cwd", ""));
        cpy(d->imported, sizeof d->imported, aj_str(x, "imported_as", "")); d->updated = (int64_t)aj_num(x, "updated", 0); d->busy = aj_bool(x, "busy", false);
    }
    aj_free(r);
}
static void ago(char *o, size_t n, int64_t ms) {
    long long s = ms > 0 ? (long long)time(NULL) - ms / 1000 : -1;
    if (s < 0) snprintf(o, n, "unknown time");
    else if (s < 90) snprintf(o, n, "just now");
    else if (s < 5400) snprintf(o, n, "%lld min ago", s / 60);
    else if (s < 129600) snprintf(o, n, "%lld h ago", s / 3600);
    else snprintf(o, n, "%lld days ago", s / 86400);
}
static void disc_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    cv->clip(cv->ctx, x, y, w, h);
    double pad = 24, yy = y + 16, bh = u->touch ? 44 : 28;
    tx(cv, x + pad, yy + cv->ascent, "Sessions on this computer", AA_FONT_BOLD, u->th.text); yy += cv->line + 10;
    if (!u->disc_on) {
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad, "aer ai reads Claude Code and Codex session files only after you turn this on.", AA_FONT_UI, u->th.muted); yy += cv->line + 10;
        button(u, cv, x + pad, yy, "Turn on", false, H_DISCON, 0);
        cv->unclip(cv->ctx); return;
    }
    if (!u->ndisc) tx(cv, x + pad, yy + cv->ascent, "No Claude Code or Codex sessions found.", AA_FONT_UI, u->th.muted);
    for (int i = 0; i < u->ndisc; i++) {
        const char *lab = u->disc[i].imported[0] ? "Open" : "Import";
        double bw = ms(cv, "Import", AA_FONT_UI) + 24;
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - bw - 16, u->disc[i].title[0] ? u->disc[i].title : u->disc[i].id, AA_FONT_UI, u->th.text);
        button_ref(u, cv, x + w - pad - bw, yy - 4, lab, false, H_DISCIMP, i, u->disc[i].id, 0);
        yy += cv->line + 4;
        char when[32], sub[400]; ago(when, sizeof when, u->disc[i].updated);
        snprintf(sub, sizeof sub, "%s · %s · %s%s", strcmp(u->disc[i].agent, "codex") ? "Claude Code" : "Codex", u->disc[i].cwd, when, u->disc[i].busy ? " · in use (opens read-only)" : "");
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad - bw - 16, sub, AA_FONT_UI, u->th.muted);
        yy += cv->line + bh / 2 + 8;
    }
    cv->unclip(cv->ctx);
}
static void settings_load(aa_ui *u) {
    u->nset = 0;
    aj *r = call(u, "settings.get", "{}", false);
    for (aj *x = r && aj_get(r, "settings") ? aj_get(r, "settings")->child : NULL; x && u->nset < 24; x = x->next) {
        set_t *e = &u->set[u->nset++];
        cpy_shown(e->key, sizeof e->key, aj_str(x, "key", "")); cpy_shown(e->value, sizeof e->value, aj_str(x, "value", ""));
        cpy(e->source, sizeof e->source, aj_str(x, "source", "")); cpy_shown(e->choices, sizeof e->choices, aj_str(x, "choices", ""));
        cpy_shown(e->desc, sizeof e->desc, aj_str(x, "description", "")); e->locked = aj_bool(x, "locked", false);
        e->user_ok = false; for (aj *l = aj_get(x, "settable_in") ? aj_get(x, "settable_in")->child : NULL; l; l = l->next) if (l->s && !strcmp(l->s, "user")) e->user_ok = true;
        const char *d = aj_str(x, "default", ""); e->boolean = !strcmp(d, "true") || !strcmp(d, "false");
    }
    aj_free(r);
}
/* F053: "A=1 B=two" -> {"A":"1","B":"two"}, sent with the request q already holding action and session_id */
/* shortcut: values cannot hold spaces in this one-line field; the CLI (project.script env) takes any text */
static void env_save(aa_ui *u, aa_buf *q) {
    aa_buf_puts(q, ",\"vars\":{"); int n = 0;
    for (const char *p = u->env_buf; *p; ) {
        while (*p == ' ') p++;
        size_t L = strcspn(p, " "); if (!L) break;
        const char *eq = memchr(p, '=', L);
        if (!eq || eq == p) { snprintf(u->status, sizeof u->status, "Write each variable as NAME=value, separated by spaces."); return; }
        if (n++) aa_buf_putc(q, ',');
        aa_json_escape(q, p, (size_t)(eq - p)); aa_buf_putc(q, ':'); aa_json_escape(q, eq + 1, L - (size_t)(eq - p) - 1);
        p += L;
    }
    aa_buf_puts(q, "}}");
    aj *r = call(u, "project.script", aa_buf_cstr(q), true);
    if (r && aj_bool(r, "ok", false)) { u->env_on = false; snprintf(u->status, sizeof u->status, n ? "Saved %d variable%s; this session's scripts get them from their next start." : "Variables cleared for this session.", n, n == 1 ? "" : "s"); }
    aj_free(r);
}
static void setting_put(aa_ui *u, int i, const char *val) { /* the person's own layer; the host checks the value */
    if (i < 0 || i >= u->nset) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"layer\":\"user\",\"key\":"); jesc(&a, u->set[i].key);
    if (val) { aa_buf_puts(&a, ",\"value\":"); jesc(&a, val); }
    aa_buf_putc(&a, '}');
    aj_free(call(u, val ? "settings.set" : "settings.revert", a.p, true)); aa_buf_free(&a);
    settings_load(u);
}
static void settings_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    cv->clip(cv->ctx, x, y, w, h);
    double pad = 24, yy = y + 16 - u->set_scroll, bh = u->touch ? 44 : 28;
    tx(cv, x + pad, yy + cv->ascent, "Settings", AA_FONT_BOLD, u->th.text); yy += cv->line + 16;
    for (int i = 0; i < u->nset; i++) {
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad, u->set[i].key, AA_FONT_MONO, u->th.text); yy += cv->line + 2;
        tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad, u->set[i].desc, AA_FONT_UI, u->th.muted); yy += cv->line + 6;
        char src[64]; snprintf(src, sizeof src, "from %s%s", u->set[i].source, u->set[i].locked ? " · locked by the organization" : "");
        double bx = x + pad;
        if (u->set[i].locked || !u->set[i].user_ok) { char v[200]; snprintf(v, sizeof v, "%s  ·  %s", u->set[i].value, u->set[i].locked ? "locked by the organization" : "set in a project or organization file"); tx_fit(cv, bx, yy + 6 + cv->ascent, w - 2 * pad, v, AA_FONT_UI, u->th.muted); }
        else if (u->set[i].boolean) bx += button(u, cv, bx, yy, !strcmp(u->set[i].value, "true") ? "On" : "Off", !strcmp(u->set[i].value, "true"), H_SETCHOICE, i * 16 + (strcmp(u->set[i].value, "true") ? 1 : 0)) + 8;
        else if (u->set[i].choices[0]) {
            int k = 0;
            for (const char *c = u->set[i].choices; *c && k < 16; k++) {
                size_t n = strcspn(c, "|"); char ch[48]; snprintf(ch, sizeof ch, "%.*s", (int)(n < 47 ? n : 47), c);
                double pw = ms(cv, ch, AA_FONT_UI) + 24;
                if (bx + pw > x + w - pad) { bx = x + pad; yy += bh + 6; }
                pill(u, cv, bx, yy, pw, bh, ch, !strcmp(ch, u->set[i].value), hovered(u, H_SETCHOICE, i * 16 + k), H_SETCHOICE, i * 16 + k); bx += pw + 6;
                c += n; if (*c == '|') c++;
            }
        } else { /* a number or text: click to type a new value; Return saves (the host checks it), Escape cancels */
            bool ed = u->set_edit == i; const char *v = ed ? u->set_buf : u->set[i].value;
            double fw = ms(cv, v, AA_FONT_MONO) + 24; if (fw < 120) fw = 120; if (fw > w / 2) fw = w / 2;
            cv->fill(cv->ctx, bx, yy, fw, bh, 6, u->th.raised); cv->stroke(cv->ctx, bx + 0.5, yy + 0.5, fw - 1, bh - 1, 6, 1, ed ? u->th.accent : u->th.border);
            tx_fit(cv, bx + 10, yy + (bh - cv->line) / 2 + cv->ascent, fw - 20, v, AA_FONT_MONO, u->th.text);
            if (ed) { double cx = bx + 10 + ms(cv, v, AA_FONT_MONO); if (cx > bx + fw - 8) cx = bx + fw - 8; cv->fill(cv->ctx, cx, yy + 6, 1.5, bh - 12, 0, u->th.accent); }
            hit(u, bx, yy, fw, bh, H_SETEDIT, i); bx += fw + 8;
            if (ed) bx += button(u, cv, bx, yy, "Save", true, H_SETEDIT, 1000 + i) + 8;
        }
        if (!u->set[i].locked && u->set[i].user_ok && !strcmp(u->set[i].source, "user")) bx += button(u, cv, bx, yy, "Reset", false, H_SETRESET, i) + 8;
        if (!u->set[i].locked && u->set[i].user_ok) tx(cv, bx + 4, yy + 6 + cv->ascent, src, AA_FONT_UI, u->th.muted);
        yy += bh + 18;
    }
    cv->unclip(cv->ctx);
}
static void inbox_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    double pad = 24, yy = y + h - 16;
    if (!u->nds) { tx(cv, x + pad, y + pad + cv->ascent, "Nothing needs you.", AA_FONT_UI, u->th.muted); return; }
    tx(cv, x + pad, y + 16 + cv->ascent, "Needs you", AA_FONT_UI, u->th.muted);
    /* stack cards from the top: approval_panel draws upward from a bottom edge */
    double top = y + 16 + cv->line + 12;
    for (int i = 0; i < u->nds; i++) {
        double probe = approval_panel(u, cv, -10000, 0, w - 2 * pad, &u->ds[i], i); /* measure (offscreen) */
        u->nhits -= u->ds[i].nchoices ? u->ds[i].nchoices : 2; if (u->nhits < 0) u->nhits = 0;
        char t[200]; snprintf(t, sizeof t, "%s", u->ds[i].title);
        tx_fit(cv, x + pad, top + cv->ascent, w - 2 * pad, t, AA_FONT_UI, u->th.muted);
        top += cv->line + 4;
        approval_panel(u, cv, x + pad, top + probe, w - 2 * pad, &u->ds[i], i);
        top += probe + 16;
        if (top > yy) break;
    }
}

static void models_load(aa_ui *u) { /* the selected agent's enabled models; 0 = the provider's default */
    u->nmod = 0; u->model_sel = 0; u->effort_sel = 0; u->models_for = u->ag_sel;
    if (u->ag_sel >= u->nag || !(u->agcap[u->ag_sel] & 1)) return;
    aa_buf a = {0}; aa_buf_puts(&a, "{\"agent\":"); jesc(&a, u->agents[u->ag_sel]); aa_buf_putc(&a, '}');
    aj *r = call(u, "models.list", a.p, false); aa_buf_free(&a);
    for (const aj *g = r && aj_get(r, "agents") ? aj_get(r, "agents")->child : NULL; g; g = g->next)
        for (const aj *m = aj_get(g, "models") ? aj_get(g, "models")->child : NULL; m && u->nmod < 16; m = m->next)
            if (aj_bool(m, "enabled", true) && !aj_bool(m, "removed", false)) cpy_shown(u->models[u->nmod++], sizeof u->models[0], aj_str(m, "id", ""));
    aj_free(r);
}
/* F052: what the scripts would run, shown exactly as the host would store and hash them */
static void scripts_review(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    tx(cv, x, y + cv->ascent, "Review setup scripts", AA_FONT_BOLD, u->th.text); y += cv->line + 4;
    char sub[700]; snprintf(sub, sizeof sub, "%s · from %s · these run in every new worktree of this project once you trust them", u->projects[u->proj_sel], u->sc_src[0] ? u->sc_src : "the project");
    tx_fit(cv, x, y + cv->ascent, w, sub, AA_FONT_UI, u->th.muted); y += cv->line + 12;
    double bh = h - 2 * cv->line - 40; if (bh < 3 * cv->line) bh = 3 * cv->line;
    cv->fill(cv->ctx, x, y, w, bh, 6, u->th.surface);
    cv->clip(cv->ctx, x, y, w, bh); double th = wrap(cv, x + 12, y + 10, w - 24, u->sc_body, strlen(u->sc_body), AA_FONT_MONO, u->th.text, true); cv->unclip(cv->ctx);
    u->sc_full = !u->sc_cut && th + 20 <= bh; /* trust only what was shown in full */
    y += bh + 12;
    double bx = x;
    if (u->sc_full) bx += button(u, cv, x, y, "Trust these scripts", true, H_STRUST, u->proj_sel) + 8;
    else { bx += tx(cv, x, y + 6 + cv->ascent, "Too long to show in full here: read the file and trust it with `aer-ai call project.trust`.", AA_FONT_UI, u->th.red) + 12; }
    button(u, cv, bx, y, "Not now", false, H_SCLOSE, 0);
}
static void new_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    double pad = 24, yy = y + 24;
    if (u->compact) { button(u, cv, x + 12, y + 12, "‹ Sessions", false, H_BACK, 0); yy += 44; }
    cv->fill(cv->ctx, x + pad, yy, 24, 2, 0, u->th.accent);
    yy += 10;
    tx(cv, x + pad, yy + cv->ascent, "New session", AA_FONT_BOLD, u->th.text); yy += cv->line + 4;
    tx(cv, x + pad, yy + cv->ascent, "Pick a project and an agent, then describe the task.", AA_FONT_UI, u->th.muted); yy += cv->line + 16;
    tx(cv, x + pad, yy + cv->ascent, "Project", AA_FONT_UI, u->th.muted); yy += cv->line + 6;
    double rh = u->touch ? 44 : cv->line + 12;
    if (!u->nproj) { tx(cv, x + pad, yy + cv->ascent, "No projects yet: run `aer-ai open <folder>` once.", AA_FONT_UI, u->th.muted); yy += rh; }
    for (int i = 0; i < u->nproj && i < 8; i++, yy += rh + 2) {
        bool cur = i == u->proj_sel;
        if (cur || hovered(u, H_PROJECT, i)) cv->fill(cv->ctx, x + pad, yy, w - 2 * pad, rh, 6, u->th.raised);
        if (cur) cv->fill(cv->ctx, x + pad, yy + 6, 3, rh - 12, 1.5, u->th.accent);
        tx_fit(cv, x + pad + 12, yy + (rh - cv->line) / 2 + cv->ascent, w - 2 * pad - 24, u->projects[i], AA_FONT_MONO, u->th.text);
        hit(u, x + pad, yy, w - 2 * pad, rh, H_PROJECT, i);
    }
    if (u->sc_open) { scripts_review(u, cv, x + pad, yy, w - 2 * pad, y + h - yy - pad); return; }
    yy += button(u, cv, x + pad, yy, u->path_mode ? "Type the folder's path below…" : "Add folder…", u->path_mode, H_ADDDIR, 0) > 0 ? cv->line + 20 : 0; /* F050: a folder on the host that is not a project yet */
    if (u->nproj && u->proj_sel < u->nproj && (u->proj_cfg[u->proj_sel] == 1 || u->proj_cfg[u->proj_sel] == 3)) { /* F052: scripts that will not run until a person trusts them */
        double tw = tx(cv, x + pad, yy + 6 + cv->ascent, u->proj_cfg[u->proj_sel] == 3 ? "This project has setup scripts that were never reviewed, so they will not run." : "This project's setup scripts changed or were never trusted, so they will not run.", AA_FONT_UI, u->th.muted);
        button(u, cv, x + pad + tw + 12, yy, "Review scripts", false, H_SREVIEW, u->proj_sel); yy += cv->line + 20;
    } else if (u->nproj && u->proj_sel < u->nproj && u->proj_cfg[u->proj_sel] == 2) { tx(cv, x + pad, yy + cv->ascent, "Trusted setup runs by itself in new worktrees.", AA_FONT_UI, u->th.muted); yy += cv->line + 10; }
    yy += 12;
    if (u->nproj > 1) { /* F050 linked folders: other projects this session may also read and change */
        tx(cv, x + pad, yy + cv->ascent, "Also give the agent access to", AA_FONT_UI, u->th.muted); yy += cv->line + 6;
        for (int i = 0; i < u->nproj && i < 8; i++, yy += rh + 2) { /* full paths: two folders can share a name */
            if (i == u->proj_sel) { yy -= rh + 2; continue; }
            bool on = (u->link_mask >> i) & 1;
            if (on || hovered(u, H_LINK, i)) cv->fill(cv->ctx, x + pad, yy, w - 2 * pad, rh, 6, u->th.raised);
            tx(cv, x + pad + 8, yy + (rh - cv->line) / 2 + cv->ascent, on ? "✓" : "+", AA_FONT_UI, on ? u->th.accent : u->th.muted);
            tx_fit(cv, x + pad + 28, yy + (rh - cv->line) / 2 + cv->ascent, w - 2 * pad - 40, u->projects[i], AA_FONT_MONO, on ? u->th.text : u->th.muted);
            hit(u, x + pad, yy, w - 2 * pad, rh, H_LINK, i);
        }
        yy += 12;
    }
    tx(cv, x + pad, yy + cv->ascent, "Agent", AA_FONT_UI, u->th.muted); yy += cv->line + 6;
    double bx = x + pad;
    if (!u->nag) { tx(cv, bx, yy + cv->ascent, "No agent is ready: `aer-ai doctor` shows how to fix that.", AA_FONT_UI, u->th.muted); }
    for (int i = 0; i < u->nag; i++) {
        double pw = ms(cv, u->agents[i], AA_FONT_UI) + 32; if (pw < 72) pw = 72;
        if (bx + pw > x + w - pad) { bx = x + pad; yy += 30; }
        pill(u, cv, bx, yy, pw, u->touch ? 36 : 24, u->agents[i], i == u->ag_sel, hovered(u, H_AGENT, i), H_AGENT, i);
        bx += pw + 3;
    }
    yy += (u->touch ? 36 : 24) + 16;
    if (u->models_for != u->ag_sel) models_load(u);
    if (u->ag_sel < u->nag && (u->agcap[u->ag_sel] & 1)) {
        tx(cv, x + pad, yy + cv->ascent, "Model", AA_FONT_UI, u->th.muted); yy += cv->line + 6; bx = x + pad;
        for (int i = 0; i <= u->nmod; i++) {
            const char *lab = i ? u->models[i - 1] : "Default";
            double pw = ms(cv, lab, AA_FONT_UI) + 32; if (pw < 72) pw = 72;
            if (bx + pw > x + w - pad) { bx = x + pad; yy += 30; }
            pill(u, cv, bx, yy, pw, u->touch ? 36 : 24, lab, i == u->model_sel, hovered(u, H_MODEL, i), H_MODEL, i); bx += pw + 3;
        }
        yy += (u->touch ? 36 : 24) + 16;
    }
    if (u->ag_sel < u->nag && (u->agcap[u->ag_sel] & 2)) {
        static const char *const ef[] = { "Default", "Low", "Medium", "High" };
        tx(cv, x + pad, yy + cv->ascent, "Reasoning effort", AA_FONT_UI, u->th.muted); yy += cv->line + 6; bx = x + pad;
        for (int i = 0; i < 4; i++) { double pw = ms(cv, ef[i], AA_FONT_UI) + 32; pill(u, cv, bx, yy, pw, u->touch ? 36 : 24, ef[i], i == u->effort_sel, hovered(u, H_EFFORT, i), H_EFFORT, i); bx += pw + 3; }
        yy += (u->touch ? 36 : 24) + 16;
    }
    tx(cv, x + pad, yy + cv->ascent, "Mode", AA_FONT_UI, u->th.muted); yy += cv->line + 6;
    static const char *const modes[] = { "Plan", "Ask first", "Auto", "Full access" };
    bx = x + pad;
    for (int i = 0; i < 4; i++) { double pw = ms(cv, modes[i], AA_FONT_UI) + 32; pill(u, cv, bx, yy, pw, u->touch ? 36 : 24, modes[i], i == u->mode_sel, hovered(u, H_MODE, i), H_MODE, i); bx += pw + 3; }
    yy += (u->touch ? 36 : 24) + 16;
    double ch = cv->line * 2 + 24;
    if (u->scope_ask) {
        size_t pa = 0, pn = 0; int n = u->nproj ? out_paths(u, u->projects[u->proj_sel], &pa, &pn) : 0;
        if (!n) u->scope_ask = 0;
        else {
            char m[400]; snprintf(m, sizeof m, "%d path%s in the task %s outside this project (%.*s). Give %s to the agent?", n, n == 1 ? "" : "s", n == 1 ? "is" : "are", (int)(pn > 120 ? 120 : pn), u->input + pa, n == 1 ? "it" : "them");
            tx_fit(cv, x + pad, yy + cv->ascent, w - 2 * pad, m, AA_FONT_UI, u->th.text); yy += cv->line + 8;
            double bx2 = x + pad; bx2 += button(u, cv, bx2, yy, "Keep and start", true, H_SCOPE, 0) + 6; button(u, cv, bx2, yy, "Remove them", false, H_SCOPE, 1);
            yy += (u->touch ? 44 : 28) + 10;
        }
    }
    composer(u, cv, x + pad, yy, w - 2 * pad, ch, u->path_mode ? "Folder on the host, e.g. /home/me/src/app (Return adds it, Esc cancels)" : "Describe the task… (Return starts the session)");
}

static void pair_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    double pad = 24, yy = y + 32, iw = w - 2 * pad;
    cv->fill(cv->ctx, x + pad, yy, 24, 2, 0, u->th.accent); yy += 10;
    tx(cv, x + pad, yy + cv->ascent, "Pair with your computer", AA_FONT_BOLD, u->th.text); yy += cv->line + 8;
    static const char *const steps =
        "1. On the computer, start the host for devices on its Tailscale address:\n"
        "   aer-ai host serve --listen 100.x.y.z:8765\n"
        "2. Then run: aer-ai devices pair\n"
        "3. Scan the QR code it shows with the camera, or type the address and the code below, e.g. 100.101.102.103:8765 ABCDE-FGHIJ\n\n"
        "Codes work once, for 10 minutes. The token stays on this device only; remove the device on the computer with aer-ai devices revoke.";
    yy += wrap(cv, x + pad, yy, iw, steps, strlen(steps), AA_FONT_UI, u->th.muted, true) + 16;
    composer(u, cv, x + pad, yy, iw, cv->line * 2 + 24, "Address and code");
    yy += cv->line * 2 + 36;
    if (u->status[0]) wrap(cv, x + pad, yy, iw, u->status, strlen(u->status), AA_FONT_UI, u->th.text, true);
}
static void do_pair(aa_ui *u) {
    u->input[u->in_len] = 0;
    char addr[160] = { 0 }, code[32] = { 0 };
    if (sscanf(u->input, " %159s %31s", addr, code) != 2) { snprintf(u->status, sizeof u->status, "Type the address, a space, then the code."); return; }
    char url[200]; snprintf(url, sizeof url, "%s%s", strncmp(addr, "http://", 7) ? "http://" : "", addr);
    char *tok = NULL;
    aer_ai_status s = aer_ai_pair(url, code, u->compact ? "phone" : "tablet", &tok);
    if (s != AER_AI_OK) {
        snprintf(u->status, sizeof u->status, s == AER_AI_E_DENIED ? "That code is wrong, used or expired. Make a new one with aer-ai devices pair." :
                 s == AER_AI_E_UNAVAILABLE ? "Too many wrong codes; wait a minute." : "Cannot reach %s.", url);
        aer_ai_free(tok); return;
    }
    cache_wipe(u); /* a new pairing starts with nothing from before */
    cpy(u->url, sizeof u->url, url); cpy(u->token, sizeof u->token, tok);
    if (u->on_paired) u->on_paired(u->pctx, u->url, u->token);
    memset(tok, 0, strlen(tok)); aer_ai_free(tok);
    memset(u->input, 0, sizeof u->input); u->in_len = u->caret = 0; /* the code is spent; do not keep it around */
    u->status[0] = 0; u->view = V_WORK;
    aa_ui_refresh(u);
}

static void canvas_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h);
static size_t cp_cols(const char *s, size_t n) { size_t c = 0; for (size_t i = 0; i < n; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) c++; return c; }
static size_t cp_skip(const char *s, size_t n, size_t cols) { size_t i = 0; while (i < n && cols) { i++; while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) i++; cols--; } return i; }
static bool ed_active(const aa_ui *u) { /* the focused pane is a Files pane with a file open: it has the keys */
    if (!u->ed_open || u->view != V_WORK || u->pal || u->ed_frame != (unsigned)u->frame) return false; /* only an editor on screen now, nothing over it */
    for (int i = 0; i < u->npn; i++) if (u->pn[i].id == u->lfocus) return !strcmp(u->pn[i].kind, "files") && !strcmp(u->pn[i].ref, u->ed_sid);
    return false;
}
static void ed_draw(aa_ui *u, aa_canvas *cv, double px, double py, double pw, double ph) {
    double y = py + 16; u->ed_frame = (unsigned)u->frame;
    char hd[600]; snprintf(hd, sizeof hd, "%s%s", u->ed_path, u->ed_dirty ? " · edited" : u->ed_ro ? " · read-only" : "");
    char hc[600]; cpy_clean(hc, sizeof hc, hd, true);
    double bx = px + 16; if (!u->ed_ro) bx += button(u, cv, bx, y - 6, "Save", u->ed_dirty, H_EDSAVE, 0) + 8;
    button(u, cv, bx, y - 6, "Close", false, H_EDCLOSE, 0);
    y += (u->touch ? 44 : 28) + 4;
    tx_fit(cv, px + 16, y + cv->ascent, pw - 32, hc, AA_FONT_BOLD, u->th.text); /* its own line: narrow panes keep the name */
    y += cv->line + 12;
    /* one line per row, cut at the pane edge (no wrapping, as in a code editor); the caret's line stays in view */
    const char *t = u->ed_text; size_t cl = 0; int nl = 0;
    for (size_t k = 0; k < u->ed_len; k++) if (t[k] == '\n') { nl++; if (k < u->ed_caret) cl++; }
    int fit = (int)((py + ph - y) / cv->line) - 1; if (fit < 1) fit = 1;
    int first = 0; if (nl + 1 > fit) { first = (int)cl - fit / 2; if (first < 0) first = 0; if (first > nl + 1 - fit) first = nl + 1 - fit; }
    if (first) { char ab[64]; snprintf(ab, sizeof ab, "… %d lines above", first); tx(cv, px + 16, y + cv->ascent, ab, AA_FONT_UI, u->th.muted); y += cv->line; fit--; }
    size_t off = 0; for (int k = 0; k < first; k++) { const char *e = memchr(t + off, '\n', u->ed_len - off); off = e ? (size_t)(e - t) + 1 : u->ed_len; }
    /* horizontal scroll by columns: the caret's column stays in view, every row shifts with it */
    /* shortcut: one column per code point (monospace); wide CJK and emoji drift right, upgrade with real glyph widths */
    double chw = cv->measure(cv->ctx, "M", 1, AA_FONT_MONO); if (chw < 1) chw = 7;
    size_t vis = (size_t)((pw - 40) / chw); if (vis < 4) vis = 4;
    { size_t ls = u->ed_caret; while (ls && t[ls - 1] != '\n') ls--; size_t cc = cp_cols(t + ls, u->ed_caret - ls);
      if (cc < u->ed_hcol) u->ed_hcol = cc > 4 ? cc - 4 : 0; else if (cc >= u->ed_hcol + vis) u->ed_hcol = cc - vis + 4; }
    size_t sa = 0, sb = 0; bool hs = ed_sel(u, &sa, &sb);
    for (int row = 0; row < fit && off <= u->ed_len; row++) {
        const char *e = memchr(t + off, '\n', u->ed_len - off); size_t L = e ? (size_t)(e - t) - off : u->ed_len - off;
        size_t sk = cp_skip(t + off, L, u->ed_hcol); /* bytes of this row left of the view */
        if (hs && sb >= off && sa <= off + L) { /* the selected part of this row, a little past its end when the newline is selected */
            size_t a0 = sa > off ? sa - off : 0, b0 = sb < off + L ? sb - off : L;
            double xa = (double)cp_cols(t + off, a0) - (double)u->ed_hcol, xb = (double)cp_cols(t + off, b0) - (double)u->ed_hcol + (sb > off + L ? 0.6 : 0);
            xa = fmax(xa, 0); xb = fmin(xb, (double)vis);
            if (xb > xa) cv->fill(cv->ctx, px + 16 + xa * chw, y, (xb - xa) * chw, cv->line, 0, u->th.selection);
        }
        char raw[2048], ln[2048]; size_t rl = L - sk; snprintf(raw, sizeof raw, "%.*s", (int)(rl < sizeof raw ? rl : sizeof raw - 1), t + off + sk);
        cpy_clean(ln, sizeof ln, raw, false); /* control and bidi characters are not drawn as themselves */
        tx_fit(cv, px + 16, y + cv->ascent, pw - 32, ln, AA_FONT_MONO, u->th.text);
        if (u->ed_hcol && L) tx(cv, px + 4, y + cv->ascent, "‹", AA_FONT_UI, u->th.muted); /* more to the left */
        if (!u->ed_ro && u->ed_caret >= off && u->ed_caret <= off + L) {
            double cx = (double)cp_cols(t + off, u->ed_caret - off) - (double)u->ed_hcol;
            cv->fill(cv->ctx, px + 16 + cx * chw, y, 2, cv->line, 0, u->th.accent);
        }
        y += cv->line;
        if (!e) break;
        off = (size_t)(e - t) + 1;
    }
}
static void ed_insert(aa_ui *u, const char *s, size_t n) { /* at the caret, over the selection; refused whole if it would not fit */
    size_t a, b; if (ed_sel(u, &a, &b) && u->ed_len - (b - a) + n < sizeof u->ed_text) ed_del_sel(u);
    if (u->ed_len + n >= sizeof u->ed_text || u->ed_caret > u->ed_len) return;
    memmove(u->ed_text + u->ed_caret + n, u->ed_text + u->ed_caret, u->ed_len - u->ed_caret + 1);
    memcpy(u->ed_text + u->ed_caret, s, n); u->ed_len += n; u->ed_caret += n; u->ed_dirty = true;
}
static void ed_open_file(aa_ui *u, const char *sid, const char *path) {
    aa_buf q = {0}; aa_buf_puts(&q, "{\"session_id\":"); jesc(&q, sid); aa_buf_puts(&q, ",\"path\":"); jesc(&q, path); aa_buf_puts(&q, ",\"limit\":65000}");
    aj *r = call(u, "files.read", aa_buf_cstr(&q), true); aa_buf_free(&q);
    if (!r || !aj_bool(r, "ok", false)) { aj_free(r); return; }
    cpy(u->ed_sid, sizeof u->ed_sid, sid); cpy(u->ed_path, sizeof u->ed_path, path); cpy(u->ed_ver, sizeof u->ed_ver, aj_str(r, "version", ""));
    const aj *t = aj_get(r, "text");
    u->ed_ro = !t || t->t != AJ_STR || !t->s || t->sn >= sizeof u->ed_text || !aj_bool(r, "eof", false) || (t->sn && memchr(t->s, 0, t->sn)); /* binary, not UTF-8 or too large: shown, never saved from here */
    if (t && !u->ed_ro) { memcpy(u->ed_text, t->s, t->sn); u->ed_len = t->sn; u->ed_text[u->ed_len] = 0; }
    else { snprintf(u->ed_text, sizeof u->ed_text, "%s", t ? "This file is too large to edit here." : "This file is not UTF-8 text; it is not edited here."); u->ed_len = strlen(u->ed_text); }
    u->ed_open = true; u->ed_dirty = false; u->ed_caret = 0; u->ed_anc = ED_NOSEL; u->ed_hcol = 0;
    aj_free(r);
}
static void ed_save(aa_ui *u) {
    if (!u->ed_open || u->ed_ro) return;
    aa_buf q = {0}; aa_buf_puts(&q, "{\"session_id\":"); jesc(&q, u->ed_sid); aa_buf_puts(&q, ",\"path\":"); jesc(&q, u->ed_path);
    aa_buf_puts(&q, ",\"text\":"); jesc(&q, u->ed_text); aa_buf_puts(&q, ",\"base_version\":"); jesc(&q, u->ed_ver); aa_buf_putc(&q, '}');
    aj *r = call(u, "files.write", aa_buf_cstr(&q), false); aa_buf_free(&q);
    if (r && aj_bool(r, "ok", false) && aj_bool(r, "written", false)) { cpy(u->ed_ver, sizeof u->ed_ver, aj_str(r, "version", "")); u->ed_dirty = false; snprintf(u->status, sizeof u->status, "Saved %s.", u->ed_path); }
    else if (r && (aj_bool(r, "ok", false) || !strcmp(aj_str(aj_get(r, "error"), "code", ""), "conflict"))) snprintf(u->status, sizeof u->status, "The file changed since you opened it; nothing was written. Close and open it again to see the new version.");
    else snprintf(u->status, sizeof u->status, "Not saved: %s", r ? aj_str(aj_get(r, "error"), "message", "the host refused") : "the host did not answer");
    aj_free(r);
}
/* F070 note editor: one row per block, drawn by type; a click edits a block, Return saves it over the
 * revision read (a stale one is kept as a competing version by the host, never lost); "/" in an empty block picks a type */
static const char *const NTYPES[][2] = { { "paragraph", "Text" }, { "heading_1", "Heading 1" }, { "heading_2", "Heading 2" }, { "heading_3", "Heading 3" },
    { "bulleted_item", "Bulleted list" }, { "numbered_item", "Numbered list" }, { "todo_item", "To-do" }, { "quote", "Quote" }, { "code_block", "Code" }, { "divider", "Divider" } };
#define N_NTYPES (int)(sizeof NTYPES / sizeof NTYPES[0])
static bool ne_active(const aa_ui *u) {
    if (u->ne_blk < 0 || u->ne_blk >= u->nnb || u->view != V_WORK || u->pal || u->ne_frame != (unsigned)u->frame) return false;
    for (int i = 0; i < u->npn; i++) if (u->pn[i].id == u->lfocus) return !strcmp(u->pn[i].kind, "note") && !strcmp(u->pn[i].ref, u->nt_id);
    return false;
}
static bool ntype_match(const aa_ui *u, int k) { /* "/head" matches Heading 1-3; "/" alone matches all */
    const char *q = u->ne_buf + 1; char lab[32]; size_t n = strlen(q);
    for (size_t i = 0; NTYPES[k][1][i] && i < sizeof lab - 1; i++) { lab[i] = (char)tolower((unsigned char)NTYPES[k][1][i]); lab[i + 1] = 0; }
    for (size_t i = 0; i < n; i++) if (tolower((unsigned char)q[i]) != lab[i]) return false;
    return true;
}
/* text with **bold** spans; returns the width drawn */
static double inline_tx(aa_canvas *cv, double x, double y, double maxw, const char *s, int font, aa_rgba c) {
    double x0 = x; bool bold = false; char seg[1024], shown[1024];
    while (*s && x - x0 < maxw) {
        const char *e = strstr(s, "**"); size_t n = e ? (size_t)(e - s) : strlen(s);
        snprintf(seg, sizeof seg, "%.*s", (int)(n < sizeof seg ? n : sizeof seg - 1), s); cpy_clean(shown, sizeof shown, seg, false);
        if (*shown) x += tx(cv, x, y, shown, bold && font == AA_FONT_UI ? AA_FONT_BOLD : font, c); /* the pane clips what runs past its edge */
        s += n; if (e) { s += 2; bold = !bold; }
    }
    return x - x0;
}
static void note_draw(aa_ui *u, aa_canvas *cv, double px, double py, double pw, double ph) {
    u->ne_frame = (unsigned)u->frame;
    double y = py + 16 + cv->ascent, x = px + 16, w = pw - 32; int num = 0;
    for (int i = 0; i < u->nnb && y < py + ph; i++) {
        const char *t = u->nb[i].type; bool ed = i == u->ne_blk;
        int font = !strncmp(t, "heading", 7) ? AA_FONT_BOLD : !strcmp(t, "code_block") ? AA_FONT_MONO : AA_FONT_UI;
        double rh = cv->line + (!strncmp(t, "heading", 7) ? 10 : 6), ix = x;
        num = !strcmp(t, "numbered_item") ? num + 1 : 0;
        if (ed) cv->fill(cv->ctx, x - 6, y - cv->ascent - 3, w + 12, rh, 4, u->th.raised);
        else if (hovered(u, H_NBLK, i)) cv->fill(cv->ctx, x - 6, y - cv->ascent - 3, w + 12, rh, 4, u->th.selection);
        if (!strcmp(t, "divider") && !ed) { cv->seg(cv->ctx, x, y - cv->ascent / 2, x + w, y - cv->ascent / 2, 1, u->th.border); hit(u, x - 6, y - cv->ascent - 3, w + 12, rh, H_NBLK, i); y += rh; continue; }
        if (!strcmp(t, "bulleted_item")) ix += tx(cv, ix, y, "•  ", AA_FONT_UI, u->th.muted);
        else if (!strcmp(t, "numbered_item")) { char nb[16]; snprintf(nb, sizeof nb, "%d.  ", num); ix += tx(cv, ix, y, nb, AA_FONT_UI, u->th.muted); }
        else if (!strcmp(t, "todo_item")) { double bx = ix; cv->stroke(cv->ctx, bx, y - cv->ascent + 1, 12, 12, 3, 1.2, u->th.muted); if (u->nb[i].checked) cv->fill(cv->ctx, bx + 3, y - cv->ascent + 4, 6, 6, 1, u->th.accent); hit(u, bx - 4, y - cv->ascent - 3, 20, rh, H_NCHECK, i); ix += 20; }
        else if (!strcmp(t, "quote")) { cv->fill(cv->ctx, ix, y - cv->ascent - 1, 2, cv->line, 0, u->th.border); ix += 12; }
        double tx0 = ix;
        if (ed) {
            char shown[1024]; cpy_clean(shown, sizeof shown, u->ne_buf, false);
            double cw = tx(cv, ix, y, shown, font, u->th.text);
            cv->fill(cv->ctx, ix + fmin(cw, x + w - ix - 2), y - cv->ascent, 2, cv->line, 0, u->th.accent);
        } else {
            aa_rgba c = !strcmp(t, "todo_item") && u->nb[i].checked ? u->th.muted : u->th.text;
            if (!u->nb[i].text[0]) tx(cv, ix, y, "Empty block", AA_FONT_UI, u->th.muted);
            else inline_tx(cv, ix, y, x + w - ix, u->nb[i].text, font, c);
        }
        hit(u, tx0 - 4, y - cv->ascent - 3, x + w - tx0 + 10, rh, H_NBLK, i);
        y += rh;
        if (ed && u->ne_buf[0] == '/') { /* the slash menu, under the block */
            for (int k = 0; k < N_NTYPES; k++) if (ntype_match(u, k)) {
                if (hovered(u, H_NTYPE, k)) cv->fill(cv->ctx, x + 14, y - cv->ascent - 3, 200, rh, 4, u->th.selection);
                tx(cv, x + 20, y, NTYPES[k][1], AA_FONT_UI, u->th.text); hit(u, x + 14, y - cv->ascent - 3, 200, rh, H_NTYPE, k); y += rh;
            }
        }
    }
    y += 4;
    if (hovered(u, H_NADD, 0)) cv->fill(cv->ctx, x - 6, y - cv->ascent - 3, 160, cv->line + 6, 4, u->th.selection);
    tx(cv, x, y, "+ Add a block", AA_FONT_UI, u->th.muted); hit(u, x - 6, y - cv->ascent - 3, 160, cv->line + 6, H_NADD, 0);
}
static void ne_save(aa_ui *u, const char *type) {
    if (u->ne_blk < 0 || u->ne_blk >= u->nnb || !u->ne_id[0]) return;
    if (!type && !u->ne_dirty) { u->ne_blk = -1; return; } /* unchanged: nothing to write */
    aa_buf q = {0}; aa_buf_puts(&q, "{\"note_id\":"); jesc(&q, u->nt_id); aa_buf_puts(&q, ",\"block_id\":"); jesc(&q, u->ne_id);
    if (type) { aa_buf_puts(&q, ",\"type\":"); jesc(&q, type); aa_buf_puts(&q, ",\"text\":\"\""); }
    else { aa_buf_puts(&q, ",\"text\":"); jesc(&q, u->ne_buf); }
    aa_buf_printf(&q, ",\"base_rev\":%d}", u->ne_rev);
    aj *r = call(u, "notes.update_block", aa_buf_cstr(&q), true); aa_buf_free(&q);
    bool ok = r && aj_bool(r, "ok", false);
    if (ok) for (const aj *bk = aj_get(aj_get(r, "note"), "blocks") ? aj_get(aj_get(r, "note"), "blocks")->child : NULL; bk; bk = bk->next) if (!strcmp(aj_str(bk, "id", ""), u->ne_id)) u->ne_rev = (int)aj_num(bk, "rev", u->ne_rev); /* our own save moves the base */
    aj_free(r); if (ok) u->ne_dirty = false;
    if (ok && type) { u->ne_buf[0] = 0; u->ne_len = 0; aa_ui_refresh(u); return; } /* keep editing the block, now of that type */
    if (ok) u->ne_blk = -1;
    aa_ui_refresh(u);
}
static void pane_content(aa_ui *u, aa_canvas *cv, int i, double px, double py, double pw, double ph) {
    if (!strcmp(u->pn[i].kind, "files") && u->ed_open && !strcmp(u->pn[i].ref, u->ed_sid)) { ed_draw(u, cv, px, py, pw, ph); return; }
    if (!strcmp(u->pn[i].kind, "note") && u->pn[i].id == u->lfocus && !strcmp(u->pn[i].ref, u->nt_id) && u->nnb) { /* F070: title, then editable blocks */
        double tw2 = tx(cv, px + 16, py + 16 + cv->ascent, "Note", AA_FONT_BOLD, u->th.muted);
        char tl[200]; size_t tn = strcspn(u->pn[i].body, "\n"); snprintf(tl, sizeof tl, "%.*s", (int)(tn < sizeof tl ? tn : sizeof tl - 1), u->pn[i].body); /* body is already cleaned */
        tx_fit(cv, px + 24 + tw2, py + 16 + cv->ascent, pw - 40 - tw2, tl, AA_FONT_BOLD, u->th.text);
        note_draw(u, cv, px, py + cv->line + 12, pw, ph - cv->line - 12); return;
    }
    static const char *const K[][2] = { { "terminal", "Terminal" }, { "note", "Note" }, { "diff", "Changes" }, { "files", "Files" }, { "preview", "Preview" }, { "browser", "Browser" } };
    const char *lab = u->pn[i].kind; for (size_t k = 0; k < sizeof K / sizeof K[0]; k++) if (!strcmp(K[k][0], lab)) lab = K[k][1];
    double tw = tx(cv, px + 16, py + 16 + cv->ascent, lab, AA_FONT_BOLD, u->th.text);
    const char *sub = u->pn[i].ref; for (int k = 0; k < u->nss; k++) if (!strcmp(u->ss[k].id, sub) && u->ss[k].title[0]) sub = u->ss[k].title; /* a session's title, not its id */
    if (strcmp(u->pn[i].kind, "note")) tx_fit(cv, px + 24 + tw, py + 16 + cv->ascent, pw - 40 - tw, sub, AA_FONT_UI, u->th.muted); /* a note's title leads its text */
    int font = !strcmp(u->pn[i].kind, "note") || !strcmp(u->pn[i].kind, "preview") || !strcmp(u->pn[i].kind, "browser") ? AA_FONT_UI : AA_FONT_MONO;
    if (!strcmp(u->pn[i].kind, "files")) { /* F072: each entry a row; a file opens to edit */
        const char *b = u->pn[i].body; double y = py + 24 + cv->line; int row = 0;
        while (*b && row < 64 && y < py + ph) {
            size_t L = strcspn(b, "\n"); char nm[512]; snprintf(nm, sizeof nm, "%.*s", (int)(L < sizeof nm ? L : sizeof nm - 1), b);
            bool dir = L && b[L - 1] == '/';
            if (hovered(u, H_FROW, i * 64 + row)) cv->fill(cv->ctx, px + 8, y - 2, pw - 16, cv->line + 4, 4, u->th.raised);
            tx_fit(cv, px + 16, y + cv->ascent, pw - 32, nm, AA_FONT_MONO, dir ? u->th.muted : u->th.text);
            hit(u, px + 8, y - 2, pw - 16, cv->line + 4, H_FROW, i * 64 + row); /* a file opens; a folder (or ../) is entered */
            y += cv->line + 4; row++; b += L; if (*b) b++;
        }
        return;
    }
    wrap(cv, px + 16, py + 24 + cv->line, pw - 32, u->pn[i].body, strlen(u->pn[i].body), font, u->th.text, true);
    (void)ph; /* the caller clips to the pane */
}
/* F011: every pane at the rectangle the host's layout gave; the focused one is the full workspace, the others a summary to click into */
static void panes_draw(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg); u->pa_x = x; u->pa_y = y; u->pa_w = w; u->pa_h = h;
    for (int i = 0; i < u->npn; i++) {
        double px = x + w * u->pn[i].x / 1000.0, py = y + h * u->pn[i].y / 1000.0, pw = w * u->pn[i].w / 1000.0, ph = h * u->pn[i].h / 1000.0;
        bool foc = u->pn[i].id == u->lfocus;
        if (u->ttab_moved && u->tdrop == i) cv->fill(cv->ctx, px, py, pw, ph, 0, u->th.selection); /* where the held tab would go */
        if (u->pn[i].nit > 1) { /* F011 tabs: the pane's stack, the active one in front */
            double th = cv->line + 12, tw = fmin(180, pw / u->pn[i].nit);
            cv->fill(cv->ctx, px, py, pw, th, 0, u->th.surface);
            for (int k = 0; k < u->pn[i].nit; k++) {
                const sess_t *ts = NULL; for (int q = 0; q < u->nss; q++) if (!strcmp(u->ss[q].id, u->pn[i].ir[k])) ts = &u->ss[q];
                char lab[240]; if (!strcmp(u->pn[i].ik[k], "chat") && ts) cpy(lab, sizeof lab, ts->title[0] ? ts->title : ts->id); else snprintf(lab, sizeof lab, "%s · %s", u->pn[i].ik[k], u->pn[i].ir[k]);
                bool on = k == u->pn[i].act, hv = hovered(u, H_PTAB, i * 8 + k);
                if (on || hv) cv->fill(cv->ctx, px + k * tw, py, tw, th, 0, on ? u->th.raised : u->th.selection);
                tx_fit(cv, px + k * tw + 10, py + 6 + cv->ascent, tw - 20, lab, AA_FONT_UI, on ? u->th.text : u->th.muted);
                if (on) cv->fill(cv->ctx, px + k * tw, py + th - 2, tw, 2, 0, u->th.accent);
                hit(u, px + k * tw, py, tw, th, H_PTAB, i * 8 + k);
            }
            py += th; ph -= th;
        }
        if (foc) {
            cv->clip(cv->ctx, px, py, pw, ph);
            if (!strcmp(u->pn[i].kind, "chat")) workspace_main(u, cv, px, py, pw, ph);
            else pane_content(u, cv, i, px, py, pw, ph);
            cv->unclip(cv->ctx);
        } else {
            cv->fill(cv->ctx, px, py, pw, ph, 0, hovered(u, H_PANE, i) ? u->th.raised : u->th.surface);
            const sess_t *ps = NULL; for (int k = 0; k < u->nss && !strcmp(u->pn[i].kind, "chat"); k++) if (!strcmp(u->ss[k].id, u->pn[i].ref)) ps = &u->ss[k]; /* a files or diff pane names a session too */
            cv->clip(cv->ctx, px, py, pw, ph);
            if (ps) { glyph(u, cv, px + 20, py + 16 + cv->line / 2, ps->state); tx_fit(cv, px + 34, py + 16 + cv->ascent, pw - 48, ps->title[0] ? ps->title : ps->id, AA_FONT_UI, u->th.text); tx_fit(cv, px + 34, py + 16 + cv->line + cv->ascent, pw - 48, state_label(ps->state), AA_FONT_UI, u->th.muted); }
            else pane_content(u, cv, i, px, py, pw, ph);
            cv->unclip(cv->ctx);
            hit(u, px, py, pw, ph, H_PANE, i);
        }
        cv->stroke(cv->ctx, px + 0.5, py + 0.5, pw - 1, ph - 1, 0, foc ? 1.5 : 1, foc ? u->th.accent : u->th.border);
    }
}
static void draw_views(aa_ui *u, aa_canvas *cv, double w, double h) {
    u->nhits = 0; u->W = w; u->H = h; u->stale = false; u->shown_drawn = false; u->nmc = 0; /* the composer recomputes suggestions when it is drawn */
    cv->fill(cv->ctx, 0, 0, w, h, 0, u->th.bg);
    if (u->view == V_PAIR) { pair_view(u, cv, 0, 0, w, h); return; }
    double top = titlebar(u, cv, w);
    double bh = h - top;
    if (u->view == V_INBOX) { inbox_view(u, cv, 0, top, w, bh); return; }
    if (u->view == V_NEW) { new_view(u, cv, 0, top, w, bh); return; }
    if (u->view == V_CANVAS) { canvas_view(u, cv, 0, top, w, bh); return; }
    if (u->view == V_SETTINGS) { settings_view(u, cv, 0, top, w, bh); return; }
    if (u->view == V_AUTO) { auto_view(u, cv, 0, top, w, bh); return; }
    if (u->view == V_DISC) { disc_view(u, cv, 0, top, w, bh); return; }
    if (u->compact) {
        if (u->detail && sel_sess(u)) workspace_main(u, cv, 0, top, w, bh);
        else session_list(u, cv, 0, top, w, bh);
        return;
    }
    double lw = w < 720 ? 220 : 260;
    session_list(u, cv, 0, top, lw, bh);
    cv->seg(cv->ctx, lw + 0.5, top, lw + 0.5, h, 1, u->th.border);
    if (u->npn >= 2) panes_draw(u, cv, lw + 1, top, w - lw - 1, bh);
    else workspace_main(u, cv, lw + 1, top, w - lw - 1, bh);
}

/* F008 palette overlay: on top of everything, takes the clicks it covers */
static void palette_draw(aa_ui *u, aa_canvas *cv, double w, double h) {
    double pw = w - 48 < 640 ? w - 48 : 640, px = (w - pw) / 2, py = u->compact ? 56 : 80, rh = u->touch ? 44 : 30;
    double ph = 44 + (u->npr ? u->npr : 1) * rh + 12; if (py + ph > h - 16) ph = h - 16 - py;
    cv->fill(cv->ctx, 0, 0, w, h, 0, (aa_rgba){ 0, 0, 0, 0.35 });
    cv->fill(cv->ctx, px, py, pw, ph, 10, u->th.surface);
    cv->stroke(cv->ctx, px + 0.5, py + 0.5, pw - 1, ph - 1, 10, 1, u->th.border);
    hit(u, 0, 0, w, h, H_PALBG, 0);
    hit(u, px, py, pw, ph, H_PALBOX, 0);
    /* F040 a date picker for history: chips that set the since: word (typed since:/before: words work too) */
    static const char *const dl[4] = { "Any time", "Today", "7 days", "30 days" };
    static const char *const dw[4] = { "", "since:1d", "since:7d", "since:30d" };
    double cx = px + pw - 10;
    for (int k = 3; k >= 0; k--) {
        double cw = ms(cv, dl[k], AA_FONT_UI) + 16; cx -= cw;
        bool on = k ? strstr(u->pq, dw[k]) != NULL : !strstr(u->pq, "since:") && !strstr(u->pq, "before:");
        pill(u, cv, cx, py + 9, cw, 26, dl[k], on, hovered(u, H_PALDATE, k), H_PALDATE, k); cx -= 4;
    }
    double qw = cx - px - 24;
    if (u->pql) { char q[160]; snprintf(q, sizeof q, "%.*s", (int)u->pql, u->pq); tx_fit(cv, px + 16, py + 14 + cv->ascent, qw, q, AA_FONT_UI, u->th.text); }
    else tx_fit(cv, px + 16, py + 14 + cv->ascent, qw, "Search actions, sessions and history…", AA_FONT_UI, u->th.muted);
    cv->seg(cv->ctx, px, py + 44, px + pw, py + 44, 1, u->th.border);
    cv->clip(cv->ctx, px, py + 45, pw, ph - 46);
    double yy = py + 50;
    if (!u->npr) tx(cv, px + 16, yy + cv->ascent + 4, "Nothing matches.", AA_FONT_UI, u->th.muted);
    for (int i = 0; i < u->npr && yy < py + ph; i++, yy += rh) {
        bool cur = i == u->psel;
        if (cur) { cv->fill(cv->ctx, px + 6, yy, pw - 12, rh - 2, 6, u->th.raised); cv->fill(cv->ctx, px + 6, yy + 6, 3, rh - 14, 1.5, u->th.accent); }
        static const char *const kinds[] = { "Action", "Session", "Found", "Terminal", "Project", "Host" }; /* indexed by PK_* */
        double kw = ms(cv, "Session", AA_FONT_UI) + 16;
        tx(cv, px + 16, yy + (rh - cv->line) / 2 + cv->ascent, kinds[u->pr[i].kind], AA_FONT_UI, u->th.muted);
        char row[340]; snprintf(row, sizeof row, "%s%s%s", u->pr[i].label, u->pr[i].sub[0] ? "  ·  " : "", u->pr[i].sub);
        tx_fit(cv, px + 16 + kw, yy + (rh - cv->line) / 2 + cv->ascent, pw - 40 - kw, row, AA_FONT_UI, u->th.text);
        hit(u, px + 6, yy, pw - 12, rh - 2, H_PALROW, i);
    }
    cv->unclip(cv->ctx);
}
void aa_ui_draw(aa_ui *u, aa_canvas *cv, double w, double h) {
    u->frame++;
    draw_views(u, cv, w, h);
    if (u->nmc && u->view == V_WORK && !u->pal) { /* suggestions on top: an approval they may cover is not "shown" */
        mention_overlay(u, cv);
        u->shown_drawn = false; u->shown_dec[0] = 0;
    }
    if (u->pal && u->view != V_PAIR) {
        palette_draw(u, cv, w, h);
        /* an approval under the overlay was not seen: no keyboard approval, and its grace period
         * starts again when it is visible (shown_dec cleared -> shown_since reset on that frame) */
        u->shown_drawn = false; u->shown_dec[0] = 0;
    }
    if (u->shown_dec[0] == 0 || !u->shown_drawn) { /* covered or not drawn this frame: every approval's clock restarts when it is next seen */
        u->shown_dec[0] = 0;
        if (u->nmc || u->pal) for (int i = 0; i < u->nds; i++) u->ds[i].drawn_frame = 0;
    }
}

/* ---------- actions ---------- */
static dec_t *dec_by_id(aa_ui *u, const char *id) { for (int i = 0; i < u->nds; i++) if (!strcmp(u->ds[i].id, id)) return &u->ds[i]; return NULL; }
/* the decision a click or key refers to, only if it is still exactly what was drawn */
static dec_t *dec_checked(aa_ui *u, const char *id, int rev) {
    dec_t *d = u->stale ? NULL : dec_by_id(u, id);
    if (!d || d->rev != rev) { snprintf(u->status, sizeof u->status, "That request changed or was already answered; review it again."); return NULL; }
    return d;
}
static void resolve(aa_ui *u, dec_t *d, bool allow) {
    aa_buf a = {0};
    aa_buf_puts(&a, "{\"decision_id\":"); jesc(&a, d->id);
    aa_buf_printf(&a, ",\"allow\":%s,\"revision\":%d}", allow ? "true" : "false", d->rev);
    aj_free(call(u, "decision.resolve", a.p, true));
    aa_buf_free(&a);
    aa_ui_refresh(u);
}
static void answer(aa_ui *u, dec_t *d, const char *text) {
    aa_buf a = {0};
    aa_buf_puts(&a, "{\"decision_id\":"); jesc(&a, d->id); aa_buf_puts(&a, ",\"text\":"); jesc(&a, text); aa_buf_putc(&a, '}');
    aj_free(call(u, "question.answer", a.p, true));
    aa_buf_free(&a);
    aa_ui_refresh(u);
}
/* F003: absolute paths in the draft (word start, optional '@') that are not inside proj; the first one's span */
static int out_paths(const aa_ui *u, const char *proj, size_t *at, size_t *len) {
    size_t pl = strlen(proj); while (pl > 1 && proj[pl - 1] == '/') pl--;
    int n = 0;
    for (size_t i = 0; i < u->in_len; i++) {
        if (i && !isspace((unsigned char)u->input[i - 1])) continue;
        size_t b = i + (u->input[i] == '@'); if (b >= u->in_len || u->input[b] != '/') continue;
        size_t e = b; while (e < u->in_len && !isspace((unsigned char)u->input[e])) e++;
        if (e - b < 2) { i = e; continue; }
        bool in = e - b >= pl && !strncmp(u->input + b, proj, pl) && (e - b == pl || u->input[b + pl] == '/');
        for (size_t k = b; in && k + 2 < e; k++) if (!memcmp(u->input + k, "/..", 3)) in = false;
        if (!in) { if (!n) { *at = i; *len = e - i; } n++; }
        i = e;
    }
    return n;
}
static void go_session(aa_ui *u, const char *sid0);
static void submit(aa_ui *u) {
    if (!u->in_len) return;
    if (u->view == V_PAIR) { do_pair(u); return; }
    u->input[u->in_len] = 0;
    if (u->view == V_NEW && u->path_mode) { /* F050: register the typed folder, select it, give the task back */
        aa_buf q = {0}; aa_buf_puts(&q, "{\"path\":"); jesc(&q, u->input); aa_buf_putc(&q, '}');
        aj *r = call(u, "project.open", aa_buf_cstr(&q), true); aa_buf_free(&q); /* the host checks the folder exists */
        if (r && aj_bool(r, "ok", false)) {
            char path[512]; cpy(path, sizeof path, aj_str(r, "path", ""));
            u->path_mode = false; cpy(u->input, sizeof u->input, u->stash); u->in_len = u->caret = strlen(u->input);
            u->nproj = 0; aa_ui_refresh(u);
            int at = -1; for (int i = 0; i < u->nproj; i++) if (!strcmp(u->projects[i], path)) at = i;
            if (at < 0) { at = u->nproj < 32 ? u->nproj++ : 31; cpy(u->projects[at], sizeof u->projects[0], path); }
            u->proj_sel = at; u->scope_ask = 0; u->link_mask = 0;
            snprintf(u->status, sizeof u->status, "Added %s.", path);
        }
        aj_free(r); return;
    }
    aa_buf a = {0};
    if (u->view == V_NEW) {
        if (!u->nproj || !u->nag) { snprintf(u->status, sizeof u->status, "Pick a project and an agent first."); return; }
        size_t pa, pn; if (!u->scope_ask && out_paths(u, u->projects[u->proj_sel], &pa, &pn)) { u->scope_ask = 1; return; } /* asked before they go to the agent */
        u->scope_ask = 0;
        static const char *const modes[] = { "plan", "ask", "auto", "full" };
        aa_buf_puts(&a, "{\"cwd\":"); jesc(&a, u->projects[u->proj_sel]); aa_buf_puts(&a, ",\"agent\":"); jesc(&a, u->agents[u->ag_sel]);
        aa_buf_printf(&a, ",\"mode\":\"%s\"", modes[u->mode_sel]);
        if (u->model_sel > 0 && u->model_sel <= u->nmod) { aa_buf_puts(&a, ",\"model_id\":"); jesc(&a, u->models[u->model_sel - 1]); }
        if (u->effort_sel > 0) { static const char *const ef[] = { "", "low", "medium", "high" }; aa_buf_printf(&a, ",\"effort\":\"%s\"", ef[u->effort_sel]); }
        bool lf = false;
        for (int i = 0; i < u->nproj && i < 8; i++) if (i != u->proj_sel && (u->link_mask >> i) & 1) { aa_buf_puts(&a, lf ? "," : ",\"linked_folders\":["); jesc(&a, u->projects[i]); lf = true; }
        if (lf) aa_buf_putc(&a, ']');
        aa_buf_puts(&a, ",\"prompt\":"); jesc(&a, u->input); aa_buf_putc(&a, '}');
        aj *r = call(u, "session.open", a.p, true);
        if (r && aj_bool(r, "ok", false)) { cpy(u->sel, sizeof u->sel, aj_str(aj_get(r, "session"), "id", "")); u->in_len = u->caret = 0; u->link_mask = 0; draft_save(u); u->view = V_WORK; u->detail = true; }
        aj_free(r);
    } else {
        sess_t *s = sel_sess(u); if (!s) { aa_buf_free(&a); return; }
        if (u->redo_kind && !strcmp(u->redo_sid, s->id)) { /* F027: an edit or a fork makes a new session; the original stays as it was */
            aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, s->id);
            aa_buf_printf(&a, u->redo_kind == 1 ? ",\"turn_seq\":%lld,\"text\":" : ",\"before_seq\":%lld,\"prompt\":", u->redo_seq); jesc(&a, u->input); aa_buf_putc(&a, '}');
            aj *r = call(u, u->redo_kind == 1 ? "session.edit" : "session.fork", a.p, true);
            if (r && aj_bool(r, "ok", false)) { u->in_len = u->caret = 0; u->input[0] = 0; u->redo_kind = 0; go_session(u, aj_str(aj_get(r, "session"), "id", "")); snprintf(u->status, sizeof u->status, "Started a new session from the earlier message; the original is unchanged."); }
            aj_free(r); aa_buf_free(&a); return;
        }
        dec_t *d = dec_for(u, s->id);
        if (d && !strcmp(d->kind, "question")) { answer(u, d, u->input); u->in_len = u->caret = 0; aa_buf_free(&a); return; }
        aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, s->id); aa_buf_puts(&a, ",\"prompt\":"); jesc(&a, u->input); aa_buf_putc(&a, '}');
        bool mention = false; /* F024: "@agent" at a word start tags other agents; quoted lines ("> ...") do not, as on the host */
        for (const char *p = u->input; *p && !mention; p++) {
            if ((p == u->input || p[-1] == '\n') && *p == '>') { while (p[1] && p[1] != '\n') p++; continue; }
            if (p[0] == '@' && (p == u->input || p[-1] == ' ' || p[-1] == '\n' || p[-1] == '(')) mention = true;
        }
        if (mention) {
            aj *ra = call(u, "session.ask", a.p, true);
            bool asked = ra && aj_bool(ra, "ok", false), plain = !asked && ra && strstr(aj_str(aj_get(ra, "error"), "message", ""), "no agent is tagged");
            aj_free(ra);
            if (asked) { u->in_len = u->caret = 0; u->input[0] = 0; draft_save(u); aa_buf_free(&a); u->tr_scroll = 0; aa_ui_refresh(u); return; }
            if (!plain) { aa_buf_free(&a); return; } /* unknown agent: the message stays, the status line says why */
            u->status[0] = 0;
        }
        aj *r = call(u, "session.send", a.p, true);
        if (r && aj_bool(r, "ok", false)) { u->in_len = u->caret = 0; draft_save(u); } /* sent: the kept draft goes too */
        aj_free(r);
    }
    aa_buf_free(&a);
    u->tr_scroll = 0;
    aa_ui_refresh(u);
}
static size_t prev_cp(const char *s, size_t i);
/* ---------- F008 palette and shortcuts ---------- */
enum { PK_ACTION, PK_SESSION, PK_HIT, PK_TERM, PK_PROJECT, PK_HOST };
enum { A_NEW, A_INBOX, A_SESSIONS, A_CHANGES, A_BACK, A_STOP, A_RETRY, A_FORK, A_SETTINGS, A_MERGE, A_REBASE, A_AUTO, A_DISC, A_SURFACE, A__N };
static const char *const ACTIONS[A__N] = { "New session", "Inbox", "Sessions", "Show changes / transcript", "Back to the previous session", "Stop this session", "Retry the last message", "Fork this session with the composer text", "Settings", "Merge the branch named in the composer into this session", "Rebase this session onto the branch named in the composer", "Automations", "Claude Code and Codex sessions on this computer", "Show this conversation as terminal / chat" };
static const char *const BIND_ACTIONS[] = { "palette", "new", "inbox", "changes", NULL };
static const char *const BIND_DEFAULT[] = { "k", "n", "i", "g", NULL };
static const char *const RESERVED[] = { "q", "w", "v", "c", "x", "a", "z", NULL }; /* the platform's own Cmd/Ctrl keys */
static bool ci_has(const char *hay, const char *n, size_t nl) {
    if (!nl) return true;
    for (const char *p = hay; *p; p++) { size_t i = 0; while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)n[i])) i++; if (i == nl) return true; }
    return false;
}
static void pal_add(aa_ui *u, int kind, int idx, const char *label, const char *sub, const char *ref, long long seq) {
    if (u->npr >= 24) return;
    u->pr[u->npr].kind = kind; u->pr[u->npr].idx = idx; u->pr[u->npr].seq = seq;
    cpy_shown(u->pr[u->npr].label, sizeof u->pr[0].label, label); cpy_shown(u->pr[u->npr].sub, sizeof u->pr[0].sub, sub ? sub : "");
    cpy(u->pr[u->npr].ref, sizeof u->pr[0].ref, ref ? ref : "");
    u->npr++;
}
/* "since:7d", "before:2026-12-01": a word in the palette query bounding history results; 0 if v is not a date. Hours, days, weeks back from now, or a local date's midnight */
static int64_t pal_when(const char *v, size_t n) {
    char b[16]; if (!n || n >= sizeof b) return 0; memcpy(b, v, n); b[n] = 0;
    char *e; long k = strtol(b, &e, 10);
    if (e != b && k > 0 && k < 100000 && e[1] == 0 && strchr("hdw", e[0])) return (int64_t)time(NULL) * 1000 - (int64_t)k * (e[0] == 'h' ? 3600000LL : e[0] == 'd' ? 86400000LL : 604800000LL);
    int y, m, d; char tail;
    if (sscanf(b, "%4d-%2d-%2d%c", &y, &m, &d, &tail) == 3 && m >= 1 && m <= 12 && d >= 1 && d <= 31) { struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_isdst = -1 }; time_t t = mktime(&tm); return t == (time_t)-1 ? 0 : (int64_t)t * 1000; }
    return 0;
}
/* splits the query: plain words go to the search, since:/before: words to from/to (ms) */
static size_t pal_terms(const char *q, size_t ql, char *out, size_t on, int64_t *from, int64_t *to) {
    size_t n = 0; *from = *to = 0;
    for (size_t i = 0; i < ql;) {
        while (i < ql && q[i] == ' ') i++;
        size_t j = i; while (j < ql && q[j] != ' ') j++;
        const char *w = q + i; size_t wl = j - i; int64_t t;
        if (wl > 6 && !strncmp(w, "since:", 6) && (t = pal_when(w + 6, wl - 6))) *from = t;
        else if (wl > 7 && !strncmp(w, "before:", 7) && (t = pal_when(w + 7, wl - 7))) *to = t;
        else if (wl && n + wl + 2 < on) { if (n) out[n++] = ' '; memcpy(out + n, w, wl); n += wl; }
        i = j;
    }
    out[n] = 0; return n;
}
static void pal_update(aa_ui *u) {
    u->npr = 0; u->psel = 0;
    if (u->pql > 5 && !strncmp(u->pq, "host:", 5)) { /* one machine's sessions */
        const char *hid = u->pq + 5;
        for (int i = 0; i < u->nss && u->npr < 24; i++) if (!strcmp(*u->ss[i].host ? u->ss[i].host : "local", hid)) pal_add(u, PK_SESSION, i, u->ss[i].title[0] ? u->ss[i].title : u->ss[i].id, u->ss[i].agent, u->ss[i].id, -1);
        return;
    }
    for (int i = 0; i < A__N; i++) if (ci_has(ACTIONS[i], u->pq, u->pql)) pal_add(u, PK_ACTION, i, ACTIONS[i], NULL, NULL, -1);
    int ns = 0;
    for (int i = 0; i < u->nss && ns < 8; i++) { /* sessions by title; worktrees by branch; terminals by the word */
        const sess_t *x = &u->ss[i]; bool term = !strcmp(x->kind, "terminal");
        if (!u->pql || !(ci_has(x->title, u->pq, u->pql) || (x->branch[0] && ci_has(x->branch, u->pq, u->pql)) || (term && ci_has("terminal", u->pq, u->pql)))) continue;
        char sub[160]; const char *fb = strrchr(x->cwd, '/'); fb = fb && fb[1] ? fb + 1 : x->cwd;
        if (term) snprintf(sub, sizeof sub, "Terminal · %s", fb); else if (x->branch[0]) snprintf(sub, sizeof sub, "%s · worktree %s", x->agent, x->branch); else snprintf(sub, sizeof sub, "%s", x->agent);
        pal_add(u, PK_SESSION, i, x->title[0] ? x->title : x->id, sub, x->id, -1); ns++;
    }
    if (u->pql) { /* projects (folders aer knows): choosing one starts a new session there */
        aj *pj = call(u, "projects.list", "{}", false); int np = 0; char seen[5][256];
        const aj *x = pj && aj_get(pj, "projects") ? aj_get(pj, "projects")->child : NULL;
        for (int i = -1; np < 5; ) { /* registered projects, then the folders sessions use (as the New view does) */
            const char *path;
            if (x) { path = aj_str(x, "path", ""); x = x->next; } else if (++i < u->nss) path = u->ss[i].cwd; else break;
            const char *b = strrchr(path, '/'); b = b && b[1] ? b + 1 : path;
            if (!*path || strlen(path) >= sizeof u->pr[0].ref || !ci_has(path, u->pq, u->pql)) continue;
            bool dup = false; for (int k = 0; k < np; k++) dup |= !strcmp(seen[k], path); if (dup) continue;
            cpy(seen[np], sizeof seen[0], path);
            char lb[160]; snprintf(lb, sizeof lb, "New session in %s", b); pal_add(u, PK_PROJECT, 0, lb, path, path, -1);
            snprintf(lb, sizeof lb, "New terminal in %s", b); pal_add(u, PK_PROJECT, 1, lb, path, path, -1); np++;
        }
        aj_free(pj);
    }
    if (u->pql) { /* machines: this computer and the added hosts; choosing one lists its sessions */
        aj *hl = call(u, "hosts.list", "{}", false); int nh = 0;
        for (aj *x = hl && aj_get(hl, "hosts") ? aj_get(hl, "hosts")->child : NULL; x && nh < 4; x = x->next) {
            const char *nm = aj_str(x, "name", ""), *id = aj_str(x, "id", "");
            if (!*id || strlen(id) > 40 || !(ci_has(nm, u->pq, u->pql) || ci_has(aj_str(x, "address", ""), u->pq, u->pql) || ci_has("host", u->pq, u->pql))) continue;
            char lb[160], sub[120]; snprintf(lb, sizeof lb, "Host %s", nm);
            int nc = 0; for (int i = 0; i < u->nss; i++) nc += !strcmp(*u->ss[i].host ? u->ss[i].host : "local", id);
            snprintf(sub, sizeof sub, "%d session%s%s%s", nc, nc == 1 ? "" : "s", strcmp(id, "local") ? " · " : " · this computer", strcmp(id, "local") ? aj_str(x, "status", aj_bool(x, "trusted", false) ? "trusted" : "not verified") : "");
            pal_add(u, PK_HOST, 0, lb, sub, id, -1); nh++;
        }
        aj_free(hl);
    }
    char hq[sizeof u->pq]; int64_t from, to; size_t hql = pal_terms(u->pq, u->pql, hq, sizeof hq, &from, &to);
    if (hql >= 3) { /* history, archived included: a phrase from any turn, optionally within since:/before: */
        aa_buf a = {0}; aa_buf_puts(&a, "{\"query\":"); aa_json_escape(&a, hq, hql); aa_buf_puts(&a, ",\"include_archived\":true,\"limit\":10");
        if (from) aa_buf_printf(&a, ",\"from_ms\":%lld", (long long)from);
        if (to) aa_buf_printf(&a, ",\"to_ms\":%lld", (long long)to);
        aa_buf_putc(&a, '}');
        aj *r = call(u, "history.search", a.p, false); aa_buf_free(&a);
        for (aj *x = r && aj_get(r, "results") ? aj_get(r, "results")->child : NULL; x; x = x->next) {
            if (strcmp(aj_str(x, "where", ""), "transcript")) continue;
            pal_add(u, PK_HIT, 0, aj_str(x, "snippet", ""), aj_str(x, "title", ""), aj_str(x, "session_id", ""), (long long)aj_num(x, "seq", -1));
        }
        aj_free(r);
        if (u->rest_sel[0]) { /* F037 the open session's whole saved terminal output, newest first */
            aa_buf b = {0}; aa_buf_puts(&b, "{\"session_id\":"); jesc(&b, u->rest_sel); aa_buf_puts(&b, ",\"query\":"); aa_json_escape(&b, hq, hql); aa_buf_puts(&b, ",\"max_results\":6,\"newest_first\":true}");
            aj *tr = call(u, "terminal.search", b.p, false); aa_buf_free(&b);
            for (aj *x = tr && aj_get(tr, "matches") ? aj_get(tr, "matches")->child : NULL; x; x = x->next) {
                char sub[64]; snprintf(sub, sizeof sub, "Terminal line %lld", (long long)aj_num(x, "line", 0));
                pal_add(u, PK_TERM, 0, aj_str(x, "text", ""), sub, u->rest_sel, -1);
            }
            aj_free(tr);
        }
    }
}
static void pal_open(aa_ui *u) {
    if (u->view == V_PAIR) return;
    if (!u->pal) { cpy(u->rest_sel, sizeof u->rest_sel, u->sel); u->rest_view = u->view; u->rest_detail = u->detail; }
    u->pal = true; u->pql = 0; u->pq[0] = 0; pal_update(u);
}
static void pal_close(aa_ui *u, bool restore) {
    u->pal = false;
    if (restore) { cpy(u->sel, sizeof u->sel, u->rest_sel); u->view = u->rest_view; u->detail = u->rest_detail; aa_ui_refresh(u); } /* focus goes back where it was */
}
/* F012: only the tiles intersecting the viewport come back (the host culls); fit asks for the zoom showing all */
static void canvas_fetch(aa_ui *u) {
    if (u->cvz <= 0) { u->cvz = 1; u->cv_fit = true; }
    double top = 36, w = u->W > 0 ? u->W : 1100, h = (u->H > 0 ? u->H : 720) - top;
    char a[256]; snprintf(a, sizeof a, "{\"x\":%.1f,\"y\":%.1f,\"w\":%.0f,\"h\":%.0f,\"zoom\":%.3f}", u->cvx, u->cvy, w, h, u->cvz);
    aj *r = call(u, "canvas.view", a, true); if (!r) return;
    if (u->cv_fit && aj_get(r, "fit")) {
        const aj *f = aj_get(r, "fit"); u->cv_fit = false;
        u->cvx = aj_num(f, "x", 0); u->cvy = aj_num(f, "y", 0); u->cvz = aj_num(f, "zoom", 1); if (u->cvz > 1) u->cvz = 1;
        aj_free(r); canvas_fetch(u); return;
    }
    u->ntl = 0; u->cv_total = (int)aj_num(r, "total", 0);
    for (const aj *t = aj_get(r, "tiles") ? aj_get(r, "tiles")->child : NULL; t && u->ntl < 256; t = t->next) {
        if (!aj_bool(t, "visible", true)) continue;
        cpy(u->tl[u->ntl].id, sizeof u->tl[0].id, aj_str(t, "session_id", "")); cpy_shown(u->tl[u->ntl].title, sizeof u->tl[0].title, aj_str(t, "title", ""));
        cpy(u->tl[u->ntl].state, sizeof u->tl[0].state, aj_str(t, "state", "")); u->tl[u->ntl].x = aj_num(t, "x", 0); u->tl[u->ntl].y = aj_num(t, "y", 0); u->tl[u->ntl].match = aj_bool(t, "match", false);
        cpy_shown(u->tl[u->ntl].preview, sizeof u->tl[0].preview, aj_str(t, "preview", ""));
        u->ntl++;
    }
    aj_free(r);
}
/* zooms by f keeping the canvas point under (px, py) on the screen in place */
static void canvas_zoom_at(aa_ui *u, double f, double px, double py) {
    double top = 36; if (u->cvz <= 0) u->cvz = 1;
    double wx = u->cvx + px / u->cvz, wy = u->cvy + (py - top) / u->cvz;
    u->cvz *= f; if (u->cvz < 0.05) u->cvz = 0.05; if (u->cvz > 4) u->cvz = 4;
    u->cvx = wx - px / u->cvz; u->cvy = wy - (py - top) / u->cvz; u->cv_fit = false;
    canvas_fetch(u);
}
static void canvas_zoom(aa_ui *u, double f) { canvas_zoom_at(u, f, u->W / 2, 36 + (u->H - 36) / 2); } /* about the viewport centre */
bool aa_ui_pinch(aa_ui *u, double scale, double x, double y) {
    if (u->view != V_CANVAS || u->pal || !(scale > 0.2 && scale < 5)) return false;
    canvas_zoom_at(u, scale, x, y); return true;
}
static void canvas_view(aa_ui *u, aa_canvas *cv, double x, double y, double w, double h) {
    cv->fill(cv->ctx, x, y, w, h, 0, u->th.bg);
    cv->clip(cv->ctx, x, y, w, h);
    double z = u->cvz > 0 ? u->cvz : 1, tw = 320 * z, th = 200 * z;
    for (int i = 0; i < u->ntl; i++) {
        double sx = x + (u->tl[i].x - u->cvx) * z, sy = y + (u->tl[i].y - u->cvy) * z;
        bool cur = !strcmp(u->tl[i].id, u->sel), hov = hovered(u, H_TILE, i);
        cv->fill(cv->ctx, sx, sy, tw, th, 8, hov ? u->th.raised : u->th.surface);
        cv->stroke(cv->ctx, sx + 0.5, sy + 0.5, tw - 1, th - 1, 8, cur || u->tl[i].match ? 1.5 : 1, cur || u->tl[i].match ? u->th.accent : u->th.border);
        if (th >= cv->line * 2 + 16 && tw >= 60) { /* too small to read: just the card */
            glyph(u, cv, sx + 16, sy + 12 + cv->line / 2, u->tl[i].state);
            tx_fit(cv, sx + 30, sy + 12 + cv->ascent, tw - 42, u->tl[i].title[0] ? u->tl[i].title : u->tl[i].id, AA_FONT_UI, u->th.text);
            tx_fit(cv, sx + 30, sy + 12 + cv->line + cv->ascent, tw - 42, state_label(u->tl[i].state), AA_FONT_UI, u->th.muted);
            if (u->tl[i].preview[0] && th >= cv->line * 3 + 24) tx_fit(cv, sx + 16, sy + 12 + cv->line * 2 + 8 + cv->ascent, tw - 28, u->tl[i].preview, AA_FONT_UI, u->th.text); /* live: the newest message */
        }
        hit_ref(u, sx, sy, tw, th, H_TILE, i, u->tl[i].id, 0);
    }
    if (!u->cv_total) tx(cv, x + 24, y + 24 + cv->ascent, "No sessions on the canvas yet.", AA_FONT_UI, u->th.muted);
    char foot[120]; snprintf(foot, sizeof foot, "%d of %d shown · %d%% · + − to zoom, 0 to fit", u->ntl, u->cv_total, (int)(z * 100 + 0.5));
    tx(cv, x + 12, y + h - 10, foot, AA_FONT_UI, u->th.muted);
    cv->unclip(cv->ctx);
}
static void go_session(aa_ui *u, const char *sid0) {
    char sid[48]; cpy(sid, sizeof sid, sid0); /* sid0 may be u->prev_sel itself */
    cpy(u->prev_sel, sizeof u->prev_sel, u->sel);
    cpy(u->sel, sizeof u->sel, sid); u->view = V_WORK; u->detail = true; u->tr_scroll = 0; u->changes = false; u->steps_on = false; u->term_on = false; u->find_on = false; review(u, false);
    aa_ui_refresh(u);
}
static bool activate(aa_ui *u, const hit_t *t);
static void run_action(aa_ui *u, int a) {
    switch (a) {
    case A_NEW: if (u->path_mode) { u->path_mode = false; cpy(u->input, sizeof u->input, u->stash); u->in_len = u->caret = strlen(u->input); } /* left while asking for a folder: the task comes back */
        u->view = V_NEW; u->nproj = 0; aa_ui_refresh(u); break;
    case A_INBOX: u->view = V_INBOX; u->detail = false; aa_ui_refresh(u); break;
    case A_SESSIONS: u->view = V_WORK; aa_ui_refresh(u); break;
    case A_CHANGES: if (sel_sess(u) && sel_sess(u)->branch[0]) { u->view = V_WORK; u->detail = true; u->changes = !u->changes; review(u, false); aa_ui_refresh(u); } break;
    case A_BACK: if (u->prev_sel[0]) go_session(u, u->prev_sel); break; /* go_session keeps the current one, so Back toggles */
    case A_STOP: if (u->sel[0]) { aa_buf b = {0}; aa_buf_puts(&b, "{\"session_id\":"); jesc(&b, u->sel); aa_buf_putc(&b, '}'); aj_free(call(u, "session.stop", b.p, true)); aa_buf_free(&b); aa_ui_refresh(u); } break;
    case A_RETRY: if (u->sel[0]) { aa_buf b = {0}; aa_buf_puts(&b, "{\"session_id\":"); jesc(&b, u->sel); aa_buf_putc(&b, '}'); aj_free(call(u, "session.retry", b.p, true)); aa_buf_free(&b); aa_ui_refresh(u); } break;
    case A_MERGE: case A_REBASE: /* F063: the person names the branch; conflicts then show in Changes */
        if (!u->sel[0]) break;
        if (!u->in_len) { snprintf(u->status, sizeof u->status, "Type the branch name in the composer, then choose %s.", a == A_MERGE ? "Merge" : "Rebase"); break; }
        { u->input[u->in_len] = 0;
          aa_buf b = {0}; aa_buf_puts(&b, "{\"session_id\":"); jesc(&b, u->sel); aa_buf_puts(&b, ",\"from\":"); jesc(&b, u->input); if (a == A_REBASE) aa_buf_puts(&b, ",\"rebase\":true"); aa_buf_putc(&b, '}');
          aj *r = call(u, "git.merge", b.p, true); aa_buf_free(&b);
          if (r && aj_bool(r, "ok", false)) {
              bool cf = !strcmp(aj_str(r, "state", ""), "conflict");
              snprintf(u->status, sizeof u->status, cf ? "%s stopped on conflicts: resolve each file in Changes, then Continue." : "%s done.", a == A_MERGE ? "Merge" : "Rebase");
              u->in_len = u->caret = 0; u->input[0] = 0; draft_save(u); u->changes = true;
          }
          aj_free(r); aa_ui_refresh(u); }
        break;
    case A_AUTO: u->view = V_AUTO; auto_load(u); break;
    case A_DISC: u->view = V_DISC; disc_load(u); break;
    case A_SURFACE: { sess_t *ss = sel_sess(u); if (!ss) break; hit_t t = { 0 }; t.kind = H_SURFACE; cpy(t.ref, sizeof t.ref, ss->id); t.rev = !strcmp(ss->surface, "terminal"); activate(u, &t); break; }
    case A_SETTINGS: u->view = V_SETTINGS; u->set_edit = -1; settings_load(u); break;
    case A_FORK: /* F027: a new session in the same folder that starts from a labelled summary of this one */
        if (!u->sel[0]) break;
        if (!u->in_len) { snprintf(u->status, sizeof u->status, "Type the fork's first message in the composer, then choose Fork."); break; }
        { u->input[u->in_len] = 0; /* only what is in the composer now */
          aa_buf b = {0}; aa_buf_puts(&b, "{\"session_id\":"); jesc(&b, u->sel); aa_buf_puts(&b, ",\"prompt\":"); jesc(&b, u->input); aa_buf_putc(&b, '}');
          aj *r = call(u, "session.fork", b.p, true); aa_buf_free(&b);
          if (r && aj_bool(r, "ok", false)) { u->in_len = u->caret = 0; u->input[0] = 0; draft_save(u); go_session(u, aj_str(aj_get(r, "session"), "id", "")); }
          aj_free(r); }
        break;
    default: break;
    }
}
static void pal_activate(aa_ui *u, int i) {
    if (i < 0 || i >= u->npr) return;
    char ref[48]; cpy(ref, sizeof ref, u->pr[i].ref);
    int kind = u->pr[i].kind, idx = u->pr[i].idx; long long seq = u->pr[i].seq;
    if (kind == PK_HOST) { snprintf(u->pq, sizeof u->pq, "host:%s", ref); u->pql = strlen(u->pq); pal_update(u); return; } /* stays open on that machine's sessions */
    pal_close(u, false);
    if (kind == PK_ACTION) { run_action(u, idx); return; }
    if (kind == PK_PROJECT && idx == 1) { /* the person's shell in that folder */
        aa_buf b = {0}; aa_buf_puts(&b, "{\"kind\":\"terminal\",\"title\":\"Terminal\",\"cwd\":"); jesc(&b, ref); aa_buf_putc(&b, '}');
        aj *r = call(u, "session.open", b.p, true); aa_buf_free(&b);
        if (r && aj_bool(r, "ok", false)) { aa_ui_refresh(u); go_session(u, aj_str(aj_get(r, "session"), "id", "")); }
        aj_free(r); return;
    }
    if (kind == PK_PROJECT) { /* the chosen folder is the one New uses: added to the list if the refresh does not have it */
        u->view = V_NEW; u->nproj = 0; aa_ui_refresh(u);
        int at = -1; for (int k = 0; k < u->nproj; k++) if (!strcmp(u->projects[k], ref)) at = k;
        if (at < 0) { at = u->nproj < 32 ? u->nproj++ : 31; cpy(u->projects[at], sizeof u->projects[0], ref); }
        pick_project(u, at); return;
    }
    go_session(u, ref); /* remembers the current session for "Back" */
    if (kind == PK_HIT) { u->focus_seq = seq; u->focus_hl = seq; }
}
static bool pal_key(aa_ui *u, aa_key k) {
    switch (k) {
    case AA_KEY_ESCAPE: pal_close(u, true); return true;
    case AA_KEY_UP: if (u->psel > 0) u->psel--; return true;
    case AA_KEY_DOWN: if (u->psel + 1 < u->npr) u->psel++; return true;
    case AA_KEY_ENTER: pal_activate(u, u->psel); return true;
    case AA_KEY_BACKSPACE: if (u->pql) { u->pql = prev_cp(u->pq, u->pql); u->pq[u->pql] = 0; pal_update(u); } return true;
    default: return true; /* the palette owns the keyboard while open */
    }
}
static void binds_reset(aa_ui *u) {
    u->nbinds = 0;
    for (int i = 0; BIND_ACTIONS[i]; i++) { cpy(u->binds[i].action, sizeof u->binds[0].action, BIND_ACTIONS[i]); cpy(u->binds[i].key, sizeof u->binds[0].key, BIND_DEFAULT[i]); u->nbinds++; }
}
/* the person's changed shortcuts are kept by the host like a draft ("action=key" lines), so they survive a restart and follow them to other clients */
static void binds_save(aa_ui *u) {
    aa_buf b = {0}; for (int i = 0; i < u->nbinds; i++) aa_buf_printf(&b, "%s=%s\n", u->binds[i].action, u->binds[i].key);
    aa_buf a = {0}; aa_buf_puts(&a, "{\"scope\":\"ui-binds\",\"text\":"); aa_json_escape(&a, b.p ? b.p : "", b.n); aa_buf_putc(&a, '}');
    aj_free(call(u, "draft.set", a.p, false)); aa_buf_free(&a); aa_buf_free(&b);
}
static int bind_one(aa_ui *u, const char *action, const char *key);
static void binds_ensure(aa_ui *u) {
    if (u->nbinds) return;
    binds_reset(u);
    aj *g = call(u, "draft.get", "{\"scope\":\"ui-binds\"}", false); const char *t = aj_str(g, "text", "");
    while (*t) { /* each saved line passes the same checks as a live rebind */
        size_t L = strcspn(t, "\n"); char line[64]; snprintf(line, sizeof line, "%.*s", (int)(L < 63 ? L : 63), t);
        char *eq = strchr(line, '='); if (eq) { *eq = 0; bind_one(u, line, eq + 1); }
        t += L + (t[L] == '\n');
    }
    aj_free(g);
}
void aa_ui_bind_reset(aa_ui *u) { binds_reset(u); binds_save(u); }
int aa_ui_bind(aa_ui *u, const char *action, const char *key) { binds_ensure(u); int r = bind_one(u, action, key); if (!r) binds_save(u); return r; }
static int bind_one(aa_ui *u, const char *action, const char *key) {
    int ai = -1; for (int i = 0; i < u->nbinds; i++) if (!strcmp(u->binds[i].action, action)) ai = i;
    if (ai < 0 || !key || strlen(key) >= sizeof u->binds[0].key) return -1;
    if (*key) {
        for (int i = 0; RESERVED[i]; i++) if (!strcmp(RESERVED[i], key)) { snprintf(u->status, sizeof u->status, "Shortcut %s is the system's own; choose another.", key); return 1; }
        for (int i = 0; i < u->nbinds; i++) if (i != ai && !strcmp(u->binds[i].key, key)) { snprintf(u->status, sizeof u->status, "Shortcut %s is already used by %s.", key, u->binds[i].action); return 1; }
    }
    cpy(u->binds[ai].key, sizeof u->binds[0].key, key); /* "" disables */
    return 0;
}
bool aa_ui_shortcut(aa_ui *u, const char *key, int mods) {
    if (!(mods & (AA_MOD_CMD | AA_MOD_CTRL)) || !key || !*key || u->view == V_PAIR) return false;
    if (ed_active(u) && tolower((unsigned char)key[0]) == 's' && !key[1]) { ed_save(u); return true; } /* F072 */
    if (ed_active(u) && !key[1] && strchr("acx", tolower((unsigned char)key[0]))) { /* select all; copy (the platform took aa_ui_selection first); cut */
        char c = (char)tolower((unsigned char)key[0]); size_t a, b;
        if (c == 'a') { u->ed_anc = 0; u->ed_caret = u->ed_len; return true; }
        if (!ed_sel(u, &a, &b)) return false;
        if (c == 'x' && !u->ed_ro) ed_del_sel(u);
        return true;
    }
    if (u->term_on && u->view == V_WORK && tolower((unsigned char)key[0]) == 'f' && !key[1]) { u->find_on = true; u->fq[0] = 0; u->nfm = 0; u->fm_total = 0; return true; } /* find in the terminal */
    binds_ensure(u);
    char k1[8]; snprintf(k1, sizeof k1, "%c", tolower((unsigned char)key[0]));
    for (int i = 0; i < u->nbinds; i++) {
        if (!u->binds[i].key[0] || strcmp(u->binds[i].key, k1)) continue;
        const char *a = u->binds[i].action;
        if (!strcmp(a, "palette")) { if (u->pal) pal_close(u, true); else pal_open(u); }
        else { if (u->pal) pal_close(u, false); run_action(u, !strcmp(a, "new") ? A_NEW : !strcmp(a, "inbox") ? A_INBOX : A_CHANGES); }
        return true;
    }
    return false;
}
static bool activate(aa_ui *u, const hit_t *t) {
    switch (t->kind) {
    case H_TAB: u->view = t->idx; u->detail = false; aa_ui_refresh(u); return true; /* refresh fetches the canvas too */
    case H_TILE: go_session(u, t->ref); return true;
    case H_TURN: return false;
    case H_TEDIT: case H_TFORK: case H_TQUOTE: {
        const aj *e = u->events && t->idx >= 0 && (size_t)t->idx < u->events->len ? aj_at(u->events, (size_t)t->idx) : NULL; sess_t *s = sel_sess(u);
        if (!e || !s) return true;
        static char txt[4200]; cpy_clean(txt, sizeof txt, aj_str(e, "t", ""), true); /* agent text is untrusted: no bidi overrides or control characters into the composer */
        if (t->kind == H_TQUOTE) { /* the reply as a quote at the caret: "> " before each line */
            char q[2048]; size_t o = 0;
            const char *p = txt;
            for (; *p && o + 8 < sizeof q; p++) { if (p == txt || p[-1] == '\n') { q[o++] = '>'; q[o++] = ' '; } q[o++] = *p; }
            if (((unsigned char)*p & 0xC0) == 0x80) { /* stopped inside a character: drop its first bytes too */
                while (o > 0 && ((unsigned char)q[o - 1] & 0xC0) == 0x80) o--;
                if (o > 0) o--;
            }
            if (o + 3 < sizeof q) { q[o++] = '\n'; q[o++] = '\n'; } q[o] = 0;
            bool nl = u->caret > 0 && u->input[u->caret - 1] != '\n'; /* a quote always starts a line, so its "> " covers every line of it */
            if (nl && o + 1 < sizeof q) { memmove(q + 1, q, o + 1); q[0] = '\n'; }
            size_t n = strlen(q); if (u->in_len + n < sizeof u->input) { memmove(u->input + u->caret + n, u->input + u->caret, u->in_len - u->caret + 1); memcpy(u->input + u->caret, q, n); u->caret += n; u->in_len += n; }
            u->input_focus = true; return true;
        }
        u->redo_seq = (long long)aj_num(e, "seq", 0); u->redo_kind = t->kind == H_TEDIT ? 1 : 2; cpy(u->redo_sid, sizeof u->redo_sid, s->id);
        if (t->kind == H_TEDIT) { size_t n = strlen(txt); if (n >= sizeof u->input) n = sizeof u->input - 1; memcpy(u->input, txt, n); u->input[n] = 0; u->in_len = u->caret = n; }
        else { u->in_len = u->caret = 0; u->input[0] = 0; }
        snprintf(u->status, sizeof u->status, t->kind == H_TEDIT ? "Editing an earlier message: Return starts a new session from before it with this text (this one stays). Esc cancels."
                                                               : "Forking from before this message: Return starts a new session with what you type (this one stays). Esc cancels.");
        u->input_focus = true; return true;
    }
    case H_PTAB: if (t->idx / 8 < u->npn && t->idx % 8 < u->pn[t->idx / 8].nit) { /* a tab: that item comes to the front of its pane */
            char a[120]; snprintf(a, sizeof a, "{\"name\":\"main\",\"op\":\"activate\",\"pane\":%d,\"index\":%d}", u->pn[t->idx / 8].id, t->idx % 8);
            aj *r = call(u, "layout.edit", a, true);
            if (r && !strcmp(u->pn[t->idx / 8].ik[t->idx % 8], "chat")) cpy(u->sel, sizeof u->sel, u->pn[t->idx / 8].ir[t->idx % 8]); /* also when the pane already had focus */
            aj_free(r); u->tr_scroll = 0; aa_ui_refresh(u);
        } return true;
    case H_PANE: if (t->idx < u->npn) { char a[96]; snprintf(a, sizeof a, "{\"name\":\"main\",\"op\":\"focus\",\"pane\":%d}", u->pn[t->idx].id); aj_free(call(u, "layout.edit", a, true)); u->tr_scroll = 0; aa_ui_refresh(u); } return true;
    case H_NEW: u->view = V_NEW; u->nproj = 0; aa_ui_refresh(u); return true;
    case H_SESSION:
        if (u->pmods & (AA_MOD_CMD | AA_MOD_CTRL)) { if (!u->nm && u->sel[0] && strcmp(u->sel, t->ref)) msel_add(u, u->sel); msel_toggle(u, t->ref); return true; }
        if (u->pmods & AA_MOD_SHIFT) { /* a range from the current session */
            int a0 = -1; for (int i = 0; i < u->nss; i++) if (!strcmp(u->ss[i].id, u->sel)) a0 = i;
            if (a0 < 0) a0 = t->idx;
            for (int i = a0 < t->idx ? a0 : t->idx; i <= (a0 < t->idx ? t->idx : a0); i++) msel_add(u, u->ss[i].id);
            return true;
        }
        if (u->nm) { msel_toggle(u, t->ref); return true; } /* while some are selected, a click adds or removes (touch has no modifiers) */
        cpy(u->sel, sizeof u->sel, t->ref); u->detail = true; u->tr_scroll = 0; review(u, false); aa_ui_refresh(u); return true;
    case H_BULK: bulk(u, t->idx); return true;
    case H_ALLOW: { /* like the keyboard: only an approval drawn unchanged for 600 ms (nothing appeared under the pointer just now) */
        dec_t *d = dec_checked(u, t->ref, t->rev);
        if (d && !d->cut && d->drawn_frame == u->frame && d->drawn_rev == d->rev && now_ms() - d->drawn_since >= 600) resolve(u, d, true);
        return true; }
    case H_DENY: { dec_t *d = dec_checked(u, t->ref, t->rev); if (d) resolve(u, d, false); return true; }
    case H_CHOICE: { dec_t *d = dec_checked(u, t->ref, t->rev); if (d && t->idx < d->nchoices) answer(u, d, d->choices[t->idx]); return true; }
    case H_PROJECT: u->proj_sel = t->idx; u->scope_ask = 0; return true;
    case H_SREVIEW: case H_STRUST: case H_SCLOSE: {
        int k = t->idx; if (t->kind == H_SCLOSE) { u->sc_open = false; return true; }
        if (k < 0 || k >= u->nproj || !u->proj_id[k][0]) return true;
        char q[160]; aa_buf b = {0};
        if (t->kind == H_STRUST) {
            if (!u->sc_open || !u->sc_full) return true; /* never trust text that was not shown whole */
            if (u->sc_dry) { /* import now; trust only if it is what was shown */
                snprintf(q, sizeof q, "{\"project_id\":\"%s\",\"dry_run\":false}", u->proj_id[k]);
                aj *r = call(u, "project.import", q, true); bool same = r && aj_bool(r, "ok", false) && !strcmp(aj_str(r, "config_hash", ""), u->sc_hash); aj_free(r);
                if (!same) { snprintf(u->status, sizeof u->status, "The setup files changed since you looked; review them again."); u->sc_open = false; u->nproj = 0; aa_ui_refresh(u); return true; }
            }
            snprintf(q, sizeof q, "{\"project_id\":\"%s\",\"config_hash\":\"%s\"}", u->proj_id[k], u->sc_hash);
            aj *r = call(u, "project.trust", q, true); /* the host refuses anyone but a person at that computer, and a changed config */
            if (r && aj_bool(r, "ok", false)) {
                char keep[48]; cpy(keep, sizeof keep, u->proj_id[k]); /* indices change when the list reloads */
                snprintf(u->status, sizeof u->status, "Trusted: setup runs by itself in new worktrees of this project."); u->sc_open = false; u->nproj = 0; aa_ui_refresh(u);
                for (int i = 0; i < u->nproj; i++) if (!strcmp(u->proj_id[i], keep)) u->proj_sel = i;
            }
            aj_free(r); return true;
        }
        /* review: the imported config, or what an import would store */
        aj *r = NULL; const aj *cfg = NULL;
        u->sc_dry = u->proj_cfg[k] == 3;
        if (u->sc_dry) { snprintf(q, sizeof q, "{\"project_id\":\"%s\",\"dry_run\":true}", u->proj_id[k]); r = call(u, "project.import", q, true); cfg = aj_get(r, "config"); cpy(u->sc_hash, sizeof u->sc_hash, aj_str(r, "config_hash", "")); cpy(u->sc_src, sizeof u->sc_src, aj_str(r, "source", "")); }
        else { r = call(u, "projects.list", "{}", true); for (const aj *x = aj_get(r, "projects") ? aj_get(r, "projects")->child : NULL; x; x = x->next) if (!strcmp(aj_str(x, "id", ""), u->proj_id[k])) { cfg = aj_get(x, "config"); cpy(u->sc_hash, sizeof u->sc_hash, aj_str(x, "config_hash", "")); cpy(u->sc_src, sizeof u->sc_src, aj_str(x, "config_source", "")); } }
        if (!cfg || !u->sc_hash[0]) { aj_free(r); snprintf(u->status, sizeof u->status, "No setup scripts to review here."); return true; }
        static const char *const K[] = { "setup", "run", "archive", NULL };
        for (int i = 0; K[i]; i++) if (*aj_str(cfg, K[i], "")) aa_buf_printf(&b, "%s%s:\n%s\n", b.n ? "\n" : "", K[i], aj_str(cfg, K[i], ""));
        for (const aj *x = aj_get(cfg, "terminals") ? aj_get(cfg, "terminals")->child : NULL; x; x = x->next) aa_buf_printf(&b, "\nterminal %s:\n%s\n", aj_str(x, "name", ""), aj_str(x, "command", ""));
        if (*aj_str(cfg, "cwd", "")) aa_buf_printf(&b, "\nruns in: %s\n", aj_str(cfg, "cwd", ""));
        if (aj_bool(cfg, "wait_for_setup", false)) aa_buf_puts(&b, "\nthe agent waits until setup succeeds\n");
        const aj *un = aj_get(r, "unsupported"); for (const aj *x = un ? un->child : NULL; x; x = x->next) aa_buf_printf(&b, "%snot imported: %s", x == un->child ? "\n" : ", ", x->s ? x->s : "");
        u->sc_cut = cpy_clean(u->sc_body, sizeof u->sc_body, aa_buf_cstr(&b), true); /* the file's text: no bidi overrides or control characters can hide a command */
        u->sc_full = false; /* decided when drawn */
        aa_buf_free(&b); aj_free(r); u->sc_open = true; return true;
    }
    case H_ADDDIR:
        if (u->path_mode) return true;
        u->path_mode = true; cpy(u->stash, sizeof u->stash, u->input); u->input[0] = 0; u->in_len = u->caret = 0; u->input_focus = true;
        snprintf(u->status, sizeof u->status, "Type the full path of a folder on the host, then Return. Esc cancels."); return true;
    case H_LINK: if (t->idx >= 0 && t->idx < 32) u->link_mask ^= 1u << t->idx; return true;
    case H_SCOPE:
        if (t->idx == 0) { submit(u); return true; } /* scope_ask is set, so Start goes ahead */
        for (size_t pa, pn; u->nproj && out_paths(u, u->projects[u->proj_sel], &pa, &pn);) {
            size_t e = pa + pn; while (e < u->in_len && u->input[e] == ' ') e++;
            memmove(u->input + pa, u->input + e, u->in_len - e + 1); u->in_len -= e - pa;
        }
        while (u->in_len && u->input[u->in_len - 1] == ' ') u->input[--u->in_len] = 0;
        u->caret = u->in_len; u->scope_ask = 0; return true;
    case H_AGENT: u->ag_sel = t->idx; return true;
    case H_MODEL: u->model_sel = t->idx; return true;
    case H_MENTION: mention_take(u, t->idx); u->input_focus = true; return true;
    case H_EFFORT: u->effort_sel = t->idx; return true;
    case H_MODE: u->mode_sel = t->idx; return true;
    case H_BACK: u->detail = false; if (u->view == V_NEW) u->view = V_WORK; return true;
    case H_STOP: { aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_putc(&a, '}'); aj_free(call(u, "session.stop", a.p, true)); aa_buf_free(&a); aa_ui_refresh(u); return true; }
    case H_SEND: submit(u); return true;
    case H_INPUT: u->input_focus = true; return true;
    case H_WM: u->wm_action = t->idx; return true;
    case H_CHANGES: u->changes = !u->changes; u->steps_on = false; review(u, false); aa_ui_refresh(u); return true;
    case H_SETCHOICE: { int i = t->idx / 16, k = t->idx % 16; if (i >= u->nset) return true;
        if (u->set[i].boolean) { setting_put(u, i, k ? "true" : "false"); return true; } /* the toggle carries the value it switches to */
        const char *c = u->set[i].choices; for (int j = 0; j < k && *c; j++) { c += strcspn(c, "|"); if (*c == '|') c++; }
        char ch[48]; snprintf(ch, sizeof ch, "%.*s", (int)strcspn(c, "|"), c); if (ch[0]) setting_put(u, i, ch); return true; }
    case H_SETRESET: setting_put(u, t->idx, NULL); return true;
    case H_SETEDIT:
        if (t->idx >= 1000) { int i = t->idx - 1000; u->set_edit = -1; setting_put(u, i, u->set_buf); return true; }
        if (t->idx < u->nset && u->set_edit != t->idx) { u->set_edit = t->idx; cpy(u->set_buf, sizeof u->set_buf, u->set[t->idx].value); }
        return true;
    case H_GROUP: u->grouped = (u->grouped + 1) % 4; aa_ui_refresh(u); return true;
    case H_GHEAD: if (t->idx < u->ngr) {
        int f = gcol_find(u, t->idx);
        if (f >= 0) { memmove(u->gcol[f], u->gcol[f + 1], (size_t)(u->ngcol - f - 1) * sizeof u->gcol[0]); u->ngcol--; }
        else if (u->ngcol < 16) { char k[540]; gcol_key(u, t->idx, k, sizeof k); cpy(u->gcol[u->ngcol++], sizeof u->gcol[0], k); }
        /* shortcut: a group key containing a newline is not kept across restarts; fine for folder, host and session-id keys */
        aa_buf b = {0}; for (int i = 0; i < u->ngcol; i++) { if (i) aa_buf_putc(&b, '\n'); aa_buf_puts(&b, u->gcol[i]); }
        aa_buf a = {0}; aa_buf_puts(&a, "{\"scope\":\"ui-collapsed\",\"text\":"); aa_json_escape(&a, b.p ? b.p : "", b.n); aa_buf_putc(&a, '}');
        aj_free(call(u, "draft.set", a.p, false)); aa_buf_free(&a); aa_buf_free(&b);
    } return true;
    case H_ROOT: {
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); if (t->idx == 3) aa_buf_puts(&a, ",\"carry\":true"); aa_buf_putc(&a, '}');
        aj *r = call(u, t->idx == 1 ? "root.release" : "root.lease", a.p, true); aa_buf_free(&a);
        if (r && aj_bool(r, "ok", false)) snprintf(u->status, sizeof u->status, t->idx == 1 ? "The root folder is back on %.80s." : "The root folder now runs this session's commit; Release root when done.", aj_str(r, "branch", ""));
        aj_free(r); aa_ui_refresh(u); return true; }
    case H_SCHRUN: case H_SCHPAUSE: case H_ROUTEON: { /* bound to the object drawn: a reload can reorder the rows */
        bool rt = t->kind == H_ROUTEON; int n = rt ? u->nrt : u->nsch;
        if (t->idx >= n || strcmp(t->ref, rt ? u->rt[t->idx].id : u->sch[t->idx].id)) return true;
        aa_buf a = {0}; aa_buf_puts(&a, rt ? "{\"route_id\":" : "{\"schedule_id\":"); jesc(&a, t->ref);
        if (rt) aa_buf_puts(&a, t->rev ? ",\"on\":false" : ",\"on\":true");
        aa_buf_putc(&a, '}');
        aj *r = call(u, rt ? "routes.update" : t->kind == H_SCHRUN ? "schedule.run" : t->rev ? "schedule.resume" : "schedule.pause", a.p, true); aa_buf_free(&a);
        if (r && aj_bool(r, "ok", false) && t->kind == H_SCHRUN) snprintf(u->status, sizeof u->status, "Started a run of %.80s.", u->sch[t->idx].name);
        aj_free(r); auto_load(u); return true; }
    case H_FROW: { /* F072: the row's name, read from the pane as drawn */
        int pi = t->idx / 64, row = t->idx % 64; if (pi < 0 || pi >= u->npn) return true;
        const char *b = u->pn[pi].body; for (int k = 0; k < row && *b; k++) { b += strcspn(b, "\n"); if (*b) b++; }
        size_t L = strcspn(b, "\n"); char nm[512]; snprintf(nm, sizeof nm, "%.*s", (int)(L < sizeof nm ? L : sizeof nm - 1), b);
        bool here = !strcmp(u->fdir_sid, u->pn[pi].ref); if (!here) u->fdir[0] = 0;
        size_t L2 = strlen(nm); if (!L2) return true;
        if (!strcmp(nm, "../")) { char *sl = strrchr(u->fdir, '/'); if (sl) *sl = 0; else u->fdir[0] = 0; }
        else if (nm[L2 - 1] == '/') { /* into the folder (the host keeps paths inside the session folder) */
            nm[L2 - 1] = 0; char nd[512]; int k2 = u->fdir[0] ? snprintf(nd, sizeof nd, "%s/%s", u->fdir, nm) : snprintf(nd, sizeof nd, "%s", nm);
            if (k2 < 0 || (size_t)k2 >= sizeof nd) return true;
            cpy(u->fdir, sizeof u->fdir, nd);
        } else { char fp[1100]; if (u->fdir[0]) snprintf(fp, sizeof fp, "%s/%s", u->fdir, nm); else snprintf(fp, sizeof fp, "%s", nm); cpy(u->fdir_sid, sizeof u->fdir_sid, u->pn[pi].ref); ed_open_file(u, u->pn[pi].ref, fp); return true; }
        cpy(u->fdir_sid, sizeof u->fdir_sid, u->pn[pi].ref); aa_ui_refresh(u);
        return true;
    }
    case H_EDSAVE: ed_save(u); return true;
    case H_NBLK: if (t->idx >= 0 && t->idx < u->nnb && t->idx != u->ne_blk) {
        char want[24]; cpy(want, sizeof want, u->nb[t->idx].id); /* the block clicked, by id: saving the previous one reloads the list */
        if (u->ne_blk >= 0 && u->ne_buf[0] != '/') ne_save(u, NULL);
        int at = -1; for (int k2 = 0; k2 < u->nnb; k2++) if (!strcmp(u->nb[k2].id, want)) at = k2;
        if (at < 0) return true;
        if (u->nb[at].cut) { snprintf(u->status, sizeof u->status, "This block is too long to edit here; edit it on the computer."); u->ne_blk = -1; return true; }
        u->ne_blk = at; cpy(u->ne_id, sizeof u->ne_id, u->nb[at].id); u->ne_rev = u->nb[at].rev; u->ne_dirty = false;
        cpy(u->ne_buf, sizeof u->ne_buf, u->nb[at].text); u->ne_len = strlen(u->ne_buf);
    } return true;
    case H_NCHECK: if (t->idx >= 0 && t->idx < u->nnb) {
        aa_buf q = {0}; aa_buf_puts(&q, "{\"note_id\":"); jesc(&q, u->nt_id); aa_buf_puts(&q, ",\"block_id\":"); jesc(&q, u->nb[t->idx].id);
        aa_buf_printf(&q, ",\"checked\":%s,\"base_rev\":%d}", u->nb[t->idx].checked ? "false" : "true", u->nb[t->idx].rev);
        aj *r = call(u, "notes.update_block", aa_buf_cstr(&q), true); aa_buf_free(&q); aj_free(r); aa_ui_refresh(u);
    } return true;
    case H_NADD: {
        aa_buf q = {0}; aa_buf_puts(&q, "{\"note_id\":"); jesc(&q, u->nt_id); aa_buf_puts(&q, ",\"blocks\":[{\"type\":\"paragraph\",\"text\":\"\"}]}");
        if (u->nb_more) { snprintf(u->status, sizeof u->status, "This note is too long to add to here; add on the computer."); aa_buf_free(&q); return true; }
        aj *r = call(u, "notes.append", aa_buf_cstr(&q), true); aa_buf_free(&q); bool ok = r && aj_bool(r, "ok", false);
        char nid2[24] = ""; int nrev = 0;
        for (const aj *bk = ok && aj_get(aj_get(r, "note"), "blocks") ? aj_get(aj_get(r, "note"), "blocks")->child : NULL; bk; bk = bk->next) { cpy(nid2, sizeof nid2, aj_str(bk, "id", "")); nrev = (int)aj_num(bk, "rev", 0); } /* the new block is the last */
        aj_free(r);
        aa_ui_refresh(u);
        for (int k2 = 0; k2 < u->nnb && nid2[0]; k2++) if (!strcmp(u->nb[k2].id, nid2)) { u->ne_blk = k2; cpy(u->ne_id, sizeof u->ne_id, nid2); u->ne_rev = nrev; u->ne_buf[0] = 0; u->ne_len = 0; u->ne_dirty = false; }
        return true;
    }
    case H_NTYPE: if (t->idx >= 0 && t->idx < N_NTYPES && u->ne_blk >= 0) ne_save(u, NTYPES[t->idx][0]); return true;
    case H_EDCLOSE: u->ed_open = false; return true;
    case H_SRVOPEN: case H_SRVSTOP: case H_SRVREL: {
        if (t->kind == H_SRVSTOP ? !t->ref[0] : t->rev <= 0) return true;
        char q[160]; aj *r;
        if (t->kind == H_SRVSTOP) { aa_buf b = {0}; aa_buf_puts(&b, "{\"action\":\"cancel\",\"job_id\":"); jesc(&b, t->ref); aa_buf_putc(&b, '}'); r = call(u, "project.script", aa_buf_cstr(&b), true); aa_buf_free(&b); }
        else { snprintf(q, sizeof q, "{\"port\":%d}", t->rev); r = call(u, t->kind == H_SRVOPEN ? (u->remote ? "ports.forward" : "open.preview") : "ports.release", q, true); } /* a phone gets a forward to itself */
        if (r && aj_bool(r, "ok", false) && t->kind == H_SRVOPEN && u->remote) {
            const char *fu = aj_str(r, "url", "");
            if (!strncmp(fu, "http://", 7) && strlen(fu) < sizeof u->open_url) { cpy(u->open_url, sizeof u->open_url, fu); u->open_ready = true; snprintf(u->status, sizeof u->status, "Opening in this device's browser (the link works for 8 hours)."); }
        } else if (r && aj_bool(r, "ok", false)) snprintf(u->status, sizeof u->status, "%s", t->kind == H_SRVOPEN ? "Opened in your browser." : t->kind == H_SRVSTOP ? "Stopped." : "Port released.");
        aj_free(r); aa_ui_refresh(u); return true;
    }
    case H_ENV: { /* F053: bound to the session drawn */
        if (strcmp(t->ref, u->sel)) return true;
        aa_buf q = {0}; aa_buf_puts(&q, "{\"action\":\"env\",\"session_id\":"); jesc(&q, t->ref);
        if (t->idx == 1) env_save(u, &q); else {
            aa_buf_putc(&q, '}'); aj *r = call(u, "project.script", aa_buf_cstr(&q), true);
            if (r && aj_bool(r, "ok", false)) {
                aa_buf b = {0}; for (const aj *e = aj_get(r, "vars") ? aj_get(r, "vars")->child : NULL; e; e = e->next) if (e->t == AJ_STR) { if (b.n) aa_buf_putc(&b, ' '); aa_buf_printf(&b, "%s=%s", e->key, e->s); }
                cpy(u->env_buf, sizeof u->env_buf, aa_buf_cstr(&b)); aa_buf_free(&b); cpy(u->env_sid, sizeof u->env_sid, t->ref); u->env_on = true;
            }
            aj_free(r);
        }
        aa_buf_free(&q); return true;
    }
    case H_STARTALL: {
        aa_buf q = {0}; aa_buf_puts(&q, "{\"action\":\"start_all\",\"session_id\":"); jesc(&q, t->ref); aa_buf_putc(&q, '}');
        aj *r = call(u, "project.script", aa_buf_cstr(&q), true); aa_buf_free(&q);
        if (r && aj_bool(r, "ok", false)) snprintf(u->status, sizeof u->status, "Started; scripts that wait start when the one before succeeds.");
        aj_free(r); aa_ui_refresh(u); return true;
    }
    case H_SETUPRETRY: { /* F052: bound to the session drawn */
        aa_buf q = {0}; aa_buf_puts(&q, "{\"action\":\"session_setup\",\"session_id\":"); jesc(&q, t->ref); aa_buf_putc(&q, '}');
        aj *r = call(u, "project.script", aa_buf_cstr(&q), true); aa_buf_free(&q);
        if (r && aj_bool(r, "ok", false)) snprintf(u->status, sizeof u->status, "Setup started; your task goes when it succeeds.");
        aj_free(r); aa_ui_refresh(u); return true;
    }
    case H_MOVEBACK: { /* F096, bound to the session drawn */
        if (strcmp(t->ref, u->sel)) return true;
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, t->ref); aa_buf_putc(&a, '}');
        snprintf(u->status, sizeof u->status, "Bringing the work back…");
        aj *r = call(u, "session.migrate_back", a.p, true); aa_buf_free(&a);
        if (r && aj_bool(r, "ok", false)) snprintf(u->status, sizeof u->status, "Back here in %.300s; the next message starts the agent here.", aj_str(r, "cwd", ""));
        aj_free(r); aa_ui_refresh(u); return true; }
    case H_SURFACE: { /* F017, bound to the session drawn; rev: it was a terminal */
        if (strcmp(t->ref, u->sel)) return true;
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, t->ref); aa_buf_puts(&a, t->rev ? ",\"surface\":\"chat\"}" : ",\"surface\":\"terminal\"}");
        aj *r = call(u, "session.surface", a.p, true); aa_buf_free(&a);
        if (r && aj_bool(r, "ok", false) && !aj_bool(r, "switched", false) && aj_get(r, "handoff")) snprintf(u->status, sizeof u->status, "%.300s", aj_str(aj_get(r, "handoff"), "label", "This agent cannot reopen the conversation as a terminal."));
        u->term_on = false; u->find_on = false; u->steps_on = false; u->changes = false;
        aj_free(r); aa_ui_refresh(u); return true; }
    case H_DISCON: { /* the person's explicit opt-in */
        aj *r = call(u, "settings.set", "{\"layer\":\"user\",\"key\":\"discovery.external\",\"value\":\"true\"}", true); aj_free(r); disc_load(u); return true; }
    case H_DISCIMP: { /* bound to the session drawn: a reload can reorder the rows */
        if (t->idx >= u->ndisc || strcmp(t->ref, u->disc[t->idx].id)) return true;
        const char *sid = u->disc[t->idx].imported; aj *r = NULL;
        if (!sid[0]) {
            aa_buf a = {0}; aa_buf_puts(&a, "{\"agent\":"); jesc(&a, u->disc[t->idx].agent); aa_buf_puts(&a, ",\"native_id\":"); jesc(&a, t->ref); aa_buf_putc(&a, '}');
            r = call(u, "sessions.import", a.p, true); aa_buf_free(&a);
            sid = r && aj_bool(r, "ok", false) ? aj_str(aj_get(r, "session"), "id", "") : "";
            if (*sid && aj_bool(r, "read_only", false)) snprintf(u->status, sizeof u->status, "Imported read-only: that session is still in use elsewhere.");
        }
        if (*sid) { cpy(u->sel, sizeof u->sel, sid); u->view = V_WORK; u->detail = true; u->tr_scroll = 0; }
        aj_free(r); aa_ui_refresh(u); return true; }
    case H_PALDATE: if (u->pal && t->idx >= 0 && t->idx < 4) { /* drop the query's date words, then add the chosen one */
        static const char *const dw[4] = { "", "since:1d", "since:7d", "since:30d" };
        char nq[sizeof u->pq]; size_t nl = 0;
        for (const char *w = u->pq; *w; ) {
            while (*w == ' ') w++;
            size_t wl = strcspn(w, " "); if (!wl) break;
            if (strncmp(w, "since:", 6) && strncmp(w, "before:", 7) && nl + wl + 1 < sizeof nq) { if (nl) nq[nl++] = ' '; memcpy(nq + nl, w, wl); nl += wl; }
            w += wl;
        }
        if (*dw[t->idx] && nl + strlen(dw[t->idx]) + 1 < sizeof nq) { if (nl) nq[nl++] = ' '; memcpy(nq + nl, dw[t->idx], strlen(dw[t->idx])); nl += strlen(dw[t->idx]); }
        nq[nl] = 0; memcpy(u->pq, nq, nl + 1); u->pql = nl; pal_update(u);
    } return true;
    case H_TERM: u->term_on = !u->term_on; u->steps_on = false; u->changes = false; u->find_on = false; if (u->term_on) term_load(u); return true;
    case H_STEPS: u->steps_on = !u->steps_on; u->term_on = false; u->changes = false; u->st_open = -1; free(u->st_out); u->st_out = NULL;
        if (u->steps_on) { u->st_page = 0; steps_load(u); if (u->nsf) { u->st_page = u->sf[0] / ST_PAGE; steps_load(u); step_open(u, u->sf[0]); } } /* opens on the first failure */
        return true;
    case H_STPAGE: u->st_page += t->idx; if (u->st_page < 0) u->st_page = 0; if (u->st_pages && u->st_page >= u->st_pages) u->st_page = u->st_pages - 1; steps_load(u); return true;
    case H_STFAIL: u->st_page = t->idx / ST_PAGE; steps_load(u); step_open(u, t->idx); return true;
    case H_STEP: step_open(u, t->idx); return true;
    case H_FSTAGE: git_file(u, "git.stage", t->idx); return true;
    case H_RESOLVE: { int i = t->idx / 3, k = t->idx % 3;
        if (i >= u->nfiles || strncmp(t->ref, u->files[i].path, sizeof t->ref - 1)) return true;
        static const char *const take[3] = { "ours", "theirs", "edited" };
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"path\":"); jesc(&a, u->files[i].path); aa_buf_puts(&a, ",\"take\":\""); aa_buf_puts(&a, take[k]); aa_buf_puts(&a, "\"}");
        aj_free(call(u, "git.resolve", a.p, true)); aa_buf_free(&a); aa_ui_refresh(u); return true; }
    case H_OPENEXT: {
        if (t->idx >= 0 && (t->idx >= u->nfiles || strncmp(t->ref, u->files[t->idx].path, sizeof t->ref - 1))) return true;
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"path\":"); jesc(&a, t->idx >= 0 ? u->files[t->idx].path : "."); if (t->idx >= 0) aa_buf_puts(&a, ",\"relative_to\":\"checkout\""); aa_buf_putc(&a, '}');
        aj *r = call(u, "open.editor", a.p, true); aa_buf_free(&a);
        if (r && aj_bool(r, "ok", false)) snprintf(u->status, sizeof u->status, "Opened in your editor.");
        aj_free(r); return true; }
    case H_GCONT: {
        if (t->idx == 1 && !(u->abort_armed && now_ms() - u->abort_armed < 5000)) { u->abort_armed = now_ms(); return true; }
        u->abort_armed = 0;
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); if (t->idx == 1) aa_buf_puts(&a, ",\"abort\":true"); aa_buf_putc(&a, '}');
        aj *r = call(u, "git.merge_continue", a.p, true); aa_buf_free(&a);
        if (r && aj_bool(r, "ok", false)) { const char *st2 = aj_str(r, "state", ""); snprintf(u->status, sizeof u->status, !strcmp(st2, "done") ? "Finished." : !strcmp(st2, "aborted") ? "Aborted: the checkout is back as it was." : "Stopped again on conflicts at the next commit."); }
        aj_free(r); aa_ui_refresh(u); return true; }
    case H_FOPEN: if (t->idx < u->nfiles) {
        if (!strcmp(u->hk_path, u->files[t->idx].path)) u->hk_path[0] = 0;
        else { cpy(u->hk_path, sizeof u->hk_path, u->files[t->idx].path); u->hk_staged = !u->files[t->idx].unstaged; }
        u->hk_confirm[0] = 0; hunks_load(u);
    } return true;
    case H_DSPLIT: u->dsplit = !u->dsplit; return true;
    case H_HCOLLAPSE: {
        if (t->idx < 0 || t->idx >= u->nhk || strcmp(t->ref, u->hk[t->idx].id)) return true; /* the list changed under the click */
        for (int i = 0; i < u->nhkcol; i++) if (!strcmp(u->hk_col[i], t->ref)) { memmove(u->hk_col[i], u->hk_col[i + 1], (size_t)(u->nhkcol - i - 1) * sizeof u->hk_col[0]); u->nhkcol--; return true; }
        if (u->nhkcol == 32) { memmove(u->hk_col[0], u->hk_col[1], 31 * sizeof u->hk_col[0]); u->nhkcol--; }
        snprintf(u->hk_col[u->nhkcol++], sizeof u->hk_col[0], "%s", t->ref); return true;
    }
    case H_HTOGGLE: u->hk_staged = !u->hk_staged; u->hk_confirm[0] = 0; hunks_load(u); return true;
    case H_HUNSTAGE: case H_HDISCARD: if (t->idx < u->nhk && !strcmp(t->ref, u->hk[t->idx].id)) { /* the hunk drawn under the pointer, not whatever is at that position now */
        if (t->kind == H_HDISCARD && !hunk_armed(u, t->idx)) { cpy(u->hk_confirm, sizeof u->hk_confirm, u->hk[t->idx].id); cpy(u->hk_confirm_sid, sizeof u->hk_confirm_sid, u->sel); cpy(u->hk_confirm_path, sizeof u->hk_confirm_path, u->hk_path); u->hk_confirm_at = now_ms(); return true; }
        u->hk_confirm[0] = 0;
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"path\":"); jesc(&a, u->hk_path); aa_buf_puts(&a, ",\"hunk_id\":"); jesc(&a, u->hk[t->idx].id); aa_buf_putc(&a, '}');
        aj_free(call(u, t->kind == H_HDISCARD ? "git.discard" : "git.unstage", a.p, true)); aa_buf_free(&a); aa_ui_refresh(u);
    } return true;
    case H_HSTAGE: if (t->idx < u->nhk && !strcmp(t->ref, u->hk[t->idx].id)) {
        aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->sel); aa_buf_puts(&a, ",\"path\":"); jesc(&a, u->hk_path); aa_buf_puts(&a, ",\"hunk_id\":"); jesc(&a, u->hk[t->idx].id); aa_buf_putc(&a, '}');
        aj_free(call(u, "git.stage", a.p, true)); aa_buf_free(&a); aa_ui_refresh(u);
    } return true;
    case H_FUNSTAGE: git_file(u, "git.unstage", t->idx); return true;
    case H_REVIEW: review(u, t->idx == 0); return true;
    case H_COMMIT: commit(u); return true;
    case H_PALBG: pal_close(u, true); return true;
    case H_PALBOX: return true;
    case H_PALROW: pal_activate(u, t->idx); return true;
    default: return false;
    }
}
static int hit_at(aa_ui *u, double x, double y) {
    for (int i = u->nhits - 1; i >= 0; i--) { hit_t *t = &u->hits[i]; if (x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h) return i; }
    return -1;
}
/* F011: a press within 5 px of a pane edge inside the panes area (not the area's own border) grabs that divider */
static bool on_divider(const aa_ui *u, double x, double y) {
    if (u->view != V_WORK || u->compact || u->npn < 2 || u->pa_w <= 0 || x < u->pa_x || y < u->pa_y || x > u->pa_x + u->pa_w || y > u->pa_y + u->pa_h) return false;
    for (int i = 0; i < u->npn; i++) {
        double px = u->pa_x + u->pa_w * u->pn[i].x / 1000.0, py = u->pa_y + u->pa_h * u->pn[i].y / 1000.0, r = px + u->pa_w * u->pn[i].w / 1000.0, b = py + u->pa_h * u->pn[i].h / 1000.0;
        if (r < u->pa_x + u->pa_w - 2 && fabs(x - r) <= 5 && y >= py && y <= b) return true;
        if (b < u->pa_y + u->pa_h - 2 && fabs(y - b) <= 5 && x >= px && x <= r) return true;
    }
    return false;
}
static void divider_op(aa_ui *u, const char *op, double x, double y) { /* the host moves the divider; its answer is the new layout */
    char a[200]; snprintf(a, sizeof a, "{\"name\":\"main\",\"op\":\"%s\",\"x\":%d,\"y\":%d,\"w\":1000,\"h\":1000,\"gap\":0}", op,
                          (int)((x - u->pa_x) / u->pa_w * 1000), (int)((y - u->pa_y) / u->pa_h * 1000));
    aj *r = call(u, "layout.edit", a, true);
    if (r) layout_take(u, r); else if (strcmp(op, "drag_move")) u->pdrag = false;
}
bool aa_ui_pointer(aa_ui *u, aa_ptr kind, double x, double y) {
    int i = kind == AA_PTR_LEAVE ? -1 : hit_at(u, x, y);
    if (u->pdrag) { /* a held divider follows the pointer; released, the host keeps it (undo puts it back); leaving the window cancels */
        if (kind == AA_PTR_MOVE) divider_op(u, "drag_move", x, y);
        else { divider_op(u, kind == AA_PTR_UP ? "drag_end" : "drag_cancel", x, y); u->pdrag = false; u->pressed = -1; }
        return true;
    }
    if (u->ttab >= 0) { /* F011: a held tab moved onto another pane goes there; a still press is an ordinary click */
        int over = -1;
        for (int k = 0; k < u->npn && u->pa_w > 0; k++) { double px = u->pa_x + u->pa_w * u->pn[k].x / 1000.0, py = u->pa_y + u->pa_h * u->pn[k].y / 1000.0;
            if (x >= px && x < px + u->pa_w * u->pn[k].w / 1000.0 && y >= py && y < py + u->pa_h * u->pn[k].h / 1000.0) over = k; }
        int from = u->ttab / 8;
        if (kind == AA_PTR_MOVE) {
            if (!u->ttab_moved && (fabs(x - u->down_x) > 6 || fabs(y - u->down_y) > 6)) u->ttab_moved = true;
            if (u->ttab_moved) { u->tdrop = over != from ? over : -1; return true; }
        } else if (kind == AA_PTR_UP && u->ttab_moved) {
            if (over >= 0 && over != from && from < u->npn) {
                char a[200]; snprintf(a, sizeof a, "{\"name\":\"main\",\"op\":\"move_item\",\"pane\":%d,\"index\":%d,\"target\":%d}", u->pn[from].id, u->ttab % 8, u->pn[over].id);
                aj *r = call(u, "layout.edit", a, true); if (r && aj_bool(r, "ok", false)) layout_take(u, r); else aj_free(r); /* layout_take keeps and frees it */
            }
            u->ttab = u->tdrop = -1; u->ttab_moved = false; u->pressed = -1; return true;
        } else if (kind == AA_PTR_LEAVE) { bool was = u->ttab_moved; u->ttab = u->tdrop = -1; u->ttab_moved = false; if (was) return true; }
        if (kind == AA_PTR_UP) { u->ttab = -1; u->ttab_moved = false; }
    }
    if (kind == AA_PTR_DOWN && i >= 0 && u->hits[i].kind == H_PTAB) { u->ttab = u->hits[i].idx; u->ttab_moved = false; u->tdrop = -1; u->down_x = x; u->down_y = y; }
    if (kind == AA_PTR_DOWN && on_divider(u, x, y)) {
        aj *r = NULL; char a[200];
        snprintf(a, sizeof a, "{\"name\":\"main\",\"op\":\"drag_begin\",\"x\":%d,\"y\":%d,\"w\":1000,\"h\":1000,\"gap\":0}", (int)((x - u->pa_x) / u->pa_w * 1000), (int)((y - u->pa_y) / u->pa_h * 1000));
        if ((r = call(u, "layout.edit", a, true))) { layout_take(u, r); u->pdrag = true; u->pressed = -1; return true; }
    }
    if (u->tdrag >= 0 && u->tdrag < u->ntl) { /* F012: a held tile follows the pointer once it moves; released, the host keeps its place */
        double z = u->cvz > 0 ? u->cvz : 1;
        if (kind == AA_PTR_MOVE && !u->tdragging && u->touch && now_ms() - u->down_ms < 400) u->tdrag = -1; /* touch: a quick move pans; a held tile drags */
        else if (kind == AA_PTR_MOVE) {
            if (!u->tdragging && (fabs(x - u->down_x) > 6 || fabs(y - u->down_y) > 6)) u->tdragging = true;
            if (u->tdragging) { u->tl[u->tdrag].x = u->cvx + x / z - u->tdx; u->tl[u->tdrag].y = u->cvy + (y - 36) / z - u->tdy; return true; }
        } else if (kind == AA_PTR_LEAVE) { u->tdrag = -1; if (u->tdragging) { u->tdragging = false; canvas_fetch(u); return true; } } /* cancelled: back to where it was */
        else if (kind == AA_PTR_UP && u->tdragging) {
            aa_buf a = {0}; aa_buf_puts(&a, "{\"session_id\":"); jesc(&a, u->tl[u->tdrag].id);
            aa_buf_printf(&a, ",\"op\":\"move\",\"x\":%.1f,\"y\":%.1f}", u->tl[u->tdrag].x, u->tl[u->tdrag].y);
            aj_free(call(u, "canvas.tile", a.p, true)); aa_buf_free(&a);
            u->tdrag = -1; u->tdragging = false; u->pressed = -1; canvas_fetch(u); return true;
        }
    }
    if (kind == AA_PTR_UP) { u->tdrag = -1; u->tdragging = false; }
    if (kind == AA_PTR_MOVE && u->drag_from >= 0 && !u->compact) { /* a held press on a session row that moves becomes a drag */
        if (!u->dragging && fabs(y - u->down_y) > 6) u->dragging = true;
        if (u->dragging) { u->drag_y = y; return true; }
    }
    if (kind == AA_PTR_LEAVE) { u->dragging = false; u->drag_from = -1; }
    if (kind == AA_PTR_MOVE || kind == AA_PTR_LEAVE) { bool ch = i != u->hover; u->hover = i; return ch; }
    if (kind == AA_PTR_DOWN && u->view == V_CANVAS && i >= 0 && u->hits[i].kind == H_TILE && u->hits[i].idx < u->ntl) {
        double z = u->cvz > 0 ? u->cvz : 1; int k = u->hits[i].idx;
        u->tdrag = k; u->tdragging = false; u->down_x = x;
        u->tdx = u->cvx + x / z - u->tl[k].x; u->tdy = u->cvy + (y - 36) / z - u->tl[k].y;
    }
    if (kind == AA_PTR_DOWN) { u->pressed = i; u->drag_from = i >= 0 && u->hits[i].kind == H_SESSION && !u->grouped ? u->hits[i].idx : -1; /* the person's order is set in the ungrouped list */ u->down_y = y; u->down_ms = now_ms(); u->dragging = false; u->drag_to = -1; return false; }
    if (u->dragging) { int f = u->drag_from, t2 = u->drag_to; u->dragging = false; u->drag_from = u->drag_to = -1; u->pressed = -1; reorder(u, f, t2); return true; }
    u->drag_from = -1;
    /* fires on release inside the same target (design: Pressed) */
    bool r = false;
    if (i >= 0 && i == u->pressed && u->touch && u->hits[i].kind == H_SESSION && now_ms() - u->down_ms >= 500) { /* F005 long press on touch: select, do not open */
        msel_toggle(u, u->hits[i].ref); u->pressed = -1; return true;
    }
    if (i >= 0 && i == u->pressed) { hit_t t = u->hits[i]; u->input_focus = false; r = activate(u, &t); }
    u->pressed = -1;
    return r;
}
bool aa_ui_dragging(const aa_ui *u) { return u->tdragging; }
bool aa_ui_scroll(aa_ui *u, double x, double y, double dy) {
    double lw = u->compact ? u->W : (u->W < 720 ? 220 : 260);
    bool in_list = u->view == V_WORK && (u->compact ? !u->detail : x < lw);
    (void)y;
    if (u->view == V_CANVAS && (u->pmods & (AA_MOD_CTRL | AA_MOD_CMD))) { double f = 1 + dy * 0.004; canvas_zoom_at(u, f < 0.5 ? 0.5 : f > 2 ? 2 : f, x, y); return true; } /* Ctrl/Cmd + wheel zooms about the pointer (desktops without a pinch) */
    if (u->view == V_CANVAS) { u->cvy -= dy / (u->cvz > 0 ? u->cvz : 1); canvas_fetch(u); return true; } /* pans; the host sends the tiles now in view */
    if (in_list) { u->list_scroll -= dy; if (u->list_scroll < 0) u->list_scroll = 0; }
    else { u->tr_scroll += dy; if (u->tr_scroll < 0) u->tr_scroll = 0; }
    return true;
}
static size_t prev_cp(const char *s, size_t i) { if (!i) return 0; i--; while (i && ((unsigned char)s[i] & 0xC0) == 0x80) i--; return i; }
static size_t next_cp(const char *s, size_t n, size_t i) { if (i >= n) return n; i++; while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) i++; return i; }
/* Keyboard shortcuts act only on the approval panel drawn in the last frame, unchanged since, and
 * shown for at least 600 ms (a request appearing mid-keystroke cannot be approved by accident). */
static dec_t *shown_decision(aa_ui *u) {
    if (u->stale || !u->shown_drawn || u->view != V_WORK || !u->shown_dec[0]) return NULL;
    dec_t *d = dec_by_id(u, u->shown_dec);
    if (!d || d->rev != u->shown_rev || now_ms() - u->shown_since < 600) return NULL;
    return d;
}
bool aa_ui_key(aa_ui *u, aa_key k, int mods) {
    if (u->pal) return pal_key(u, k);
    if (ne_active(u) && !(mods & (AA_MOD_CMD | AA_MOD_CTRL))) { /* F070: the block being edited has the keys */
        if (k == AA_KEY_ENTER) {
            if (u->ne_buf[0] == '/') { for (int i = 0; i < N_NTYPES; i++) if (ntype_match(u, i)) { ne_save(u, NTYPES[i][0]); return true; } return true; }
            ne_save(u, NULL); return true;
        }
        if (k == AA_KEY_ESCAPE) { u->ne_blk = -1; return true; }
        if (k == AA_KEY_BACKSPACE && u->ne_len) { u->ne_len = prev_cp(u->ne_buf, u->ne_len); u->ne_buf[u->ne_len] = 0; u->ne_dirty = true; return true; }
    }
    if (ed_active(u) && !u->ed_ro && !(mods & (AA_MOD_CMD | AA_MOD_CTRL))) { /* F072: the open file has the keys */
        char *t = u->ed_text; size_t c = u->ed_caret;
        bool mv = k == AA_KEY_LEFT || k == AA_KEY_RIGHT || k == AA_KEY_UP || k == AA_KEY_DOWN || k == AA_KEY_HOME || k == AA_KEY_END;
        if (mv) { if (!(mods & AA_MOD_SHIFT)) u->ed_anc = ED_NOSEL; else if (u->ed_anc == ED_NOSEL) u->ed_anc = c; } /* Shift extends the selection */
        { size_t a, b; if ((k == AA_KEY_BACKSPACE || k == AA_KEY_DELETE) && ed_sel(u, &a, &b)) { ed_del_sel(u); return true; } }
        if (k == AA_KEY_ESCAPE && u->ed_anc != ED_NOSEL) { u->ed_anc = ED_NOSEL; return true; }
        if (k == AA_KEY_ENTER) { ed_insert(u, "\n", 1); return true; }
        if (k == AA_KEY_BACKSPACE && c) { size_t p = prev_cp(t, c); memmove(t + p, t + c, u->ed_len - c + 1); u->ed_len -= c - p; u->ed_caret = p; u->ed_dirty = true; return true; }
        if (k == AA_KEY_DELETE && c < u->ed_len) { size_t q = c + 1; while (q < u->ed_len && ((unsigned char)t[q] & 0xC0) == 0x80) q++; memmove(t + c, t + q, u->ed_len - q + 1); u->ed_len -= q - c; u->ed_dirty = true; return true; }
        if (k == AA_KEY_LEFT) { u->ed_caret = prev_cp(t, c); return true; }
        if (k == AA_KEY_RIGHT) { if (c < u->ed_len) { c++; while (c < u->ed_len && ((unsigned char)t[c] & 0xC0) == 0x80) c++; } u->ed_caret = c; return true; }
        size_t ls = c; while (ls && t[ls - 1] != '\n') ls--; /* start of the caret's line */
        size_t le = c; while (le < u->ed_len && t[le] != '\n') le++;
        if (k == AA_KEY_HOME) { u->ed_caret = ls; return true; }
        if (k == AA_KEY_END) { u->ed_caret = le; return true; }
        if (k == AA_KEY_UP || k == AA_KEY_DOWN) { /* the same byte column on the line above or below, on a character boundary */
            size_t col = c - ls, ns, ne;
            if (k == AA_KEY_UP) { if (!ls) { u->ed_caret = 0; return true; } ne = ls - 1; ns = ne; while (ns && t[ns - 1] != '\n') ns--; }
            else { if (le >= u->ed_len) { u->ed_caret = u->ed_len; return true; } ns = le + 1; ne = ns; while (ne < u->ed_len && t[ne] != '\n') ne++; }
            size_t nc = ns + (col < ne - ns ? col : ne - ns); while (nc > ns && ((unsigned char)t[nc] & 0xC0) == 0x80) nc--;
            u->ed_caret = nc; return true;
        }
        if (k == AA_KEY_ESCAPE && !u->ed_dirty) { u->ed_open = false; return true; }
    }
    if (u->find_on && u->term_on && u->view == V_WORK) { /* the find bar has the keys */
        if (k == AA_KEY_ENTER) find_run(u);
        else if (k == AA_KEY_ESCAPE) { u->find_on = false; u->fq[0] = 0; u->nfm = 0; }
        else if (k == AA_KEY_BACKSPACE) { size_t L = strlen(u->fq); if (L) u->fq[prev_cp(u->fq, L)] = 0; }
        return true;
    }
    if (u->env_on && u->view == V_WORK && !strcmp(u->env_sid, u->sel)) { /* the variables field has the keys */
        if (k == AA_KEY_ENTER) { aa_buf q = {0}; aa_buf_puts(&q, "{\"action\":\"env\",\"session_id\":"); jesc(&q, u->env_sid); env_save(u, &q); aa_buf_free(&q); }
        else if (k == AA_KEY_ESCAPE) u->env_on = false;
        else if (k == AA_KEY_BACKSPACE) { size_t L = strlen(u->env_buf); if (L) u->env_buf[prev_cp(u->env_buf, L)] = 0; }
        return true;
    }
    if (u->view == V_SETTINGS && u->set_edit >= 0) { /* the value field has the keys */
        if (k == AA_KEY_ENTER) { int i = u->set_edit; u->set_edit = -1; setting_put(u, i, u->set_buf); }
        else if (k == AA_KEY_ESCAPE) u->set_edit = -1;
        else if (k == AA_KEY_BACKSPACE) { size_t L = strlen(u->set_buf); if (L) u->set_buf[prev_cp(u->set_buf, L)] = 0; }
        return true;
    }
    if (u->view == V_CANVAS && !(mods & (AA_MOD_CMD | AA_MOD_CTRL))) {
        double step = 120 / (u->cvz > 0 ? u->cvz : 1);
        switch (k) {
        case AA_KEY_LEFT: u->cvx -= step; canvas_fetch(u); return true;
        case AA_KEY_RIGHT: u->cvx += step; canvas_fetch(u); return true;
        case AA_KEY_UP: u->cvy -= step; canvas_fetch(u); return true;
        case AA_KEY_DOWN: u->cvy += step; canvas_fetch(u); return true;
        case AA_KEY_ESCAPE: u->view = V_WORK; return true;
        default: break;
        }
    }
    bool cmd = mods & (AA_MOD_CMD | AA_MOD_CTRL);
    dec_t *d = shown_decision(u);
    if (cmd && (k == AA_KEY_ENTER || k == AA_KEY_BACKSPACE)) {
        if (d && strcmp(d->kind, "question") && (k == AA_KEY_BACKSPACE || !d->cut)) resolve(u, d, k == AA_KEY_ENTER);
        return true; /* never falls through to send */
    }
    if (u->nmc && u->view == V_WORK && (k == AA_KEY_TAB || k == AA_KEY_UP || k == AA_KEY_DOWN || k == AA_KEY_ESCAPE)) { /* the suggestion list has the keys */
        if (k == AA_KEY_TAB) mention_take(u, u->mci);
        else if (k == AA_KEY_UP) u->mci = u->mci > 0 ? u->mci - 1 : u->nmc - 1;
        else if (k == AA_KEY_DOWN) u->mci = (u->mci + 1) % u->nmc;
        else { u->nmc = 0; u->mc_hide = u->caret + 1; }
        return true;
    }
    switch (k) {
    case AA_KEY_ENTER: if (mods & AA_MOD_SHIFT) { if (u->in_len + 1 < sizeof u->input) { memmove(u->input + u->caret + 1, u->input + u->caret, u->in_len - u->caret); u->input[u->caret++] = '\n'; u->in_len++; } } else submit(u); return true;
    case AA_KEY_BACKSPACE: if (u->caret) { size_t p = prev_cp(u->input, u->caret); memmove(u->input + p, u->input + u->caret, u->in_len - u->caret); u->in_len -= u->caret - p; u->caret = p; } return true;
    case AA_KEY_DELETE: if (u->caret < u->in_len) { size_t q = next_cp(u->input, u->in_len, u->caret); memmove(u->input + u->caret, u->input + q, u->in_len - q); u->in_len -= q - u->caret; } return true;
    case AA_KEY_LEFT: u->caret = prev_cp(u->input, u->caret); return true;
    case AA_KEY_RIGHT: u->caret = next_cp(u->input, u->in_len, u->caret); return true;
    case AA_KEY_HOME: u->caret = 0; return true;
    case AA_KEY_END: u->caret = u->in_len; return true;
    case AA_KEY_UP: case AA_KEY_DOWN: {
        if (u->view == V_NEW) { if (k == AA_KEY_UP && u->proj_sel > 0) u->proj_sel--; if (k == AA_KEY_DOWN && u->proj_sel + 1 < u->nproj) u->proj_sel++; return true; }
        int i = 0; for (; i < u->nss; i++) if (!strcmp(u->ss[i].id, u->sel)) break;
        if (k == AA_KEY_UP && i > 0) i--; else if (k == AA_KEY_DOWN && i + 1 < u->nss) i++;
        if (i < u->nss) { cpy(u->sel, sizeof u->sel, u->ss[i].id); u->tr_scroll = 0; aa_ui_refresh(u); }
        return true;
    }
    case AA_KEY_PAGEUP: u->tr_scroll += u->H * 0.8; return true;
    case AA_KEY_PAGEDOWN: u->tr_scroll -= u->H * 0.8; if (u->tr_scroll < 0) u->tr_scroll = 0; return true;
    case AA_KEY_TAB: if (u->view == V_PAIR) return false; u->view = (u->view + 1) % 3; if (u->view == V_NEW) u->nproj = 0; aa_ui_refresh(u); return true;
    case AA_KEY_ESCAPE: /* false when there is nothing left to close, so a phone's Back can leave the app */
        if (u->path_mode) { u->path_mode = false; cpy(u->input, sizeof u->input, u->stash); u->in_len = u->caret = strlen(u->input); u->status[0] = 0; return true; } /* F050 */
        if (u->redo_kind) { u->redo_kind = 0; u->in_len = u->caret = 0; u->input[0] = 0; snprintf(u->status, sizeof u->status, "Cancelled; nothing was changed."); return true; } /* F027 */
        if (u->view == V_PAIR || (u->view == V_WORK && !u->detail)) return false;
        if (u->view != V_WORK) u->view = V_WORK; else u->detail = false;
        return true;
    default: return false;
    }
}
bool aa_ui_text(aa_ui *u, const char *t) {
    size_t n = strlen(t);
    if (u->view == V_CANVAS && !u->pal && n == 1 && strchr("+=-0", t[0])) { /* zoom keys on the canvas */
        if (t[0] == '0') { u->cv_fit = true; canvas_fetch(u); } else canvas_zoom(u, t[0] == '-' ? 1 / 1.25 : 1.25);
        return true;
    }
    if (ed_active(u) && !u->ed_ro) { ed_insert(u, t, n); return true; } /* F072 */
    if (ne_active(u)) { for (size_t i = 0; i < n && u->ne_len + 1 < sizeof u->ne_buf; i++) if ((unsigned char)t[i] >= 0x20 && t[i] != 0x7f) u->ne_buf[u->ne_len++] = t[i]; u->ne_buf[u->ne_len] = 0; u->ne_dirty = true; return true; } /* F070 */
    if (u->pal) { if (u->pql + n < sizeof u->pq) { memcpy(u->pq + u->pql, t, n); u->pql += n; u->pq[u->pql] = 0; pal_update(u); } return true; }
    if (u->find_on && u->term_on && u->view == V_WORK) { size_t L = strlen(u->fq); for (size_t i = 0; i < n && L + 1 < sizeof u->fq; i++) if ((unsigned char)t[i] >= 0x20 && t[i] != 0x7f) u->fq[L++] = t[i]; u->fq[L] = 0; return true; }
    if (u->env_on && u->view == V_WORK && !strcmp(u->env_sid, u->sel)) { size_t L = strlen(u->env_buf); for (size_t i = 0; i < n && L + 1 < sizeof u->env_buf; i++) if ((unsigned char)t[i] >= 0x20 && t[i] != 0x7f) u->env_buf[L++] = t[i]; u->env_buf[L] = 0; return true; }
    if (u->view == V_SETTINGS && u->set_edit >= 0) { size_t L = strlen(u->set_buf); for (size_t i = 0; i < n && L + 1 < sizeof u->set_buf; i++) if ((unsigned char)t[i] >= 0x20 && t[i] != 0x7f) u->set_buf[L++] = t[i]; u->set_buf[L] = 0; return true; } /* one line, no controls */
    /* number keys answer a question when the composer is empty */
    dec_t *d = shown_decision(u);
    if (!u->in_len && n == 1 && t[0] >= '1' && t[0] <= '9' && d && !strcmp(d->kind, "question") && t[0] - '1' < d->nchoices) { answer(u, d, d->choices[t[0] - '1']); return true; }
    if (u->in_len + n >= sizeof u->input) return false;
    memmove(u->input + u->caret + n, u->input + u->caret, u->in_len - u->caret);
    memcpy(u->input + u->caret, t, n); u->caret += n; u->in_len += n;
    return true;
}
bool aa_ui_input_focused(const aa_ui *u) { return u->input_focus; }
static bool link_param(const char *q, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key), n = 0;
    for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (strncmp(p, key, kl) || p[kl] != '=') continue;
        for (const char *s = p + kl + 1; *s && *s != '&'; s++) {
            int c = (unsigned char)*s;
            if (c == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) { char hx[3] = { s[1], s[2], 0 }; c = (int)strtol(hx, NULL, 16); s += 2; }
            if (!(isalnum(c) || c == '.' || c == ':' || c == '[' || c == ']' || c == '-')) return false; /* addresses and codes only */
            if (n + 1 >= cap) return false;
            out[n++] = (char)c;
        }
        out[n] = 0;
        return n > 0;
    }
    return false;
}
bool aa_ui_pair_link(aa_ui *u, const char *link) {
    static const char pre[] = "aerai://pair?";
    char h[160], c[32];
    if (!u->remote || !link || strncmp(link, pre, sizeof pre - 1)) return false;
    if (!link_param(link + sizeof pre - 1, "h", h, sizeof h) || !link_param(link + sizeof pre - 1, "c", c, sizeof c)) return false;
    if (u->token[0]) { /* never silently swap the paired computer */
        snprintf(u->status, sizeof u->status, "Ignored a pairing link: this device is already paired. Remove it on the host first to pair elsewhere.");
        return false;
    }
    { /* numeric address + port that the token policy would accept */
        char ip[64]; const char *colon = strrchr(h, ':');
        size_t il = colon ? (size_t)(colon - h) : 0;
        if (!colon || il == 0 || il >= sizeof ip || !colon[1]) return false;
        memcpy(ip, h, il); ip[il] = 0;
        char *ipp = ip;
        if (ip[0] == '[' && ip[il - 1] == ']') { ip[il - 1] = 0; ipp = ip + 1; }
        struct sockaddr_storage ss; memset(&ss, 0, sizeof ss);
        struct sockaddr_in *v4 = (struct sockaddr_in *)&ss; struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&ss;
        if (inet_pton(AF_INET, ipp, &v4->sin_addr) == 1) ss.ss_family = AF_INET;
        else if (ipp != ip && inet_pton(AF_INET6, ipp, &v6->sin6_addr) == 1) ss.ss_family = AF_INET6;
        else return false;
        bool lo;
        const char *lan = getenv("AER_AI_ALLOW_LAN");
        if (!aa_remote_private_addr((struct sockaddr *)&ss, &lo) && !(lan && !strcmp(lan, "1"))) return false;
    }
    u->view = V_PAIR;
    int n = snprintf(u->input, sizeof u->input, "%s %s", h, c);
    u->in_len = u->caret = n > 0 ? (size_t)n : 0;
    snprintf(u->status, sizeof u->status, "Check that %s is your computer, then tap Pair.", h);
    return true;
}
void aa_ui_set_window_controls(aa_ui *u, bool on) { u->wm = on; }
int aa_ui_take_wm_action(aa_ui *u) { int a = u->wm_action; u->wm_action = AA_WM_NONE; return a; }
bool aa_ui_is_drag_area(aa_ui *u, double x, double y) { return y < 36 && u->view != V_PAIR && hit_at(u, x, y) < 0; }
size_t aa_ui_describe(aa_ui *u, char *out, size_t n) {
    size_t k = 0;
    #define AP(...) do { int w_ = snprintf(out + k, n > k ? n - k : 0, __VA_ARGS__); if (w_ > 0) k += (size_t)w_; if (k >= n) k = n ? n - 1 : 0; } while (0)
    if (u->view == V_PAIR) AP("Pair with a computer. Field: %.*s. ", (int)u->in_len, u->input);
    if (u->view == V_WORK && u->npn >= 2) AP("Layout: %d panes. ", u->npn);
    if (u->nm) AP("%d selected. ", u->nm);
    if (u->view == V_CANVAS) AP("Canvas: %d of %d sessions in view at %d%%. ", u->ntl, u->cv_total, (int)(u->cvz * 100 + 0.5));
    AP("%d sessions, %d need you. ", u->nss, u->nds);
    sess_t *s = sel_sess(u);
    if (s) AP("Selected: %s, %s, %s. ", s->title, s->agent, state_label(s->state));
    dec_t *d = s ? dec_for(u, s->id) : NULL;
    if (d) AP("%s: %s. ", !strcmp(d->kind, "question") ? "Question" : "Approval needed", d->text[0] ? d->text : d->detail);
    if (u->status[0]) AP("%s", u->status);
    #undef AP
    return k;
}

void *aa_ui_watch_main(void *arg) {
    aa_ui_watch *w = arg;
    aer_ai_client *c = NULL;
    long long seq = -1;
    while (!w->stop) {
        if (!c && (w->url[0] ? aer_ai_connect_remote(w->url, w->token, &c) : aer_ai_connect(w->state_dir, 0, &c)) != AER_AI_OK) { c = NULL; sleep(w->url[0] ? 5 : 1); continue; }
        char args[96]; snprintf(args, sizeof args, "{\"after\":%lld,\"timeout_s\":50}", seq);
        char *out = NULL;
        aer_ai_status s = aer_ai_call(c, "changes.wait", args, 60, &out); /* client timeout > server wait */
        if (s == AER_AI_E_TRANSPORT) { aer_ai_disconnect(c); c = NULL; aer_ai_free(out); sleep(1); continue; }
        const char *e; aj *v = out ? aj_parse(out, strlen(out), &e) : NULL;
        long long ns = AJ_INT(long long, v, "seq", (double)seq);
        aj_free(v); aer_ai_free(out);
        if (ns != seq) { seq = ns; if (w->wake) w->wake(w->ctx); }
    }
    aer_ai_disconnect(c);
    return NULL;
}

/* F068 direct links: navigation only. Known shapes are routed; anything else is refused with a
 * status line and changes nothing (a link can never run a command or change a setting). */
/* a project chosen from outside the form (a link, the palette) goes to the top of the list, which shows only the
 * first 8, and is named in full: what Start will use is always on screen */
static void pick_project(aa_ui *u, int k) {
    if (k < 0 || k >= u->nproj) return;
    if (k > 0) { char t[512]; cpy(t, sizeof t, u->projects[k]); memmove(u->projects[1], u->projects[0], (size_t)k * sizeof u->projects[0]); cpy(u->projects[0], sizeof u->projects[0], t); u->link_mask = 0; }
    u->proj_sel = 0;
    snprintf(u->status, sizeof u->status, "New session in %.400s", u->projects[0]);
}
/* the id right after a link prefix: letters, digits, _ and - only; rest points past it */
static bool link_id(const char *p, char *out, size_t n, const char **rest) {
    size_t L = strcspn(p, "/?#"); if (!L || L >= n) return false;
    for (size_t i = 0; i < L; i++) if (!isalnum((unsigned char)p[i]) && p[i] != '_' && p[i] != '-') return false;
    memcpy(out, p, L); out[L] = 0; *rest = p + L; return true;
}
static bool open_session(aa_ui *u, const char *sid, bool changes) {
    aa_ui_refresh(u);
    for (int i = 0; i < u->nss; i++) if (!strcmp(u->ss[i].id, sid)) {
        cpy(u->sel, sizeof u->sel, sid); u->view = V_WORK; u->detail = true; u->tr_scroll = 0;
        u->changes = changes && u->ss[i].branch[0]; u->steps_on = false; u->term_on = false;
        aa_ui_refresh(u);
        return true;
    }
    snprintf(u->status, sizeof u->status, "That link points to a session this account cannot see.");
    return false;
}
/* F068 links only navigate: open a session (or its changes), a project's new-session form, or a task's first
 * session the account can see. Nothing in a link runs a command or changes a setting; anything else is refused. */
bool aa_ui_open_link(aa_ui *u, const char *link) {
    if (!link) return false;
    if (!strncmp(link, "aerai://pair?", 13)) return aa_ui_pair_link(u, link);
    char id[96]; const char *rest = "";
    if (!strncmp(link, "aerai://session/", 16) && link_id(link + 16, id, sizeof id, &rest)) {
        if (!*rest || *rest == '?' || *rest == '#') return open_session(u, id, false);
        if (!strcmp(rest, "/changes")) return open_session(u, id, true);
    } else if (!strncmp(link, "aerai://project/", 16) && link_id(link + 16, id, sizeof id, &rest) && !*rest) {
        aj *r = call(u, "projects.list", "{}", false); char path[512] = "";
        for (aj *x = r && aj_get(r, "projects") ? aj_get(r, "projects")->child : NULL; x; x = x->next) if (!strcmp(aj_str(x, "id", ""), id)) cpy(path, sizeof path, aj_str(x, "path", ""));
        aj_free(r);
        if (!*path) { snprintf(u->status, sizeof u->status, "That link points to a project this account cannot see."); return false; }
        u->view = V_NEW; u->nproj = 0; aa_ui_refresh(u);
        for (int k = 0; k < u->nproj; k++) if (!strcmp(u->projects[k], path)) { pick_project(u, k); return true; }
        snprintf(u->status, sizeof u->status, "That link points to a project this account cannot see."); return false;
    } else if (!strncmp(link, "aerai://workspace/", 18) && link_id(link + 18, id, sizeof id, &rest) && !*rest) { /* a managed worktree: its session */
        aj *r = call(u, "workspaces.list", "{}", false); bool seen = false;
        for (aj *x = r && aj_get(r, "workspaces") ? aj_get(r, "workspaces")->child : NULL; x && !seen; x = x->next) seen = !strcmp(aj_str(x, "id", ""), id);
        aj_free(r);
        if (seen) return open_session(u, id, false);
        snprintf(u->status, sizeof u->status, "That link points to a workspace this account cannot see."); return false;
    } else if (!strncmp(link, "aerai://task/", 13) && link_id(link + 13, id, sizeof id, &rest) && !*rest) {
        aa_buf a = {0}; aa_buf_puts(&a, "{\"task_id\":"); jesc(&a, id); aa_buf_putc(&a, '}');
        aj *r = call(u, "task.status", a.p, false); aa_buf_free(&a); char sid[64] = "";
        for (aj *x = r && aj_get(r, "repos") ? aj_get(r, "repos")->child : NULL; x && !*sid; x = x->next) cpy(sid, sizeof sid, aj_str(x, "session_id", ""));
        aj_free(r);
        if (*sid) return open_session(u, sid, false);
        snprintf(u->status, sizeof u->status, "That link points to a task this account cannot see."); return false;
    }
    snprintf(u->status, sizeof u->status, "Ignored a link aer ai does not know.");
    return false;
}
