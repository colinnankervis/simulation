Simulation daemon
=================

The simulation runs the game engine. The master spawns it as one
of the core_daemons, with communication and message. It has
no public port. It does not talk to the communication daemon by
socket. It does not detach, and it does not spawn further daemons.
A line on stderr starts with the local time, `simulation`, and the catalog config name from the `--config` file stem: `simulation testgame7:`. The name is absent until that path is accepted.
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
the file descriptors from the parent. It also receives the store
directory. The file is
`/home/gamed/<name>/<name>.conf`. A map line is `root_store_location=`
and a directory name relative to the game's `sim` directory, with
no `.str`. The store is `/home/gamed/<name>/sim/<root_store_location>`.
`..` is rejected. The master reads the line with its `key=value`
reader, resolves the path, and passes it as `--map`. The parent sets
this process's working directory to `<game>/sim` before it runs.
The directory holds `scaffold` and `leaf/<index>.str`. The master
creates the queue memfd and the scaffold memfd empty and does not
map them. This process ftruncates both. It does not look the path
up in the catalog.

The same file may name `simulation_trace`. The simulation reads
that key once at startup. The master accepts the key and does
not use the value. A missing key, or `off`, leaves the debug
trace unbuilt. `on` builds rank 3 and above and offers the two
trace commands to a game master. Any other value, or a repeated
key, exits the process. The high-level log is written either
way. Changing the key takes a restart.

The same file may name `flush`. The simulation reads that key
once in the same pass. `off` writes nothing, including at
shutdown. `on` hands a generate buffer, and a later save of a
changed leaf, to the flush thread. Ruleset 6 writes one STR6 per
leaf. A missing key is `off`.
Any other value, including `objects`, exits the process. The
master accepts the key and does not use the value.

The same file may name `pause`. The simulation reads that key
once in the same pass. A missing key, or `off`, does not offer
pause. `on` offers pause and unpause to any player. `gm` offers
them to a game master. Any other value exits the process. The
master accepts the key and does not use the value. A worker
stores the published pause bit in the control region's `paused`
word. The flush thread does not read that word. A change in that
bit closes every present leaf once, on its owner. Leaf pause is
in the scaffold section below.
A paused tick still lists and applies kick, destroy, create,
and modify-terrain for a login with the game-master bit.
Movement, harvest, deposit, pickup, and drop stay withheld.

The same file must name `ruleset_name`. The simulation reads
that key once in the same pass. It calls `sim_ruleset6_export`
when the name is `ruleset6`. A missing key exits the process.
Any other name exits the process. A later ruleset is another
export beside that call. The master requires the key
before it spawns. The hook table is `docs/architecture/ruleset.md`
in the protocol repository. The ruleset body is the ruleset
repository. The keys and the sample file are
in `docs/etc-gamed.txt` and `config/game-root/game.conf` in the
master repository.

`--control-fd` is the control region, fd 4. `--queue-fd` is the
queue slab, fd 9. `--scaffold-fd` is the scaffold memfd, fd 16.
Fd 5 is unused. The listener is fd 6. `--map` is the store
directory. `--map-fd` is rejected. `--supervisor-fd` is the
unix socket back to the master, fd 3. A restart passes the same
config path and the store directory again. SIGHUP is received by the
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
`PROTO_LAYOUT_VERSION`, `PROTO_STORE6_MAGIC` and
`PROTO_STORE6_VERSION`, `PROTO_MAP6_MAGIC` and
`PROTO_MAP6_VERSION`, `PROTO_OBJ6_MAGIC` and
`PROTO_OBJ6_VERSION`, then `PROTO_MAP_VERSION`, `PROTO_VIEW_MAGIC`,
`PROTO_QUEUE_MAGIC`, and `PROTO_CONTROL_REGION_MAGIC`. A magic
is the four characters of its value. Stdout and stderr are
line-buffered, so those lines reach the log as they are written.


Shared memory
-------------

