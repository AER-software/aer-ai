/* Internal helpers shared by the command implementation files. */
#ifndef AA_CMD_INT_H
#define AA_CMD_INT_H
#include "api/cmd.h"
#include "git/git.h"
#include <limits.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* every handler has the same signature; not all use every parameter */
#pragma GCC diagnostic ignored "-Wunused-parameter"
#define ARGS aa_host *h, const aa_caller *c, const aj *a, aa_jw *w, aa_buf *err
#define FAIL(code, ...) do { aa_buf_printf(err, __VA_ARGS__); return (code); } while (0)
enum { E_INVALID = 1, E_NOT_FOUND = 2, E_DENIED = 3, E_CONFLICT = 4, E_UNAVAILABLE = 5, E_INTERNAL = 6, E_TIMEOUT = 7 };

static inline aj *obj_get(aa_host *h, aa_coll_id cid, const char *id) { aa_obj *o = aa_coll_get(aa_host_coll(h, cid), id ? id : ""); return o ? o->v : NULL; }
static inline aj *obj_copy(aa_host *h, aa_coll_id cid, const char *id) { aj *v = obj_get(h, cid, id); return v ? aj_clone(v) : NULL; }
static inline const char *sarg(const aj *a, const char *k) { const char *s = aj_str(a, k, NULL); return s && *s ? s : NULL; }

/* defined in cmd_session.c */
void cmd_write_session(aa_jw *w, aa_host *h, const char *sid, const aj *s);
int cmd_open_session(aa_host *h, const aa_caller *c, const aj *a, char sid_out[48], aa_buf *err);
const char *cmd_caller_session(const aa_caller *c, const aj *a, const char *key);
int cmd_caller_mode_cap(aa_host *h, const aa_caller *c);
bool cmd_agent_controls(aa_host *h, const aa_caller *c, const char *sid);
bool cmd_visible(aa_host *h, const aa_caller *c, const aj *session);

#define CMD(n) int n(ARGS)
/* sessions & delegation */
CMD(c_version); CMD(c_changes_wait); CMD(c_device_pair_code); CMD(c_device_list); CMD(c_device_revoke); CMD(c_doctor); CMD(c_agents_list); CMD(c_agents_create); CMD(c_project_open); CMD(c_projects_list); CMD(c_clone);
CMD(c_session_open); CMD(c_session_open_many); CMD(c_session_list); CMD(c_session_read); CMD(c_session_send);
CMD(c_session_wait); CMD(c_session_stop); CMD(c_session_close); CMD(c_session_tag); CMD(c_session_update);
CMD(c_whoami); CMD(c_children); CMD(c_report_to_parent); CMD(c_submit_result); CMD(c_set_parent);
CMD(c_session_diff); CMD(c_session_revert); CMD(c_session_follow); CMD(c_split_pane); CMD(c_open_browser);
CMD(c_wt_copy_preview);
#include "git/wtcopy.h"
int cmd_wt_plan(const aa_caller *c, const aj *a, const char *root, aa_wt_plan *p, aa_buf *err);
int cmd_wt_carry(const char *root, const char *dest, aa_buf *err);
 CMD(c_open_editor); CMD(c_open_preview);
