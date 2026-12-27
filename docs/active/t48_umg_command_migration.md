# T48 UMG command authority

Create Widget Blueprints from the folder candidate with `asset.open`, then `asset.apply`. The default base class is UserWidget. Query the target's Designer Palette and candidate prototype with `client.umg.widget_candidates(...)`; discover bindable delegates with `client.umg.widget_events_discover(...)`.

Graph queries stage the widget tree before collecting actions. Preserve each valid, unique widget or animation GUID, including on rename. For a new or conflicting ID, derive a deterministic GUID from the full normalized UTF-8 name and skip reserved IDs. Duplicate property checks still use the native owner and property path. For a widget or slot property error, retain the owner and resolve the authored row in `widgets.hjson`, even when a graph query triggered the check.

Create success requires terminal native state and independent persisted
readback. Discovery retains its actual state layer. Prewrite failures leave no
residue; unknown state is reconciled. Cleanup is bounded to the owned fixture
and verified independently.