It maps the control region, the queue slab, and the scaffold
read-write. It is the only initializer. It initializes the
process-shared mutex, condition variables, and the map rwlock in
the control region, then the queue slab and the scaffold header.
It ftruncates fd 9 and fd 16 before it store-releases the ready
word. `map_count` is 1. `map[0].nbytes` is the scaffold length.
`map[0].front_offset` stays 0. Task threads start after that store.

The communication daemon is waiting on that word. This process does
not signal it by socket.

This version does not add a map after ready. There is no map daemon
and no lock daemon. The locks are the bytes this process initialized.


Duty
----

It owns the leaves and the game loop. It writes each leaf image in
the scaffold memfd. The communication daemon reads those images and
queues actions on the leaf that holds the body. Sixteen workers drain
the leaf queues. A worker calls the ruleset's `apply` for each slot
on the leaves it owns. Workers do not lock each other's leaves.
Session records hold the ENTER annex, the capability annexes, and
the scan text. Commands are not written to session queues. Scheduled
tasks and spurious tasks are not in this version. The logging thread
is the only database holder. MySQL is not on a worker. The logging
thread samples session queues and the leaf queues.


Publish
-------

Each leaf has three image copies in the scaffold memfd. The stride
is `proto_scaffold_stride` of one MAP6 image. Copy `which` of leaf
`index` is at `images_off + (index * 3 + which) * stride`. Cells
stay leaf-local. Communication adds `(lx * 200, ly * 200)` when it
builds a window.

A worker publishes one leaf. The sequence on that leaf's record
goes odd, the image is copied into the next slot, `front` advances,
then the sequence goes even. `present` is set when the image is
installed. `present` 0 means do not copy the image. Communication
copies while the sequence is even and unchanged. It does not take
`map[0]`'s rwlock. The record layout is
`protocol/docs/architecture/scaffold.md`.

At the end of a tick the worker calls `apply` with a zeroed action.
That bumps `sim_tick`, rebuilds the affordance map, bumps
`generation`, and projects the image. A command closes the leaf
that ran it. Other present leaves stay on the image already
published. A full map request still closes every present leaf on
that tick. Ruleset 6 publishes a MAP6 image of that leaf. The
trailer symbols are `proto_map6_*`.


Persistence
-----------

`flush` is read once at startup, in the same pass as the other
keys above. A missing key is off. `0` does not start a flush
thread and does not write a file. `1` starts the thread. The value
`objects` is rejected and the process exits.

`generate` returns one STR6 and does not write a file. The flush
thread is the only writer of `leaf/<index>.str`, and only when
flush is on. The buffer is the cells and the entities. The
affordance block, the cargo block, and the result records are not
in the file. The thread writes `leaf/<index>.str.tmp`, fsyncs,
renames it over the leaf path, and fsyncs the parent directory.
One pending buffer per leaf. A newer copy replaces an unwritten
older one. On SIGTERM, SIGINT, or SIGHUP it writes buffers already
queued, then the process exits. flush=off does not start the
thread, queues nothing, and shutdown writes nothing. A crash loses
a change that has not been flushed. The next start loads a leaf
file it finds and generates a missing leaf again. MySQL is not on
this path.

Ruleset 6 writes one STR6 per leaf. What that file contains is the
ruleset note.


`ruleset_name` selects the export. This process calls
`sim_ruleset6_export` when the name is `ruleset6`. Any other name
is refused. A later ruleset is another export beside that call.
The store and the predicates are
`ruleset/docs/architecture/ruleset6.md`. Communication stitches
the centered 9×9 from the leaves the window touches. Each load
reads one `STR6` file, one leaf. The cells section is `MAP6`,
version 1. The entity section is `OBJ6`, version 1. Each entity
is a `proto_obj6_entity` prefix and `PROTO_COMP_*` records. A
missing `leaf/<index>.str` stays absent. Startup does not generate.

