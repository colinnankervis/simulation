# MAP6 (simulation)

Companion to protocol docs/architecture/map6.md.

## Publish

Ruleset6 publishes the centered 9×9 (entity at local 4,4) and sets:

- origin/offset (world coordinates of local 0,0)
- publisher tag
- geometry id
- per-cell generation watermark

PROTO_VIEW_MORE stays set until the final chunk of a multi-frame view.

## Persistence

flush=off: the store under sim/<mapname>.str is read once at startup and never written. No flush thread.
flush=on: the existing flush path writes the authoritative world map.

Belief maps are not the simulation’s responsibility; communication (and later message) own them.

## Delta vs full

Emit a delta when the change set inside the window is small. Emit a full chunk on connect, on request, or when the delta would be larger than the chunk. Deltas still name base_world_version and apply only inside the matching geometry.
