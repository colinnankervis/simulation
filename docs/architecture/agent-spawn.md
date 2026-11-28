# Agent spawn and death (simulation)

Companion to protocol `phase2a-family-protocol.md` and agent `phase2b-worker-demux.md`.

## Authority

The simulation creates and destroys unit entities, including where they stand. A loaded caste starts with zero bodies. A script login does not `ENTER`. Player `ENTER` carries no spawn string, and the first enterable cell is used. Script login does not `ENTER`. A unit's identity kind is `PROTO_IDENTITY_AGENT`. `family_id` is written 0. `caste_id` on the identity and on the published object is `caste.id`.

A caste row is a species. Creating one is a speciation event on the agenthost control channel. It is not this path and it writes no entity.

## Birth

Until the simulation requests bodies itself, a game master emulates that request. The command text is `birth`. The opcode stays `PROTO_ACTION_SPAWNUNIT` (20). `spawnunit` is no longer a command.

```
birth <caste_id> <designation> <x> <y>
birth <display_name> <designation>
```

`<caste_id>` is `caste.id`, the routing id, not the display ordinal and not the worker slot. The client resolves `<display_name>` and still sends `caste.id`. The designation is the last two resume-token bytes, little-endian. The client keeps its `player:` prefix and counts those two bytes in `token_len`. A token of length 2 is only the designation. Communication queues opcode 20 only when a socket is registered for that caste, and it stamps `reserved1` with that socket's agent account. It does not go to the agenthost, does not insert a caste, does not open a connection, and does not write MySQL. The simulation does not open MariaDB. It trusts that stamp.

The object id comes from `next_id`, the same allocator deer and halls use. The mind is `PROTO_UNIT_ACTOR_BASE` (`1<<33`) plus that object id. It is not the session account and it is not the game master. The body stores `caste_id` and `owner_account`. `owner_account` is not written into the player account arrays, and the body is not `ECS_PLAYER`. Health is 100, identity kind is `PROTO_IDENTITY_AGENT`, and `family_id` is 0. Birth accepts any designation except 0 and still attaches a mind. A birth of player 30 stores identity agent and a unit mind. It is not an entered player and it is not `ECS_PLAYER`. An entered player is also designation 30, with identity player. Death of designation 30 writes corpse 31 either way. Kind 50 stores no quantity. The cell uses the same enterable-cell rule as GM `CREATE`. Create does not attach a mind. Kind 51 is a deer corpse named deer, quantity 5, capacity 5. Kind 20 is a hall and kind 22 is a bag, each with an empty inventory. Any other number is a bare positioned body.

A caste id outside `1..INT32_MAX`, an owner account outside the agent band, or a missing registered socket never reaches the simulation. A cell that fails the enterable-cell rule creates nothing. A second birth on the same connection is accepted. The living-unit cap is unchanged.

On success the simulation bumps `world_version` and writes one `birth` row. `actor_id` is the new mind. `entity_id` is the object id. `caste_id`, `entity_kind`, `x`, `y`, and `source` `gm` are filled. `detail` is `birth`. There is no target, no `resource_kind`, no `entity_created`, and no amount. Communication's next observation emits the type 16 birth for that `caste_id` before the snapshot. The simulation does not write that frame.

## Death

`PROTO_ACTION_DEATH` (23) is the game-master command for one body on a cell. It is a cell command, the same shape as destroy. An even kind at or above 30 becomes kind+1. An odd kind, or a kind below 30, is refused. A bound mind is not required. When a mind is bound, health is set to 0, the `death` row is written while that mind is still bound, then identity and vitals are cleared and the corpse kind is written. When no mind is bound, the row's actor is null and those clears are skipped. The object id, the cell, and the pack stay. Kind 50 becomes deer corpse 51 with quantity 5. Kind 40 becomes dead unit 41. Kind 30 becomes dead player 31. A later even kind, such as 32, becomes 33. When a mind was bound, `caste_id` is cleared, so the published object has `actor_id` 0 and `caste_id` 0. That is what drops the mind from the roster. The result `target_id` stays 0, so communication does not close a socket. A login player that dies this way keeps `ECS_PLAYER`. A later destroy of that corpse still closes the account. The caste connection stays up. Other units of that caste stay. The last unit's death leaves the script loaded and leaves the caste row in place. A worker restart and an unload also drop admission and do not write a death. The simulation row is the authority.

