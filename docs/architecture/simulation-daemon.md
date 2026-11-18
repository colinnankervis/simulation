Simulation daemon
=================

The simulation runs the game engine. The master spawns it as one
of the core_daemons, with communication and message. It has
no public port. It does not talk to the communication daemon by
socket. It does not detach, and it does not spawn further daemons.
A line on stderr starts with the local time, `simulation`, and the catalog config name from the `--config` file stem: `simulation testgame5:`. The name is absent until that path is accepted.
When the master is writing `/var/log/gamed`, this process's stdout
and stderr are `simulation.<host_id>.<game_id>.log` in that
directory. host_id comes from the topology file. game_id is the
catalog id.

The name `sim_worker` is retired. Scheduled, spurious, and
player-event work are threads of this process. The master does not
posix_spawn them.


Spawn
-----

It receives the resolved config path, the game database name, and
the file descriptors from the parent. It also receives the map
path. The file is
`/home/gamed/<name>/<name>.conf`. A map line is `root_store_location=`
and a path relative to the game's `sim` directory. `<name>.str` is
`/home/gamed/<name>/sim/<name>.str`. `..` is rejected.
The master reads the line with its `key=value` reader, resolves
the path, and passes it. The parent sets this process's working
directory to `<game>/sim` before it runs. The ruleset loads that image. The simulation copies it into
the map memfd. The master creates that memfd and does not map it.
The simulation does not look the path up in the catalog.

The same file may name `simulation_trace`. The simulation reads
that key once at startup. The master accepts the key and does
not use the value. A missing key, or `off`, leaves the debug
trace unbuilt. `on` builds rank 3 and above and offers the two
trace commands to a game master. Any other value, or a repeated
key, exits the process. The high-level log is written either
way. Changing the key takes a restart.

The same file may name `flush`. The simulation reads that key
once in the same pass. `off` writes nothing. `on` writes the
buffer the selected ruleset's `save` copied: STR6 for ruleset6,
STR5 for ruleset5. A missing key is `off`.
Any other value, including `objects`, exits the process. The
master accepts the key and does not use the value.

The same file may name `pause`. The simulation reads that key
once in the same pass. A missing key, or `off`, does not offer
pause. `on` offers pause and unpause to any player. `gm` offers
them to a game master. Any other value exits the process. The
master accepts the key and does not use the value. The world
thread stores the published pause bit in the control region's
`paused` word and waits on the existing `work_cv` when the
queue is empty. The flush thread does not read that word.
A paused tick still lists and applies kick, destroy, create,
and modify-terrain for a login with the game-master bit.
Movement, harvest, deposit, pickup, and drop stay withheld.

The same file must name `ruleset_name`. The simulation reads
that key once in the same pass. It selects `sim_ruleset6_export`
or `sim_ruleset5_export` when `name` matches. A missing key exits
the process.
Any other name exits the process. The master requires the key
before it spawns. The hook table is `docs/architecture/ruleset.md`
in the protocol repository. The ruleset body is the ruleset
repository. The keys and the sample file are
in `docs/etc-gamed.txt` and `config/game-root/game.conf` in the
master repository.

`--control-fd` is the control region, fd 4. This version passes one
`--map-fd`, the map memfd on fd 5, because the listener is fd 6.
`--map` is the resolved path of that image. `--supervisor-fd` is the
unix socket back to the master, fd 3. A restart passes the same
config path and the map path again. SIGHUP is received by the
master, which rereads the config and replaces the core_daemons.

In its own main it sets PR_SET_PDEATHSIG to SIGTERM. If getppid is
1, the parent is already gone and it exits 1 before it starts. It
blocks SIGHUP, SIGTERM, SIGINT, and SIGCHLD before it creates
threads, and it ignores SIGPIPE. One thread waits in sigwait.
SIGTERM stops the task threads and exits. A missing flag prints a
usage line and exits 2.

Once the arguments are accepted, it writes one line per ruleset
export this binary links: `ruleset: <name> abi <version>`. The
name and the version come from that export. It then writes the
layout magics and versions it was built with.
`PROTO_LAYOUT_VERSION`, `PROTO_STORE5_MAGIC` and
`PROTO_STORE5_VERSION`, `PROTO_MAP5_MAGIC` and
`PROTO_MAP5_VERSION`, `PROTO_OBJ5_MAGIC` and
`PROTO_OBJ5_VERSION`, then the same three for STR6, MAP6, and
OBJ6, then `PROTO_MAP_VERSION`, `PROTO_VIEW_MAGIC`,
`PROTO_QUEUE_MAGIC`, and `PROTO_CONTROL_REGION_MAGIC`. A magic
is the four characters of its value. Stdout and stderr are
line-buffered, so those lines reach the log as they are written.


