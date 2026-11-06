# Capability-request (simulation)

Companion to protocol `docs/architecture/capability-request.md`.

## Parse and validate

- Parse the s-expression as data. No eval.
- Reject on: unknown schema-version, expiry not in the future,
  stale world-version or agent-version, unknown affordance-id,
  missing or over-long resume-token.
- Preconditions and constraints are accepted as lists and not evaluated.
- On accept, apply the affordance (move-to, harvest, deposit) and emit
  a RESULT that echoes the resume-token.
- On reject, emit a REJECT that echoes the resume-token.

## Done

- A valid move-to / harvest / deposit packet is applied or rejected
  with the token echoed.
- A stale or malformed packet is rejected without eval.
