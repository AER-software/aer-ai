/* F051: what to copy into a new worktree (ignored files matching .worktreeinclude or given
 * patterns, optional untracked work), with default exclusions, a preview, and the copy itself. */
#ifndef AA_WTCOPY_H
#define AA_WTCOPY_H
#include "core/json.h"
#include <stdbool.h>
#include <stddef.h>

enum { AA_WT_UNTRACKED = 1, AA_WT_SECRETS = 2, AA_WT_DEPS = 4 };
typedef struct { char *path; long long bytes; const char *skip; bool link; } aa_wt_item; /* skip: reason, NULL = copy */
typedef struct { aa_wt_item *v; size_t n, cap; long long bytes; size_t ncopy; bool truncated; } aa_wt_plan;

/* pats: extra patterns after the repository's .worktreeinclude. 0 ok. */
int aa_wt_plan_build(const char *root, const char *const *pats, size_t npats, unsigned flags, aa_wt_plan *p);
int aa_wt_plan_apply(const char *root, const char *dest, const aa_wt_plan *p, aa_buf *err);
void aa_wt_plan_free(aa_wt_plan *p);
bool aa_wt_match(const char *pat, const char *path); /* exposed for tests */
#endif
