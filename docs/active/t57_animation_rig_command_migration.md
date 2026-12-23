# T57 Animation rig command authority

IK Rig and IK Retargeter use the asset draft. Find the native creation candidate in the destination folder and pass its `create` object to `asset.open`. Before the first commit, edit `preview_mesh` in the IK Rig's `rig.hjson`, or edit `rigs.source` and `rigs.target` in the retargeter's `rig.hjson`. Check and apply the draft, then reopen the asset to read the saved references.

These operations have separate native semantics.

```python
client.animation.control_rig_asset_create(...)
client.animation.control_rig_shape_library_asset_create(...)
client.animation.ik_rig_definition_auto_generate(...)
```

The skeleton-seeded Control Rig operation imports its native reference bones, records the source skeleton and recompiles the VM. The shape-library operation constructs a library with an empty default mesh. The UE Content Browser factory populates a default mesh, material and color parameter. Animation Layer Interface creation uses the native Blueprint interface kind. For ordinary Control Rig hierarchy and RigVM edits, open the asset and edit its declared HJSON locations. Check the current asset's writable scope before editing a Skeleton or shape library. [Public command discovery](../../../../UeAgentInterfaceCMD/docs/PYTHON_SDK_AND_CLI.md#command-discovery)

semantic_frame_id, write/read/verify frames, unit, basis_evidence, and
conversion_chain remain explicit. Terminal writes require independent
persisted readback. Prewrite failures leave no residue; unknown state is
reconciled. Cleanup is bounded and independently verified.

Control Rig hierarchy local, control offset, and shape transforms use native
double values in memory. UE's package serializer stores their compact form, so
saved readback can round components to float precision or elide near-identity
components. Verification uses that native serialization rule; other double
values retain their declared comparison semantics.
