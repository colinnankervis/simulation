# MAP6 (simulation)

Companion to protocol docs/architecture/map6.md.

## Publish

The selected ruleset publishes the whole world. This process copies that image into the map memfd. Communication extracts the centered 9×9. The image carries the window fields the ruleset filled: origin, publisher, `world_gen`, and per-cell watermarks. `PROTO_VIEW_MORE` stays set until the final chunk of a multi-frame view.

## Persistence

`flush=off`, and a missing key, reads `sim/<mapname>.str` once at startup and does not write. `flush=on` asks the ruleset to copy the cells and the entities on the world thread, and this process's flush thread writes that buffer. Ruleset 6 copies an STR6 file. The value `objects` is not accepted.

Belief maps are not this process. Communication owns them. The message process stores no map. Family fields on the object record are `ruleset/docs/architecture/map6.md`.

## Scaffold (unbuilt)

Publish and flush of one leaf, the worker pool, and the background fill are `simulation-daemon.md`. The store directory and `generate` are `ruleset/docs/architecture/map6.md`. The memfd layout is `protocol/docs/architecture/scaffold.md`.

## Delta vs full

Emit a delta when the change set inside the window is small. Emit a full chunk on connect, on request, or when the delta would be larger than the chunk. Deltas still name base_world_version and apply only inside the matching geometry.