Shared memory
-------------

It maps the control region and the map memfd read-write. It is the
only initializer. It initializes the process-shared mutex, condition
variables, and the map rwlock in the control region. The ruleset
loads the map. This process ftruncates the map memfd to the size
that load reported. It publishes that size in the control region,
then store-releases the ready word. Task threads start after that
store.

The communication daemon is waiting on that word. This process does
not signal it by socket.

This version does not add a map after ready. There is no map daemon
and no lock daemon. The locks are the bytes this process initialized.


Duty
----

It owns the map and the game loop. It writes the cache image in the
map memfd. The communication daemon reads the map and queues actions
on a session. One world thread drains every session queue. It is
the only writer of the cache, so players do not contend on the map.
The thread calls the ruleset's `apply` for each slot. It
round-robins across sessions. Scheduled tasks and spurious tasks
are not in this version. The logging thread is the only database
holder. MySQL is not on the world thread.

The world thread waits until `work_pending` is set. It then drains
the actions already queued, applies them, and publishes once. An
empty queue does not advance the tick.


Publish
-------

The map memfd holds three copies of one image. `nbytes` in the
control slot is one copy. `front_offset` 0 is the base. At startup
the three slots are filled from the load. Front starts at slot 0,
Back at slot 1, and the third slot is the hold.

The world thread writes only Back. Before the tick it copies Front
onto Back, outside the seqlock, then applies the queued actions on
Back. It then calls `apply` with a zeroed action. That bumps
`sim_tick`, rebuilds the affordance map, bumps `generation`, and
projects the image.

Publish waits until the flush thread is idle. The seqlock covers
the `front_offset` store and nothing else. The critical section
adds one to `sequence`, stores `front_offset` as the new Front
times the stride, then adds one again so `sequence` is even. The
old Front becomes the hold. The old hold becomes Back. A shutdown
that begins before that store leaves Back unpublished and does not
advance `read_index`. The store is what lets the world thread
advance `read_index`.

Communication copies one image while `sequence` is even and
unchanged across the copy. The slot fields are
`protocol/docs/architecture/control-region.md`. The selected
ruleset chooses the image bytes. Ruleset 6 publishes a MAP6 image
of the whole world. Ruleset 5 publishes a MAP5 image.


Persistence
-----------

`flush` is read once at startup, in the same pass as the other
keys above. A missing key is off. `0` does not start a flush
thread and does not write a file. `1` starts the thread. The value
`objects` is rejected and the process exits.

When flush is on, the world thread calls the ruleset's `save` on
the image just published. That buffer is the cells and the
entities. The affordance block, the cargo block, and the result
records are not in the file. The flush thread writes the buffer
to `path.tmp`, fsyncs, renames it over the map path, and fsyncs
the parent directory. On SIGTERM, SIGINT, or SIGHUP it writes a
snapshot already queued, then the process exits. A crash loses a
change that has not been flushed. The next start loads the last
complete file. MySQL is not on this path.

Ruleset 6 writes one STR6 file. Ruleset 5 writes one STR5 file.
What those files contain is the ruleset note.


`ruleset_name` selects the export. Ruleset 6's store and predicates
are `ruleset/docs/architecture/ruleset6.md`. Communication extracts
the 9×9. The paragraphs from here through the Ruleset 5 image
describe the store this process still loads when the name is
`ruleset5`.

ruleset5 is one 10 by 10 chunk and one world thread. Load reads
one `STR5` file at the map path. The cells section is `MAP5`,
version 6. The header is 32 bytes. The count word in that section
is reserved and zero, and no objects follow the cells. The entity
section is `OBJ5`, version 5. `MAP1`, `MAP2`, and a raw `MAP5`
file are not accepted. A missing path fails the load. A cells
section whose version is not 6 fails the load with `bad image`.
Entities come from the entity section. The published generation
is the newer of the two sections. The file write is Persistence
above.

The ruleset5 test loads
`/home/gamed/testgame5/sim/testgame5_10x10.str` and does not
rewrite it. That file is 1840 bytes. The cells section is 1632
bytes at offset 64. The entity section is 144 bytes at offset
1696, and it has no vital or identity components.

