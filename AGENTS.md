## Project instructions

- One of the core_daemons. `simulation.c` is the program. `build/simulation` is the binary. No public port. It does not detach and does not spawn further daemons. The master passes the config, the database name, the map path, and the memfds. The working directory is `<game>/sim`.
- It maps the control memfd and the map memfd. One world thread drains every session queue and calls the ruleset's `apply`. That thread is the only writer of the map cache. It does not talk to communication by socket. The unbuilt scaffold phase, a worker pool over fd 16 and a queue slab on fd 9, is `docs/architecture/simulation-daemon.md`. This version is still fd 5 and one world thread.
- It links `libruleset6.a` and `ruleset/include/sim_event.h`, and selects `sim_ruleset6_export` when `ruleset_name` matches. An unknown name exits. A later ruleset is another export beside that call. The ruleset body stays in the ruleset repository. The hook table is `protocol/rulesets/ruleset_contract.h`. This repository decides which export runs. It does not redefine the struct.
- `flush=on` copies the store on the world thread, and a flush thread writes that file. `flush=off`, and a missing key, reads the store once and does not write. The value `objects` is not accepted. Belief maps are not this process.
- `config/simulation.cnf` is the MariaDB sample. The installed file is `/etc/gamed/simulation.cnf`.
- `docs/architecture/simulation-daemon.md` binds the daemon. `docs/architecture/agent-spawn.md` binds unit creation. `docs/architecture/map6.md` binds publish and the world flush. The logging thread writes `simulation_log`. `simulation_trace` is read once at startup and defaults to off.
- `build/` is compiler output.

## Branch rules

- Work on `code`. That branch is the source of truth for the programs and the notes. Update markdown there.
- `docs` is the branch the Grok.com web UI pushes. A session may add markdown under `docs/architecture` there. `merge-to-main.sh docs` merges that branch into `main`. `merge-to-main.sh code` merges `code` into `main`. Then `sync-lanes.sh` brings `main` back into `code` and `docs`.

## Architecture notes

Each decision has one owner. Another repository keeps a note only when that process does something the owner does not already say.

| Decision | Owner |
|---|---|
| Frame layouts, action ids, result codes | protocol |
| Movement, harvest, affordances, the store, the entity set | ruleset |
| Tick, queue, save thread, which export runs | simulation |
| What is extracted and sent on a session | communication |
| Drawing and keys | client |
| Readout and the script worker | agent |
| Tables and grants | historian |
| Process spawn and game.conf | master |
| Shared maps and desires, once those exist | message |
| Utility to create map-trees and stores | map_creator |


This repository owns simulation. Do not restate another owner's decision. Do not move or delete architecture notes unless this session was asked to sort documents. An unbuilt phase stays.

