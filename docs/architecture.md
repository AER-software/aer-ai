# aer ai: architecture

All authored executable code is C17 (about 8.8k lines in `src/` at cfa315d). There is no ObjC, Swift, Java, JS runtime or Electron. Each platform app is a `.c` file that talks to that platform's native API.

```
 agents (claude, codex, …, fixture)                 people
   │ stdio NDJSON / stream-json / PTY                 │
   ▼                                                  ▼
┌──────────────────────── host (one per user) ────────────────────────┐   UIs: src/ui (portable C)
│ host.c   session lifecycle, adapters, decisions, scheduler tick    │◄── macOS  apple/app_mac.c  (AppKit via objc_msgSend)
│ store/journal.c  event-sourced journal + group commit + snapshots  │◄── iOS/iPadOS apple/app_ios.c (UIKit via objc_msgSend)
│ api/cmd*.c  one validated command table (84 commands)             │◄── Linux  linux/app_wayland.c (xdg-shell, wl_shm)
│ policy/decision.c  approval state machine, canonical request text  │◄── CLI    cli/main.c
│ git/git.c  checkpoints (async), diff, guarded revert, hardening    │◄── SDK    include/aer_ai/aer_ai.h (local + remote)
│ sched/  cron + TZif + natural language, ready queue with aging     │◄── MCP    mcp/mcp.c (36 diri_* tools over stdio)
│ server.c  unix socket (0700, uid check, pid-ancestry agent pinning)│◄── web    remote/remote.c (no-JS companion)
│ remote/  HTTP/1.1 on loopback/Tailscale only, pairing, device keys │
└─────────────────────────────────────────────────────────────────────┘
```

## Process model
- **Host.** `aer-ai host serve` runs one host per user. It is started lazily by the first client (CLI, SDK, app). It runs a single-threaded `poll` loop (`host.c`, `server.c`). Git checkpoints run on worker threads and report back through a self-pipe. The host stays up while sessions run and exits after an idle period, but never while a remote listener is open.
- **Clients.** UIs never touch the store. They call the same command table as the CLI, the SDK and MCP, over the unix socket or the HTTP remote endpoint. Who is calling decides what is allowed: an agent caller is capped to its own mode and subtree, a remote device to its scopes, and some commands are local-only (`host.stop`, `device.*`, grants).
- **UI core.** `src/ui/ui.c` holds the layout, state and input handling for all native apps. It draws only through `aa_canvas`, which has 7 callbacks: fill, stroke, seg, text, measure, clip and unclip. Each platform supplies the canvas: CoreGraphics/CoreText on Apple, and a software ARGB canvas with FreeType/fontconfig on Linux (`linux/sw_canvas.c`). Tokens come from the aer terminal design system: one accent, pill tabs, no motion, 28/44 px targets.
- **Updates.** A watch thread long-polls `changes.wait` on the journal sequence and wakes the UI. The wake goes through the platform's main-thread hop: `dispatch_async_f`, or a self-pipe on Wayland.

## Durability
- **Journal.** Every state change is a journal record, appended and group-committed before the command answers. A torn tail is truncated, and corrupt data is quarantined rather than deleted.
- **Recovery.** On restart, a session that was running is marked uncertain/interrupted and never succeeded (test_host #11).

## Trust boundaries
These are listed in `docs/threat-model.md`. In short:
- Agent output is untrusted. Approvals show the canonical argv, never the agent's own description of it.
- The repository is untrusted: per-sequence git filter and hook overrides, and binaries found inside the checkout are never executed.
- The network is untrusted. Remote access is limited to loopback or Tailscale unless `--allow-lan` is passed. There is no custom cryptography. Device tokens are stored only as digests. Web requests get CSRF, Origin, Host and CSP checks.

## Platforms
Terminal emulation (F035/F036) and pane layouts (F011) are aer-terminal's own C17 core (parser, grid, wcwidth) and layout engine, linked from
its checkout through `AA_AER_TERMINAL_DIR` (default `../Aer-terminal`); nothing is copied. Without
it the build still works and `terminal.screen/select/links/paste/clipboard` answer `unavailable`.
The Linux container mounts that checkout read-only at /aerterm.
| platform | app | status |
|---|---|---|
| macOS arm64 | `aer-ai-app` (CMake, clang) | runs; snapshots in docs/screens |
| iOS / iPadOS | `apps/3-ios-ipados/build.sh` | runs in iOS 26.5 Simulator against a real host |
| Linux (Wayland) | `aer-ai-app` (CMake, when wayland/xkbcommon/freetype/fontconfig dev files exist) | built and run under headless weston in a Debian aarch64 container; snapshots in docs/screens |
| Android | NativeActivity in C | blocked: NDK not installed (B-NDK) |
| any browser | web companion served by the host | no-JS, tested in test_remote |
