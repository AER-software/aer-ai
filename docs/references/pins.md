# Pinned references (M0, 2026-12-21)

Resolved with `git ls-remote` over public HTTPS. No reference repository was cloned or executed.
Reference docs are treated as data (spec §1.3). Diri is AGPL-3.0: only observable behaviour and
public documentation are used; no source is read or translated.

| Key | Origin | Ref | SHA | Notes |
|---|---|---|---|---|
| D | https://github.com/cristicretu/diri.git | HEAD | 919f0dd6b9ad76f03267c85d99e1feb83c1c9d0b | latest tag v2.0.16 = 917c721fd93a0488a5b3d821b75decb03ceb2240 |
| P | https://github.com/superset-sh/superset.git | HEAD | 22b9fd5bd1fa3ada6e9e8511a68006e81e47db3e | redirects to Paradev; tags are per-integration (e.g. zapier@1.0.4), no app tag |
| OG | https://github.com/stablyai/orca.git | HEAD | 55c3b137a696818968d7df2cd4e86d097d55ec45 | latest tag v1.4.317 = bae880df184fd720ee3d230a520998fea3de26c7 |
| A | /Users/bene/Aer-terminal (local, owner = project owner) | 5b28655 | 5b28655217701003a80db730f378932dec16b21d9cffd79fe6eefeed5d61e93a | authorized local source |
| C | https://www.conductor.build/llms.txt | docs snapshot | n/a | closed source; docs only |

## Binary baselines
- **Diri binary: not pinned (blocker B-DIRI-BIN).** No Diri build on this host; installing one is a
  third-party install needing owner approval. Until then no comparison against Diri is claimed (§6.5).
- Conductor / Orca / Paradev binaries: not installed; same rule.

## Version skew
- Diri docs fetched 2026-12-21 (`docs/references/diri-mcp-tools.md`) vs tag v2.0.16: not reconciled
  because the release notes were not read. Docs list `worktree`, `branch`, `base` on
  `diri_open_session` as "Not working yet"; aer ai implements them (strengthened requirement).
