# STATUS

Revision: 38ba14b · Platform: Apple M2 Pro, macOS 26.6.2, Apple clang 21 + gcc-14, Xcode iOS 26.5 SDK

## Next command
```
make sanitize && make verify && packaging/ios/build.sh
```
Then, in order: Linux build + Wayland client (needs a Linux VM/container: colima/docker) →
docs/parity.csv, docs/agents.csv, docs/architecture.md → QR code for pairing → B14 companion
benchmark → Android (blocked: NDK not installed; installing needs the user's approval).

## Done (verified on this machine)
- Core, host, server, SDK, MCP, CLI, authorization, git hardening (see git log; earlier entries kept below)
- Portable C UI core (src/ui): sessions, transcript, approvals (exact argv, sanitized, never silently
  cut, id+revision bound, keyboard grace), questions, new session, compact phone layout, pairing screen
- macOS app in C (src/platform/apple/app_mac.c): AppKit via objc runtime; runs; headless PNG snapshots
- Remote companion endpoint (src/remote): loopback/Tailscale only (else --allow-lan), one-time codes,
  device tokens as digests, scopes, local-only management, Bearer-only API, no-JS web companion with
  CSRF/Origin/CSP/Host checks, separate HTTP connection pool
- SDK remote transport (aer_ai_connect_remote, aer_ai_pair) with the same address policy
- iPhone/iPad app in C (app_ios.c): built with packaging/ios/build.sh; run in iOS 26.5 Simulator
  (iPhone 16 Pro, iPad Pro 11) paired to a real host; screenshots docs/screens/
- Tests: test_core 281, test_host 60, test_cli 19, test_ui 55, test_remote 63 — all pass under
  ASan+UBSan and gcc-14 -O3 (TSan last run before the UI/remote work: rerun pending)

## Pending gates / blockers
- B-NDK: Android NDK missing → Android companion not built (needs approval to install).
- B-LINUX: no Linux machine/VM run yet (Wayland client not written).
- B-DIRI-BIN: no Diri binary → no comparative claims.
- Real-agent runs (Claude/Codex) not executed: would use the user's accounts.
- iOS on a physical device: needs the user's signing identity; not done.
- No TLS of our own (by design, no custom crypto): remote use relies on Tailscale/WireGuard.
- Pairing QR code not implemented (code + typed address only).
- Docs not yet written: parity.csv, agents.csv, architecture.md, models/*. Fuzzing not run.
