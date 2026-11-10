# Caste demux (simulation)

Companion to protocol `docs/architecture/family-demux.md` and `agent-spawn.md`.

## Birth and death

The simulation creates and destroys the body. `actor_id` is 1:1 with that entity. Communication emits the type 16 birth or death when it publishes the next view. The simulation does not write that frame and does not open the caste socket.

`spawnunit` is action 20. It takes `caste.id`. Login does not create a unit. `family_id` on the identity is written 0.
