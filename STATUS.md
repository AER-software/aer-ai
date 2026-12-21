# STATUS

Revision: 709a3c2 (+ uncommitted security fixes being committed now)
Platform measured: Apple M2 Pro, macOS 26.6.2, Apple clang 21 (ASan+UBSan debug build `build/`)

## Next command
```
make sanitize && make verify
```
Then: benchmarks harness (bench/bench_*.c, raw CSV per spec §6) → docs/parity.csv + docs/agents.csv
→ native macOS UI in C (objc runtime from .c, aer tokens) → iOS/iPadOS → Linux (Wayland) → Android.

## Done (verified)
- M0 core: JSON, FSM, journal (torn-write at every boundary), scheduler, cron/DST, decisions/grants — test_core 250/250
- Process layer, fixture agent, agent catalog/adapters (Claude stream-json, Codex JSONL, PTY)
- Git layer: worktrees, private checkpoints, guarded restore, hardened invocations
- Host + command registry (~80 commands, 36 Diri MCP names), unix-socket server, C SDK
  (include/aer_ai/aer_ai.h), MCP stdio server with Claude approval bridge, aer-ai CLI
- Integration: test_host 52/52 (approval allow/deny/stale/self, question, stop, crash, worktree
  diff/revert, crash recovery, authorization), test_cli 19/19 (exit codes, lazy host, MCP)
- State-space explorer: docs/proofs/state-space.md (5.37 M states, mutants caught)

## Current failures
None in tests. Known gaps below.

## Pending gates / blockers
- B-DIRI-BIN: no Diri binary available → no comparative performance claims.
- B-NDK: Android NDK not installed; installing needs the user's approval.
- Linux build not yet run (docker/colima available).
- Native UIs (macOS/iOS/iPadOS/Linux/Android/web): not started.
- Benchmarks B01–B14, docs/parity.csv, docs/agents.csv, docs/architecture.md, docs/models/*: not started.
- gcc-14 -O3 release build: all suites pass. TSan and fuzzing: not run yet.
- Real-agent (Claude/Codex) end-to-end runs: not run (would use the user's accounts; needs approval).
