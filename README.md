<p align="center">
  <img src="docs/brand/banner.svg" alt="aer ai: coding agents on every screen, one host, pure C17" width="100%">
</p>

<p align="center">
  <img alt="C17" src="https://img.shields.io/badge/code-C17%20only-FF3038?style=for-the-badge&labelColor=101114">
  <img alt="Linux" src="https://img.shields.io/badge/Linux-Wayland-F2F3F5?style=for-the-badge&labelColor=101114">
  <img alt="macOS" src="https://img.shields.io/badge/macOS-Apple%20silicon-F2F3F5?style=for-the-badge&labelColor=101114">
  <img alt="iOS and iPadOS" src="https://img.shields.io/badge/iOS%20%C2%B7%20iPadOS-simulator-9297A3?style=for-the-badge&labelColor=101114">
  <img alt="Android" src="https://img.shields.io/badge/Android-emulator-9297A3?style=for-the-badge&labelColor=101114">
  <img alt="Status" src="https://img.shields.io/badge/status-pre--alpha-7CCB7A?style=for-the-badge&labelColor=101114">
</p>

<h3 align="center">Run Claude Code, Codex and other coding agents from one host,<br>and steer them from native apps on your desktop, phone and tablet.</h3>

---

**aer ai** is a per-user host that starts, supervises and records coding-agent sessions. Each session gets its own git
worktree, and every approval, question and diff waits for you in one inbox. Native clients on Linux, macOS, iPhone, iPad
and Android all talk to the same host. Everything is plain C17: no Electron, no web views, no Swift, Kotlin or JavaScript.
The look comes from **aer-terminal**, so the apps feel like one family.

```
 agents (claude · codex · …)                       you
   │ stdio / stream-json / PTY                      │
   ▼                                                ▼
┌──────────────────── aer-ai host (one per user) ────────────────────┐
│ sessions · worktrees · approvals · journal · scheduler · remote    │◄── Linux · macOS
│ one validated command table, shared by every client                │◄── iOS · iPadOS · Android (paired)
└────────────────────────────────────────────────────────────────────┘◄── CLI · SDK · MCP
```

## The apps

### Desktop

| Linux (Wayland) | macOS (AppKit through the C runtime) |
|:---:|:---:|
| <img src="docs/screens/linux-dark.png" width="420"> | <img src="docs/screens/macos-dark-approval.png" width="420"> |
| <img src="docs/screens/linux-light-compact.png" width="420"> | <img src="docs/screens/mac-diff-split.png" width="420"> |

| Review changes | Command palette | Live canvas |
|:---:|:---:|:---:|
| <img src="docs/screens/mac-changes-review.png" width="280"> | <img src="docs/screens/mac-palette.png" width="280"> | <img src="docs/screens/mac-canvas-live-tile.png" width="280"> |

### Mobile

| iPhone | iPad | Android phone | Android tablet |
|:---:|:---:|:---:|:---:|
| <img src="docs/screens/ios-iphone-sessions.png" width="190"> | <img src="docs/screens/ios-ipad-approval.png" width="250"> | <img src="docs/screens/android-inbox-question.png" width="190"> | <img src="docs/screens/android-tablet.png" width="250"> |

Phones and tablets pair with your host over loopback or Tailscale. The host never opens a public listener.

## Where we are

> **Pre-alpha.** Nothing is released, signed or notarized. All screenshots come from this repository's own builds,
> on simulators, emulators and a Mac.

**106 features** are tracked in [`docs/parity.csv`](docs/parity.csv). Each row names its tests, its evidence and what
is still missing.

| Workstream | Features | Working, gaps listed | Blocked |
|---|:---:|:---:|:---:|
| 01 · First session and native shell | 15 | 15 | |
| 02 · Real agent sessions | 18 | 18 | |
| 03 · Terminal, persistence and recovery | 7 | 7 | |
| 04 · Delegation and coordination | 8 | 8 | |
| 05 · Projects, worktrees and delivery | 20 | 20 | |
| 06 · Notes, editing, previews and interaction | 11 | 11 | |
| 07 · Scheduling and integrations | 12 | 11 | 1 waits on a live service |
| 08 · Remote, mobile, collaboration and cloud | 15 | 12 | 3 |
| **Total** | **106** | **102** | **4** |

```
working, gaps listed ███████████████████████████████████████████████░░  102 / 106
fully verified       ░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░    0 / 106
```

"Working, gaps listed" means the feature works end to end against the real host, with automated tests on macOS (clang with
ASan and UBSan, and gcc 14) and Linux (gcc with ASan). No feature counts as **fully verified** yet. Each still lacks at
least one piece of evidence: a run with real Claude and Codex accounts, a physical phone or a signed iOS build, a real
Tailscale link, or a gesture driven on a real device.

**Recently landed**

- Canvas: pinch to zoom, dragging tiles (hold to drag on touch), live tiles showing each session's newest message.
- Bringing a session back from another machine, with its work checked and rebuilt locally.
- `aer-ai data backup / restore / remove`, and `aer-ai update` and `uninstall`. Updates need a matching Apple-anchored
  signature or an explicit `--trust-unsigned`.
- `aerai://` links to sessions, projects, tasks and workspaces.
- Hardware keyboards on iPad; syntax colours across multi-line comments and strings in diffs.

**Next up:** real-agent runs, device signing, a measured remote link, and moving rows from built to verified.

## Build it

```sh
make            # release build: host, CLI and (on macOS) the app
make test       # unit and end-to-end tests
make sanitize   # the same under ASan and UBSan
```

| Platform | Command | Output |
|---|---|---|
| Linux | `make` (needs `libwayland-dev`, `wayland-protocols`, `libfreetype-dev`) | `build-release/aer-ai-app` |
| macOS | `make` | `build-release/aer-ai-app.app` |
| iOS / iPadOS | `apps/3-ios-ipados/build.sh OUT` (`SDK=iphoneos` for devices) | `aer ai.app` for the Simulator |
| Android | `apps/4-android/build.sh` (Android SDK and NDK) | `build-android/aer-ai.apk` |

Try it without an agent account by using the bundled fixture agent:

```sh
export AA_FAKE_AGENT=$PWD/build-release/aer-ai-fake-agent
build-release/aer-ai open . --agent fixture --task "say hello" --wait
build-release/aer-ai list
```

## Repository layout

```
apps/
  1-linux/        Wayland app (xdg-shell, software canvas, FreeType)
  2-macos/        AppKit app and bundle Info.plist
  3-ios-ipados/   UIKit app, Info.plist, build script
  4-android/      NativeActivity app, manifest, build script
src/              the host and everything the apps share
  ui/             portable UI core plus the software and CoreGraphics canvases
  host/ api/ store/ policy/ git/ sched/ remote/ mcp/ cli/ …
include/aer_ai/   public C SDK
tests/ fuzz/ bench/ verify/   tests, fuzzers, benchmarks, checks
docs/             architecture, threat model, benchmarks, models, parity, screenshots
```

## Read more

- [Architecture](docs/architecture.md): process model, the command table, how the UIs draw.
- [Threat model](docs/threat-model.md): what the host trusts, and how pairing, approvals and updates are checked.
- [Benchmarks](docs/benchmarks.md) and [models](docs/models/): measured numbers and the analysis behind them.
- [Status log](STATUS.md): the running engineering log.

<p align="center"><sub>aer ai · built in C17, styled after aer-terminal</sub></p>
