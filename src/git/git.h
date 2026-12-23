/* Git integration by argv-exec of the user's git (never a shell). Worktrees, checkpoints that do
 * not touch the user's index or history, diffs, and guarded restore (F028, F049, F056, F058). */
#ifndef AA_GIT_H
#define AA_GIT_H
#include "core/json.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct { bool is_git; char root[1024]; char branch[256]; char head[64]; bool dirty; } aa_repo;
int aa_git_inspect(const char *path, aa_repo *out); /* 0 ok (is_git may be false) */
/* Run git with argv (no "git" in argv). out may be NULL. Returns exit code, or <0 on spawn error. */
int aa_git(const char *cwd, const char *const *args, aa_buf *out, int timeout_ms);
/* The top folder of the checkout holding cwd (real path): the nearest folder upward with a .git entry,
 * and git must agree; false when a repository's core.worktree points anywhere else. */
bool aa_git_top(const char *cwd, char *out, size_t n);
/* same, with extra environment entries (e.g. GIT_CONFIG_COUNT pins) */
int aa_git_env(const char *cwd, const char *const *args, const char *const *env, aa_buf *out, int timeout_ms);
/* Creates a worktree at dest on new branch from base ("" = HEAD). */
int aa_git_worktree_add(const char *repo, const char *dest, const char *branch, const char *base, aa_buf *err);
/* Removes a managed worktree only if clean and without unpushed work unless force. Returns 0,
 * 1 = refused (reason in err). */
int aa_git_worktree_remove(const char *repo, const char *wt, bool force, aa_buf *err);
/* Snapshot of the full working tree (tracked + untracked, honouring .gitignore) as a commit object
 * that is not on any branch, using a temporary index. The user's index/HEAD are untouched. */
/* Resolves the git executable once; call before using git from several threads. */
void aa_git_prepare(void);
int aa_git_checkpoint(const char *wt, char sha[64]);
/* Diff between two checkpoints/commits (or "WORKTREE" for the live tree via a fresh checkpoint). */
int aa_git_diff(const char *wt, const char *a, const char *b, bool stat_only, aa_buf *out);
/* Paths that differ between a and b. */
int aa_git_changed_paths(const char *wt, const char *a, const char *b, aa_buf *out);
/* Restores the working tree to checkpoint `to`. Refuses (returns 1) if any path changed since
 * checkpoint `expected_current` (manual edits after the turn) unless force; before restoring it
 * writes a recovery checkpoint into recovery_sha. */
int aa_git_restore(const char *wt, const char *to, const char *expected_current, bool force, char recovery_sha[64], aa_buf *err);
#endif
