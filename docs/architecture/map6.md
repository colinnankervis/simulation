# MAP6 (simulation)

Companion to protocol docs/architecture/map6.md.

## Publish

Ruleset6 publishes the centered 9×9 and sets origin/offset, publisher tag,
geometry id, and the per-cell generation watermark.
PROTO_VIEW_MORE stays set until the final chunk.

## Delta vs full

Emit a delta when the change set inside the window is small.
Emit a full chunk on connect, on request, or when the delta would be
larger than the chunk.