The `death` row is the historian schema note. The GM player is the killer: that mind, that body, the victim as target, the removed mind as `target_actor_id`, and the corpse designation as `target_kind`. `detail` is `death`. Amount is 5 only for the deer corpse. A corpse, kind `31` or `41`, is offered nothing. Destroying that corpse still closes a logged-in account. A hunter's blow that drops health to 0 uses the same death row. `release_actor` is not this path. Unload keeps the caste row and does not destroy these bodies. A reload of that same `caste.id` re-admits the living ones. A corpse is not a living unit. A later load of that caste posts `PROTO_ACTION_CLAIM`. The map file still does not store `owner_account`. `drop`, or deleting the owning agent, is what leaves an orphan. There is no reaper.

GM `DESTROY` deletes the body. It is the editor action for cleaning the map. It may delete a hall, a carcass, a corpse, or a living `30` or `40`. Deleting a living body is not the simulation's death. One body on the named cell, that body and what it carries are removed, and `world_version` bumps. Each held item is its own `entity_destroyed`, then the body. The actor is the GM player and the target is the deleted object. The roles are in the historian schema note. A harvest that finishes a corpse is the same destroy, with the harvester as the actor.

## What the simulation does not store

Unit `actor_id`s, roster size, and which script is loaded stay out of MySQL. The count of bodies for a caste is the ECS. The `caste_id` on the published object is how communication finds the socket. The admitted set on that socket is not a column.

## Schema

`CREATE TABLE IF NOT EXISTS` does not add columns to a live game. The new simulation names `target_actor_id`, `amount`, and `source` on every insert, and `birth` and `death` fail the old `event_kind` check. Alter `simulation_log` and `simulation_trace` before restarting the new binary. A failed insert retries and stalls the log thread. Do not start that binary against the old tables.

```sql
ALTER TABLE simulation_log
  ADD COLUMN target_actor_id BIGINT UNSIGNED NULL DEFAULT NULL AFTER target_kind,
  ADD COLUMN amount INT NULL DEFAULT NULL AFTER y,
  ADD COLUMN source VARCHAR(8) CHARACTER SET ascii COLLATE ascii_bin NULL DEFAULT NULL AFTER amount,
  ADD CONSTRAINT simulation_log_source CHECK (source IS NULL OR source IN ('gm', 'world', 'agent'));
ALTER TABLE simulation_log DROP CONSTRAINT simulation_log_kind;
ALTER TABLE simulation_log ADD CONSTRAINT simulation_log_kind CHECK (event_kind IN (
  'world_start', 'world_stop', 'session_start', 'session_stop',
  'season', 'battle', 'first_contact',
  'entity_created', 'entity_destroyed', 'entity_released',
  'trace_mode', 'trace_target', 'log_drop',
  'command_rejected', 'command_accepted', 'position_settled',
  'inventory_change', 'vitals_change', 'affordance_rebuilt',
  'birth', 'death'));
```

`simulation_trace` is the same statement with `simulation_trace_source` and `simulation_trace_kind`. Keep `log_drop` in the trace check. `target_actor_id` is the other body's mind. First contact sets it when the body seen has one. Birth, death, and a game-master destroy are the rows that fill `caste_id`, `entity_kind`, `x`, `y`, `amount`, and `source`. The column roles are in the historian schema note.

The CREATE strings include `resource_kind`. A live game that was built before that column needs this statement on both tables before the new binary inserts a row:

```sql
ALTER TABLE simulation_log
  ADD COLUMN resource_kind INT UNSIGNED NULL DEFAULT NULL AFTER entity_kind;
```

`simulation_trace` takes the same column, after `entity_kind`.

## Acceptance

- A missing caste, a script that is not ready, a bad cell, or designation 0 creates nothing.
- A success writes `birth` and does not change `caste` or `worker_slot`.
- The type 16 birth carries the new `actor_id` and object id before the snapshot of that body.
- A second birth on the same ready connection is accepted.
- A script load passes the same checks. That load is one connection. Another load of the same key is another connection.
- Death of one unit leaves the other units and leaves the connection up. The body stays as a corpse.
- Death of the last unit leaves the script loaded.
- Destroy of a packed corpse writes each carried item, then the body, with `source` `gm`.
