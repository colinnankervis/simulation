# Agent spawn and death (simulation)

Companion to protocol `phase2a-family-protocol.md` and agent `phase3-roster-desire.md`.

## Authority

Simulation controls create and destroy of entities, including placement on the map. Bodies are ECS entities. A loaded script may have no body. The simulation does not create a body for an over-mind.

## On birth

Simulation assigns a fresh `actor_id` (1:1 with the new `entity_id`) and emits a frame payload containing:

- `family_membership` — which family the body belongs to. This does not select the TCP connection.
- `caste_id` — unique in that family. This selects the connection of the script that will own the body.
- `caste_type` — the underlying script. The same `caste_type` may be running on more than one connection, with different `caste_id`s.
- `actor_id`
- location
- `world_version` / `sim_tick`

Communication transmits the frame on the connection that presented that `caste_id` under that family. The worker's C layer adds the `actor_id` to that slot's roster before the first entity view. A `caste_id` with no live connection is an error back to the simulation. Errors from the worker are back-propagated the same way.

## On death

Simulation emits a death/LEAVE payload for that `actor_id`. The worker drops that roster entry. The script stays loaded. An empty roster does not unload the script. Lisp drops the cognitive state for that body. The system frame remains.

## Frames

The connection always has a system frame, including when the roster is empty. Entity frames exist for the `actor_id`s in the roster. Each live `actor_id` receives its own snapshots and deltas from its current location, on the connection `caste_id` selected.

## Logs

Birth, death, and notable world changes are written to the simulation log so the agenthost evolution thread can later extract fitness samples and culture facts. See historian `evolution-log.md`.

No MySQL is consulted for live `actor_id`s or roster state.