Entities live in a sparse set private to this process. The dense
index is not the published id. A player id is
`PROTO_PLAYER_OBJECT_BASE` plus the account. Components are
position, kind, name, quantity, capacity, inventory (eight entity
ids, one level), and account. The account component is `PROTO_COMP_ACCOUNT`,
type 7, a `uint64`. Living bodies also carry vitals, type 8,
four bytes (health, thirst, hunger, reserved, each vital 0
through 100), and identity, type 9, 56 bytes. The two are stored
together or not at all. An entity with neither loads.
An entity with only one fails the load. A hall, an item, and a
corpse do not carry them. Load puts an
account entity in the account table.
Kind stays the designation. An account-to-player table answers in
constant time. Lookups are by id, by cell, and by component.
The mask bits are `ECS_VITALS` and `ECS_IDENTITY`. The columns
exist on every slot and stay unused unless both bits are set.
The store magic is `OBJ6`.
There is no converter for these components.
Only the worker that owns the leaf mutates that set. A contained item has no
position, so it is absent from the object list and from the name
table. Publish and the file write are the headings above. This
image is magic `MAP6`. After 512 object slots, a
trailer holds `sim_tick`, a component summary, 512 result
records, a fixed affordance block of 256 actor rows and 16
actions, and a cargo block of every player pack.
The trailer symbols are `proto_map6_*`.
`PROTO_MAP6_CARGO_PACKS` is 256. `ECS_ACCT_CAP` is 128.

The affordance map is a derived cache of that leaf. It is not
in the ECS and it is not written to the STR6 file. Each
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

ENTER creates the player on an enterable cell, designation 30,
name `player`, and stores the account component, including an
empty inventory. Communication posts an ENTER whose spawn length
is 0 on leaf 0, including one that carries a world suggestion.
The worker copies `session.enter` under the session mutex when
the dequeued slot is ENTER. That copy is checked against the
entity directory before any plant. A row applies the command on
that body's leaf and clears `have_spawn` on the copy, so a
suggestion does not move the body. The session annex is left
unchanged for the hop. `have_spawn` 1 and no directory row wraps
`world_x` and `world_y` onto the 800 square and applies the
command on that leaf. The copy then holds the local string
`x:<int> y:<int>`, and `have_spawn` is clear on that copy. A
spawn length of 0 and no suggestion uses the first enterable
cell of leaf 0 when the directory has no row. A spawn length
above 0 with `have_spawn` clear stays on the leaf the command
was admitted on.
The string is exactly `x:<int> y:<int>`, one space, an optional
minus, and no trailing bytes. A parse failure, a missing cell,
water, mountain, or an occupied cell uses the first enterable
cell of the leaf already chosen, and the login still succeeds.
The fallback does not log the string. The worker passes that copy
to `ruleset6_note_enter`, applies the slot, and then clears the copy.
A new body receives health 100, thirst 0, and hunger 0, plus an
identity component. The kind is player or agent from the annex.
Any other annex kind, including 0 and `PROTO_IDENTITY_FAMILY`,
plants a player. A stored identity whose kind is neither player
nor agent is not loaded. `family_id` is written 0. `caste_id` on
a player stays 0. A stored identity copies `caste_id` and does
not copy `family_id`. Script
login does not `ENTER`. A player `actor_id` is the wire account
id when the annex supplies one, and otherwise the action's actor
id. A unit is not planted by ENTER. Birth, still opcode 20, accepts any designation except 0 and
still attaches a mind: identity agent, `actor_id`
`PROTO_UNIT_ACTOR_BASE` plus the object id, `caste_id`, and
`owner_account`. Designation 30 on that path is
the player designation. It is not an entered player and it is not
`ECS_PLAYER`. An entered player is also designation 30, with
identity player. Death of designation 30 writes corpse 31 either
way. Create,
harvest, and meat do not set these bits. Deer never receives
them. A second ENTER leaves that player where it is and refreshes
the game-master bit. Stored vitals and identity on that body are
left alone, so a saved player that has neither component stays
that way until the body is destroyed and enters again. A player body of designation 30
that no login owns, whose identity `actor_id` is the
entering account, is claimed in place. The cell, the object id,
the vitals, and the identity stay. The planted body has no
inventory component, and a save of that unclaimed body does not
add one. The account component is stored on claim. An empty
inventory is added when the body has none. The next ENTER finds
that account. When no such body
exists, ENTER creates one. No tick
and no rule reads health, thirst, or hunger.
When the number of positioned players is already the actor-row
cap, ENTER returns `FULL` and does not spawn. LEAVE keeps the
player, the cell, the inventory, and the account, whether flush
is on or off. The next login finds the same account, the same
object id, and designation 30 at that cell. Flush does not decide
LEAVE. With `flush=off`, a restart loads no leaf file, so the next
login plants again. With `flush=on`, the file brings the body back.
W, A, S, and D step one cell. The callback checks the published
map. A destination that is not listed returns
`PROTO_RESULT_NOT_AFFORDED` and does not move. A listed
destination is checked with the same predicate. A miss keeps
the position and returns that code. HARVEST is action id 9 and
DEPOSIT is action id 10. Harvest is offered when its predicate
accepts the deer. Deposit is offered when exactly one hall is in
range and at least one carried item would be accepted. The
command `target_id` is that item. Harvest takes one from a deer
(kind 51) within Chebyshev distance 1 and appends a contained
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

