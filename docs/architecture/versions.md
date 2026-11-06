# World-version and agent-version (simulation)

Companion to protocol `docs/architecture/versions.md`.

## Maintenance

- `world_version` starts at 0 (or 1) and increments on any world change
  that other observers can see: entity created, entity destroyed,
  terrain change, or an inventory change that is not private to one agent.
- `agent_version` is per agent. It increments when that agent’s own
  position, inventory, or vitals change.
- Stamp both on every published snapshot and on every RESULT.
- Do not reuse `generation` or `sim_tick` for these counters.

## Done

- A deer destroy or hall create bumps `world_version`.
- An agent move or inventory change bumps that agent’s `agent_version`.
- The counters appear on the snapshot and on the RESULT.
