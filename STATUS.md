# STATUS

Revision: 43f37dc+ · Platform: Apple M2 Pro, macOS 26.6.2, Apple clang 21 + gcc-14, Xcode iOS 26.5 SDK

## Next command
```
make sanitize && make verify && packaging/ios/build.sh
```
Linux: `colima start` then build in the `aer-linux` image with openssh-client installed (F092 test) and ~/Aer-terminal mounted read-only as AA_AER_TERMINAL_DIR (F035; see docs/architecture.md).
Then, in order: measure the remote model on a real Tailscale link (docs/models/remote-protocol.md) → models for other subsystems → move partial rows to verified (each row's "missing" note in
docs/parity.csv names what is left: native-client drawing, live providers, real agents) (0 pending, 102 partial, 3 blocked, 1 untested-integration, 0 fully verified).

## Done (verified on this machine)
- Since c382f9e (all tests pass: macOS clang+ASan/UBSan, gcc-14, Linux aarch64 gcc ASan; test_host 805/0):
  F065/F066 forge checks panel, PR preview/exact submit, exact-SHA merge; F067 supervised delivery
  (rounds and spend bounds, stops for people, auto-merge only at the started head); F064 issues to
  workspaces. gh runs outside the checkout with --repo; network git (forge and git.fetch/pull/push)
  refuses checkout-local config beyond a plain allowlist. Stand-in gh only; no real forge was touched.
  F035/F036 terminal screen, selection, links, paste, path drop and clipboard on aer-terminal's linked core.
  F070 note blocks: table editing, block moves, undo, Markdown round trip with listed losses.
  F047 workers on other aer hosts with lease fencing (no duplicate until reconciled or fenced).
  F093 per-user helper install on hosts: verified upload, api negotiation, atomic switch, rollback, uninstall.
  F094 remote folders confirmed by repository identity (shared root commit), used for placement.
  F096 restart-based move of a stopped session to another host: verified checkpoint, one writer, reconciliation after drops.
  F011 workspace pane layouts on aer-terminal's layout engine (arrangements, drag/cancel, drop preview, stack/tile, undo).
  F012 canvas viewport culling across 200 sessions, fit, search, per-tile view state.
  F103 shared sessions with owner/editor/observer roles, hand-off, revocation, observer masking (observers deny-by-default; forks inherit members).
  F073 safe previews of Markdown, HTML, SVG, PDF, images and Mermaid with active content removed and remote links not loaded.
  F026 push-to-talk state: preview, accept, exact cancel, microphone release, external recognition only with consent.
  F017 chat/terminal switch of one conversation (mid-stream, one process, native resume, handoff offer).
  F075 per-worktree preview pane state: port check, history, reload, zoom, scoped profile, recent servers.
  F078 desktop automation broker: approved apps, window leases, memory-only protected text, pause, emergency Stop, timeline.
  F079 simulator per session by id: grant, revoke on switch, launch/terminate/open_url/screenshot, results for the app under test.
  F084 Teams/Notion/Gmail/Calendar with chosen scopes (out-of-scope dropped unstored) and route post grants.
  F074 private pages with read-only sandboxed links, approved refresh, link feedback to the agent, revocation.
  F077 automation browser on real Chrome over a pipe (isolated profile, consent for foreign tabs, no remote takeover) and F076 design mode (element at a point after scroll and scale, region PNG, verified selector, no invented source).
