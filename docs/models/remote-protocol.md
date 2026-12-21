# Model: remote protocol cost (companion apps, web companion)

Scope: bytes and round trips for one user-visible step over the remote endpoint (`src/remote`, SDK `aer_ai_connect_remote`).
This is a retrospective model. The endpoint was built before this model existed, and the model was then checked against the B14 measurements.

## Variables (units)
- C: calls per step (count). The SDK makes one TCP connection per call (`Connection: close`).
- F = Q_h + R_h: framing per call (bytes). Q_h is the request header and R_h the response header.
- q_i, r_i: JSON request and response bodies of call i (bytes).
- U: unread finished sessions visible to the device (count); s: bytes per session record in an inbox.
- RTT: loopback ≈ 0.1 ms; Tailscale (DERP-free, same region) is typically 5–30 ms. That figure is an assumption, not measured here.

## Derivation
B_step = Σ_{i=1..C} (F + q_i + r_i). Latency ≥ C·(RTT + TCP setup) + host work, where TCP setup is one extra RTT per call.

Parameters, from the code and one measured call (rev fd2e8d7):
- Q_h = 25 (request line) + 23 (Host) + 32 (Content-Type) + 20 (Content-Length) + 19 (Connection) + 92 (Authorization: Bearer + 68-char token) + 2 = **213 B**.
- R_h = **334 B**, measured with curl. Most of it is fixed security headers.
- So F = **547 B**.

## Check against B14 (approval_visible, native, OPT-5 applied)
A traced run makes C = 5 calls: 3 inbox and 2 changes.wait.
- Framing: 5·547 = 2,735 B
- Inbox response bodies: 26 + 26 + 333 = 385 B
- Request bodies: 3·41 + 2·57 = 237 B
- changes.wait response bodies: 2·22 = 44 B
- **Predicted total: 3,401 B. Measured: 3,494 B. Relative error: 2.7%.**

Before OPT-5, each inbox also carried U·s. The measured difference per step is (17,973 − 3,494) / 3 inbox calls = 4,826 B per inbox. That is consistent with U ≈ 40 at s ≈ 120 B; U was not instrumented, so this is a consistency check, not a measurement.

## Limiting cases
- With U = 0 and an idle host, a refresh costs about 2·F ≈ 1.1 kB (one wait and one inbox).
- With the full inbox at large U (before OPT-5), refresh bytes grow linearly in U. At U = 1,000 that would be about 120 kB per refresh. This is what OPT-5 removed for the apps; the web companion still renders its pages from the full lists.
- On a high-RTT link, latency is dominated by C·2·RTT (TCP setup plus request). At 30 ms that is about 300 ms for this step, against about 95 ms measured on loopback, where agent start-up dominates.

## Design choices and what would change them
- One connection per call keeps the server simple: there is no keep-alive state, and the separate HTTP pool and 10 s header deadline stay easy to bound.
- Crossover. HTTP keep-alive saves about one RTT per call but almost no bytes. It pays when C·RTT matters (above roughly 10 ms RTT with C ≥ 3). Prediction: at 30 ms RTT, keep-alive cuts approval_visible by about 30%; on loopback, by less than 2%.
- Trimming R_h on `/api/*` would cut F by up to about 40%. Fixed HTML headers such as `X-Frame-Options` and CSP don't apply to JSON. Prediction: about 25% fewer bytes per step with unchanged security for the API.
- Neither change is made yet. Both need a measurement on a real Tailscale link first: no phone or second machine was used here, so the high-RTT figures are assumptions.
