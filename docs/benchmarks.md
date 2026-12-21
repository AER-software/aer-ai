# Benchmarks

Harness: `bench/bench_host.c` (L0: deterministic C fixture agent, in-process host and the real
CLI). Raw rows in `bench/raw/<build>-l0.csv` with the 15 spec columns. No Diri binary is available
on this machine (blocker B-DIRI-BIN), so `baseline_id` is `none` and **no comparative claims are
made**. Platform for all rows below: Apple M2 Pro, macOS 26.6.2, Apple clang 21, Release (-O2).

Reproduce: `make release && ./build-release/bench_host --out bench/raw --build $(git rev-parse --short HEAD) [--quick]`

## Harness validation (H00)
Known 10 ms `usleep`: median 11.3 ms (scheduler wake-up granularity, recorded, not subtracted).
Timer overhead: below clock resolution (0 ns at the reported precision).

## Measurement defects found and fixed (kept for the record)
- Run b1b5f9d: B05/B06 numbers were **invalid**. The bench derived the fixture path from a
  relative argv[0]; the agent probe correctly refuses relative executables, so every session failed
  fast and B05 counted failures as completions. B06's integrity check (bytes retained) caught it:
  100% of bytes missing. Fixed: absolute paths, completion counts only `succeeded`, integrity
  debug output. Those rows remain in `bench/raw/b1b5f9d-l0.csv` with `success=0`.

## Optimization records

### OPT-1 · Time-zone computation for schedules (B12)
- Hypothesis: `aa_spec_next`/`aa_spec_parse` cost is dominated by `setenv(TZ)`+`tzset()`, which
  reloads a tzfile on every zone change; push+pop reloads twice per call.
- Revision: before b1b5f9d; after = this commit (src/sched/tz.c).
- Predicted gain: ≥100× on zone-bearing specs (parse costs 0.2 µs; zone handling ~700 µs).
- Measured (2,000 specs, `every weekday at 9am`):

| case | before µs/spec | after µs/spec |
|---|---|---|
| system zone | 16.9 | 0.5 |
| same named zone | 739.0 | 0.6 |
| 4 alternating zones | 483.7 | 0.9 |
| zone validation | 19.1 | 0.1 |

  B12 bench (10k specs, 4 zones): 6,105 ms median before.
- Correctness: differential test against libc on 30,000 random instants, 10 zones, 1900–2100:
  0 mismatches both directions; all cron/DST unit tests unchanged and passing.
- Risk: zones whose TZif footer has DST without explicit rules (e.g. bare `EST5EDT`) fall back
  to the last transition after the table ends (documented shortcut in tz.c).
- Other effects: removes process-global TZ mutation (thread-safety; spawned agents no longer
  inherit a temporarily switched TZ).
- Decision: **keep**.

### OPT-2 · Group commit for agent output (B06, durable profile)
- Hypothesis: one `F_FULLFSYNC` per transcript event bounds durable streaming at ~200 events/s
  (measured 4.7–6.5 ms per F_FULLFSYNC of a 1.1 KiB append on this SSD).
- Change: appends during one host loop step are synced once at the end of the step; no reply is
  sent while writes are unsynced (aa_host_call refuses with `unavailable`); failed syncs retry.
- Correctness: journal unit tests (pending flag observable), crash/torn-write tests unchanged.
- Measured: pending the re-run in progress (see bench/raw/<rev>-l0.csv).
