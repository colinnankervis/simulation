# Agent spawn and death (simulation)

Companion to protocol `phase2a-family-protocol.md` and agent `phase2b-worker-demux.md`.

## Authority

The simulation creates and destroys unit entities, including where they stand. A loaded caste starts with zero bodies. Login does not `ENTER` for an agent key or a family key, and `spawn_location` on those rows does not place a unit. Player `ENTER` is unchanged.

A caste row is a species. Creating one is a speciation event on the agenthost control channel. It is not this path and it writes no entity.

## spawnunit

Until the simulation requests bodies itself, a game master emulates that request:

```
spawnunit <caste_id> <x> <y>
```

`<caste_id>` is `caste.id`, the routing id, not the display ordinal. The command is a game-master action into the simulation. It does not go to the agenthost, does not insert a caste, does not open a connection, and does not write MySQL.

The simulation assigns a new entity id and a new `actor_id` that is 1:1 with it. That `actor_id` is not the session account. The body carries identity: the unit `actor_id`, the caste id, and the agent or family account. The cell uses the same enterable-cell rules as GM `CREATE`. The first test body is one unit designation with vitals and that identity. Deer (10) and hall (20) stay what `CREATE` plants.

The cap is enforced by counting live bodies that carry this caste id. `none` creates nothing. `single` refuses a second body. `multi` accepts another `actor_id`. An unknown caste, or a caste whose script is not ready, creates nothing.

On success the simulation bumps `world_version`, writes `entity_created`, and emits one system-frame message to that caste before the first entity view of the body. Communication routes that message by caste id.

## Death

GM `DESTROY` stays the editor action for a deer or a hall: one body on the named cell, that body and what it carries are removed, `world_version` bumps, `entity_destroyed` is written.

When the body carries a caste unit `actor_id`, that same removal is also the unit death. The simulation emits the death on that caste's system frame. The caste connection stays up. Other units of a `multi` caste stay. The last unit's death leaves the script loaded and leaves the caste row in place. A player body on the cell still names that account so communication can close the player's socket. `release_actor` is not this path. It leaves the body standing and strips the identity, and nothing in a tick calls it.

## What the simulation does not store

Unit `actor_id`s, roster size, and which script is loaded stay out of MySQL. The count of bodies for a caste is the ECS. The caste id on the body's identity is how a later death finds the system frame.

## Acceptance

- A missing caste, a script that is not ready, or a bad cell creates nothing.
- A success writes `entity_created` and does not change `caste` or `worker_slot`.
- The system frame carries the new `actor_id` before any entity view of that body.
- `multi` accepts a second id. `single` refuses it. `none` refuses the first.
- An agent loaded `multi` passes the same checks. That load is one connection.
- Destroying one unit of a `multi` caste leaves the other unit and leaves the connection up.
- Destroying the last unit leaves the script loaded.
