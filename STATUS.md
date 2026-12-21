# STATUS

Revision: fc9cd92 · Platform: Apple M2 Pro, macOS 26.6.2, Apple clang 21 + gcc-14

## Next command
```
make sanitize && make verify && ./build-release/bench_host --quick --out bench/raw --build $(git rev-parse --short HEAD)
```
Then, in order: cache agent probes (path+mtime) → B06 throughput profile → docs/parity.csv +
docs/agents.csv + docs/architecture.md → native macOS UI in C (objc runtime from .c, aer tokens)
→ iOS/iPadOS → Linux (Wayland, via docker/colima build) → Android (needs NDK: blocker).

## Done (verified on this machine)
- Core: JSON, FSM, journal (torn write at every boundary, group commit), scheduler, cron/DST,
  C TZif reader (differential vs libc: 30k instants, 0 mismatches), decisions/grants — test_core 258+/0
- Process layer, fixture agent, agent catalog/adapters (Claude stream-json, Codex JSONL, PTY)
- Git: worktrees, private checkpoints (worker threads), guarded restore, hardened invocations
  (hooks/fsmonitor/pager/ext-diff/textconv off, attributes from empty tree, filter drivers
  neutralised, fail closed; live-attack regression test)
- Host, ~80 commands (36 Diri MCP names), unix-socket server (uid + peer-ancestry pinning),
  C SDK (include/aer_ai/aer_ai.h), MCP stdio server + Claude approval bridge, aer-ai CLI
- Authorization: agents capped to own mode, act only on their subtree, cannot decide permissions,
  create grants, pick executables or detach; automations carry max_mode
- Tests: test_core, test_host (56), test_cli (19): pass under ASan+UBSan, TSan, gcc-14 -O3
- Verification: docs/proofs/state-space.md (5.37 M states, depth 14, 3 mutants caught)
- Benchmarks (L0): docs/benchmarks.md, OPT-1..3 recorded, raw rows in bench/raw/

## Current failures
None in tests.

## Pending gates / blockers
- B-DIRI-BIN: no Diri binary → no comparative claims; baseline_id = none.
- B-NDK: Android NDK not installed; installing requires the user's approval.
- Real-agent runs (Claude/Codex) not executed: they would use the user's accounts.
- Linux build/test not yet run. Fuzzing not run. §6 randomized 30-block protocol not run.
- Native UIs (macOS, iOS/iPadOS, Linux, Android, web companion): not started.
- Docs not yet written: parity.csv, agents.csv, architecture.md, models/*.
