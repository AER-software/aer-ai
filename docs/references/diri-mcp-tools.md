# Diri public MCP tool surface (documented facts, fetched 2026-12-21 from https://diri.sh/docs/mcp-tools/)

36 tools. The page documents no result shapes; aer ai defines its own (see `src/mcp/tools.c`, the
source of truth for argument schemas, and `docs/api.md`). `*` = marked Required on the page.

| Tool | Arguments |
|---|---|
| diri_open_session | kind(enum chat,claude,codex,gemini,agy,pi,opencode,cursor,amp,terminal,shell,browser,note; def chat), url, note_id, model_id, cwd, project, group_idx:int, title, prompt, parent_session_id, worktree:bool, branch, base, split(none,left,right,bottom), host, result_schema:object |
| diri_open_sessions | sessions:array, count:int(max 20), host, model_id, prompt({n}), title({n}), cwd, parent_session_id, result_schema |
| diri_list_sessions | include_archived:bool(false), running_only:bool, project, parent_session_id |
| diri_read_session | session_id*, last_n:int(10), include_steps:bool(false), max_chars:int(16000) |
| diri_send_message | session_id*, prompt*, model_id, post_to_parent:bool, reply_to_preview |
| diri_wait_for_session | session_id, session_ids:array, timeout_s:num(300), poll_ms:int(120) |
| diri_close_session | session_id*, force:bool — an agent cannot close its own |
| diri_tag_agent | agent*, prompt*, parent_session_id, cwd, split, wait:bool, timeout_s:num(180) |
| diri_list_hosts | — |
| diri_whoami | — |
| diri_list_children | parent_session_id, include_archived:bool |
| diri_report_to_parent | summary*, status(update,done,blocked,failed; def done), details, parent_session_id |
| diri_submit_result | result:any* — validated against parent's result_schema |
| diri_set_parent | parent_session_id* ("" = top level), session_id |
| diri_split_pane | direction*(left,right,bottom), session_id, target_session_id, kind, model_id, cwd, prompt |
| diri_open_browser | url*, split(right,left,bottom,none; def right), title, target_session_id |
| diri_notes_list | project_path |
| diri_notes_read | note_id* |
| diri_notes_create | title*, icon, project_path, markdown, blocks:array, open_in_split(right,left,bottom,tab,none; def right) |
| diri_notes_append | note_id*, markdown, blocks, after_block_id |
| diri_notes_update_block | note_id*, block_id*, type, text, checked:bool, lang, detail, icon, title |
| diri_notes_delete_block | note_id*, block_id* |
| diri_notes_replace | note_id*, markdown*, title |
| diri_schedule_agent | prompt, when, cron, in_minutes:num, at_ms:num, name, cwd, model_id, host, wake_mac:bool, paused:bool, schedule_id |
| diri_list_schedules | — |
| diri_delete_schedule | schedule_id* |
| diri_list_event_sources | — (never returns tokens) |
| diri_connect_source | kind*(folder,git,slack,github,linear,sentry,vercel,webhook,command), path, pattern, name |
| diri_create_route | source*, event*, filter:array{field,op,value}, project, agent, prompt({{text}},{{sender}},{{channel}},{{title}},{{url}}), sessions(per_conversation,one_session), name, on:bool |
| diri_update_route | route_id*, source, event, filter, project, agent, prompt, name, sessions, on |
| diri_list_routes | — |
| diri_delete_route | route_id* |
| diri_list_route_runs | route_id, limit:int(10, max 50) |
| diri_events_log | limit:int(30), source, outcome |
| diri_events_replay | log_id* |
| diri_events_reply | text*, action_kind(slack_reply,github_comment,linear_comment,webhook_post), source_name, target_label, channel_or_url, thread_ts_or_ref, thread_id — waits for user OK unless the route auto-sends |

## Agents page (https://diri.sh/docs/agents/)
Tier A full chat: claude, codex, agy. Tier B chat: cursor-agent, opencode, gemini, devin, grok, goose,
copilot, kiro-cli, qwen, amp-acp, hermes, kimi, auggie, droid, vibe-acp, kilo. Terminal recognition:
Aider, Cline, Copilot, Devin, Droid, Gemini CLI, Grok, Hermes, Kilo, Kimi, Kiro, Maki, Qoder; Pi
working/done only. Search paths: /opt/homebrew/bin, /usr/local/bin, ~/.local/bin, PATH. Plan mode
refuses permission requests; an agent that never asks is not stopped. Remote Codex/Gemini cannot ask,
so Ask first is read-only remotely. Resume/fork: not documented on that page.
