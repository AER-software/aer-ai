# Fuzzing

The harnesses are C files in `fuzz/`, built with `-DAA_FUZZ=ON` (clang, libFuzzer + ASan + UBSan, no recovery). Seeds are in `fuzz/corpus/` and inputs that once crashed are in `fuzz/regress/`.
Environment: Debian clang 19.1.7, aarch64, 4 vCPU, in a container on Apple M2 Pro (colima).
Reproduce: `cmake -S . -B f -G Ninja -DCMAKE_C_COMPILER=clang -DAA_FUZZ=ON && cmake --build f && f/fuzz_json fuzz/corpus/json -max_total_time=400`

| harness | input surface | oracle beyond "no crash / no UB" |
|---|---|---|
| fuzz_json | JSON parser (all protocols) | serialize∘parse is a fixed point |
| fuzz_http | remote endpoint: framing, auth, routes, forms, against a real host | complete request never over-claims length; every reply is framed HTTP |
| fuzz_spec | schedule expressions in 4 time zones | – |
| fuzz_shown | canonical approval text from agent-influenced inbox entries | text claimed whole never contains NUL |
| fuzz_journal | any bytes as the on-disk journal, then replay + append | – |
| fuzz_yaml | orca.yaml subset parser (repository-controlled file) | a result is an object that serializes to parseable JSON; a refusal always carries a message |
| fuzz_cmd | 50 non-spawning commands with arbitrary arguments, as a person and as an agent | every reply has `ok`; an agent never gets ok on decision.resolve, grants.revoke or device.* |

## Findings, all fixed with regression inputs
| found by | bug | fix |
|---|---|---|
| fuzz_spec | `in N days` with a huge N: signed overflow computing the time | refuse anything more than 10 years ahead (7c19650) |
| fuzz_json | invalid UTF-8 was written as `\ufffd` the first time and as raw UTF-8 on re-serialization (not a fixed point) | always emit U+FFFD as UTF-8 (7c19650) |
| fuzz_json | `jw_num` cast a huge double to long long before checking its range (UB) | check the range first; and **62 integer reads of JSON numbers** across the host, which could be reached from agents and remote callers, now clamp through `AJ_INT` (2d22d67) |
| review prompted by the clamp | a note block's `indent` was unbounded, so Markdown export could loop about 2^31 times | clamp to 0..16 on store and export |

## Latest clean run (rev 28e72ac, 400 s per harness, in parallel)
| harness | executions | coverage (edges) | result |
|---|---|---|---|
| fuzz_json | 4354957 | 259 | no crash, leak or timeout |
| fuzz_http | 4472334 | 336 | no crash, leak or timeout |
| fuzz_spec | 7894713 | 197 | no crash, leak or timeout |
| fuzz_shown | 4189974 | 226 | no crash, leak or timeout |
| fuzz_journal | 133292 | 47 | no crash, leak or timeout |
| fuzz_cmd | 131684 | 695 | no crash, leak or timeout |

Logs are in `evidence/28e72ac/*-fuzz.log`.

These are bounded campaigns, not proofs. fuzz_journal's coverage is low (47 edges), because the record CRC rejects most mutations; a structure-aware mutator is the next step. fuzz_cmd runs slowly (about 330 executions/s) because each call persists to the journal.

## fuzz_yaml first run (rev after 64d55ad, Linux aarch64 clang, 300 s, max_len 4096)
| harness | executions | coverage (edges) | result |
|---|---|---|---|
| fuzz_yaml | 1843998 | 385 | no crash, leak or timeout |
