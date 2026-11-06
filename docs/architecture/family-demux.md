# Family demux (simulation)

Companion to protocol docs/architecture/family-demux.md.

## Birth and death

Simulation informs the agent C-layer of spawn and death by actor_id.
No change to how the world is stepped. actor_id is 1:1 with an entity body.
