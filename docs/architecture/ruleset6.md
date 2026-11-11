# Ruleset 6 (simulation)

Load and save STR6.
On every cell write store current sim_tick in the cell watermark.
world_gen is set once at world creation and never changes.
Publish path supplies the full world image; communication extracts the 9×9.
flush=on/off behavior is identical to Ruleset 5.
Belief maps are not simulation’s responsibility.