void cmd_presence_seen(aa_host *h, const aa_caller *c, const char *sid); /* F103 */ CMD(c_draft_set); CMD(c_draft_get);
void cmd_triggers_tick(aa_host *h, int64_t now);
bool cmd_triggers_active(aa_host *h);
CMD(c_sessions_discover); CMD(c_sessions_import);
int cmd_attachments(aa_host *h, const aa_caller *c, const aj *sess, const aj *list, aa_buf *out, aa_jw *pv, aa_buf *err);
CMD(c_providers_save); CMD(c_providers_list); CMD(c_providers_remove);
/* a person at this computer (not an agent session, not a paired device) */
static inline bool local_person(const aa_caller *c) { return c && !c->session_id && c->kind && (!strcmp(c->kind, "cli") || !strcmp(c->kind, "ui") || !strcmp(c->kind, "sdk")); }
int cmd_provider_env(aa_host *h, const char *agent, const char *id, aa_strv *env, char *ep, size_t epn, aa_buf *err);
int cmd_provider_check(aa_host *h, const char *agent, const char *id, char *ep, size_t n, aa_buf *err);
CMD(c_review_comment); CMD(c_review_list); CMD(c_review_send); CMD(c_review_discard);
CMD(c_hosts_discover); CMD(c_hosts_add); CMD(c_hosts_verify); CMD(c_hosts_trust); CMD(c_hosts_details); CMD(c_hosts_forget);
int cmd_host_ssh_argv(aa_host *h, const char *id, aa_strv *v, aa_buf *err);
CMD(c_skills_catalog_add); CMD(c_skills_install); CMD(c_skills_update); CMD(c_skills_rollback); CMD(c_skills_set_enabled); CMD(c_skills_remove); CMD(c_skills_list);
void cmd_skill_tools(aa_host *h, const char *project_scope, aj *out);
CMD(c_accounts_add); CMD(c_accounts_login); CMD(c_accounts_list); CMD(c_accounts_remove); CMD(c_session_set_account); CMD(c_diagnostics_export);
int cmd_account_check(aa_host *h, const char *agent, const char *name, aa_buf *err);
CMD(c_hosts_set_wake); CMD(c_hosts_wake); CMD(c_hosts_shutdown);
CMD(c_files_list); CMD(c_files_read); CMD(c_files_write); CMD(c_files_replace); CMD(c_files_create); CMD(c_files_rename); CMD(c_files_trash); CMD(c_files_restore); CMD(c_files_search); CMD(c_files_quick_open);
CMD(c_diff_view);
int cmd_remote_safe(const char *wt, aa_buf *err); /* refuses transport settings from a checkout's own git config */ CMD(c_forge_checks); CMD(c_forge_route_failure); CMD(c_forge_pr_preview); CMD(c_forge_pr_submit); CMD(c_forge_merge); CMD(c_deliver_start); CMD(c_deliver_status); CMD(c_issues_list); CMD(c_issues_open_work); CMD(c_issues_assign); CMD(c_terminal_drop_paths); CMD(c_terminal_screen); CMD(c_terminal_select); CMD(c_terminal_links); CMD(c_terminal_paste); CMD(c_terminal_clipboard); CMD(c_notes_block_types); CMD(c_notes_undo); CMD(c_notes_move_blocks); CMD(c_notes_table); CMD(c_session_renew_lease); CMD(c_hosts_set_workers); CMD(c_workers_place); CMD(c_workers_status); CMD(c_workers_stop); CMD(c_workers_replace); CMD(c_hosts_install_helper); CMD(c_hosts_helper_rollback); CMD(c_hosts_helper_uninstall); CMD(c_hosts_map_path); CMD(c_session_migrate); CMD(c_session_migrate_status); CMD(c_session_migrate_back); CMD(c_layout_get); CMD(c_layout_edit); CMD(c_canvas_view); CMD(c_canvas_tile); CMD(c_session_share); CMD(c_session_unshare); CMD(c_session_transfer_owner); CMD(c_session_members);
const char *cmd_secretish(const char *s);
bool cmd_json_secretish(const char *json); /* decoded strings and names of a JSON text; unparsable counts */
/* F052: a new managed worktree runs its project's trusted setup script; true when the first prompt must wait for it */
bool cmd_auto_setup(aa_host *h, const aa_caller *c, const char *sid, const char *prompt);
/* F052: stop a session's pending setup; the held prompt is kept (paused queue), never sent. True if one was running */
bool cmd_setup_cancel(aa_host *h, const char *sid);
/* F087: start a bot's session (instructions, memory, connectors); extra: more session.open options (mode cap, denied tools) or NULL */
int cmd_bot_start(aa_host *h, const aa_caller *c, const char *bid, const char *prompt, const aj *extra, char sid[48], aa_buf *gone, aa_buf *kept, aa_buf *err);
aj *cmd_md_to_blocks(aa_host *h, const char *md); /* cmd_more.c: Markdown to note blocks */
CMD(c_files_preview); CMD(c_dictation_begin); CMD(c_dictation_partial); CMD(c_dictation_finish); CMD(c_dictation_status); CMD(c_session_surface); CMD(c_preview_open); CMD(c_preview_nav); CMD(c_preview_recent); CMD(c_desktop_allow); CMD(c_desktop_lease); CMD(c_desktop_act); CMD(c_desktop_next); CMD(c_desktop_report); CMD(c_desktop_control); CMD(c_desktop_timeline); CMD(c_desktop_windows); CMD(c_pages_publish); CMD(c_pages_refresh); CMD(c_pages_approve); CMD(c_pages_share); CMD(c_pages_revoke); CMD(c_pages_view); CMD(c_pages_feedback); CMD(c_pages_list);
int cmd_steps_selftest(void); /* steps.c: test-summary parser cases; returns how many failed */
void cmd_coord_tick(aa_host *h, int64_t now); /* coord.c: running coordinators advance without a client */
void cmd_pages_drop(aa_host *h, const char *sid); /* pages.c: a purged session's pages go with it */
int cmd_pages_redact(aa_host *h, const char *sid, const char *needle); /* pages.c */ CMD(c_abrowser_open); CMD(c_abrowser_allow_profile); CMD(c_abrowser_tabs); CMD(c_abrowser_attach); CMD(c_abrowser_navigate); CMD(c_abrowser_text); CMD(c_abrowser_close); CMD(c_design_select); CMD(c_devices_list); CMD(c_devices_select); CMD(c_devices_act); CMD(c_devices_record); /* bots.c: key-looking text, or NULL */
extern _Thread_local const char *g_aa_cmd_now; /* the command being run, for deny-by-default role checks */
const char *cmd_role(aa_host *h, const aa_caller *c, const aj *s);
const char *cmd_acl_root_of(aa_host *h, const char *sid); /* the shared session whose members govern sid, or NULL */ /* F103: owner, editor, observer, or NULL (not a member of a shared session) */
int cmd_build_replay(aa_host *h, const char *sid, int64_t before, aa_buf *out, int *turns, int64_t *last_user_seq, char *last_user, size_t lun); /* cmd_fork.c */
int cmd_ssh_run(aa_host *h, const char *host_id, const char *line, const void *in, size_t inn, aa_buf *out, aa_buf *err); /* helper.c: 0, >0 E_*, <0 -exit */
int cmd_ssh_fetch(aa_host *h, const char *host_id, const char *line, aa_buf *out, size_t cap, aa_buf *err); /* stdout bytes only, up to cap */
bool cmd_fd_path(int fd, char out[PATH_MAX]); /* where an open descriptor really points */
CMD(c_coord_start); CMD(c_coord_approve); CMD(c_coord_status);
CMD(c_session_steps); CMD(c_session_step);
CMD(c_bots_save); CMD(c_bots_list); CMD(c_bots_memory_propose); CMD(c_bots_memory_apply); CMD(c_bots_run); CMD(c_bots_export); CMD(c_bots_import); CMD(c_sources_disconnect);
CMD(c_notes_resolve_block); CMD(c_terminal_search); CMD(c_terminal_history);
CMD(c_task_open); CMD(c_task_status); CMD(c_task_commit);
CMD(c_race_start); CMD(c_race_compare); CMD(c_race_take); CMD(c_race_combine);
CMD(c_ports_list); CMD(c_ports_claim); CMD(c_ports_release); CMD(c_ports_forward);
int cmd_port_claim(aa_host *h, const char *owner, const char *name, const char *session, int want, int n, bool insist, aa_buf *err);
void cmd_port_release(const char *owner);
CMD(c_models_list); CMD(c_models_set); CMD(c_models_remove); CMD(c_models_default);
int cmd_model_resolve(aa_host *h, const char *agent, const char *requested, const char *project_root, char *out, size_t n, aa_buf *err);
bool cmd_model_retired(aa_host *h, const char *agent, const char *model);
void cmd_model_used(aa_host *h, const char *agent, const char *model);
CMD(c_instructions_sources); CMD(c_project_agent_config);
CMD(c_root_lease); CMD(c_root_status); CMD(c_root_release);
bool cmd_root_carry_held(aa_host *h, const char *sid);
void cmd_discover_tick(aa_host *h, int64_t now); /* F009 live follow of read-only imported sessions */
bool cmd_branch_template_ok(const char *t); /* F050 worktree.branch_template check */
const char *cmd_linked_check(aa_host *h, const char *path, char rp[PATH_MAX]); /* F050: NULL when the folder may be linked */
CMD(c_session_fork); CMD(c_session_ask); CMD(c_session_edit); CMD(c_session_retry);
CMD(c_settings_get); CMD(c_settings_set); CMD(c_settings_revert);
const char *cmd_setting(aa_host *h, const char *root, const char *key, char *out, size_t n);
CMD(c_project_import); CMD(c_project_trust); CMD(c_project_script);
void cmd_jobs_tick(aa_host *h);
bool cmd_jobs_active(void);
CMD(c_events_ingest); CMD(c_git_status); CMD(c_git_hunks); CMD(c_git_stage); CMD(c_git_unstage); CMD(c_git_discard); CMD(c_git_restore_discard); CMD(c_git_commit_preview); CMD(c_git_commit); CMD(c_git_switch); CMD(c_git_fetch); CMD(c_git_pull); CMD(c_git_merge); CMD(c_git_resolve); CMD(c_git_merge_continue); CMD(c_git_push_preview); CMD(c_git_push);
CMD(c_session_update_many); CMD(c_history_search); CMD(c_session_export); CMD(c_session_redact); CMD(c_session_purge);
CMD(c_inbox); CMD(c_decision_resolve); CMD(c_question_answer); CMD(c_grants_list); CMD(c_grant_revoke);
CMD(c_approval_request); CMD(c_decision_wait);
CMD(c_host_stop); CMD(c_hosts_list); CMD(c_terminals_create); CMD(c_worktree_cleanup); CMD(c_usage);
/* notes */
CMD(c_notes_list); CMD(c_notes_read); CMD(c_notes_create); CMD(c_notes_append); CMD(c_notes_update_block);
CMD(c_notes_delete_block); CMD(c_notes_replace);
/* schedules / automations */
CMD(c_schedule_preview); CMD(c_schedule_create); CMD(c_schedule_list); CMD(c_schedule_delete); CMD(c_schedule_pause);
CMD(c_schedule_resume); CMD(c_schedule_run); CMD(c_schedule_logs); CMD(c_schedule_get_prompt); CMD(c_schedule_set_prompt); CMD(c_schedule_retrieve);
/* events */
CMD(c_sources_list); CMD(c_source_connect); CMD(c_route_create); CMD(c_route_update); CMD(c_routes_list);
CMD(c_route_delete); CMD(c_route_runs); CMD(c_events_log); CMD(c_events_replay); CMD(c_events_reply); CMD(c_events_ingest);
/* tasks / workspaces / org */
CMD(c_tasks_create); CMD(c_tasks_list); CMD(c_tasks_retrieve); CMD(c_tasks_update); CMD(c_tasks_delete); CMD(c_task_statuses);
CMD(c_workspaces_list); CMD(c_workspaces_create); CMD(c_workspaces_update); CMD(c_workspaces_delete); CMD(c_org_members);
#endif
