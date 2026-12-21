# Threat model (working draft)

Assets: user source trees and Git history, credentials in the user's environment, approval
decisions, the event journal, notes.

Principals: the local user (UI, CLI, SDK); agent processes the host spawns (same OS uid);
MCP clients; event sources (HMAC-signed webhooks); scheduled and routed runs.

## Boundaries and controls
| Boundary | Control | Evidence |
|---|---|---|
| Other OS users → host socket | socket in 0700 state dir, `getpeereid` uid check | src/host/server.c |
| Agent → host (impersonating the user) | per-run capability token (only SHA-256 digest stored); peer pid ancestry and process-group mapping pins a connection to the agent's session regardless of what it claims | server.c `agent_of_peer`, test_host §8 |
| Agent → wider authority | agents cannot raise modes above their own, control non-descendant sessions, decide permission requests, create grants, choose executables; schedules/routes store the creator's `max_mode` and are clamped at fire time | cmd_session.c, cmd_more.c, test_host §8 |
| Repository content → code execution in host's git | hooks, fsmonitor, pager, ext diff, textconv disabled; attributes from empty tree; every configured filter driver replaced by passthrough; fail closed if overrides do not fit or config cannot be read | src/git/git.c |
| Approval races | single atomic pending→terminal transition, revision + generation fencing, consume-once use, 1 h expiry denies | decision.c, verify_explore |
| Reusable grants | token-boundary prefix, principal/host/project binding, never for destructive ops; fail-closed allowlist | decision.c, test_core |
| Webhooks | HMAC over "<ts>.<body>", 5 minute window, delivery-id dedupe | cmd_more.c |

## Residual risks (accepted, documented)
- **Same-uid agents.** Agents run as the user. A process that double-forks away from its agent
  (reparented to launchd/init) and connects without its token is treated as a user client.
  Closing this needs OS sandboxing of agents (macOS sandbox profiles / Linux namespaces), which
  is not implemented. Agents in `full` mode can also simply edit files directly.
  The same residual risk covers every person-only command, since "person" means a client that is
  not pinned to an agent: decision.resolve, session.redact, session.purge, and the git.* changes
  (stage, discard, commit, push). A purge cannot be undone. Caller identity is derived on the server
  (process ancestry and process group); the label a client sends is never trusted alone.
- **Agent-planted repository config.** An agent can write its checkout's `.git/config`. Every
  person-side git change (git.stage ... git.push) first lists the repository's own config
  (local/worktree scope, includes counted) and refuses if it sets core.sshCommand, gitProxy,
  askPass, credential.*, url.* (insteadOf), http.*, protocol.* or gpg.*. Diffs run with
  --no-textconv and --no-ext-diff. Filters, hooks, fsmonitor and pager are overridden on every call.
  The push preview uses `git remote get-url --push --all` (rewrites applied); a remote with several
  push URLs is refused. Residual risk: a global `insteadOf` set by the user is trusted.
- **Repository attributes and `git apply`.** All git runs pass `--attr-source=<empty tree>` so a
  repository's .gitattributes cannot select filters. Git 2.50.1 segfaults in `apply` with that
  option, so `apply` (hunk stage, unstage, discard) runs without it. There it relies on the
  per-sequence filter-driver overrides and `core.attributesFile=/dev/null`.
- **Agent CLIs' own permission systems.** For PTY-only agents without an approval protocol, ask
  and plan modes are refused rather than emulated.
- **External side effects.** A decision guarantees one local use, not exactly-once at a provider.