Entities live in a sparse set private to this process. The dense
index is not the published id. A player id is
`PROTO_PLAYER_OBJECT_BASE` plus the account. Components are
position, kind, name, quantity, capacity, inventory (eight entity
ids, one level), and account. The account component is `OBJ5`
type 7, a `uint64`. Living agents may also carry vitals, type 8,
four bytes (health, thirst, hunger, reserved, each vital 0
through 100), and identity, type 9, 56 bytes. The two are stored
together or not at all. A version-5 entity with neither loads.
A version-5 entity with only one fails the load. Deer, halls,
meat, terrain, and a corpse do not carry them. Load puts an
account entity in the account table.
Kind stays the designation. An account-to-player table answers in
constant time. Lookups are by id, by cell, and by component.
The mask bits are `ECS_VITALS` and `ECS_IDENTITY`. The columns
exist on every slot and stay unused unless both bits are set.
`OBJ5` stays version 5. `STR5` stays version 1. `MAP5` stays
version 6. There is no converter for these components.
Only the world thread mutates the set. A contained item has no
position, so it is absent from the object list and from the name
table. Publish and the file write are the headings above. This
image is magic `MAP5`, version 6. After 256 object slots, a
trailer holds `sim_tick`, a component summary, 256 result
records, a fixed affordance block of 128 actor rows and 16
actions, and a cargo block of every player pack.
`PROTO_MAP5_CARGO_PACKS` and `ECS_ACCT_CAP` are both 128.

The affordance map is a derived cache on this thread. It is not
in the ECS and it is not written to the MAP5 or OBJ5 file. Each
actor row is an action id and the targets that looked legal.
Movement targets are destination cells. A registered predicate
is the only enterability check: the cell exists, terrain is not
1 or 5, and no other entity with a position stands there.
Harvest targets the deer. Deposit targets each carried item the
single in-range hall would accept. The hall cell is on that
target for display. Range for both is Chebyshev distance at most 1.
Two halls in range list no deposit. A position, quantity, or
inventory change marks the cache dirty. The tick rebuild clears
that flag. Registering those predicates does not change the
layout. `legal_actions` reads the published block and returns
ids that have a target, in registration order.

ENTER creates the player on the first enterable cell, kind 30,
name `player`, and stores the account component, including an
empty inventory. The world thread copies `session.enter` under
the session mutex when the dequeued slot is ENTER, passes it to
`ruleset5_note_enter`, applies the slot, and then clears that
copy. A spawn length of 0 uses the first enterable cell. Otherwise
the string is exactly `x:<int> y:<int>`, one space, an optional
minus, and no trailing bytes. A parse failure, a missing cell,
water, mountain, or an occupied cell uses that same default, and
the login still succeeds. The fallback does not log the string.
A new body receives health 100, thirst 0, and hunger 0, plus an
identity component. The kind is player or agent from the annex.
Any other annex kind, including 0 and `PROTO_IDENTITY_FAMILY`,
plants a player. A stored identity whose kind is neither player
nor agent is not loaded. `family_id` is written 0. `caste_id` on
a player stays 0. A stored identity copies `caste_id` and does
not copy `family_id`. Script
login does not `ENTER`. A player `actor_id` is the wire account
id when the annex supplies one, and otherwise the action's actor
id. A unit is not planted by ENTER. Birth, still opcode 20, sets
kind 50, 40, or 30, identity kind agent, `actor_id` to
`PROTO_UNIT_ACTOR_BASE` plus the object id, `caste_id`, and
`owner_account`. Create,
harvest, and meat do not set these bits. Deer never receives
them. A second ENTER leaves that player where it is and refreshes
the game-master bit. Stored vitals and identity on that body are
left alone, so a saved player that has neither component stays
that way until the body is destroyed and enters again. A kind-30
body that no login owns, whose identity `actor_id` is the
entering account, is claimed in place. The cell, the object id,
the vitals, and the identity stay. The planted body has no
inventory component, and a save of that unclaimed body does not
add one. The account component is stored on claim. An empty
inventory is added when the body has none. The next ENTER finds
that account. When no such body
exists, ENTER creates one. No tick
and no rule reads health, thirst, or hunger.
When the number of positioned players is already the actor-row
cap, ENTER returns `FULL` and does not spawn. With `flush=off`,
LEAVE destroys the player and the items still in its inventory.
With `flush=on`, LEAVE keeps the entity, so the next login finds
the same account, the same object id, and kind 30 at the saved cell.
W, A, S, and D step one cell. The callback checks the published
map. A destination that is not listed returns
`PROTO_RESULT_NOT_AFFORDED` and does not move. A listed
destination is checked with the same predicate. A miss keeps
the position and returns that code. HARVEST is action id 9 and
DEPOSIT is action id 10. Harvest is offered when its predicate
accepts the deer. Deposit is offered when exactly one hall is in
range and at least one carried item would be accepted. The
command `target_id` is that item. Harvest takes one from a deer
(kind 10) within Chebyshev distance 1 and appends a contained
meat item (kind 11, no position). When that quantity reaches 0,
the deer body is destroyed. Deposit removes that id from the
player list, appends it to the hall, and adds that item's
quantity to the hall. It fails
when the hall's quantity would pass its capacity or the hall
already holds eight ids. An id that is not in the pack returns
`PROTO_RESULT_NOT_AFFORDED`, not `EMPTY`. A listed id that fails
the predicate returns that code and changes nothing. An id that
is not listed returns `PROTO_RESULT_NOT_AFFORDED`. A positioned deer or hall occupies its cell, so a move does not enter it. Every applied
action appends a result code, including success. MySQL is not
on this path.

