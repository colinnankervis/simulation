# Delta snapshots (simulation)

Companion to protocol `docs/architecture/deltas.md`.

## Emission

- Emit a delta when the change set since the last published view is
  small (one entity create/destroy, one move, a few inventory changes).
- Emit a full snapshot on first connect, on an explicit full request,
  and when the delta would be larger than a full view.
- Every delta names the base world_version it applies to and the
  world_version / agent_version after the ops.

## Done

- A deer destroy or a single move can be a delta.
- A full snapshot is still available on request.
