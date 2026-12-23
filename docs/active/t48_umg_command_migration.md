# T48 UMG command authority

Create Widget Blueprints from the folder candidate with `asset.open`, then `asset.apply`. The default base class is UserWidget. Query the target's Designer Palette and candidate prototype with `client.umg.widget_candidates(...)`; discover bindable delegates with `client.umg.widget_events_discover(...)`.

Create success requires terminal native state and independent persisted
readback. Discovery retains its actual state layer. Prewrite failures leave no
residue; unknown state is reconciled. Cleanup is bounded to the owned fixture
and verified independently.
