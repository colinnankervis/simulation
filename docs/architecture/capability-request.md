# Capability-request (simulation)

Companion to protocol `docs/architecture/capability-request.md`.

## Parse and validate

- Parse the s-expression as data. No eval.
- Reject on: unknown schema-version, expiry not in the future,
  stale world-version or agent-version, unknown affordance-id,
  missing or over-long resume-token.
- Preconditions and constraints are accepted as lists and not evaluated.
- On accept, apply the affordance (move-to, harvest, deposit) as
  `slot->actor_id` and emit a RESULT that echoes the resume-token.
  Communication set that actor from the CAP1 header. The annex is
  the s-expression alone. `player_slot` does not find a unit, so the
  agent-version stale check does not apply to that actor. The
  world-version check still does.
- On reject, emit a REJECT that echoes the resume-token.

## Done

- A valid move-to / harvest / deposit packet is applied or rejected
  with the token echoed.
- A stale or malformed packet is rejected without eval.
