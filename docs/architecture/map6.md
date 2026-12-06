# MAP6 (simulation)

Companion to protocol docs/architecture/map6.md.

## Publish

The selected ruleset publishes one leaf. This process copies that image into the scaffold memfd. Communication stitches the centered 9×9 from the leaves the window touches. Cells in the image are leaf-local. The image carries the window fields the ruleset filled: origin, publisher, `world_gen`, and per-cell watermarks. `PROTO_VIEW_MORE` stays set until the final chunk of a multi-frame view.

## Persistence

`flush=off`, and a missing key, loads each `leaf/<index>.str` that exists and does not write. `generate` returns a buffer and does not write a file. `flush=on` hands that buffer to the flush thread, which writes `leaf/<index>.str`. Ruleset 6 copies one STR6 per leaf. The value `objects` is not accepted.

Belief maps are not this process. Communication owns them. The message process stores no map. Family fields on the object record are `ruleset/docs/architecture/map6.md`.

## Scaffold

Publish and flush of one leaf, the worker pool, and the background fill are `simulation-daemon.md`. The store directory and `generate` are `ruleset/docs/architecture/map6.md`. The memfd layout is `protocol/docs/architecture/scaffold.md`. A file found at startup is loaded and is not generated again. A leaf that exists only in memory is generated again on the next start.

## Delta vs full

Emit a delta when the change set inside the window is small. Emit a full chunk on connect, on request, or when the delta would be larger than the chunk. Deltas still name base_world_version and apply only inside the matching geometry.
