# Agent spawn and death (simulation)

Companion to protocol `phase2a-family-protocol.md` and agent `phase3-roster-desire.md`.

## Authority

Simulation controls create and destroy of entities, including placement on the map. Bodies are ECS entities.

## On birth

Simulation assigns a fresh `actor_id` (1:1 with the new `entity_id`) and emits a frame payload containing:

- `family_membership`
- `caste_type`
- `caste_id` (when known)
- `actor_id`
- location
- `world_version` / `sim_tick`

The frame is handed to communication for the family. Communication transmits it on the wire to the agentworker C-layer, which attaches the body to the correct script before the first view is sent. Errors are back-propagated to simulation.

## On death

Simulation emits a corresponding death/LEAVE payload. The worker drops the roster entry; Lisp drops the cognitive state.

## Views

Each live `actor_id` receives its own snapshots and deltas based on its current location.

## Logs

Birth, death, and notable world changes are written to the simulation log so the agenthost evolution thread can later extract fitness samples and culture facts. See historian `evolution-log.md`.

No MySQL is consulted for live `actor_id`s or roster state.