`release_actor` is not called from a tick or from an action. It removes the account-table entry and the account
component, clears the player bit and both agent bits, zeroes the
vital and identity columns, and appends `PROTO_RESULT_RELEASED`.
Position, designation, name, and inventory stay. The remaining
object is a non-agent. Communication ignores that result code:
the socket stays up and no row is deleted. The view result is
still forwarded to the matching observer. Unit death is not this
hook. A body that carries a caste unit `actor_id` is removed by
the destroy path and reported on that caste's system frame. See
`agent-spawn.md`.

Those threads hand plain records to the logging thread. They do not
hold the database connection. The signal thread does not touch the
region or the database client.


Log
---

A logging thread is the only MySQL writer in this process. A
worker builds one record and enqueues it. A full queue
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
Rank 3 is a harvest, a deposit, or a withdraw flow: `resource_kind`,
`amount`, the body the resource left, and the body that received it. The
column roles are the historian schema note. The meat's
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
in the control region and the leaf queues in the queue slab. On its normal schedule it reads each queue's
`max_occupancy`, computes the highest threshold (5/10/25/50/75/90/95/100)
crossed by that high-water mark, stores the value in
`last_threshold` if it is higher than the previous value, and
inserts one row into `admin_log` when a new threshold is recorded.
The producer path only updates `max_occupancy`; the logger owns
threshold logic and the database write. See
`protocol/docs/architecture/control-region.md`.


Scaffold
--------

Sixteen leaves, each 200×200, on a 4×4 torus. The disk file
`scaffold` is SCF6, 1624 bytes: version 1, side 200, leaves_wide 4,
branch_tile 2, and sixteen 10×10 previews. The memfd is SCM6, not
that file. The queue slab is QSL6 on fd 9. Layouts are
`protocol/docs/architecture/scaffold.md`. Leaf files and `generate`
are `ruleset/docs/architecture/map6.md`.

Startup loads each `leaf/<index>.str` that exists and leaves the
others absent. It does not generate. A file found at startup is
not generated again.

Sixteen workers drain the leaf queues. Cold start puts every leaf
on worker 0. The other workers own nothing and park until a handoff
gives them a leaf. A worker that sheds its last leaf parks again.
Branch id is `(ly / 2) * 2 + (lx / 2)`. The owner id is the leaf
record's `owner` word. Communication enqueues on the leaf queue and
wakes the owner it read.

