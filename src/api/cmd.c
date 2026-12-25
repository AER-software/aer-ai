/* Command table. Argument specs use a compact form: "name:T[*][=a|b|c]" separated by commas,
 * T in s(string) i(integer) n(number) b(boolean) a(array) o(object) x(any); '*' = required.
 * The same spec validates input on every surface and is emitted as JSON Schema for MCP. */
#include "cmd_int.h"

#define SESS_OPEN "kind:s=chat|claude|codex|gemini|agy|pi|opencode|cursor|amp|terminal|shell|browser|note|workspace,url:s,note_id:s,model_id:s,model:s,effort:s,agent:s,mode:s=plan|ask|auto|full,cwd:s,project:s,group_idx:i,title:s,prompt:s,parent_session_id:s,worktree:b,isolate:b,branch:s,base:s,copy:a,include_untracked:b,include_secrets:b,include_deps:b,carry_changes:b,deny_tools:a,split:s=none|left|right|bottom,host:s,result_schema:o,fixture_scenario:s,fixture_args:a,linked_folders:a,exe:s,provider_id:s,account:s,lease_s:i"

static const aa_cmd T[] = {
    { "version", NULL, NULL, "Version and API level", "", false, c_version },
    { "device.pair_code", NULL, NULL, "Make a one-time code to pair a phone, tablet or browser (host computer only)", "name:s,scopes:s", true, c_device_pair_code },
    { "device.list", NULL, NULL, "Paired devices and their scopes (host computer only)", "", false, c_device_list },
    { "device.revoke", NULL, NULL, "Remove a paired device; its token stops working at once (host computer only)", "device_id:s*", true, c_device_revoke },
    { "changes.wait", NULL, "changes.wait", "Wait until anything changes after a sequence number (UI push)", "after:i,timeout_s:n", false, c_changes_wait },
    { "doctor", NULL, NULL, "Check setup: state, git, agents with a distinct fix for each problem", "", false, c_doctor },
    { "agents.list", NULL, "agents.list", "Agent profiles with capabilities", "probe:b,include_catalog:b", false, c_agents_list },
    { "agents.create", NULL, "agents.create", "Register a custom agent executable", "name:s*,command:s*,protocol:s=pty|acp|fixture-ndjson,args:a", true, c_agents_create },
    { "sessions.discover", NULL, NULL, "Opt-in (setting discovery.external): Claude Code and Codex sessions kept on this computer, with folder, title, last activity and whether in use", "limit:i", false, c_sessions_discover },
    { "sessions.import", NULL, NULL, "Import a discovered session (text copied, source untouched); it resumes the native session; in use elsewhere = read-only", "agent:s*,native_id:s*", true, c_sessions_import },
    { "hosts.discover", NULL, NULL, "List SSH aliases from your ssh config, or Tailscale devices, when asked (nothing saved or contacted)", "source:s*=ssh|tailscale,config_path:s", false, c_hosts_discover },
    { "hosts.add", NULL, NULL, "Add a host by name and address (unverified until its key is trusted)", "name:s*,address:s*,user:s,port:i,source:s", true, c_hosts_add },
    { "hosts.verify", NULL, NULL, "Read the host's key: first time shows fingerprints; later, a changed key blocks the host", "host_id:s*", true, c_hosts_verify },
    { "hosts.trust", NULL, NULL, "Pin one of the fingerprints the host presented", "host_id:s*,fingerprint:s*,replace:b", true, c_hosts_trust },
    { "hosts.details", NULL, NULL, "OS, CPUs, memory, disk and agents of a trusted host (over ssh with the pinned key only)", "host_id:s*", false, c_hosts_details },
    { "hosts.forget", NULL, NULL, "Remove a host and its pinned key (nothing on the host changes)", "host_id:s*", true, c_hosts_forget },
    { "skills.catalog_add", NULL, NULL, "Add a skill catalog (a git origin; nothing fetched until an install names a commit)", "name:s*,url:s*,scope:s", true, c_skills_catalog_add },
    { "skills.install", NULL, NULL, "Install a skill from a catalog at an exact commit (no symlinks, submodules, executables or path escapes); each permission must be in accept_permissions", "catalog:s*,skill:s*,commit:s*,scope:s,accept_permissions:a", true, c_skills_install },
    { "skills.update", NULL, NULL, "Move a skill to another pinned commit; new permissions need accept_permissions", "skill:s*,commit:s*,scope:s,accept_permissions:a", true, c_skills_update },
    { "skills.rollback", NULL, NULL, "Go back to the version installed before the last update", "skill:s*,scope:s", true, c_skills_rollback },
    { "skills.set_enabled", NULL, NULL, "Enable or disable a skill (disabled skills grant no tools)", "skill:s*,enabled:b*,scope:s", true, c_skills_set_enabled },
    { "skills.remove", NULL, NULL, "Remove a skill; its tools are revoked at once", "skill:s*,scope:s", true, c_skills_remove },
    { "skills.list", NULL, NULL, "Installed skills (version, commit, permissions, rollback) and the tools they grant", "scope:s", false, c_skills_list },
    { "accounts.add", NULL, NULL, "Add an account for claude or codex: its own config folder, signed in with the agent's own login", "agent:s*,name:s*,label:s", true, c_accounts_add },
    { "accounts.login", NULL, NULL, "How to sign in (or sign in again) to an account, and whether it is signed in", "agent:s*,name:s*", false, c_accounts_login },
    { "accounts.list", NULL, NULL, "Accounts per agent, sign-in state and running sessions", "", false, c_accounts_list },
    { "accounts.remove", NULL, NULL, "Remove an account and its sign-in folder (refused while a session runs on it)", "agent:s*,name:s*", true, c_accounts_remove },
    { "session.set_account", NULL, NULL, "Switch a stopped session to another account (next turn starts a new conversation)", "session_id:s*,account:s", true, c_session_set_account },
    { "diagnostics.export", NULL, NULL, "Versions and counts for a bug report (no paths, prompts, settings values or accounts)", "", false, c_diagnostics_export },
    { "hosts.set_wake", NULL, NULL, "Set a host's MAC and broadcast address for Wake-on-LAN", "host_id:s*,mac:s*,broadcast:s,port:i", true, c_hosts_set_wake },
    { "hosts.wake", NULL, NULL, "Send one Wake-on-LAN packet to a registered host (only when asked), with setup diagnostics", "host_id:s*", true, c_hosts_wake },
    { "hosts.shutdown", NULL, NULL, "Shut down a trusted host over ssh; confirm_name must be its exact name", "host_id:s*,confirm_name:s", true, c_hosts_shutdown },
    { "files.preview", NULL, NULL, "Safe preview of Markdown, HTML, images, SVG, PDF and Mermaid: active content removed or refused, remote links listed and never fetched; unsupported renderers explained", "session_id:s*,path:s*", false, c_files_preview },
    { "files.list", NULL, NULL, "Entries of a folder in the session's folder", "session_id:s*,path:s", false, c_files_list },
    { "files.read", NULL, NULL, "Read a file in line-aligned parts (offset, limit); non-UTF-8 comes back as exact hex; gives its version", "session_id:s*,path:s*,offset:i,limit:i", false, c_files_read },
    { "files.write", NULL, NULL, "Write a file atomically if it is still at base_version; otherwise nothing is written and a merge is offered (with base_text)", "session_id:s*,path:s*,text:s*,base_version:s,base_text:s", true, c_files_write },
    { "files.replace", NULL, NULL, "Exact byte replacement in a file at base_version (keeps any encoding intact)", "session_id:s*,path:s*,find:s*,replace:s*,base_version:s*", true, c_files_replace },
    { "files.create", NULL, NULL, "Create a new file or folder (never overwrites)", "session_id:s*,path:s*,folder:b,text:s", true, c_files_create },
    { "files.rename", NULL, NULL, "Rename or move inside the session's folder (never overwrites)", "session_id:s*,path:s*,to:s*", true, c_files_rename },
    { "files.trash", NULL, NULL, "Move a file or folder to aer's trash (restorable)", "session_id:s*,path:s*", true, c_files_trash },
    { "files.restore", NULL, NULL, "Put a trashed item back where it was", "session_id:s*,trash_id:s*", true, c_files_restore },
    { "files.search", NULL, NULL, "Search text in the session's files; exclude takes glob patterns", "session_id:s*,query:s*,exclude:a,max:i", false, c_files_search },
    { "files.quick_open", NULL, NULL, "Find files by fuzzy name", "session_id:s*,query:s*,exclude:a", false, c_files_quick_open },
    { "diff.view", NULL, NULL, "Structured diff of a session: files and hunks in order, unified or split rows, ignore_whitespace, context; anchor reports current/moved/stale", "session_id:s*,from:s,path:s,context:i,ignore_whitespace:b,layout:s=unified|split,anchor:o", false, c_diff_view },
    { "forge.checks", NULL, NULL, "CI checks, conflicts and review of the session branch's pull request (Unknown without permission; stale after a new commit)", "session_id:s*", false, c_forge_checks },
    { "forge.route_failure", NULL, NULL, "Send a failing CI run's log to the session's agent as quoted data", "session_id:s*,run_id:s*", true, c_forge_route_failure },
    { "forge.pr_preview", NULL, NULL, "Exactly what a pull request will send: title, description, test plan, base, reviewers, draft, commits", "session_id:s*,title:s*,body:s,test_plan:s,issue:s,base:s,draft:b,reviewers:a", false, c_forge_pr_preview },
    { "forge.pr_submit", NULL, NULL, "Open the previewed pull request (preview_id must match; origin's branch must equal the local head)", "session_id:s*,preview_id:s*,title:s*,body:s,test_plan:s,issue:s,base:s,draft:b,reviewers:a", true, c_forge_pr_submit },
    { "forge.merge", NULL, NULL, "Merge the session branch's pull request at exactly expected_head (parents first)", "session_id:s*,expected_head:s*,method:s=merge|squash|rebase", true, c_forge_merge },
    { "deliver.start", NULL, NULL, "Supervise a pull request to merge-ready: route CI failures to the agent and push fixes, within max_rounds and max_cost_usd; auto_merge only if you allow it", "session_id:s*,max_rounds:i,max_cost_usd:n,auto_merge:b", true, c_deliver_start },
    { "deliver.status", NULL, NULL, "Advance supervised delivery one step and show its state and log (stops for conflicts, reviews, repeated failure, spend)", "session_id:s*", true, c_deliver_status },
    { "issues.list", NULL, NULL, "Issues of the repository's forge (gh), with the session already working on each", "cwd:s*,state:s,search:s,assignee:s,limit:i", false, c_issues_list },
    { "issues.open_work", NULL, NULL, "Open a workspace for an issue with its text quoted as data; the same issue again returns the existing session", "cwd:s*,number:i*,prompt:s,agent:s,model_id:s,mode:s,worktree:b,fixture_scenario:s", true, c_issues_open_work },
    { "issues.assign", NULL, NULL, "Add or remove an assignee on an issue (your gh sign-in)", "cwd:s*,number:i*,assignee:s*,remove:b", true, c_issues_assign },
    { "coord.start", NULL, NULL, "Coordinate a goal: steps (default implement, test, review) run by workers once their dependencies are accepted with evidence", "goal:s*,cwd:s*,agent:s,steps:a,plan:o,worker_mode:s=plan|ask|auto|full", true, c_coord_start },
    { "coord.approve", NULL, NULL, "Run a planned coordinator's proposed steps (the person who started it, after reading them)", "coordinator_id:s*,steps_digest:s*", true, c_coord_approve },
    { "coord.status", NULL, NULL, "Advance a coordinator; steps, escalated decisions and, once settled, one final summary with evidence and unresolved items", "coordinator_id:s*", true, c_coord_status },
    { "review.comment", NULL, NULL, "Draft a review comment on a session file: line or range, optional suggestion (kept locally; never posted to a forge)", "session_id:s*,path:s*,line:i*,end_line:i,body:s*,suggestion:s", true, c_review_comment },
    { "review.list", NULL, NULL, "Draft comments with where each points now: current, moved or outdated", "session_id:s*,include_sent:b", false, c_review_list },
    { "review.send", NULL, NULL, "Send draft comments (all or chosen) to the session's agent with file, revision, lines and quoted code", "session_id:s*,comment_ids:a,prompt:s,send_outdated:b", true, c_review_send },
    { "review.discard", NULL, NULL, "Discard a draft comment", "comment_id:s*", true, c_review_discard },
    { "providers.save", NULL, NULL, "Add or change a provider gateway (your own key by variable name, never stored): anthropic, openai, openrouter, vercel, bedrock, vertex, foundry, custom", "provider_id:s*,kind:s*,base_url:s,region:s,project_id:s,resource:s,profile:s,key_env:s,label:s,api_key:s,key:s", true, c_providers_save },
    { "providers.list", NULL, NULL, "Provider gateways and the endpoint each sends data to", "", false, c_providers_list },
    { "providers.remove", NULL, NULL, "Remove a provider gateway", "provider_id:s*", true, c_providers_remove },
    { "session.steps", NULL, NULL, "A turn's steps one page at a time, with a summary: failing steps and the final answer", "session_id:s*,attempt:i,page:i,page_size:i", false, c_session_steps },
    { "session.step", NULL, NULL, "One step: its output and the related patch (the files it edited, or the whole turn)", "session_id:s*,index:i*,attempt:i", false, c_session_step },
    { "bots.save", NULL, NULL, "Create or change a bot: agent, model, project, instructions, memory, connectors (tools), schedule; secrets are refused", "bot_id:s,name:s,agent:s,model_id:s,project:s,instructions:s,memory:s,tools:a,schedule:s", true, c_bots_save },
    { "bots.list", NULL, NULL, "Bots of this organization", "", false, c_bots_list },
    { "bots.memory_propose", NULL, NULL, "Propose a bot's full new memory; returns a line diff (the bot's own sessions or people)", "bot_id:s*,memory:s*", true, c_bots_memory_propose },
    { "bots.memory_apply", NULL, NULL, "Accept or reject the pending memory proposal (person at this computer)", "bot_id:s*,proposal_id:s*,accept:b", true, c_bots_memory_apply },
    { "bots.run", NULL, NULL, "Start a session as the bot: instructions, memory and only the connectors still connected", "bot_id:s*,prompt:s,fixture_scenario:s", true, c_bots_run },
    { "bots.export", NULL, NULL, "A bot as readable text (header + Markdown); never contains secrets", "bot_id:s*", false, c_bots_export },
    { "bots.import", NULL, NULL, "Create a bot from exported text", "text:s*", true, c_bots_import },
    { "sources.disconnect", NULL, NULL, "Remove a connected source (person at this computer)", "source_id:s*", true, c_sources_disconnect },
    { "terminal.search", NULL, NULL, "Search a session's persisted terminal output (oldest first, or newest_first), ANSI stripped; reports dropped history", "session_id:s*,query:s*,max_results:i,newest_first:b", false, c_terminal_search },
    { "terminal.screen", NULL, NULL, "A session's terminal as cells: lines, cursor, modes (alt screen, bracketed paste, mouse), title; cells_row gives one row's cells", "session_id:s*,cols:i,rows:i,cells_row:i", false, c_terminal_screen },
    { "terminal.select", NULL, NULL, "Text of a word, logical line or range at a cell (y below 0 reaches into history)", "session_id:s*,x:i,y:i,unit:s,x2:i,y2:i,cols:i,rows:i", false, c_terminal_select },
    { "terminal.links", NULL, NULL, "Web links (http/https only) shown in a session's terminal, with their cells", "session_id:s*,cols:i,rows:i", false, c_terminal_links },
    { "terminal.paste", NULL, NULL, "Paste text into a terminal session (bracketed when the program asks; multi-line otherwise needs confirm_multiline)", "session_id:s*,text:s*,confirm_multiline:b,dry_run:b", true, c_terminal_paste },
    { "terminal.drop_paths", NULL, NULL, "Shell-quote dropped paths so each stays one argument", "paths:a*", false, c_terminal_drop_paths },
    { "terminal.clipboard", NULL, NULL, "Take (accept) or decline a program's clipboard write; allow_remote lets remote devices take them for this session", "session_id:s*,accept:b,allow_remote:b", true, c_terminal_clipboard },
    { "terminal.history", NULL, NULL, "Terminal retention: hot window in memory, bytes on disk, bytes removed by policy", "session_id:s*", false, c_terminal_history },
    { "task.open", NULL, NULL, "One task across repositories: a worktree session per repository, each on its own base (label optional)", "title:s,prompt:s,repos:a*,agent:s,mode:s,label:s", true, c_task_open },
    { "task.status", NULL, NULL, "Per-repository state, failure and diff of a multi-repo task (patch:true for full diffs)", "task_id:s*,patch:b", false, c_task_status },
    { "task.commit", NULL, NULL, "Commit each repository's staged changes separately (per-repo preview ids); never atomic, partial results reported", "task_id:s*,message:s*,previews:o*", true, c_task_commit },
    { "race.start", NULL, NULL, "Race 2-6 agents on one prompt, each in its own worktree on the same base commit", "cwd:s*,prompt:s*,candidates:a*,base:s", true, c_race_start },
    { "race.compare", NULL, NULL, "Compare race candidates: state, result, diff stat, files, elapsed, cost, tokens (snapshots pinned under refs/aer/race)", "race_id:s*", false, c_race_compare },
    { "race.take", NULL, NULL, "Stage one candidate's result in the clean root checkout (not committed); the others stay recoverable", "race_id:s*,session_id:s*,dry_run:b", true, c_race_take },
    { "race.combine", NULL, NULL, "Combine candidates in a new review worktree session; conflicts are marked there for review, nothing is committed", "race_id:s*,session_ids:a*,agent:s", true, c_race_combine },
    { "ports.list", NULL, NULL, "Ports claimed by servers started through aer (owner, session, listening)", "", false, c_ports_list },
    { "ports.claim", NULL, NULL, "Claim a port (or count consecutive ones): a taken port gets the next free one, or with exact:true an explanation of who holds it", "session_id:s,name:s,port:i,count:i,exact:b", true, c_ports_claim },
    { "ports.forward", NULL, NULL, "Forward a port aer holds to paired devices: a link that works only with its token, on its own port beside the device listener, for 8 hours or until the claim ends (people only)", "port:i*", true, c_ports_forward },
    { "ports.release", NULL, NULL, "Release a port claimed with ports.claim (a job's ports go when it ends)", "port:i*", true, c_ports_release },
    { "models.list", NULL, NULL, "Models per agent: id, alias, enabled, removed (kept for history), last used; no choice = the provider's default", "agent:s", false, c_models_list },
    { "models.set", NULL, NULL, "Add or update a model for an agent (alias, enabled)", "agent:s*,id:s*,alias:s,enabled:b", true, c_models_set },
    { "models.remove", NULL, NULL, "Remove a model: running work keeps it; its sessions must pick a replacement before the next request", "agent:s*,id:s*", true, c_models_remove },
    { "models.default", NULL, NULL, "Per-project default model for an agent (empty = provider default)", "project_id:s*,agent:s*,model:s", true, c_models_default },
    { "instructions.sources", NULL, NULL, "Instruction files, hooks, MCP servers and skills an agent would read here, whether each is on, and the session's settings sources and denied tools", "session_id:s,cwd:s", false, c_instructions_sources },
    { "project.agent_config", NULL, NULL, "Trust (or stop trusting) a project's own agent hooks, MCP servers and settings; until then they stay off (person at the host)", "project_id:s*,trusted:b*,config_hash:s", true, c_project_agent_config },
    { "root.lease", NULL, NULL, "Root test mode: put the repository's main folder on this session's commit under an exclusive lease (people; refused when dirty unless stash, or when an agent works in the repository); carry:true also brings the session's uncommitted changes, taken back out on release", "session_id:s*,stash:b,carry:b", true, c_root_lease },
    { "root.status", NULL, NULL, "Whether the repository's root is leased, by whom, and what will be restored", "session_id:s*", false, c_root_status },
    { "root.release", NULL, NULL, "End root test mode: switch the root back to its previous branch and restore stashed files (also after an interruption)", "session_id:s*", true, c_root_release },
    { "session.ask", NULL, NULL, "Message with @agent or @agent:model mentions: each tagged agent gets a child session (parent link, results reported back); @path names a file; the session's own agent answers only with @owner; dry_run previews destinations and text", "session_id:s*,prompt:s*,dry_run:b,fixture_scenario:s", true, c_session_ask },
    { "session.fork", NULL, NULL, "New session that starts from a labelled summary of this one (up to before_seq); another agent = hand-off. Files are not touched", "session_id:s*,prompt:s*,before_seq:n,agent:s,model_id:s,title:s", true, c_session_fork },
    { "session.edit", NULL, NULL, "Edit an earlier message: fork before turn_seq with the new text (the original transcript stays)", "session_id:s*,turn_seq:n*,text:s*,agent:s,title:s", true, c_session_edit },
    { "session.retry", NULL, NULL, "Send the last message again in the same session (files are not restored)", "session_id:s*", true, c_session_retry },
    { "settings.get", NULL, NULL, "Effective settings with their source (default, account, organization, user, repository, local); query searches keys and descriptions", "key:s,query:s,project_id:s,cwd:s", false, c_settings_get },
    { "settings.set", NULL, NULL, "Set a value in one layer (people only; organization at the host, optionally locked). Comments in the file are kept", "key:s*,value:s*,layer:s,project_id:s,cwd:s,locked:b", true, c_settings_set },
    { "settings.revert", NULL, NULL, "Remove a layer's value so the inherited one applies again", "key:s*,layer:s,project_id:s,cwd:s", true, c_settings_revert },
    { "project.import", NULL, NULL, "Read setup/run/archive scripts from .paradev/config.json or .toml, .superset/config.json or .toml, conductor.json or orca.yaml (source files are never changed); dry_run defaults to true", "project_id:s*,source:s,dry_run:b", false, c_project_import },
    { "project.trust", NULL, NULL, "Trust the reviewed scripts of a project (person at the host; config_hash must match)", "project_id:s*,config_hash:s*,revoke:b", true, c_project_trust },
    { "project.script", NULL, NULL, "Run a trusted project script as a job: start/start_all/retry/rollback/status/log/cancel/list; override sets your own version of a script (body; empty clears); env reads or sets (vars) the session workspace's own variables; session_setup (re)runs a session's setup and then sends what waited for it", "action:s,script:s,project_id:s,session_id:s,job_id:s,body:s,vars:o", true, c_project_script },
    { "project.open", NULL, NULL, "Open a folder (Git or plain)", "path:s*,name:s", true, c_project_open },
    { "projects.list", NULL, "projects.list", "Recent projects", "", false, c_projects_list },
    { "project.clone", NULL, NULL, "Clone a repository and open it", "url:s*,dest:s*", true, c_clone },
    { "session.open", "diri_open_session", NULL, "Open a session (chat, agent, terminal, browser, note) and optionally run a prompt", SESS_OPEN, true, c_session_open },
    { "session.open_many", "diri_open_sessions", NULL, "Open up to 20 chats at once", "sessions:a,count:i,host:s,model_id:s,agent:s,mode:s,prompt:s,title:s,cwd:s,project:s,parent_session_id:s,result_schema:o,worktree:b,fixture_scenario:s,fixture_args:a", true, c_session_open_many },
    { "session.list", "diri_list_sessions", NULL, "List sessions, most recent first", "include_archived:b,running_only:b,project:s,parent_session_id:s,host:s,limit:i,offset:i,include_snoozed:b,pinned_only:b,hide_settled:b,state:s,query:s,sort:s=recent|order|created,group_by:s=folder|host|parent", false, c_session_list },
    { "session.read", "diri_read_session", NULL, "Recent messages, status and final answer", "session_id:s,last_n:i,include_steps:b,max_chars:i,after:i", false, c_session_read },
    { "session.follow", NULL, NULL, "Events after a cursor (optionally wait for new ones)", "session_id:s*,after:i,limit:i,wait:b,timeout_s:n", false, c_session_follow },
    { "session.send", "diri_send_message", NULL, "Send a message: starts a turn, or queues/steers while one runs; attachments [{path, lines} | {quote, source}] (dry_run previews them)", "session_id:s*,prompt:s*,model_id:s,post_to_parent:b,reply_to_preview:s,steer:b,attachments:a,dry_run:b,client_msg_id:s", true, c_session_send },
    { "session.wait", "diri_wait_for_session", NULL, "Wait until a session finishes its turn (any of several)", "session_id:s,session_ids:a,timeout_s:n,poll_ms:i", false, c_session_wait },
    { "session.renew_lease", NULL, NULL, "Renew a placed worker's lease (it stops itself when the lease lapses)", "session_id:s*,lease_s:i", true, c_session_renew_lease },
    { "hosts.set_workers", NULL, NULL, "Allow or refuse workers on a trusted host, and the remote folders they may use", "host_id:s*,allow:b*,projects:a,aer_path:s", true, c_hosts_set_workers },
    { "hosts.install_helper", NULL, NULL, "Install aer-ai for your user on a trusted host: verified upload, version/api check, atomic switch, health check with rollback (no root)", "host_id:s*,artifact:s*,version:s*,sha256:s", true, c_hosts_install_helper },
    { "hosts.helper_rollback", NULL, NULL, "Switch a host back to its previous aer-ai helper (health checked)", "host_id:s*", true, c_hosts_helper_rollback },
    { "hosts.helper_uninstall", NULL, NULL, "Remove the aer-ai helper and its versions from a host (confirm_name = address)", "host_id:s*,confirm_name:s*", true, c_hosts_helper_uninstall },
    { "hosts.map_path", NULL, NULL, "Confirm which folder on a host holds a local repository (same root commit required, not the same name)", "host_id:s*,local_path:s*,remote_path:s*", true, c_hosts_map_path },
    { "session.migrate", NULL, NULL, "Move a stopped session to another machine (restart-based): checkpoint commit, staged, unstaged and chosen untracked files plus a summary, verify them there, then hand over", "session_id:s*,host_id:s*,untracked:a,prompt:s,lease_s:i,fixture_scenario:s", true, c_session_migrate },
    { "session.migrate_status", NULL, NULL, "State of a move; reconciles a hand-over whose answer was lost", "session_id:s*", true, c_session_migrate_status },
    { "session.migrate_back", NULL, NULL, "Bring a moved session back here (restart-based): checkpoint its work on the other machine once the agent there has stopped, bring and check every file, rebuild it in a new worktree here, prove it matches, then continue here", "session_id:s*,untracked:a", true, c_session_migrate_back },
    { "session.share", NULL, NULL, "Let a person take part in a session as observer (follows) or editor (sends, decides); owner only", "session_id:s*,principal:s*,role:s", true, c_session_share },
    { "session.unshare", NULL, NULL, "Remove a person from a session; owner only", "session_id:s*,principal:s*", true, c_session_unshare },
    { "session.transfer_owner", NULL, NULL, "Hand a session to one of its editors; you stay an editor", "session_id:s*,principal:s*", true, c_session_transfer_owner },
    { "session.members", NULL, NULL, "Who takes part in a session and your role", "session_id:s*", false, c_session_members },
    { "canvas.view", NULL, NULL, "Session tiles for a viewport (x, y world top-left; w, h pixels; zoom): only visible tiles and search matches are sent; fit gives the viewport showing all", "name:s,project:s,x:n,y:n,w:n,h:n,zoom:n,search:s", false, c_canvas_view },
    { "canvas.tile", NULL, NULL, "Move a tile, save its view state (scroll, cursor, focus), or select it to get that state back", "name:s,session_id:s*,op:s*,x:n,y:n,scroll:n,cursor:n,focus:s", true, c_canvas_tile },
    { "layout.get", NULL, NULL, "A workspace's panes and their rectangles for an area (w, h, gap)", "name:s*,w:i,h:i,gap:i", false, c_layout_get },
    { "layout.edit", NULL, NULL, "Change a workspace layout: open, close, focus, activate (a tab of the pane's stack), move_item (one tab to the target pane), maximize, restore_all, equalize, arrange (rows, columns, grid, main_stack), resize, drop (preview), stack, tile, drag_begin/move/end/cancel, undo", "name:s*,op:s*,pane:i,index:i,target:i,kind:s,ref:s,split:s,mode:s,dir:s,edge:s,delta:n,x:i,y:i,w:i,h:i,gap:i,preview:b", true, c_layout_edit },
    { "workers.place", NULL, NULL, "Start work on a named trusted host (explicit placement) with a lease the host enforces", "host_id:s*,cwd:s,project:s,prompt:s*,agent:s,model_id:s,mode:s,lease_s:i,fixture_scenario:s", true, c_workers_place },
    { "workers.status", NULL, NULL, "Reconcile a worker with its host and renew its lease; unreachable shows when it is fenced", "worker_id:s*", true, c_workers_status },
    { "workers.stop", NULL, NULL, "Stop a worker on its host", "worker_id:s*", true, c_workers_stop },
    { "workers.replace", NULL, NULL, "Start the work again (optionally elsewhere) only once the old run is reconciled or fenced", "worker_id:s*,host_id:s", true, c_workers_replace },
    { "session.surface", NULL, NULL, "Show the same conversation as chat or as the agent's own terminal (switching while streaming stops the stream first; one process per session); a non-resumable agent gets a labelled handoff offer", "session_id:s*,surface:s*", true, c_session_surface },
    { "session.stop", NULL, NULL, "Stop the running turn (and tagged child work); queued messages pause", "session_id:s*", true, c_session_stop },
    { "session.close", "diri_close_session", NULL, "Stop and close a session; results are kept", "session_id:s*,force:b", true, c_session_close },
    { "session.tag", "diri_tag_agent", NULL, "Ask another agent; its answer returns to this chat", "agent:s*,prompt:s*,parent_session_id:s,cwd:s,split:s=none|left|right|bottom,wait:b,timeout_s:n,mode:s,fixture_scenario:s,fixture_args:a", true, c_session_tag },
    { "session.update", NULL, NULL, "Rename, pin, archive, snooze, settle, reorder, edit queue", "session_id:s*,title:s,icon:s,pinned:b,archived:b,settled:b,unread:b,snooze_until:n,order:n,mode:s,model:s,queue:a,resume_queue:b", true, c_session_update },
    { "hosts.list", "diri_list_hosts", "hosts.list", "Machines and chat counts", "", false, c_hosts_list },
    { "host.stop", NULL, NULL, "Stop the local host (stops owned jobs)", "", true, c_host_stop },
    { "whoami", "diri_whoami", NULL, "This session, its parent and its children", "", false, c_whoami },
    { "session.update_many", NULL, NULL, "Apply one update (pin, archive, snooze, settle, unread...) to up to 200 sessions", "session_ids:a*,title:s,icon:s,pinned:b,archived:b,settled:b,unread:b,snooze_until:n,order:n", true, c_session_update_many },
    { "session.children", "diri_list_children", NULL, "Sessions this session started", "parent_session_id:s,include_archived:b", false, c_children },
    { "session.report", "diri_report_to_parent", NULL, "Send a result, update or problem to the parent", "summary:s*,status:s=update|done|blocked|failed,details:s,parent_session_id:s", true, c_report_to_parent },
    { "session.submit_result", "diri_submit_result", NULL, "Hand in a result in the shape the parent asked for", "result:x*", true, c_submit_result },
    { "session.set_parent", "diri_set_parent", NULL, "Move a session under another (or to top level with \"\")", "parent_session_id:s*,session_id:s", true, c_set_parent },
    { "layout.split", "diri_split_pane", NULL, "Place a session beside another", "direction:s*=left|right|bottom,session_id:s,target_session_id:s,kind:s,model_id:s,cwd:s,prompt:s,agent:s,fixture_scenario:s", true, c_split_pane },
    { "abrowser.open", NULL, NULL, "Open a tab in the automation browser for a session: isolated profile by default (no personal cookies, deleted on close); a named profile needs a person's allowance", "session_id:s,url:s,profile:s,group:s,visible:b", true, c_abrowser_open },
    { "abrowser.allow_profile", NULL, NULL, "Let a session use a named (possibly signed-in) browser profile", "profile:s*,session_id:s*,allow:b", true, c_abrowser_allow_profile },
    { "abrowser.tabs", NULL, NULL, "Pages in the automation browser; ones aer did not open show no URL until a person consents", "", false, c_abrowser_tabs },
    { "abrowser.attach", NULL, NULL, "Ask to use a tab aer did not open (a person answers with allow, naming the session that asked)", "tab_id:s*,session_id:s,allow:b", true, c_abrowser_attach },
    { "abrowser.navigate", NULL, NULL, "Load a page in a tab and wait until it is complete", "tab_id:s*,url:s*", true, c_abrowser_navigate },
    { "abrowser.text", NULL, NULL, "The visible text of a tab", "tab_id:s*", false, c_abrowser_text },
    { "abrowser.close", NULL, NULL, "Close the automation browser (an isolated profile is deleted)", "", true, c_abrowser_close },
    { "design.select", NULL, NULL, "Design mode: the element at a point (after optional scroll and device scale) with bounds, region screenshot, a verified selector, computed styles and the page's own source reference if any; to_draft puts it in the session's composer", "tab_id:s*,x:n*,y:n*,scroll_y:n,scale:n,highlight:b,to_draft:b", true, c_design_select },
    { "pages.publish", NULL, NULL, "Write a private page (Markdown, rendered escaped) for a session: a report, design notes, data", "session_id:s,title:s,markdown:s*", true, c_pages_publish },
    { "pages.refresh", NULL, NULL, "Offer new content for a page; it waits for a person's approval", "page_id:s*,markdown:s*", true, c_pages_refresh },
    { "pages.approve", NULL, NULL, "Apply a page's waiting refresh: pass the digest pages.list showed for what you reviewed", "page_id:s*,digest:s*", true, c_pages_approve },
    { "pages.share", NULL, NULL, "Make a read-only link to a page (only its digest is kept)", "page_id:s*", true, c_pages_share },
    { "pages.revoke", NULL, NULL, "Stop a page's link working", "page_id:s*", true, c_pages_revoke },
    { "pages.view", NULL, NULL, "A shared page by its link token, as escaped HTML", "token:s*", false, c_pages_view },
    { "pages.feedback", NULL, NULL, "Leave feedback on a shared page; it is queued to the agent as untrusted text", "token:s*,text:s*", true, c_pages_feedback },
    { "pages.list", NULL, NULL, "Pages of sessions you control, with sharing state and feedback", "", false, c_pages_list },
    { "devices.list", NULL, NULL, "Available iOS simulators (by id) and whether Android tools are installed", "", false, c_devices_list },
    { "devices.select", NULL, NULL, "Give one session one simulator and the app under test; choosing another revokes the previous one", "session_id:s*,udid:s*,app:s*", true, c_devices_select },
    { "devices.act", NULL, NULL, "On the session's granted simulator and app: launch, terminate, open_url, screenshot (app brought forward), tap or type", "session_id:s,action:s*,url:s,x:n,y:n,text:s", true, c_devices_act },
    { "devices.record_result", NULL, NULL, "Record a UI test result for the app under test", "session_id:s,name:s*,passed:b*,details:s,app:s", true, c_devices_record },
    { "desktop.allow", NULL, NULL, "Approve (or remove) an app for accessibility automation; background_input says it accepts input while behind other windows", "app:s*,allow:b,background_input:b", true, c_desktop_allow },
    { "desktop.windows", NULL, NULL, "For the accessibility client on this computer: the windows it sees and the app owning each", "windows:o*", true, c_desktop_windows },
    { "desktop.lease", NULL, NULL, "Take or renew the 30 s lease on a reported window of an approved app; one holder at a time", "session_id:s,window_id:s*,app:s", true, c_desktop_lease },
    { "desktop.act", NULL, NULL, "Queue inspect, click, type or scroll on a leased window; protected text is shown as dots and never stored", "session_id:s,window_id:s*,action:s*,x:n,y:n,dy:n,text:s,protected:b,background:b", true, c_desktop_act },
    { "desktop.next", NULL, NULL, "For the client driving accessibility: the next pending step (held while paused or stopped)", "", true, c_desktop_next },
    { "desktop.report", NULL, NULL, "For the client driving accessibility: a step's outcome", "step_id:s*,ok:b*,observed:s", true, c_desktop_report },
    { "desktop.control", NULL, NULL, "pause, resume, or stop (emergency: revokes all pending input and every lease)", "op:s*", true, c_desktop_control },
    { "desktop.timeline", NULL, NULL, "Steps with their state, for the timeline and replay scrubber (protected text as dots)", "session_id:s", false, c_desktop_timeline },
    { "preview.open", NULL, NULL, "Open a worktree's preview pane at a local port (with path) or an http(s) URL; says whether the port answers; the pane has its own browser profile", "session_id:s,port:i,path:s,url:s", true, c_preview_open },
    { "preview.nav", NULL, NULL, "Preview pane: back, forward, reload, zoom (0.25-5), devtools on/off, or go to a URL", "session_id:s,op:s*,url:s,zoom:n,on:b", true, c_preview_nav },
    { "preview.recent", NULL, NULL, "Local servers previewed before, and whether each answers now", "", false, c_preview_recent },
    { "browser.open", "diri_open_browser", NULL, "Open a web page beside the session", "url:s*,split:s=right|left|bottom|none,title:s,target_session_id:s", true, c_open_browser },
    { "notes.list", "diri_notes_list", NULL, "List notes", "project_path:s,include_archived:b", false, c_notes_list },
    { "notes.read", "diri_notes_read", NULL, "Read a note as Markdown and blocks", "note_id:s*", false, c_notes_read },
    { "notes.create", "diri_notes_create", NULL, "Create a note from Markdown or blocks", "title:s*,icon:s,project_path:s,markdown:s,blocks:a,open_in_split:s=right|left|bottom|tab|none", true, c_notes_create },
    { "notes.append", "diri_notes_append", NULL, "Add to a note at the end or after a block", "note_id:s*,markdown:s,blocks:a,after_block_id:s", true, c_notes_append },
    { "notes.update_block", "diri_notes_update_block", NULL, "Change one block or rename the note", "note_id:s*,block_id:s*,type:s,text:s,checked:b,lang:s,detail:s,icon:s,title:s,indent:i,base_rev:i", true, c_notes_update_block },
    { "notes.resolve_block", NULL, NULL, "Resolve a block's kept versions: keep_host, keep_local (index) or merge (text); the others go to the note's trash", "note_id:s*,block_id:s*,choice:s*=keep_host|keep_local|merge,index:i,text:s,base_rev:i", true, c_notes_resolve_block },
    { "notes.delete_block", "diri_notes_delete_block", NULL, "Remove one block (recoverable)", "note_id:s*,block_id:s*", true, c_notes_delete_block },
    { "notes.block_types", NULL, NULL, "Block types for the slash menu, with their Markdown shorthand", "", false, c_notes_block_types },
    { "notes.undo", NULL, NULL, "Undo the last change to a note (up to 30 steps)", "note_id:s*", true, c_notes_undo },
    { "notes.move_blocks", NULL, NULL, "Move a selection of blocks (kept in order) after a block, or to the top", "note_id:s*,block_ids:a*,after_block_id:s", true, c_notes_move_blocks },
    { "notes.table", NULL, NULL, "Edit a table block: set_cell, insert_row, delete_row, move_row, insert_col, delete_col, move_col", "note_id:s*,block_id:s*,op:s*,row:i,col:i,to:i,text:s,base_rev:i", true, c_notes_table },
    { "notes.replace", "diri_notes_replace", NULL, "Replace all content with Markdown (previous kept)", "note_id:s*,markdown:s*,title:s", true, c_notes_replace },
    { "schedule.create", "diri_schedule_agent", "automations.create", "Create or edit a schedule", "prompt:s,when:s,cron:s,in_minutes:n,at_ms:n,zone:s,name:s,cwd:s,model_id:s,host:s,agent:s,mode:s,wake_mac:b,paused:b,reuse:b,schedule_id:s,fixture_scenario:s", true, c_schedule_create },
    { "schedule.update", NULL, "automations.update", "Edit a schedule", "schedule_id:s*,prompt:s,when:s,cron:s,zone:s,name:s,cwd:s,model_id:s,agent:s,mode:s,wake_mac:b,paused:b,reuse:b", true, c_schedule_create },
    { "schedule.list", "diri_list_schedules", "automations.list", "Schedules with next run and recent results", "", false, c_schedule_list },
    { "schedule.retrieve", NULL, "automations.retrieve", "One schedule", "schedule_id:s*", false, c_schedule_retrieve },
    { "schedule.delete", "diri_delete_schedule", "automations.delete", "Delete a schedule (its sessions remain)", "schedule_id:s*", true, c_schedule_delete },
    { "schedule.pause", NULL, "automations.pause", "Pause a schedule", "schedule_id:s*", true, c_schedule_pause },
    { "schedule.resume", NULL, "automations.resume", "Resume a schedule", "schedule_id:s*", true, c_schedule_resume },
    { "schedule.run", NULL, "automations.run", "Run now (even if paused; stays paused)", "schedule_id:s*", true, c_schedule_run },
    { "schedule.logs", NULL, "automations.logs", "Recent runs and outcomes", "schedule_id:s*", false, c_schedule_logs },
    { "schedule.get_prompt", NULL, "automations.getPrompt", "The schedule's prompt", "schedule_id:s*", false, c_schedule_get_prompt },
    { "schedule.set_prompt", NULL, "automations.setPrompt", "Replace the schedule's prompt", "schedule_id:s*,prompt:s*", true, c_schedule_set_prompt },
    { "schedule.preview", NULL, NULL, "Next fire times in local and target zones", "when:s,cron:s,zone:s,count:i", false, c_schedule_preview },
    { "sources.list", "diri_list_event_sources", NULL, "Connected sources and whether each works (never tokens)", "", false, c_sources_list },
    { "sources.connect", "diri_connect_source", NULL, "Watch a folder, repo, command or app", "kind:s*=folder|git|slack|github|linear|sentry|vercel|webhook|command|teams|notion|gmail|gcal,path:s,pattern:s,name:s,secret_env:s,argv:a,interval_ms:n,debounce_ms:n,cooldown_ms:n,ignore:a,scopes:a", true, c_source_connect },
    { "routes.create", "diri_create_route", NULL, "Start an agent when an event arrives", "source:s*,event:s*,filter:a,project:s,agent:s,prompt:s,sessions:s=per_conversation|one_session,name:s,on:b,mode:s=plan|ask|auto,fixture_scenario:s,auto_send:b,grants:a", true, c_route_create },
    { "routes.update", "diri_update_route", NULL, "Change a route; only given fields change", "route_id:s*,source:s,event:s,filter:a,project:s,agent:s,prompt:s,name:s,sessions:s=per_conversation|one_session,on:b,mode:s=plan|ask|auto,grants:a", true, c_route_update },
    { "routes.list", "diri_list_routes", NULL, "Routes, each described in a sentence", "", false, c_routes_list },
    { "routes.delete", "diri_delete_route", NULL, "Delete a route (its sessions remain)", "route_id:s*", true, c_route_delete },
    { "routes.runs", "diri_list_route_runs", NULL, "Recent events a route received", "route_id:s,limit:i", false, c_route_runs },
    { "events.log", "diri_events_log", NULL, "Recent events and outcomes", "limit:i,source:s,outcome:s", false, c_events_log },
    { "events.replay", "diri_events_replay", NULL, "Re-send a past event through routes (new run id)", "log_id:s*", true, c_events_replay },
    { "events.reply", "diri_events_reply", NULL, "Draft a reply to an external thread; waits for your OK", "text:s*,action_kind:s=slack_reply|github_comment|linear_comment|webhook_post,source_name:s,target_label:s,channel_or_url:s,thread_ts_or_ref:s,thread_id:s", true, c_events_reply },
    { "events.ingest", NULL, NULL, "Deliver an external event (authenticated sources verify HMAC)", "source:s*,event:s*,delivery_id:s,conversation:s,payload:o,body:s,signature:s,timestamp_ms:n", true, c_events_ingest },
    { "worktree.copy_preview", NULL, NULL, "What a new worktree would get copied: paths, bytes and why others are left out", "cwd:s*,copy:a,include_untracked:b,include_secrets:b,include_deps:b", false, c_wt_copy_preview },
    { "open.preview", NULL, NULL, "Open a server aer started (a held, listening port) in your browser at http://127.0.0.1:PORT/ (people only)", "port:i*,dry_run:b", true, c_open_preview },
    { "open.editor", NULL, NULL, "Open a file of a session in your editor at a line, or reveal it (people only)", "session_id:s*,path:s*,line:i,editor:s=code|cursor|windsurf|zed|subl|idea|fleet|xed,reveal:b,dry_run:b,relative_to:s=session|checkout", true, c_open_editor },
    { "draft.set", NULL, NULL, "Keep the unsent text of a session (or \"new\") across switches and restarts; scope \"ui-collapsed\" keeps the app's collapsed list groups, \"ui-binds\" its changed shortcuts", "scope:s*,text:s", true, c_draft_set },
    { "dictation.begin", NULL, NULL, "Start push-to-talk into a draft: keeps the exact prior text and cursor; local recognition by default, external only with allow_external", "scope:s*,engine:s,allow_external:b,cursor:i", true, c_dictation_begin },
    { "dictation.partial", NULL, NULL, "Live preview of the draft with the words heard so far (the draft is not changed)", "scope:s*,text:s", false, c_dictation_partial },
    { "dictation.finish", NULL, NULL, "accept: put the heard words in the draft; otherwise cancel and restore the prior text exactly. Releases the microphone", "scope:s*,accept:b,text:s", true, c_dictation_finish },
    { "dictation.status", NULL, NULL, "Whether a dictation holds the microphone for a draft", "scope:s*", false, c_dictation_status },
    { "draft.get", NULL, NULL, "The kept unsent text of a scope", "scope:s*", false, c_draft_get },
    { "git.status", NULL, NULL, "Branch, upstream and changed files of a session's checkout", "session_id:s*", false, c_git_status },
    { "git.hunks", NULL, NULL, "Hunks of one file (unstaged, or staged) with ids", "session_id:s*,path:s*,staged:b", false, c_git_hunks },
    { "git.stage", NULL, NULL, "Stage a file, or one hunk by id", "session_id:s*,path:s*,hunk_id:s", true, c_git_stage },
    { "git.unstage", NULL, NULL, "Unstage a file, or one staged hunk by id", "session_id:s*,path:s*,hunk_id:s", true, c_git_unstage },
    { "git.discard", NULL, NULL, "Discard unstaged changes of a file or hunk; a recovery patch is kept", "session_id:s*,path:s*,hunk_id:s", true, c_git_discard },
    { "git.restore_discard", NULL, NULL, "Put back a discarded change from its recovery patch", "session_id:s*,recovery_id:s*", true, c_git_restore_discard },
    { "git.commit_preview", NULL, NULL, "Exactly what a commit will contain (staged diff) and its preview id", "session_id:s*", false, c_git_commit_preview },
    { "git.commit", NULL, NULL, "Commit the staged changes; preview_id must match the current staged diff", "session_id:s*,message:s*,preview_id:s*", true, c_git_commit },
    { "git.switch", NULL, NULL, "Switch to (or create) a branch", "session_id:s*,branch:s*,create:b", true, c_git_switch },
    { "git.fetch", NULL, NULL, "Fetch from a remote (or all)", "session_id:s*,remote:s", true, c_git_fetch },
    { "git.pull", NULL, NULL, "Fast-forward to the upstream (never merges or rebases implicitly)", "session_id:s*", true, c_git_pull },
    { "git.merge", NULL, NULL, "Merge a branch into the checkout, or rebase onto it; stops on conflicts (never with uncommitted changes, never forced)", "session_id:s*,from:s*,rebase:b", true, c_git_merge },
    { "git.resolve", NULL, NULL, "Resolve one conflicted file: take ours, theirs, or the edited file (no markers left)", "session_id:s*,path:s*,take:s*=ours|theirs|edited", true, c_git_resolve },
    { "git.merge_continue", NULL, NULL, "Finish the merge or rebase once every conflict is resolved, or abort it", "session_id:s*,abort:b", true, c_git_merge_continue },
    { "git.push_preview", NULL, NULL, "The exact push target: remote, URL and branches", "session_id:s*,remote:s,branch:s", false, c_git_push_preview },
    { "git.push", NULL, NULL, "Push HEAD to the previewed target (never forced)", "session_id:s*,remote:s,branch:s,confirm_target:s*", true, c_git_push },
    { "history.search", NULL, NULL, "Search session titles and transcripts (case-insensitive; prefix = word starts)", "query:s*,prefix:b,include_archived:b,from_ms:n,to_ms:n,limit:i", false, c_history_search },
    { "session.export", NULL, NULL, "Export a transcript as Markdown or JSON", "session_id:s*,format:s=markdown|json", false, c_session_export },
    { "session.redact", NULL, NULL, "Replace text in a session's record and transcript (people only, on the host)", "session_id:s*,text:s*", true, c_session_redact },
    { "session.purge", NULL, NULL, "Delete a stopped session, its transcript and decisions from the store (people only, on the host)", "session_id:s*", true, c_session_purge },
    { "inbox", NULL, NULL, "Needs you: pending decisions and unread results (sessions:false = decisions only)", "sessions:b", false, c_inbox },
    { "decision.resolve", NULL, NULL, "Allow once or deny a pending request", "decision_id:s*,allow:b*,reason:s,revision:i,remember_prefix:s,remember_until:n", true, c_decision_resolve },
    { "approval.request", NULL, NULL, "Agent asks for permission (MCP approval bridge)", "tool_name:s*,input:o,tool_use_id:s", true, c_approval_request },
    { "decision.wait", NULL, NULL, "Wait until a decision is resolved", "decision_id:s*,timeout_s:n", false, c_decision_wait },
    { "question.answer", NULL, NULL, "Answer an agent's question", "decision_id:s*,text:s*,revision:i", true, c_question_answer },
    { "grants.list", NULL, NULL, "Reusable approvals", "", false, c_grants_list },
    { "grants.revoke", NULL, NULL, "Revoke a reusable approval", "grant_id:s*", true, c_grant_revoke },
    { "session.diff", NULL, NULL, "What a turn changed (stat and patch)", "session_id:s*,attempt:i,stat:b,live:b,max_bytes:i", false, c_session_diff },
    { "session.revert", NULL, NULL, "Revert files to before a turn (refuses to clobber later edits)", "session_id:s*,attempt:i,force:b,dry_run:b", true, c_session_revert },
    { "worktrees.cleanup", NULL, NULL, "Remove merged, clean, idle managed copies (dry run by default)", "dry_run:b", true, c_worktree_cleanup },
    { "usage", NULL, NULL, "Token and cost usage by agent, model or project", "by:s=agent|model|project,since:n", false, c_usage },
    { "terminals.create", NULL, "terminals.create", "Open a plain terminal", "cwd:s,project:s,title:s,host:s", true, c_terminals_create },
    { "tasks.create", NULL, "tasks.create", "Create a task (optionally start it)", "title:s*,description:s,status:s,priority:n,assignee:s,labels:a,external_ref:s,start:b,cwd:s,agent:s,worktree:b,fixture_scenario:s", true, c_tasks_create },
    { "tasks.list", NULL, "tasks.list", "List tasks", "status:s", false, c_tasks_list },
    { "tasks.retrieve", NULL, "tasks.retrieve", "One task", "task_id:s*", false, c_tasks_retrieve },
    { "tasks.update", NULL, "tasks.update", "Update a task", "task_id:s*,title:s,description:s,status:s,priority:n,assignee:s,labels:a", true, c_tasks_update },
    { "tasks.delete", NULL, "tasks.delete", "Delete a task", "task_id:s*", true, c_tasks_delete },
    { "tasks.statuses", NULL, "tasks.statuses.list", "Task statuses", "", false, c_task_statuses },
    { "workspaces.list", NULL, "workspaces.list", "Isolated checkouts", "", false, c_workspaces_list },
    { "workspaces.create", NULL, "workspaces.create", "Create an isolated checkout", "cwd:s,project:s,name:s,branch:s,base:s", true, c_workspaces_create },
    { "workspaces.update", NULL, "workspaces.update", "Rename or archive a workspace", "workspace_id:s*,name:s,archived:b", true, c_workspaces_update },
    { "workspaces.delete", NULL, "workspaces.delete", "Remove a workspace (refuses dirty or unmerged work unless force)", "workspace_id:s*,force:b", true, c_workspaces_delete },
    { "organization.members", NULL, "organization.members.list", "Members of the current organization", "", false, c_org_members },
};

