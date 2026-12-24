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
- Measured (run 910e7be, valid, 0 failed rows): durable 32 MiB stream 7.3 MiB/s vs no-fsync
  26.6 MiB/s (1 KiB JSON frames). Per-event fsync would bound it near 0.2 MiB/s; the before
  number for the durable profile was not separately captured because the b1b5f9d run was invalid.
- Decision: **keep**. Next: B06 no-fsync throughput itself (byte-wise line assembly, per-line JSON
  parse and per-event journal frame) is the next profile target.

### OPT-3 · Git work off the host loop, fewer git processes (B05)
- Hypothesis: sessions serialize because `session.open` (git inspect: 4 hardened calls = 8 git
  processes) and both turn checkpoints (4 calls = 8 processes, ~153 ms) ran on the single host
  loop thread. Per-session timelines from transcript timestamps confirmed it: with 8 sessions the
  first opened waited 1.6 s to spawn, the last 0.3 s.
- Changes: (a) checkpoints run on detached worker threads, completion posted through a pipe the
  loop polls; a session reaches a terminal state only after its after-turn checkpoint exists, and
  a stop during the before-turn checkpoint prevents the agent from starting; (b) filter-driver
  overrides computed once per Git operation sequence (thread-local), (c) inspect = `rev-parse
  --show-toplevel` + one `status --porcelain=v2 --branch`.
- Predicted: ≥3× on 8 concurrent sessions; checkpoint ≥35% cheaper.
- Measured (quick profile, 5 reps; raw: bench/raw/910e7be-l0.csv vs b3a0612-seq-l0-B05.csv):

| metric | before | after |
|---|---|---|
| checkpoint (single) | 153 ms | 95 ms |
| B05 1 session open→done | 500 ms | 249 ms |
| B05 8 sessions, capacity 8 | 4,294 ms | 981 ms |
| B05 32 sessions, capacity 8 | 14,243 ms | 3,759 ms |
| approve → turn done | 144 ms | 117 ms |
| stop → cancelled | 149 ms | 122 ms |

- Correctness: all suites pass under ASan+UBSan and under ThreadSanitizer (0 reports); the live
  filter-driver attack regression still passes.
- Remaining: session.open still runs inspect (~45 ms) synchronously; agent version probes
  (8.7 ms fixture, 57 ms Claude) run on every spawn and should be cached by path+mtime.
- Decision: **keep**. Statistics: quick-profile medians only (5 reps); the pre-registered
  30-block randomized protocol of §6 has not been run, so these are engineering measurements, not
  confirmatory results.

### OPT-4 · Cache agent version probes
- Measured directly: version probe 8.7 ms (fixture), 57.5 ms (Claude Code 2.1.353) per spawn.
- B05 with the fixture: no change beyond noise (quick profile: 8 sessions 910 ms vs 981 ms;
  1 session and 32 sessions moved in opposite directions) → below this benchmark's floor.
- Kept because the Claude/Codex saving is a direct, repeatable 57 ms per spawn and the change is
  small; cache keyed by binary identity (dev, inode, size, mtime, ctime), flushed by doctor.

## B14 · native client vs web companion (headless part)

Command: `build-release/bench_companion --cli build-release/aer-ai --agent build-release/aer-ai-fake-agent --reps 20 --out bench/raw --build <rev>`
Raw: `bench/raw/B14-6ec10f8.csv` · Apple M2 Pro, macOS 26.6.2, release build, loopback, fixture agent.
Native = the C SDK remote API the iOS/iPadOS/macOS/Linux apps use (bytes counted by a TCP relay); web = no-JS companion pages.

| step | native median / p95 ms | web median / p95 ms | native B/op | web B/op |
|---|---|---|---|---|
| pair | 7.95 / 14.98 | 9.88 / 28.35 | 612 | 3239 |
| start_task | 172.31 / 344.10 | 209.57 / 314.09 | 1091 | 710 |
| approval_visible | 311.89 / 1019.42 | 361.86 / 800.29 | 19803 | 59463 |
| approve | 22.88 / 37.70 | 25.28 / 46.81 | 745 | 664 |
| review | 395.24 / 841.65 | 1.17 / 3.98 | 2573 | 3057 |
| resume | 2.50 / 16.99 | 1.18 / 3.04 | 6478 | 6687 |

Notes, so the rows are not misread:
- **review** is not the same work on the two sides. Native reads the transcript and a *live diff*, which takes a git snapshot (about 360 ms). The web page shows only the transcript. Do not compare those two rows.
- **approval_visible** depends on the fixture agent's start‑up. Its bytes are dominated by the inbox response, which grows with the number of unread finished sessions (up to about 40 by the end of the run).
- Not measured, because they need a physical device: touch latency and battery. iOS ran only in the Simulator.
- There is no baseline (B-DIRI-BIN), so no ratios against Diri are made.

### OPT-5 · inbox size grows with unread history: keep
- **Hypothesis, revised before coding.** Reading the code showed the apps use only the inbox's `decisions`, because their list comes from `session.list`. The O(U) `sessions` part of the inbox was therefore unused. Revision: add `inbox {"sessions":false}`, used by the UI core and the benchmark. This is smaller than the change-ID design proposed first, which would also have touched `session.list`.
- **Prediction.** Bytes per op drop from about 19.8 KB to under 3 KB at U≈40. Latency changes by less than 5%.
- **Measured.** Paired and interleaved A/B on the same binaries: A requests the full inbox (behaviour before OPT-5), B requests decisions only. 3 × 20 runs each, raw output in `bench/raw/OPT5-ab-*.txt`.

| run | A bytes/op | B bytes/op | A median ms | B median ms |
|---|---|---|---|---|
| 1 | 17,973 | 3,494 | 95.49 | 94.14 |
| 2 | 17,973 | 3,494 | 92.38 | 100.38 |
| 3 | 17,973 | 3,494 | 91.28 | 98.37 |

- **Result.** Bytes fell 80.6% and were deterministic. The prediction was off by 16% (3.49 KB measured against under 3 KB), which is past the 15% revisit threshold. The residual is HTTP/1.1 framing on 5 requests (about 600 B each, one connection per call). The next lever would be connection reuse, not payload size.
- **Latency.** No significant change: medians are 91–95 ms against 94–100 ms, which is within run-to-run noise on loopback.
- **Risk.** Low. The parameter is opt-in and the default output is unchanged (test_host checks both).
- **Decision.** Keep.
- **Note.** An earlier "after" run used a stale host binary because the build had stopped at a test compile error. That run was discarded; always rebuild cleanly before measuring.

## B15 · Android software canvas frame time (emulator, not a device)
Android 15 arm64 emulator on an Apple M2 Pro (swiftshader GPU, unused by the software canvas), aer ai companion
built -O2 (packaging/android/build.sh), one paired host. Temporary log around `draw()` in app_android.c (removed after),
tab switches by tap, 8 frames:
- 2560×1488 content (tablet, 320 dpi, scale 2): UI drawing 30.8–51.5 ms (median ≈ 37 ms), copy to the window 4.8–5.4 ms.
So a full redraw on a tablet-size screen is about 25 frames per second. Not yet measured on a phone-size screen or on
real hardware; the obvious next step if it matters is redrawing only damaged rows (the copy already reuses one buffer).
One unexplained event: the first typed pairing code on the tablet lost its last two characters; two fresh repeats
received every character.