A worker snapshots its leaves for the local phase and the arrival
phase. A neighbor with the same owner is applied in the local
phase. A neighbor with another owner is a cut. The source detaches
during local, publishes, and sets local-complete. The destination
attaches during arrival, after that publish. The body is in neither
image between those publishes. Opposite crossings are both admitted.
Workers do not lock each other's leaves. East of local x=199 is the
next leaf's local x=0, modulo 4. West of local x=0 is the previous
leaf's local x=199. North and south wrap the same way.

A crossing step records `PROTO_RESULT_OK` on the leaf it left.
Communication does not apply that step again. A command that
names a leaf the body has already left, and that publish has no
`PROTO_RESULT_OK` for it, stays a session-local status.
Communication resubmits that command after the leaf publishes.

Object ids come from one process counter, and the scaffold records which leaf holds each id. Bodies already in a leaf file keep the id they were stored with.

`paused` stays one word. A snapshot already started finishes local,
arrival, and the tick. A change in the bit closes every present leaf
once, on its owner. After that publish a paused worker takes no new
commands and does not start another tick. Bodies already removed
still arrive. The balancer posts nothing while pause is set.

The balancer runs about once a second. It colors the sixteen leaves
and hands one connected piece from one donor to one receiver. Busy
load is local-phase time plus time spent waiting on a foreign
neighbor, including a generate stall. Leaf weight is commands,
actors, and foreign arrivals. A leaf is heavy at weight 2 or more.
It only posts release requests. The current owner writes that
leaf's `owner` word after arrival and before the next local phase,
then wakes the new owner when the queue is not empty. Changing
owner does not clear `present`. It skips while the process is
paused, or while every local-phase time is under 1 ms. A leaf with
a release already waiting is left alone. A leaf that changed owner,
and each of its four neighbors, stays put for the next two
decisions. A full adopt inbox leaves the owner unchanged and does
not start that hold. One decision moves one donor to one receiver.

A quiet server is one region: every leaf targets worker 0. The
price of a face is the crossings in both directions plus the actors
standing on both rims. A price of 1 is one crossing and nobody on
the rim. Heavy leaves that share a face of price 2 or more, or a
face with an actor on the rim, are one crowd. The coloring grows a
region from each crowd. Empty faces are cheap, so two crowds meet
in the gap and that seam is the cut. One crowd stays one region on
worker 0, even when it sits inside a larger blob. A second region
opens only when a cheap seam separates two crowds and some owner
has at least 1 ms of busy load. The cap is sixteen regions. The
gift is the heaviest connected piece on the border. A whole branch
moves when it touches a receiver that already owns a leaf, or when
the receiver owns nothing and every leaf of the branch is on that
border. Equal weight keeps the piece that holds the lower leaf
index. The donor's remainder stays connected. An empty remainder
is allowed.

`generate` returns a buffer. It does not write a file. The flush
thread is started before the workers and is the only writer of
`leaf/<index>.str`. flush=off does not start it. A body admitted
on a leaf posts one job for each absent leaf the 9×9 covers from
that cell, including the diagonal at a corner, and one job for the
destination when that leaf is absent. An interior cell posts none.
A later step posts again from the new cell. A background
thread calls the ruleset. The owner installs the buffer at its next
phase boundary, publishes, and sets `present`. Present follows that
install, not the rename. A second job is dropped when the leaf is
queued, present, or already on disk. A crossing into a leaf whose
buffer is not ready waits, then admits. Borders are the facing 10
preview bytes, wrapped modulo 4. This process does not link
`map_creator`.

An ENTER with no coordinates is admitted on leaf 0 (`SIM_SPAWN_LEAF`),
which is leaf (0,0). The ruleset's first walkable scan runs inside
that leaf. On the plains fixture the body stands at local (0,0),
world (0, 0). A stored body stays on its cell. An ENTER that
carries coordinates uses those coordinates. The first ENTER on an
empty leaf directory generates leaf 0. The body stands at local
(0, 0), so the window also posts west 3, south 12, and southwest 15.

`sim_decide` is pure. `scaffold_test` covers decide, the phase
machine on real workers, a nine-file store, and an empty leaf
directory with flush off.
