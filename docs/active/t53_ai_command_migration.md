# T53 AI command authority

Use `asset.find` with `want="addable"` for both asset creation and member templates. Open the chosen folder candidate with `asset.open`, edit the HJSON and publish with `asset.apply`. The AI provider owns native configuration and persistence.

For Blackboard, select `["blackboard","blackboard_keys"]` and supply `where.names` with native type names or labels. Reuse the exact returned key class, use the entry key as the user-defined key name and retain any explicit settings. Existing keys can be queried as `blackboard_key`. Do not derive class paths from another key.

For StateTree, choose a schema for `create.inputs.schema`. The folder template lists loaded native choices. At `["state_tree","items"]`, query top-level states, colors, bindings and global nodes. Append an existing state alias for child states, transitions and local tasks or conditions. Append a transition alias to the collection for transition conditions. The template supplies the native placement and parent. Bindings require source and target aliases and their relative property paths. Property functions use the receiving item followed by `properties` and the field name, keeping the paired binding from the template.

Terminal success requires applicable native settle and independent persisted
readback. Prewrite failures leave no residue; unknown state is reconciled.
Cleanup is bounded to owned fixtures and independently verified.