const aa_cmd *aa_cmds(size_t *n) { *n = sizeof T / sizeof *T; return T; }
const aa_cmd *aa_cmd_find(const char *k) {
    if (!k) return NULL;
    for (size_t i = 0; i < sizeof T / sizeof *T; i++)
        if (!strcmp(T[i].name, k) || (T[i].mcp && !strcmp(T[i].mcp, k)) || (T[i].sdk && !strcmp(T[i].sdk, k))) return &T[i];
    return NULL;
}

/* iterate spec entries: name, type char, required, enum list */
typedef struct { char name[40]; char type; bool req; char en[200]; } spec_ent;
static const char *spec_next(const char *p, spec_ent *e) {
    if (!p || !*p) return NULL;
    const char *end = strchr(p, ','); size_t n = end ? (size_t)(end - p) : strlen(p);
    char buf[300]; if (n >= sizeof buf) n = sizeof buf - 1;
    memcpy(buf, p, n); buf[n] = 0;
    memset(e, 0, sizeof *e);
    char *colon = strchr(buf, ':');
    if (colon) { *colon = 0; e->type = colon[1]; e->req = colon[2] == '*'; char *eq = strchr(colon, '='); if (eq) snprintf(e->en, sizeof e->en, "%s", eq + 1); }
    snprintf(e->name, sizeof e->name, "%s", buf);
    return end ? end + 1 : p + strlen(p);
}
int aa_cmd_validate(const aa_cmd *c, const aj *args, aa_buf *err) {
    if (args && args->t != AJ_OBJ) { aa_buf_puts(err, "arguments must be an object"); return E_INVALID; }
    spec_ent e;
    for (const char *p = c->schema; (p = spec_next(p, &e));) {
        const aj *v = aj_get(args, e.name);
        if (!v || v->t == AJ_NULL) { if (e.req) { aa_buf_printf(err, "%s is required", e.name); return E_INVALID; } continue; }
        bool ok = e.type == 'x' || (e.type == 's' && v->t == AJ_STR) || (e.type == 'n' && v->t == AJ_NUM) ||
                  (e.type == 'i' && v->t == AJ_NUM && v->num == (double)(long long)v->num) ||
                  (e.type == 'b' && (v->t == AJ_TRUE || v->t == AJ_FALSE)) || (e.type == 'a' && v->t == AJ_ARR) || (e.type == 'o' && v->t == AJ_OBJ);
        if (!ok) { aa_buf_printf(err, "%s has the wrong type", e.name); return E_INVALID; }
        if (e.en[0] && v->t == AJ_STR) {
            bool hit = false; char tmp[200]; snprintf(tmp, sizeof tmp, "%s", e.en); char *save = NULL;
            for (char *t = strtok_r(tmp, "|", &save); t; t = strtok_r(NULL, "|", &save)) if (!strcmp(t, v->s)) hit = true;
            if (!hit) { aa_buf_printf(err, "%s must be one of: %s", e.name, e.en); return E_INVALID; }
        }
        if (v->t == AJ_STR && v->sn > (1u << 20)) { aa_buf_printf(err, "%s is too long", e.name); return E_INVALID; }
    }
    for (const aj *x = args ? args->child : NULL; x; x = x->next) { /* unknown arguments are errors, not ignored */
        if (x->key[0] == '_') continue; /* transport-internal (e.g. _deadline) */
        bool known = false;
        for (const char *p = c->schema; (p = spec_next(p, &e));) if (!strcmp(e.name, x->key)) { known = true; break; }
        if (!known) { aa_buf_printf(err, "unknown argument '%s'", x->key); return E_INVALID; }
    }
    return 0;
}