- Core, host, server, SDK, MCP, CLI, authorization, git hardening (see git log; earlier entries kept below)
- Since acd4c3d (all tests pass: macOS clang+ASan/UBSan, gcc-14, Linux aarch64 gcc ASan):
  F040 history search/export/redact/purge · F060/F063 git actions (hunks, recovery, exact commit,
  previewed never-forced push; repo-config allowlist + per-run pins; refused while an agent runs in
  the repo) · F004/F005 list sort/group/filter/snooze + session.update_many · F051 worktree copy
  rules (.worktreeinclude, preview, default exclusions, carry_changes) · F068 open.editor + aerai://session
  links · F085 local triggers (folder/git/command; debounce, ignore, cooldown, loopback; command
  sources people-at-host only) · UI: Changes view (stage/unstage, exact-diff review, commit), F003
  drafts per session (org-scoped; purge/redact delete them), F008 command palette (Cmd/Ctrl+K,
  archived history search, jump to turn, rebinding) · F052/F053/F057 project script import from
  .paradev/.superset config.json, conductor.json, orca.yaml (bounded YAML subset, fuzzed), person-only
  trust by hash, jobs with log/retry/rollback/cancel · F014 layered settings (locked policy wins,
  comment-preserving edits, malformed files rejected, live) · F027 fork/edit/retry with a fenced,
  labelled summarized replay (palette Retry/Fork) · F054 root test mode (exclusive lease, stash,
  recovery after restart, no overwrite of ignored files) · F024 @agent mentions (tagged children,
  owner only with @owner, Stop cancels all; composer routing).
  Since 129d8f8: F029 instruction sources and project agent-config trust (Claude starts with
  --setting-sources user --strict-mcp-config until a person trusts a hash of hooks/MCP/skills, which
  fails closed on links/caps and is rechecked at each start; per-session deny_tools inherited by
  children) · F018 models (aliases, enabled list, last used, per-project default; removing a model
  mid-run keeps the run, the next request needs a replacement) · F009 opt-in Claude Code/Codex session
  discovery and text import (sources untouched, busy = read-only, local person only) · F055 port
  claims with conflict explanations and job port blocks; aa_proc_stop never signals a reaped pid.
  Since 5a2d832: F031 usage limits (persisted reset, bounded backoff, continuation-only resume, sign-in
  never retried) · F046 races (isolated worktrees, pinned snapshots, take stages without committing,
  conflicting combine opens a review worktree) · F050 multi-repo tasks (per-repo bases, failures,
  diffs; commits never atomic) · F101 note block versions kept and resolved (keep_host/local/merge) ·
  F037 bounded terminal memory + persisted, searchable, redactable term log (1M lines < 6 MB) ·
  F087 bots (no secrets, memory proposals, export/import, revoked connectors left out).
  Since 103f663: F025 attachments (fd-checked containment, no truncation, dry-run preview) · F022 step
  pager with failing-step jump and related patch · F033 provider gateways (keys by variable name,
  endpoint per session, inherited provider vars replaced) · F061 review drafts with unambiguous
  re-anchoring, sent only to the agent · F041 coordinator with evidence-based acceptance and one
  final summary · F092 host picker with pinned host keys (changed key blocks).
  Since 33961fe: F088 skill catalogs (commit-pinned, tree-read, unsafe entries refused, every
  permission accepted explicitly, rollback, revoke on remove) · F030 accounts as separate agent
  config folders + diagnostics.export without account data · F097 Wake-on-LAN on request, confirmed
  shutdown · F072 session files (containment, line-aligned parts, byte-exact non-UTF-8 edits,
  version-checked writes with merge offer, restorable trash, search/quick open) · F059 diff view
  with content anchors (current/moved/stale).
- Portable C UI core (src/ui): sessions, transcript, approvals (exact argv, sanitized, never silently
  cut, id+revision bound, keyboard grace), questions, new session, compact phone layout, pairing screen
- macOS app in C (src/platform/apple/app_mac.c): AppKit via objc runtime; runs; headless PNG snapshots
- Remote companion endpoint (src/remote): loopback/Tailscale only (else --allow-lan), one-time codes,
  device tokens as digests, scopes, local-only management, Bearer-only API, no-JS web companion with
  CSRF/Origin/CSP/Host checks, separate HTTP connection pool
- SDK remote transport (aer_ai_connect_remote, aer_ai_pair) with the same address policy
- Android phone app in C (src/platform/android/app_android.c, NativeActivity, FreeType over system fonts): packaging/android/build.sh;
  run on an Android 15 emulator paired to a real host (pair, live inbox, answer, send, revoke); screenshots docs/screens/android-*
- iPhone/iPad app in C (app_ios.c): built with packaging/ios/build.sh; run in iOS 26.5 Simulator
  (iPhone 16 Pro, iPad Pro 11) paired to a real host; screenshots docs/screens/
- Linux desktop app in C (src/platform/linux): Wayland xdg-shell, software canvas, FreeType;
  ran under headless weston; all suites pass on Linux aarch64 gcc-14 incl. ASan+UBSan
- TSan rerun after UI/remote work: 5/5 pass, 0 reports
- docs/parity.csv, docs/agents.csv (25 profiles, probed), docs/architecture.md
- OPT-5 kept: decisions-only inbox, -81% bytes per approval refresh (paired A/B)
- B14 headless benchmark (native SDK path vs web companion; docs/benchmarks.md)
- Linux app: key repeat
- Tests: test_core 281, test_host 60, test_cli 19, test_ui 55, test_remote 63 — all pass under
  ASan+UBSan and gcc-14 -O3 

## Pending gates / blockers
- Android: companion built (NDK 28.2, arm64) and run on an Android 15 emulator; not yet on a physical device or a tablet-size emulator; debug-signed only.
- Linux: keyboard input verified under headless sway (verify/linux-input.sh: answer by key, type and send); pointer clicks not driven yet (no persistent virtual pointer in the container).
- B-DIRI-BIN: no Diri binary → no comparative claims.
- Real-agent runs (Claude/Codex) not executed: would use the user's accounts.
- iOS on a physical device: needs the user's signing identity; not done.
- No TLS of our own (by design, no custom crypto): remote use relies on Tailscale/WireGuard.
- QR pairing: encoder verified by CoreImage; terminal rendering and a real camera scan not checked.
- docs/models: remote-protocol.md (checked, 2.7% error); other subsystems not modelled yet. Fuzzing: 6 libFuzzer harnesses, 4 bugs found and fixed, latest round clean (docs/fuzzing.md); journal harness coverage is low.