The published object record is 40 bytes. `agent_mark` is 1 when
both components are present and 0 otherwise. A mark of 0 forces
the three vital bytes, `actor_id`, and `caste_id` to 0. A mark
of 1 carries the unit or player `actor_id` and `caste_id`.
`family_id` stays off that 40-byte object. It remains in the
56-byte identity record and is 0. The published image stride
is unchanged.

`release_actor` is not called from a tick or from an action. The
test calls it. It removes the account-table entry and the account
component, clears the player bit and both agent bits, zeroes the
vital and identity columns, and appends `PROTO_RESULT_RELEASED`.
Position, designation, name, and inventory stay. The remaining
object is a non-agent. Communication ignores that result code:
the socket stays up and no row is deleted. The view result is
still forwarded to the matching observer. Unit death is not this
hook. A body that carries a caste unit `actor_id` is removed by
the destroy path and reported on that caste's system frame. See
`agent-spawn.md`.

ruleset5 reads `MAP5` and `OBJ5` itself. `MAP1` and `MAP2` are
refused.

Those threads hand plain records to the logging thread. They do not
hold the database connection. The signal thread does not touch the
region or the database client.


Log
---

A logging thread is the only MySQL writer in this process. The
world thread builds one record and enqueues it. A full queue
drops the record. The logger later writes one `log_drop` row on
`simulation_log` whose outcome is the cumulative drop count.

`simulation_log` keeps every rank from 1 through 5. That table has
no off switch. The ruleset reports every fact. This process drops
a higher rank before the queue when `simulation_trace` is off, so
a step does not crowd out a birth. `simulation_trace` receives the
same row when the config key is on and the row passes the filter
held by this thread, including ranks above 5. The column list is
in the historian schema note. World start is written after the map
loads, with outcome `trace_on` or `trace_off`. World stop is
written on SIGTERM. `log_drop` is written only on `simulation_log`.

Rank comes from `sim_event_rank` of the whole event. Rank 1 is the
world, the session, the season, a battle, and first contact. Rank
2 is created, destroyed, released, `log_drop`, birth, and death.
Rank 3 is a harvest or a deposit: the amount, the resource kind,
the body it left, and the body that received it. The meat's
`entity_created` row stays rank 2 and is not a second score. Rank
4 is `command_rejected` for harvest or deposit. Rank 5 is a terrain
edit (`command_accepted`, detail `terrain`). Rank 6 is unused.
Rank 7 is a settled position, any other accepted command, and any
other rejection. Rank 8 is vitals, an affordance rebuild, pickup,
and drop. Rank 9 is `trace_mode`. Rank 10 is `trace_target`.
`log_rank` may be 1 through 100.

The filter starts unfiltered. A game master can set it to off,
unfiltered, or one entity. The filter advances when the control
row has been written, in queue order. Control rows are kept on the
trace table when the config key is on. They are not history. This
thread leaves the trace statement unprepared while the key is off.

The account reads `/etc/gamed/simulation.cnf` when it has a row to
write. It may insert `simulation_log` and `simulation_trace`.

This file is the engine child. Config resolution and the allocation
of the memfds are the master's.


Admin log
---------

The same logging thread also samples the per-session action queues
in the control region. On its normal schedule it reads each queue's
`max_occupancy`, computes the highest threshold (5/10/25/50/75/90/95/100)
crossed by that high-water mark, stores the value in
`last_threshold` if it is higher than the previous value, and
inserts one row into `admin_log` when a new threshold is recorded.
The producer path only updates `max_occupancy`; the logger owns
threshold logic and the database write. See
`protocol/docs/architecture/control-region.md`.
