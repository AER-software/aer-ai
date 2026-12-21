# Bounded state-space exploration (spec §5)

Program: `verify/verify_explore.c` (C17). Run: `make verify` or `build/verify_explore --depth N [--mutant M]`.

## Configuration
2 worker slots (capacity), 2 clients, 3 jobs, 2 host generations, a 3-slot client→host channel
with arbitrary reordering and one duplicate delivery per message. Actions: dispatch, spawned, ask
approval, client send allow/deny, deliver (any order, optionally duplicated), use, revoke,
timeout (expiry), stop, cancel-done, finish/exit ok/exit fail, crash (generation bump with the
same reconciliation as `recover()` in `src/host/host.c`), reconnect, reconcile.

The transition relation calls production code: `aa_fsm_next` (src/core/fsm.c) and
`aa_dec_resolve/use/cancel/tick` (src/policy/decision.c). Visited states are stored in full
(no hash compaction), so there are no false "already seen" merges. BFS order makes every
counterexample a shortest one (minimized by construction).

## Invariants
- I1 slots in use ≤ capacity; a job holds a slot iff its state needs one
- I2 a decision leaves PENDING at most once
- I3 an approved effect runs at most once, only after a consumed ALLOW, never after revocation,
  never after a host restart (stale generation)
- I4 no job is starting/running/waiting under an older host generation (no stale writer)
- I5 SUCCEEDED only after a clean exit
- I6 every host-forced transition (crash, stop, resolve, expiry) is a legal FSM edge

## Results (Apple M2 Pro, macOS 26.6.2, Apple clang; see evidence/<rev>/verify_explore.txt)
| run | depth | distinct states | transitions | result |
|---|---|---|---|---|
| production | 14 | 5,369,339 | 20,590,478 | I1–I6 hold |
| mutant no-fence (no gen fence, no cancel on crash, use bound to old gen) | 14 | 3,518 | 7,550 | I3 stale generation, 7-step trace |
| mutant no-use-check (effect without aa_dec_use) | 14 | 3,422 | 7,383 | I3 violation, 7-step trace |
| mutant double-use (consumed decision reused) | 14 | 3,422 | 7,383 | I3 effect twice, 7-step trace |

Removing a single guard (only the generation fence, or only the revision check) is *not*
detected: crash recovery cancels pending decisions and `aa_dec_use` re-checks the generation
binding, so each hazard has at least two independent guards. The mutants therefore remove a
whole guard chain to show the checker can see the hazard at all.

## Limits
Bounded coverage, not an unbounded proof: results hold for this configuration and depth only.
Not modelled: parent/child waits, schedules, grants with prefixes (covered by unit tests in
tests/test_core.c), multiple hosts, provider-side idempotency (one local decision does not imply
exactly-once execution at an external provider; such outcomes are marked uncertain).
