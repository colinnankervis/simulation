# Agent spawn and death (simulation)

Companion to protocol `phase2a-family-protocol.md` and agent `phase2b-worker-demux.md`.

## Authority

The simulation creates and destroys unit entities, including where they stand. A loaded caste starts with zero bodies. A script login does not `ENTER`. Player `ENTER` carries no spawn string, and the first enterable cell is used. Script login does not `ENTER`. A unit's identity kind is `PROTO_IDENTITY_AGENT`. `family_id` is written 0. `caste_id` on the identity and on the published object is `caste.id`.

A caste row is a species. Creating one is a speciation event on the agenthost control channel. It is not this path and it writes no entity.

## spawnunit

Until the simulation requests bodies itself, a game master emulates that request:

```
spawnunit <caste_id> <x> <y>
spawnunit <display_name>
```

`<caste_id>` is `caste.id`, the routing id, not the display ordinal and not the worker slot. The client resolves `<display_name>` and still sends `caste.id`. The opcode is `PROTO_ACTION_SPAWNUNIT` (20). It is a game-master view command. Communication queues it only when a socket is registered for that caste, and it stamps `reserved1` with that socket's agent account. It does not go to the agenthost, does not insert a caste, does not open a connection, and does not write MySQL. The simulation does not open MariaDB. It trusts that stamp.

The object id comes from `next_id`, the same allocator deer and halls use. The unit `actor_id` is `PROTO_UNIT_ACTOR_BASE` (`1<<33`) plus that object id. It is not the session account. The body stores `caste_id` and `owner_account`. `owner_account` is not written into the player account arrays, and the unit is not `ECS_PLAYER`. Kind is `RULESET6_KIND_UNIT` (40), health 100, identity kind `PROTO_IDENTITY_AGENT`, `family_id` 0. The published object's `account_id` stays 0 and its `caste_id` is the caste id. The cell uses the same enterable-cell rule as GM `CREATE`. Deer (10) and hall (20) stay what `CREATE` plants.

A caste id outside `1..INT32_MAX`, an owner account outside the agent band, or a missing registered socket never reaches the simulation. A cell that fails the enterable-cell rule creates nothing. There is no rejector round-trip in this cut. A second birth on the same connection is accepted.

On success the simulation bumps `world_version`, writes `entity_created` with reason `spawnunit`, and publishes the body. Communication's next observation emits the type 16 birth for that `caste_id` before the snapshot. The simulation does not write that frame.

## Death

GM `DESTROY` stays the editor action for a deer or a hall: one body on the named cell, that body and what it carries are removed, `world_version` bumps, `entity_destroyed` is written.

When the body has `caste_id` of at least 1, that same removal is the unit death. The result `target_id` stays 0, so communication does not close a socket. The caste connection stays up. Other units of that caste stay. The last unit's death leaves the script loaded and leaves the caste row in place. Communication emits the type 16 death when the object is absent from the next published image. A player body on the cell still names that account so communication can close the player's socket. `release_actor` is not this path. It leaves the body standing and strips the identity, and nothing in a tick calls it. Unload keeps the caste row and does not destroy these bodies. A reload of that same `caste.id` re-admits them. A later load of that caste posts `PROTO_ACTION_CLAIM`. The map file still does not store `owner_account`. `drop`, or deleting the owning agent, is what leaves an orphan. There is no reaper.

## What the simulation does not store

Unit `actor_id`s, roster size, and which script is loaded stay out of MySQL. The count of bodies for a caste is the ECS. The `caste_id` on the published object is how communication finds the socket. The admitted set on that socket is not a column.

## Acceptance

- A missing caste, a script that is not ready, or a bad cell creates nothing.
- A success writes `entity_created` and does not change `caste` or `worker_slot`.
- The type 16 birth carries the new `actor_id` and object id before the snapshot of that body.
- A second birth on the same ready connection is accepted.
- A script load passes the same checks. That load is one connection. Another load of the same key is another connection.
- Destroying one unit leaves the other units and leaves the connection up.
- Destroying the last unit leaves the script loaded.