void aa_cmd_schema_json(const aa_cmd *c, aa_jw *w);
void aa_cmd_schema_json(const aa_cmd *c, aa_jw *w) {
    jw_obj(w); jw_kstr(w, "type", "object"); jw_key(w, "properties"); jw_obj(w);
    spec_ent e;
    for (const char *p = c->schema; (p = spec_next(p, &e));) {
        jw_key(w, e.name); jw_obj(w);
        const char *t = e.type == 's' ? "string" : e.type == 'i' ? "integer" : e.type == 'n' ? "number" : e.type == 'b' ? "boolean" : e.type == 'a' ? "array" : e.type == 'o' ? "object" : NULL;
        if (t) jw_kstr(w, "type", t);
        if (e.en[0]) { jw_key(w, "enum"); jw_arr(w); char tmp[200]; snprintf(tmp, sizeof tmp, "%s", e.en); char *save = NULL; for (char *x = strtok_r(tmp, "|", &save); x; x = strtok_r(NULL, "|", &save)) jw_str(w, x); jw_end_arr(w); }
        jw_end_obj(w);
    }
    jw_end_obj(w);
    jw_key(w, "required"); jw_arr(w);
    for (const char *p = c->schema; (p = spec_next(p, &e));) if (e.req) jw_str(w, e.name);
    jw_end_arr(w);
    jw_kbool(w, "additionalProperties", false);
    jw_end_obj(w);
}

