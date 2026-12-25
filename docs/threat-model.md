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

- F103 shared sessions: membership narrows visibility (outsiders in the organization get not_found); observers are deny-by-default in cmd_visible (the check every session lookup goes through): only session.read and session.members resolve, and session.read gives them the record's outline and replaces key-looking events and results; children, forks and browser panes carry an immutable acl_root stamped at creation (or when sharing starts); re-parenting never changes it and a deleted root fails closed (only the session's own principal keeps it). Dictation records go with drafts on redact and purge. Only the owner's own account shares, revokes or hands over.

- F073 previews never run document code or fetch: HTML is reduced to text with active elements, handlers, javascript: URLs and forms removed; SVG is refused on any sign of code or smuggling (no XML parser: entity and character references, DOCTYPE, animation, embeds and handlers with any separator are all refusals) and is drawn only as an image; PDF actions are flagged and pages go to the platform viewer; remote references are listed only. Paths use files.read's containment (no symlink escapes).

- F026 dictation: recognition is local unless the person allows an external engine (the reply states where audio goes); the host stores text only, never audio; one microphone holder per draft.

- F017 surface switch: the terminal form keeps F029's project-config trust gate, the resume-id validation, the session's mode and denied tools (codex refuses the terminal when tools are denied, since it cannot express that); a terminal run has no steering or question channel, and sends are refused while it owns the conversation; it starts only after the previous process exited, so two processes never write one conversation.

- F075 preview: http(s) only, no file:, javascript: or data: pages; each worktree gets its own browser profile id so cookies and storage never cross worktrees; the host never launches a browser.

- F078 desktop automation: apps need a person's approval; window ownership comes from the local accessibility client, never from a worker; one lease holder per window, workers act only for sessions they control; withdrawing approval revokes leases and waiting steps; protected and key-looking text stays in memory only and is wiped on use or Stop; only the local person's client executes or controls steps; Stop revokes everything pending.

- F079 simulators: a person grants one simulator and one app per session; actions carry no device id, so a new grant revokes the old; results are recorded only for the granted app; screenshots bring that app forward first.

- F084 scoped providers: person-chosen read scopes without wildcards; out-of-scope events are dropped before storage, so unrelated mail never enters the log; a routed session (and its children and forks) may only request posts to its route's person-given grants, and each post still needs approval; agents cannot add grants or edit a granted route; signed sources take the verified body as the event; Teams batches are cut to in-scope items.

- F074 pages: Markdown rendered with everything escaped; links are 128-bit random tokens with only the digest stored; served with the strict CSP plus sandbox (no scripts, no fetches, unique origin), so a page cannot reach the API; link feedback is untrusted text kept on the page for the agent to read, never queued as a prompt; approving a refresh is bound to the digest of the reviewed text; pages are purged and redacted with their session; revocation is immediate.