static const char *code_name(int r) {
    switch (r) { case E_INVALID: return "invalid_argument"; case E_NOT_FOUND: return "not_found"; case E_DENIED: return "permission_denied";
    case E_CONFLICT: return "conflict"; case E_UNAVAILABLE: return "unavailable"; case E_TIMEOUT: return "timeout"; default: return "internal"; }
}

_Thread_local const char *g_aa_cmd_now;
int aa_host_call(aa_host *h, const aa_caller *c, const char *name, const aj *args, aa_buf *out) {
    const aa_cmd *cmd = aa_cmd_find(name);
    aa_buf err = {0};
    int r;
    aa_buf body = {0}; aa_jw w; jw_init(&w, &body);
    jw_obj(&w);
    if (aa_host_sync(h)) { r = E_UNAVAILABLE; aa_buf_puts(&err, "storage is not accepting durable writes; nothing was changed"); }
    else if (!cmd) { r = E_NOT_FOUND; aa_buf_printf(&err, "unknown command '%s'", name ? name : ""); }
    else if (!(r = aa_cmd_validate(cmd, args, &err))) {
        aj *empty = NULL;
        if (!args) args = empty = aj_new(AJ_OBJ);
        /* F103: observers reach a shared session only through the reads cmd_visible allows; say so plainly when named */
        const char *osid = aj_str(args, "session_id", NULL); const aj *os = osid ? obj_get(h, AC_COLL_SESSIONS, osid) : NULL;
        const char *prev = g_aa_cmd_now; g_aa_cmd_now = cmd->name;
        if (os && cmd_role(h, c, os) && !strcmp(cmd_role(h, c, os), "observer") && !cmd_visible(h, c, os)) { r = E_DENIED; aa_buf_puts(&err, "observers follow the session; an editor or the owner acts on it"); }
        else {
        jw_kbool(&w, "ok", true);
        r = cmd->fn(h, c, args, &w, &err);
        }
        g_aa_cmd_now = prev;
        aj_free(empty);
    }
    if (r == AA_RC_PENDING) { aa_buf_free(&body); aa_buf_free(&err); return r; }
    if (r) { /* rebuild as an error object: partial output is discarded */
        aa_buf_free(&body); jw_init(&w, &body);
        jw_obj(&w); jw_kbool(&w, "ok", false);
        jw_key(&w, "error"); jw_obj(&w); jw_kstr(&w, "code", code_name(r)); jw_kstr(&w, "message", aa_buf_cstr(&err)); jw_end_obj(&w);
    }
    jw_end_obj(&w);
    aa_buf_put(out, body.p, body.n);
    aa_buf_free(&body); aa_buf_free(&err);
    return r;
}