- App approvals: a click or key approves only what was drawn unchanged for 600 ms with no overlay above it.
- A coordinator's planner is read-only (mode plan), and its reply is data: only step names, roles, prompts and order are taken from it, and nothing runs until the starter approves the exact steps (by digest); planned workers ask first unless the starter chose otherwise.
- @path suggestions offer only names that the host reads back as that one file (never an agent: bare names go in as ./name) and that contain no control or bidi characters.
- Merge and rebase are person-only, use the same hardened git runs as commits (no hooks, no repository merge drivers, pinned program keys), never start with uncommitted changes, and an abort returns the checkout to where it was.
- Git path commands run from the checkout's top folder only when it is the nearest folder upward with a .git entry; a repository's core.worktree cannot widen what they or open.editor reach.
- App tests set an editor that is not installed, so a stray click in a test cannot open a real editor.
- Turning a route on or off is not a review: an agent-made route keeps its mode limit and maker; only a person's substantive edit adopts it.
- Destructive buttons in the app (hunk discard) confirm on a second click bound to the same object, not a list position.
- Coordinators advanced by the host act as exactly the caller who started them, re-checked before each step: a revoked device or one without work scope stops the coordinator.
- Plain shells are for a person at this computer only: agents, schedules, routes and paired devices cannot open one or type into one; no queued input; the host re-checks before starting one (a shell runs commands with no approval).
- Terminal history on disk is bounded by terminal.retention_mb and terminal.retention_days.
- Reasoning effort is one of five known words before it can reach an agent's argument (codex -c).
- Folder watch descriptors have a process-wide budget (a quarter of the descriptor limit, at most 256); past it, sources fall back to 1 s scans.
- F076/F077 automation browser: Chrome is driven over --remote-debugging-pipe (no debugging port); the default profile is fresh and deleted on close; named profiles need a person's per-session allowance and are signed into by the person; tabs aer did not open need a person's consent; remote callers cannot drive it; each session gets its own browser context; named-profile allowance re-checked per use, withdrawal closes tabs; tab consent bound to the requesting session; only people put a selection in the composer; design mode never invents a source mapping.
- Restrictions travel (and fail closed: agents that cannot deny single tools are refused; agents of restricted sessions cannot open terminals): deny_tools carry into forks, agent-opened sessions, agent-made schedules and routes, and machine moves (a route's thread session with other tool limits a wider mode than the route allows, or another folder or agent is not reused); agents change or delete only routes their own session tree made, a person's edit makes a route theirs, and a route that may post is deleted only by a local person; routed sessions are not moved; worker folders must be plain absolute paths; redaction covers decisions, review comments, trash and delivery records, and purge removes review, delivery and move records and the worker record carrying a moved session's summary. Design mode runs its picker in an isolated JavaScript world, and page-made selector text is reduced to selector characters outside the JSON fence.

## Residual risks (accepted, documented)
- F103: the key detector is pattern-based and can miss keys an observer then reads in session.read.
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
  (local/worktree scope, includes counted). It refuses while any key outside an allowlist is set
  (format and core flags, remote url/pushurl/fetch, branch tracking, user, LFS filter; see
  `safe_key` in src/api/cmd_git.c). Commit, fetch, pull and push also pin the program-running keys
  through GIT_CONFIG_COUNT (command scope, above local): core.sshCommand, askPass, gitProxy,
  alternateRefsCommand, gpg programs and protocol.ext. Each takes the user's global or system value,
  or a safe default; credential.helper is reset to the user's own list. A rewrite between the check
  and the run therefore cannot start a program. Diffs run with --no-textconv and --no-ext-diff;
  push, pull and switch never recurse into submodules. The push preview uses
  `git remote get-url --push --all` (rewrites applied); several push URLs are refused.
  The push goes to the confirmed URL itself (not the remote name), and person-side changes are
  refused while any agent session is running in the same repository, so nothing can rewrite the
  config between the check and the run. Residual risks: a process that double-forks away from its
  agent (see above) could still race; a global `insteadOf` set by the user is trusted.
- **Worktree copy (F051).** Only gitignored files matching `.worktreeinclude` or the request's
  patterns are copied (untracked work only on request). Secret-looking names are excluded unless a
  person opts in (agents cannot). Dependency trees, files over 50 MB (500 MB total) and symlinks
  that resolve outside the repository are excluded. Files are opened with O_NOFOLLOW and created
  with O_EXCL. worktree.copy_preview lists paths, bytes and exclusion reasons first.
- **Repository attributes and `git apply`.** All git runs pass `--attr-source=<empty tree>` so a
  repository's .gitattributes cannot select filters. Git 2.50.1 segfaults in `apply` with that
  option, so `apply` (hunk stage, unstage, discard) runs without it. There it relies on the
  per-sequence filter-driver overrides and `core.attributesFile=/dev/null`.
- **Agent CLIs' own permission systems.** For PTY-only agents without an approval protocol, ask
  and plan modes are refused rather than emulated.
- **External side effects.** A decision guarantees one local use, not exactly-once at a provider.

- **Local trigger sources (F085).** Command sources run a program every interval outside approvals,
  so only a person at the host may create them (agents and paired devices are refused) and the tick
  runs only sources marked as set up that way. Agents may watch only inside their own session
  folder. Each folder scan checks that the opened folder has the device and inode recorded at
  connect, so a folder swapped for a symlink is not scanned. Scans share a 40k-entry budget per
  tick, and the start rotates between sources. Residual risk: a git source path swapped between the
  check and the `git rev-parse` call would reveal another repository's HEAD hash and branch name to
  the event log; no file content is read.
- **Imported project scripts (F052).** Setup, run and archive scripts from `conductor.json`,
  `orca.yaml`, `.paradev/config.json` or `.superset/config.json` are shell code from the repository.
  An import stores them untrusted with a SHA-256 of the translated config. Nothing runs until a
  person at the host calls project.trust with that hash; a new import clears trust. What runs is the
  stored copy the person reviewed, never a re-read of the file. Config files are read only inside the
  project (realpath containment, regular files, at most 256 KiB, a bounded YAML subset that rejects
  anchors, aliases, tags, flow collections and duplicate keys). The config's cwd must resolve inside
  the workspace. Variable names from a config cannot set PATH, HOME, IFS, ENV, BASH_ENV, LD_*, DYLD_*,
  GIT_* or AER_*. Residual: a trusted script is arbitrary code running as the user, as in every
  predecessor. A legacy `<key>.sh` beside the config is stored as text, so the trusted hash covers it. Commands that call other repository files (`./setup.sh` written inline, package scripts) run whatever those files hold at run time, as in every predecessor. Agents may start trusted scripts only for their own session's project, in its workspace, and only in auto or full mode. A paired phone
  (a person) may start them, but may not trust them.
- **Repository settings (F014).** `.aer/settings.conf` is repository-controlled (agents can write it). The local layer is kept in the state folder (`repos/<sha256(root)>/settings.local.conf`), outside the tree agents write to; a `.aer/settings.local.conf` in the repository is not read. The repository a folder belongs to is git's top level only when that really contains the folder's real path (repository config such as core.worktree cannot borrow another repository's local layer). Settings that would
  widen what agents may do (session.mode) or set retention cannot come from the repository layer;
  values are checked against fixed types and choices; a locked organization value cannot be
  overridden. Changes are person-only (organization: at the host). A `.aer` that is not a plain
  folder (e.g. a planted symlink) is refused for writes.
- **Summarized replay (F027).** A fork sends earlier transcript text to an agent. That text can
  include agent output, so continuation lines are indented (they cannot start a `Person:` line), the
  block is fenced by a random nonce, and the block says it is quoted history, not instructions.
  Residual: an agent may still follow injected text, as with any context.
- **Root test mode (F054).** root.lease changes the person's main checkout, so it uses the same gate
  as other git changes (people only, refused while an agent works in the repository, repository
  config allowlist). It never discards work: a dirty root is refused or stashed into a recorded stash
  applied by hash on release, and release refuses while tracked files differ, keeping the lease.
- **Repository agent config (F029).** A cloned repository can carry `.claude/settings.json` hooks and
  `.mcp.json` servers that run programs when an agent starts. aer starts Claude with
  `--setting-sources user --strict-mcp-config` (its own approval bridge still comes in through
  `--mcp-config`) until a person at the host trusts that project with project.agent_config.
  Instruction files (CLAUDE.md, AGENTS.md ...) are text and always read. Residual: other agents'
  project config (e.g. Codex `.codex/config.toml`) follows that agent's own trust rules; the
  `--setting-sources` flag was checked in the installed Claude CLI's help, not against a live run.
- **External session discovery (F009).** Off by default; when on, it reads other tools' transcripts
  under the user's own config folders (Claude `projects/`, Codex `sessions/`), bounded to 2000
  files and only text parts. Import locates the file through its own scan by agent and id, never a
  path from the caller, and never writes to the source. Imported text is shown in aer and may contain
  anything the person typed there before.
- **Ports and stopping processes (F055).** aer signals a process group only while its leader is
  aer's own unreaped child (running or a zombie, checked with `waitid(WNOWAIT)`); once reaped, the pid
  may belong to anyone and is never signalled. Ports bound by other programs are reported, never
  freed by killing. Port probes bind briefly to wildcard/loopback and close at once; nothing listens.
- **Usage limits (F031).** aer never retries before the provider's stated reset, never switches
  accounts on its own, and bounds unknown-reset checks to six, then stops. A resume continues the
  agent's own session with a fixed continuation prompt, so nothing aer sent is replayed; agents that
  cannot resume are not retried. Expired sign-in is never retried.
- **Terminal history (F037).** Terminal output is also written to `<state>/term/<sid>.log` (0600,
  O_NOFOLLOW). Redaction rewrites it in place via a temp file and rename; purge deletes it. Chunks
  evicted from memory are not in later journal checkpoints, so the term log is their only copy.
- **Bots (F087).** Profiles refuse key-like values and secret-named fields; memory changes from a
  bot's own session are proposals a person applies; runs list revoked connectors and leave them out.
- **Provider gateways (F033).** Only a person at this computer sets providers. Keys stay in the
  person's environment (aer stores the variable's name); base URLs must be https or localhost
  with no userinfo; a provider's variables replace inherited ones so a stray ANTHROPIC_BASE_URL
  cannot redirect data; every session records its endpoint.
- **Hosts (F092).** Discovery reads only the local ssh config or local tailscale client, on request.
  Host keys are pinned by a person from fingerprints shown on first verify; ssh is run only with
  aer's known_hosts and StrictHostKeyChecking=yes, so a changed key fails in ssh itself as well as
  in aer's own status check.
- **Coordinators (F041).** Only the person who started a coordinator can see or advance it;
  workers run with that person's caller identity; caller-supplied step state is discarded.
- **Skill catalogs (F088).** Installs are pinned to a full commit id and read with git cat-file
  from aer's own bare copy; no hooks, checkouts or bundle scripts run. Executable, symlink and
  submodule entries are refused. Permission growth on update needs an explicit per-permission yes.
- **Forge (F065/F066).** gh runs with the person's own sign-in; its output is data. Forge
  failures read as Unknown, never passing. A PR is created only from an exact preview after origin
  is confirmed at the local head; merges pin the reviewed SHA. Tests use a stand-in gh: nothing
  is ever published by the test suite.
- **Network git from a checkout (F065/F067).** Before push or ls-remote, aer reads config with
  --show-scope and refuses any key the repository or worktree itself sets outside a plain allowlist
  (format, remotes' url/fetch, branch tracking, user name/email); ssh commands, helpers, rewrites,
  signing programs and the rest may come only from the person's global/system config. Applies to
  git.fetch/pull/push too. Delivery pins the target repository at start. Issue text and titles reach
  agents only inside a data fence longer than any backtick run.
- **Terminal output (F035/F036).** Output is parsed by aer-terminal's core, which never answers
  clipboard reads or title queries. OSC 52 writes wait for a person; remote devices need that
  person's per-session allowance. Pastes drop ESC, so pasted text cannot end bracketed paste and
  inject keystrokes; un-bracketed multi-line pastes need confirmation. Only http/https links are
  offered. Dropped paths are single-quoted and control characters are refused.
- **Workers on other hosts (F047).** Only trusted hosts (pinned keys) that a person opened to
  workers, and only in the remote folders they listed. Runs hold leases their own host enforces, so a
  lost controller cannot leave a duplicate running past the lease; a replacement waits for a settled
  state or for the lease plus a margin. The remote command line is single-quoted JSON.
- **Host helper install (F093).** Only by a person at this computer, onto a trusted host, with no
  root. The upload is hash-checked on the host before anything runs. The binary runs once,
  unlinked from the live path, to report its version and api, and only then is the link switched.
  A failed health check rolls back. Uninstall needs the host's address typed again.
- **Moving a session (F096).** Only by a person here, to a trusted host and a confirmed folder. Only
  the untracked files the person names are sent (relative, inside the folder, no .git), each
  hash-checked on arrival. The source refuses new turns while a move is pending or done, so there is
  one writer. The conversation travels as labelled, quoted history.

- Android companion: the paired host's address and device token are one file in the app's private data folder (0600, written atomically, O_NOFOLLOW); the manifest turns backups off so the token never leaves the device. The app has no Java of its own; JNI calls only read key characters, the launch link, the light/dark setting and show the keyboard. There is no aerai:// link handler on Android, because any app may register the same custom scheme and read the one-time code; the address and code are typed. Taps that arrive while another app's window covers ours are dropped (tapjacking), and overlays are hidden on Android 12+. Known remaining risk: the iOS app still accepts aerai://pair links (they only fill the form, but a different app claiming the scheme could read the code; the code is single use for 10 minutes and the stolen pairing shows in `aer-ai devices list`). Tokens go only to loopback/Tailscale addresses, as on every client; the emulator test used adb reverse to loopback.
- Linux app: a keyboard or pointer that goes away and comes back (unplug, Bluetooth) is released and picked up again (checked under headless sway with virtual keyboards, verify/linux-input.sh).
- Live follow of an imported session reads only the file the host's own discovery scan found (stored as follow_path, which no command accepts from a caller: unknown arguments are rejected), opens it with O_NOFOLLOW, regular files only, and stops when discovery is turned off.
- Android devices for agents (F079): adb joins arguments into one device shell line, so every value (package, URL, typed text) is single-quoted; taps, typing and screenshots need the granted package (compared exactly, from strictly parsed ActivityRecord/Window lines) to be both the resumed activity and the focused window, and a screenshot is deleted if the app left the front during capture; open_url is confined to the granted package (-p), so another app cannot receive it; a switch between the check and the input can still race (instrumentation bound to the package would close it); a person grants one serial and one package per session.
- Imported-session follow fails closed: an unreadable file or discovery turned off stops following but keeps the session read-only; only a fresh successful look showing 15 s of quiet makes it writable.
- Settings account layer: <state>/account.conf (0600, written atomically, no symlinks followed), below organization policy so a policy still wins; agents cannot set it; per-computer keys (discovery.external) are refused there.
- Linked folders (F050) widen what an agent can reach, so only a person sets them at session.open; each is resolved to its real path and refused if it is the whole disk or the state folder (or contains it); forks and tagged children do not inherit them. The same check runs again before every agent start, and a folder whose real path changed since it was linked refuses the start; the agent itself still resolves the path after that check (an inherent window).

## F015 backup, restore, data removal
- All three need the host stopped: they take the host's lock, so a host cannot start mid-copy and a live journal is never copied half-written.
- A backup is used only when every file named in its MANIFEST hashes to the recorded SHA-256 and no listed path is absolute, has `..`, or leaves `repos/`; anything else refuses with nothing changed. The hash guards against damage, not an attacker who can rewrite both the files and the manifest; a backup folder deserves the same protection as the state folder.
- The restore preview opens a throwaway copy, never the live state, so reading a bad backup cannot change it. The replaced files are kept beside the state folder before anything is overwritten.
- `remove` refuses a folder without a journal or checkpoint (and `/` or the home folder), deletes only inside the state folder, does not follow symlinks (nftw FTW_PHYS), and keeps a managed copy that has uncommitted work or that git cannot read.
- Restore never brings authority back. One list in src/cli/data.c names it: the devices, grants, sources, routes, hosts and org collections whole; the trust fields of each project (trusted_hash, agent_config_trusted, agent_config_hash, project_config_trusted; cleared for a project absent now); settings entries abrowser:allow:*, desktop*, org_policy*; and page link digests. All are carried over from the current state, so anything revoked after the backup stays revoked (test_cli: a source disconnected after the backup is still gone after restoring it).
- File lists that would exceed the backup limit abort before anything is written instead of being cut short; a backup without a journal or checkpoint is refused.
- `remove` asks git about each managed copy again immediately before deleting it, with no fixed-size keep list; anything git cannot read is kept.
- The restored state is built in a staging folder beside the state: copied, opened by the host's own loader, given the current authority, and only then moved into place, with the current files kept aside first. A failure before the move leaves the live state untouched. Before the first file moves, a durable RESTORING marker naming the copy kept aside is written; while it exists the host refuses to open the state and `data backup` refuses, and a rerun of restore takes the current authority from that copy, never from the mixed files (test_cli).
- `host serve` takes the host lock before it reads the state (aa_host_lock), so a host starting during `aer-ai data` cannot serve state read before or during the change.

## F003 paths outside the project
- Starting a new session whose task names absolute paths (optionally @-prefixed) outside the chosen project, or with `/..`, first asks: keep them, or remove them from the task. Nothing is sent until the person answers.

## Updates (F015)

`aer-ai update apply` installs only a package whose SHA-256 matches its manifest. The hash proves integrity, not origin, so on macOS the staged file (the exact bytes that get renamed into place) must also satisfy an explicit code requirement: anchored to Apple, the running program's identifier and its Team ID as the leaf certificate's OU (the running program's own signature must chain to Apple first, so ad-hoc or self-made certificates never count). The version is read from the package's bytes, which the signature covers, so an older signed build cannot be passed off as newer. Where that cannot be shown (Linux, ad-hoc or unsigned builds) the update is refused unless the person passes `--trust-unsigned`. Nothing is fetched from a network; the previous binary is kept for `update rollback`. Residual risk: a person who vouches for a malicious file with `--trust-unsigned` installs it.

## Quoting and editing earlier messages (F027)
- Quote copies an agent's reply into the composer. The text is cleaned first (no bidi overrides or control characters, cut on a code-point boundary), as it is on screen.
- A quoted line ("> ...") tags nobody: both the app's mention check and the host's `session.ask` parser skip such lines, so a reply that says "@other-agent do X" cannot be relayed to another agent by quoting it (tested in test_host). A quote pasted after typed text starts its own line, so "> " covers it there too (tested in test_ui).
- The transcript's click targets (message, Edit, Fork, Quote) are clipped to the transcript area, and the buttons are drawn only when fully inside it, so a long message scrolled off the top cannot lay a target over the header, approval or composer controls.
- Edit and Fork create a new session (session.edit / session.fork); the original transcript and files are not changed.

## Bot schedules (F087)
- A bot's schedule is an ordinary schedule with a `bot` link: it is created by the same person-at-this-computer check as the bot, gets the same mode cap (`stamp_cap`) and tool denials, and runs as the "scheduler" caller in the bot's organization.
- Importing a bot never starts automation by itself: the imported schedule is created paused.
- A schedule whose timing does not parse is refused before the bot is changed, so a bot never points at a half-made schedule.
- Every schedule, bot schedule and route run is started with an explicit mode: the one asked for, else the live `session.mode` default, cut down to the cap. Before, a run with no mode fell back to the default after the cap check, so a wide default could exceed a narrow cap (found by review; test_host sets the default to full and checks a plan-capped bot schedule starts in plan, and fails without the fix).

## Project config files (F052)
- `.paradev/config.toml` is read by a bounded TOML subset reader with the same limits as the YAML one (256 KiB, regular file inside the project, no symlink escape). What it does not understand exactly is refused whole, with the line, so a script is never imported from a half-understood file. Imported scripts stay untrusted until a person trusts their hash.
- Automatic setup (F052): only a script whose imported config hash a person has trusted runs by itself when a new worktree opens; a re-import makes it untrusted again until trusted. With wait_for_setup, nothing reaches the agent before setup succeeds; a failed or cancelled setup sends nothing and keeps the task in the paused queue.
- Review fixes: the TOML reader's number buffer reserves room for an exponent sign (a 62-digit number with `e+1` is refused, under ASan), keys and table names are limited to 32 parts; a schedule that reuses its session applies the schedule's current mode before the cap (tested by narrowing a schedule that already ran); a bot run resolves its default mode from the bot's current project.
- Review fixes (round 2): automatic setup follows project.script's gate (an agent below auto mode, or a plan-mode session, never triggers it; the session records needs_person); Stop and close cancel a pending setup so a held prompt is never sent after the person stopped it; a reused schedule session's mode is only narrowed by the schedule, and an agent running its own schedule lowers the cap to its own. Each has a test.
- The app's script review shows the cleaned text of exactly the config it will trust; trusting a not-yet-imported config imports it first and trusts it only if its hash equals the one reviewed.
- Review fixes (round 3): the script review never offers Trust for text it could not show whole (cut by the buffer or taller than the box), and the trust action re-checks that; sessions opened by a schedule or route (no person's authority) run setup by themselves only in auto or full mode. Both tested, and both tests fail without the fix.
- open.preview (F055): people only; opens http://127.0.0.1:PORT/ for a port aer itself holds and that is listening. The URL is built from the integer, so a request cannot name a command, a host or a path; a port held by a program outside aer is refused.
- Review fixes (F055 strip): open.preview is for a person at the host computer only (refused for paired devices and in remote_denies); a port claimed for a session is listed, previewed or released only by those who can see that session, and an unseen claim answers exactly like no claim; xdg-open is taken only from fixed system folders, never searched on PATH; the app's Open/Release/Stop buttons carry the port or job id drawn, not a row index. F103: observers may follow a session live, with key-looking events hidden as in session.read. Each tested and mutation-checked.
- Observer hiding (F103) checks what each event says once decoded (every string and member name, each piece around an embedded NUL), so JSON escapes cannot hide a key; an event that does not parse is hidden. Presence is in memory only, counts people (never agents) and says only "seen in the last minute" to those who can see the session.
- File editor in the app (F072): text from the host is copied only if it fits the buffer (else read-only); keys reach the editor only when it was drawn in the current frame with nothing over it (no palette), never with Cmd/Ctrl held. files.read now treats overlong forms, UTF-16 surrogates and code points past U+10FFFF as not UTF-8 (exact hex), so such files are never silently re-encoded. Tested and mutation-checked.
- Note editor in the app (F070): an edit is bound to the block id and revision it started from, found again by id after every reload (a block removed elsewhere ends the edit and says so; it never moves onto a neighbour); a block longer than the app holds is read-only; unchanged text is not written; a new block is edited only when its id from notes.append is among the blocks shown, and adding is refused when the note has more blocks than the app shows.
- Project scripts (F053): an override is set only by a person at the host and runs only for that person's runs and sessions they own; it still needs the project's imported scripts to be trusted. The shell comes from the person's settings (never the repository file, which agents can write) and only from /bin/sh, /bin/bash or /bin/zsh. A job started later by start_all runs with the asking caller's own gates again (an agent's mode and session are checked at that moment). Stopping or closing a session cancels its waiting jobs, and a deferred start re-checks that the session is still open. A data restore keeps overrides as they are now (a backup cannot bring back one that was cleared), and projects.list shows each person only their own. On restore every copy of a trust key is removed before the current value is set (a backup with a repeated key cannot keep its own), and the restored scripts' hash is recomputed: trust stays only if it matches the hash trusted now. Workspace variables are set only by a person at the host (paired phones and observers may read them, agents get nothing), since they change what trusted scripts run; names that make a shell or interpreter load code (SHELLOPTS, PS4, NODE_OPTIONS, PYTHON*, PERL5*, RUBYOPT, JAVA_TOOL_OPTIONS, NPM_CONFIG_* and the like) and other tools' reserved prefixes are refused, per session, under the same name rules as the config (no PATH, HOME, LD_*, DYLD_*, GIT_*, AER_*, ENV, BASH_ENV, ZDOTDIR) and apply only to that session's jobs.
- Companion offline cache (F101): transcripts and lists the phone already displayed are kept on the device in app-private storage (files 0600, folder 0700, opened with O_NOFOLLOW; a link at the folder disables the cache); no token or credential is written there (the token stays in the keychain / app storage as before). The cache and queued messages are wiped when the host removes the device. Queued messages are sent through the same authenticated call path once connected, so the host's checks apply then.
- Review fixes (F101): cache file names and the outbox are bound to the paired host's address; a new pairing and an unpaired start wipe the cache (including interrupted .tmp files); a removal noticed while flushing writes nothing back. Every send from a companion carries a random client_msg_id from its first attempt; the host keeps the last 64 per session and answers a repeat as a duplicate without running it, so a queued resend after an ambiguous failure cannot start the agent twice. The synthetic "queued" reply is parsed with its real length (the composer empties). Tested and mutation-checked.
- State format (F015): a FORMAT number newer than this build, or an unreadable one, makes the host refuse to open the state without touching any file.
- Port forward to phones (F055): a new listener per forwarded port, only on the device listener's address (never a default public one) and only while that listener exists. Asked for by a person with the work scope, never an agent. The app behind it runs code an agent may have written, so it gets its own origin (its own port) and never sees aer's credentials: the link token becomes a per-port HttpOnly cookie, every request head is checked and rewritten (aer's aad/aaf cookies removed, Host set to the local port, one request per connection so each is checked), and responses cannot set aer's cookie names. Exactly one request per connection reaches the app: only its declared body (Content-Length; chunked bodies refused with 411), nothing after it; the app's Connection and Keep-Alive headers are replaced by Connection: close. A websocket is relayed raw only after the app answers 101 to a request with a Connection token 'upgrade' and Upgrade: websocket; a 101 nobody asked for, a response head over 16 KiB, or a non-HTTP/1 answer gets 502. Each forward belongs to the device that asked and ends when that device is removed or loses the work scope, with the claim, after 8 hours, or when the host stops; the connect to the app never blocks the host loop. Request and response lines with a bare CR, NUL or other control character (tab excepted), and header names that are not RFC 9110 tokens, are refused (400 to the browser, 502 from the app) before anything is relayed. Response headers with a malformed name (empty, leading or trailing space or tab) get 502, and Set-Cookie lines with no name, no '=' or an aad/aaf name are dropped, so the app cannot set aer's cookies through a different reading. Cookies ignore ports, so a page on the forward can still set an aad cookie from script; the companion trusts no browser cookie when two aad cookies arrive, so a tossed one cannot shadow the real one (it can only sign the browser out). Residual: anyone holding the link can use it until it ends, and a page on the forward could place its own valid device cookie in a browser that has none.
