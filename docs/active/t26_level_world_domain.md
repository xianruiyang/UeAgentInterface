# T26 Level / World domain

Open an existing level with `client.asset.open(at=target)`. Read the returned `level.hjson` and follow its Actor files. Edit the selected records, then use `client.asset.apply(drafts=[draft], mode="check")` or commit with `client.asset.apply(drafts=[draft])`. The default profile is `llm_authoring`. The compatibility workspace sections below describe the previous command family.

## Optional scene-editing profile

Both profiles enumerate loaded level packages even when there are no
editable actors. The entry in `level.hjson` lists a writable shard with
`actors: {}`. The first instance uses the same class and state fields as
subsequent additions. The shard supplies the default level package without
requiring another actor to infer it. Look up the shard again after reopening.

`client.asset.open(at=target, profile_id="scene_editing")` opens a separate Level draft for placement work. Actor and Component filtering happens before their reflected property requests are built. World topology and WorldSettings follow the full contract.

The scene profile retains Actor/Component membership, identity, label, folder,
tags, level ownership, attachment, Actor world transform and component relative
transform. Basic reflected Actor properties include `bHidden`; component properties
include `StaticMesh`, `SkeletalMeshAsset`, `OverrideMaterials`, `Mobility`,
`bVisible`, `bHiddenInGame` and `CastShadow`, where their existing native authorability
rules permit editing. Material overrides keep the native slot-indexed array,
including null entries. It edits component references/overrides, not shared assets.
Built-in native Engine light components also expose `ULightComponentBase::Intensity`
and `ULocalLightComponent::AttenuationRadius`; native PostProcessVolume exposes its
complete `Settings` struct. Edit the required fields while retaining other Settings
members, references and override flags. This is the same reflected-property codec,
not a partial struct or a separate light setter. These additions check the actual
resolved class and declaring property, including initial properties of new components;
a same-named property on an unrelated or Blueprint class is not thereby supported.
PCG authoring state is omitted. World topology and WorldSettings retain their
existing contract; this profile specializes placed Actors and their components.

Pass the returned directory to `asset.find`, `asset.open`, `asset.apply` and `world.scene_context(input={"workspace_root": draft, "surface_overlap": "exists"})`. The draft binding retains the profile during native checks, saves, and refreshes. A handwritten out-of-profile property or PCG state produces a diagnostic, including initial properties on new members. Excluded fields keep their saved values. Use a separate full draft for other light parameters, simulation, custom gameplay variables, PCG and native modeling recipes.

Actor/component creation and removal keep their existing membership semantics;
all unrelated rows must remain in the captured collection. Successful refresh keeps
`scene_editing`, including newly created objects. The profile does not weaken
identity/revision validation, transaction recovery, persistence or readback. Complete
recovery/persistence captures can still run internally, so reduced export cost does
not imply an equal reduction in total import/save cost.

For an `asset.open` Level draft, use `asset.find` on `["actors"]` in a listed
actor file with `want="addable"`, `text` and `template=True`. A unique match
returns an insertable `entry` with the native or generated `class` path.
Class queries use Actor ancestry and saved class flags for unloaded Blueprints.
Resident classes use their current editor state. Paging and returning a class
template do not require loading every matching class. Applying the selected
class checks its native placeability and authorability in the destination.
The instance key and owning shard supply the defaults.

For the placement-menu workspace, query `client.world.actor_candidates(...)` with the saved
World as `target` and the required placement `category`/`query`. A saved map package
and its matching World object path resolve to the same canonical scope. A missing
package, a non-map asset or a mismatched object name cannot name a World.

The full menu starts with native placement categories. The All Classes category
also discovers Blueprint assets through registry ancestry, class flags and
preview-provider or target-skeleton metadata. Known abstract or non-placeable
Actor classes are excluded. A preview-provider asset can still require a
specific skeleton or mesh at placement time. After resolving the exact selection,
UAI asks the editor for the registered factory and checks the selected asset
before placing it. A factory rejection identifies that asset and leaves the
other candidates available. Listing the menu does not open every Blueprint to
probe its factory.

In the exported `actors` map, add one keyed item and copy
the selected candidate's readable `name` directly into that item; the map key is
the instance identity. For a real same-name ambiguity, copy the returned short `select`
alongside `name`; discovery remains names-only. Actor choices can distinguish an asset's
`folder`, `class_module` or `factory_module`, using the shortest real namespace needed.
`select.folder` identifies the candidate asset directory, not the placed Actor's folder.
Do not write a nested `candidate` object. Keep placement,
attachment and owner context in their declared item fields. Do not use a
separate authoring-schema command, static template or legacy folder contract.

For an existing Level Actor, `world.component.candidates` uses that Actor's exact
`object_ref` from the `items` section of `content_graph.compound`. It shares native component discovery and
property description with other authoring domains, but binds the Level instance
owner. Query a Blueprint/SCS parent through `asset.find(want="addable")`.

Each captured Actor owns a `level_components` structure with a public `components`
map. Add a key with the returned candidate `name` (and `select` when needed) to
create an instance component; remove an exact captured key to delete it. The
common collection diff lowers these edits into the existing Level lifecycle,
transaction, persistence and workspace refresh. Do not invent owner GUIDs,
write internal operations, or delete component directories. Class/SCS-generated
components remain owned by their class and cannot be removed as instance additions.

`world.component.candidates(..., describe={name, select?, fields?})` returns native
default property descriptors and creation support. A new component row can carry
the selected `description.properties` as `properties` in its first import. Native
asset-backed candidates use their component asset broker. Existing component
properties stay in their ordinary property document; attachment uses the exported
Level attachment shape. A new Actor must first be created and refreshed before
its component collection is available. Independent scene parts still belong in
separate Actors; component support is not a reason to wrap a scene in one container.

The `world.actor.candidates` call returns placement names. Its result does not declare editable
initial properties. Use current exported fields/examples for Actor placement;
use the refreshed native component property document for reflected edits. A
selected mesh asset can be placed through its native Actor candidate/factory
without first creating an empty Actor or a scene-container Blueprint.

## Scene context and geometry analysis

### Inspect a world-space region for overlapping surfaces

For `world.geometry_overlap`, supply `input.regions` with centimeter `min_cm` and `max_cm`, plus `region_mode="exists"` (first confirmed fragment) or `"fragments"` (grouped fragment scan). The query discovers eligible loaded StaticMesh components, ISM/HISM instances, DynamicMesh components and Landscape components. It compares distinct placements, including two instances of the same mesh. A lone placement needs no triangle capture. Each fragment is clipped to the selected box and must have positive area. Source face identifiers retain StaticMesh triangle/polygon groups, DynamicMesh triangle/material IDs or Landscape cell triangles.

`presence` distinguishes confirmed source overlap, near candidates, absence within the examined source, and an undetermined or pending result. Read `region_scan_complete`, `region_coverage_complete`, the returned region boxes, counters and limitations. The default `triangle_budget` is four million broad-phase triangle pairs. A budget stop, missing source or partially masked terrain cannot establish absence. Results preserve intentional overlaps. Per-pair areas sum triangle fragments within each individual input box. Stacked sheets can cover the same point more than once. Shrink the box for precise localization. `include_contours=true` adds bounded samples of world polygons, while `highlight_seconds` in [0,10] draws up to 32 sampled contours in the current Editor for the requested time. Paging uses the returned `analysis_ref`.

Both confirmed and near fragments require the two front sides to point the same way within the angular tolerance. Opposite-facing sheets contribute no fragments, including with two-sided materials. The comparison applies the LOD0 asset build scale, placement transforms and the component’s raster cull mode, including explicit reverse culling and mirrored component transforms. Conventional ISM/HISM share the component cull mode across the batch. A mirrored instance of a Nanite-capable mesh has unresolved raster-path winding and reports incomplete coverage when it has a candidate partner.

Static geometry uses source LOD0 with actual placement matrices, including mirrored and nonuniform scale. A DynamicMesh component with a nearby candidate supplies a game-thread snapshot of its current local triangles and material IDs. Reusing a region analysis checks captured dynamic geometry even if its bounds stayed fixed. A separate postprocessed render mesh has incomplete source coverage. Landscape uses loaded, final composed mip-0 heights and available visibility allocations. Fully masked cells are omitted and transition cells carry incomplete coverage. LOD transitions, Nanite, spline deformation, arbitrary material masking, WPO, PDO, view occlusion and render pass behavior require rendered evidence.

`region_source_count` counts eligible placements, while `region_geometry_snapshot_count` counts available triangle sources. `region_source_status` distinguishes empty scope, pending work, available triangles and a scope with no triangles examined. Paged `coverage` rows identify component class and object, state, representation and any unsupported reason. The optional draft and StaticMesh reimport reports use the same neighborhood sources.

For a Level workspace, request `input.surface_overlap="exists"` or `"fragments"` in the pre-import `world.scene_context` query. `analysis.surface_overlap` contains the requested report alongside the ordinary context. Both share one native HJSON preparation, source checkpoint and proposed layout. Without the option, the context captures no extra source triangles. The independent `world.geometry_overlap` step retains its geometry projections and can also be called directly.

Additions contribute proposed bounds and removals contribute old bounds. Movement contributes separate boxes at both endpoints. `affected_placement_bounds_cm` contains those original bounds. `examined_regions_cm` includes the near-distance tolerance and optional margin, clipped to any requested `regions`. The report identifies `state="proposed"`, coverage and the source of the boxes. Construction scripts, unsupported native effects and the 128-box budget can leave coverage incomplete. Actor and component transforms propagate to the actual placed ISM/HISM matrices. The scene-editing profile exposes component transforms. A caller may import independently or explicitly bind to the selected context. Surface findings, incomplete coverage and auxiliary errors add no import condition.

### Context and prepared workspace analysis

`world.scene_context` and `world.geometry_overlap` are independent read-only Query
commands. Both accept the current loaded World's exact `targets` or `regions`
(`min_cm`/`max_cm`), or a `workspace_root` containing an edited `scene_editing` Level
workspace. The latter shares `TryPrepareLevelWorkspace` and
`FPreparedAuthoringImport` with Import: identity, native normalization, upsert,
membership removal, baseline/current rebase and conflicts have one owner. Missing
fields retain their existing import meaning. The proposal overlays additions and
updates and removes deletions in memory; it does not run arbitrary construction
scripts, mutate the live World or clone a map.

The returned `analysis_ref` owns that preparation and snapshot. Either command can
reuse it; only `offset`, `limit` (1–200, default 40) and `object_ref` may change.
Changing the source, scope or tolerance requires a new preparation. A context-only
snapshot can be upgraded to geometry without repeating import preparation.
After geometry computation ends, the snapshot retains materialized facts, surface
totals, coverage metadata and version bindings, and releases its raw mesh/BVH
references, including failed or cancelled computation. Paging and bound-apply
validation do not pin that consumed working set. The shared mesh-version cache
remains reusable and reclaimable; a genuinely over-budget live working set still
reports incomplete coverage rather than a clean result.
Current-scene queries require a scope rather than defaulting to a whole-map scan.
For current-world `world.geometry_overlap`, `geometry_scope` defaults to `all`.
The opt-in `main_pass_eligible` scope uses the same editor primitive eligibility
as viewport geometry capture: registered, native `Component::IsVisible()`, owner
not `IsHiddenEd()`, and `bRenderInMainPass` (not the renderer's full show-flag test).
It filters before triangle capture, without adding a camera/frustum restriction.
It is not available with `workspace_root`; proposed analysis and bound Apply keep
their complete default metadata binding. Targets still add their bounds to the
neighborhood; targets and explicit regions are not an intersection filter.
The resulting ref retains this scope. Its context projection includes only actual
geometry consumers. Unsupported eligible primitives remain minimal, capture-time
coverage omissions, rather than live metadata promises; their changing bounds do
not invalidate the known geometry subset. Changes to consumed geometry, render
qualification or relevant qualified membership still invalidate that ref.
`geometry_candidate_count`, `scope_filtered_count` and `scope_uncovered_count`
distinguish providers, filtered rows and uncovered eligible geometry. Inspect paged
`coverage` and the existing representation limits; this scope does not certify
rendered exposure or a clean World, and does not change the default general query.
Old and new bounds remain separate regions for moves and replacements. The local
index includes components and individual ISM/HISM instances without collision
filtering; large Actors do not collapse to a single Actor bound. Attachments carry
predictable native relative transforms to affected children. Unknown construction,
socket/actor attachment effects and unsupported component geometry are explicit.
Actual WorldSettings/topology edits and unbounded native construction effects mark
`affected_scope_unknown`; an empty predictable region is not a clean scene result.
Their binding conservatively checks loaded-world membership, and cannot certify
uncaptured mutable geometry. Post-apply verification retains an explicit actual
scope review for these edits.
World Partition queries cover loaded cells and report that limit.

Geometry uses immutable StaticMesh source LOD0 or DynamicMesh vertex/triangle
snapshots, shared local BVHs and transformed surface comparisons. StaticMesh source
geometry is not final render LOD, Nanite, animation, WPO or material depth output.
Editor visualization components and native `UDebugDrawComponent` helpers are
excluded explicitly: their debug-container bounds are not scene surfaces. This is
not a blanket exclusion of Editor-only content. Other primitive types remain
listed with an unsupported reason. Broad-phase bounds
select candidates, not verdicts. The kernel canonicalizes exactly coincident
vertices across UV/normal seams and joins adjacent coplanar triangles into complete
surfaces. It reports same-facing `coplanar_overlap`/`duplicate_surface`,
`near_coplanar_overlap`, `surface_crossing`, `touching`, closed-solid island
containment and asset-internal duplicate/intersection facts. Normal shared edges
are not internal defects. Open/nonmanifold/inconsistently oriented/self-intersecting
geometry cannot certify solid containment. Contact/embedded geometry is not
automatically an error; collision profiles and object names do not authorize it.

Area facts include `area_cm2`, each related whole `surface_a_cm2`/`surface_b_cm2`,
and the two fractions. `surface_totals` union coverage on each whole surface across
objects, avoiding repeated area counting. Near-coplanar facts include projection
area and signed plane distance. Line/point facts and containment do not invent
volume percentages. Ratios neither rank design severity nor prove rendered
Z-fighting. Negative/nonuniform transforms are evaluated in world space.

The default result includes compact counts, paged object/fact rows, representation
and coverage, and capture/compute timings. Object rows retain exact identities,
ownership, mesh, effective matrix and bounds. A single merged mesh remains one
component in context; its bound is not a semantic decomposition into local walls
or floors. Geometry facts associate that component with specific surface IDs and
witness positions. `object_ref` retrieves one object's
metadata or facts; full HJSON/property descriptions remain at the existing
content-graph/workspace entrance. Counts and paging flags also apply to surface
totals and coverage. Unsupported, budget-limited, cancelled or stale results are
never equivalent to zero overlaps or a design pass.

Capture is game-thread-only; triangle mathematics runs on one background worker.
A reusable component/instance index is refreshed from a lightweight live inventory
to catch manual changes that bypass UObject notifications. Formal import
preparation and this inventory still have scene-size costs. Geometry/BVH caches
are shared by asset incarnation/revision; unchanged local pair results are reused.
Relevant mutable meshes also bind an actual vertex/topology digest. A newer edit
of the same workspace cancels an older analysis. Resource bounds currently retain
at most 8 snapshots, 64 geometry cache entries, an estimated 128 MiB geometry
allocation, 16 MiB pair results, 500,000 captured vertices per preparation,
100,000 inventory entries, 20,000 scoped entries and 20,000 facts. Limits produce
explicit failure/coverage information; they do not silently truncate a clean
result. Cold assets, many instances, broad edits and shared-asset changes can
still be costly. These bounds are resource protection, not a global import gate.

An optional top-level `analysis_ref` on semantic Level Import validates the edited
workspace, canonical prepared native changes, relevant live objects/assets and
neighborhood membership before mutation. Supported structure edits use the formal
hierarchy/collection path. Unsupported raw manifest edit kinds are rejected by
formal preparation before mutation, not enabled by analysis. Persistent import
independently reads the saved World, using the isolated-package scope below where
eligible and the existing World reload otherwise; a related snapshot survives an
unrelated reload only after exact identities, measured state, asset dependencies
and neighborhood membership have been rechecked. The package name alone is not
proof that geometry is unchanged.
It does not alter ordinary Import defaults. Native application/save/readback keep
their existing success and recovery contracts. A bound import adds `scene_analysis`
after successful readback: predicted source geometry/placement either matches or
identifies concrete objects requiring current-state reanalysis. It does not claim
to have executed previously unknown behavior in the read-only preview. The old
reference can page this applied verification as a historical snapshot, and cannot
be replayed as a new mutation authorization. Recover interrupted operations using
their existing identity instead of resubmitting mutations.

## Stage ownership, retirement and restoration

Level blockout, art blockout and final-scene instances use the same Level
workspace. Organize scene-content instances under one World Outliner root, then
the three stage folders: `SceneContent/<stage>/<optional nested folders>`.
Every scene-content Actor belongs beneath a stage; region/function/part nesting
is flexible. Tags are additional query aids, not a substitute for this folder
ownership. Keep independently replaceable parts as independent Actors. Shared
gameplay has its own group inside the owning stage, not a parallel root-level
escape from stage classification. When carried forward, retain the existing
instance and references, record its original ownership and change `folder_path`
to the receiving stage before retiring the old stage. There is no need to
duplicate a reusable Content Browser mesh/material asset for each stage.
Folders and tags do not implement visibility, deactivation or loading.

Stage retirement is an edit of the affected instances, not a new command or a
deletion request. Keep their captured Actor/component collection rows and
identities. Temporary display isolation and persistent static retirement differ:

| Native field | Meaning for an applicable component/Actor |
| --- | --- |
| Actor `bHidden` | Hidden in game; not an Editor-folder visibility toggle or a collision/behavior switch |
| Component `bVisible`, `bHiddenInGame` | Rendering visibility and game-hidden state; edit every relevant component, not only a parent |
| Primitive `CastShadow` | Shadow contribution; hiding alone may retain a hidden shadow |
| Primitive `bGenerateOverlapEvents` | Overlap-event participation; does not itself remove blocking collision |
| StaticMeshComponent `bUseDefaultCollision` | Whether the mesh asset supplies collision; explicitly set false when instance collision must override it |
| Primitive `BodyInstance` | Native collision profile, enabled state, object type and channel responses |

For an ordinary static blockout mesh retained off-stage, use the exported fields:
`bHidden=true`, `bVisible=false`, `bHiddenInGame=true`, `CastShadow=false`,
`bGenerateOverlapEvents=false`; select the project's native no-collision profile
and `BodyInstance.CollisionEnabled=NoCollision`. For StaticMeshComponent also set
`bUseDefaultCollision=false` in the same import. With it left true, UE can keep
using the mesh asset's collision even when the authored profile name reads
`NoCollision`. Changing shared mesh collision is not a substitute for this
instance edit. Do not insert fields into component classes that do not expose them.

Collision/overlap/default-collision settings require `llm_authoring`; they are not
in the optional `scene_editing` projection. Preserve the current property type
definitions and unrelated values. Native profile normalization can change
`ObjectType` and `CollisionResponses` alongside `CollisionEnabled` and
`CollisionProfileName`. Record the original collision configuration, including
the default-collision flag, before retirement and consume normalized readback.
Import success can carry warnings: a relevant `readback_mismatch` is not evidence
that the requested retirement succeeded. The SDK recipe is in
[CMD T26](../../../../UeAgentInterfaceCMD/docs/active/t26_level_world_domain.md#stage-management-with-existing-hjson).

Restore recorded values into a current/refreshed workspace for the same objects;
do not import an old complete workspace as a restore operation. Restore fields
changed directly or by native normalization, preserving unrelated later edits.
Do not reset all instances to visible or `QueryAndPhysics`: the original states
can differ. Handle the current replacement instances in the same intended scope
so restoration does not leave both stages active. Removing and recreating an
Actor creates a new identity and belongs to the replacement contract below.

These fields do not suspend arbitrary Blueprint logic, Tick, timers, AI, audio,
Niagara or other lifecycle behavior. `bStartWithTickEnabled` and `bAutoActivate`
are initialization settings, not proof of current deactivation. Use the behavior's
existing owner and supported lifecycle; report any still-active content rather
than claiming a universal dormant state. Old lights, navigation contributions,
baked lighting and other derived data need their own applicable handling; the
static-mesh recipe alone does not prove they have been removed.

Retained instances still load and may retain assets in memory or cooking. Existing
sublevel/Data Layer loading can be used where the map already has suitable
ownership; Editor session visibility/loading, persistent initial configuration
and runtime activation remain separate contracts. Stage classification alone
does not require conversion to World Partition or new streaming infrastructure.

## Replacement through the existing workspace

For the same Actor and the same StaticMeshComponent, edit only the exported
`StaticMesh` and/or `OverrideMaterials` property values. This keeps the existing
Actor/Component target; it does not edit the shared mesh/material asset or replace
the Actor class. Existing references still address those same objects; neither
recreating an Actor with the same label nor creating a similarly named component
provides that guarantee. Preserve the property `type` and `definition`. Material overrides
are indexed by the replacement mesh's slots, not by the old mesh's slot names;
mesh-local bounds, pivot and collision may change even when Actor placement and
identity do not. Use the actual replacement asset and the current component
`BodyInstance` when those differences matter. Blueprint construction logic may
also own a value or reconstruct components; an instance override is not a substitute
for changing that owner or proof of reconstructed component identity. A cleared
override slot uses the replacement mesh's material; retaining an old slot-indexed
array does not establish the intended material mapping.

For one-to-many or many-to-many Actor replacement, add the selected new keyed
Actor rows. For permanent removal, remove only the replaced Actor keys from the **same captured**
`actors` map. The semantic collection diff converts a missing captured key to
remove and a new key to create; no authored `operation` or machine identifier is
needed. Retain all unrelated rows. The component membership map uses the same
captured-key removal rule; `level_world.streaming_levels` has a different omission
contract. For recoverable old-stage content retain the rows and apply
[stage retirement](#stage-ownership-retirement-and-restoration). Deleting an
exported file or Component directory does not remove its object.

New and removed Actors enter the shared import transaction. Do not also edit the
state/properties of an Actor being removed. Replacement Actors have new identities;
references and independent gameplay ownership do not automatically transfer from
an old Actor to a new one. Assign each needed relationship to the part that now
owns its responsibility; a scalar Actor reference cannot become a reference to
several Actors. Preserve independently needed gameplay/interaction owners instead
of copying behavior onto every visual part or creating a scene-container Blueprint.

When new component properties or exact native references are needed, create the
new Actors first, consume the same workspace's refresh and obtain their actual
`object_ref` values. Then configure parts, explicitly rebind known supported
references and retire the old presentation. Reflected Actor-reference changes
on surviving components can share an import with old-Actor removal once the new
targets exist. Other binding owners may require their own sequence; the Level
transaction does not make separate asset imports atomic. Do not present the
intermediate overlap as the completed replacement. Transaction support alone
does not establish visual, collision or gameplay correctness.

### Reference scope and preservation

Use the full `llm_authoring` workspace when finding/editing ordinary reflected
references; `scene_editing` deliberately omits most such fields. Within the
selected map's exported objects, locate exact old Actor/component references and
the actual referring fields, including nested arrays/structs. Read known owners
with the `properties` section of `content_graph.compound`. Edit the typed property value, not dependency
reports, definitions, machine metadata or a text-wide replacement of names.
Returned native object paths, captured Actor keys and generated workspace aliases
are different identities; consume the refreshed mapping after membership changes.

`asset.relations` reports on-disk Asset Registry dependencies, not live Actor-field
referencers. Level the `relations` section of `content_graph.compound` currently emits Actor membership and
component ownership; it does not derive reference edges from arbitrary reflected
properties. `reference.origin.resolve` resolves origin, not incoming references.
Searching one full Level workspace therefore covers only its exported objects
and values, not all other maps, graph nodes, Sequence bindings, construction logic,
runtime state or name-based gameplay lookups. Inspect affected known owners using
their existing domain entry; report uncovered consumers without claiming a global
reference scan. Native deletion is not a generic reference-remapping service.

In Level item queries, attached Actors return their native parent's exact path
as `attachment.parent_object_ref`. The default compact CLI view can therefore
omit generated ownership IDs while retaining the actual parent relationship.
Keep existing attachment state when only changing a mesh. Actor attachment uses
the exported `parent_managed_id`, not the hierarchy key or native `object_ref`.
For a new parent, query that Actor through the `items` section of `content_graph.compound` with
`fields: ["name", "managed_id"]` and copy its non-empty `managed_id` into the
child's existing attachment field. This is a read-only lookup of the Actor's
existing managed ownership, not permission to assign or change its identity.
Actors without managed ownership return an empty string and cannot serve as a
new parent through this contract; do not invent an identifier or substitute a
path. An empty `parent_managed_id` on the child keeps its existing detach meaning.
Old workspaces and already exported parent identifiers remain valid. Ordinary
reflected `object_ref` rebinding uses its separate relation contract.

The SDK examples and scoped property queries are in
[CMD T26](../../../../UeAgentInterfaceCMD/docs/active/t26_level_world_domain.md#component-properties-and-same-actor-replacement).

## Apply and native state

When a class-based draft creates an Actor, the scratch world instantiates the
class defaults once. The live spawn takes the prepared world transform. The
class root scale, rotation and translation therefore contribute once, including
when the draft omits the transform. An explicit transform patch replaces its
selected components. Duplicating an existing Actor for preparation preserves
its resolved world transform. The readback comparison uses that same baseline.

During a batched Actor creation, a component keyed by the name of a component
created by the class reuses that component when the classes match. Preflight
and application share this rule. The prepared Actor includes its placement
before a later edit reads its native root component. Changing just a root
property therefore preserves the Actor transform in the expected readback.
Child components keep their parent-relative transforms. Name conflicts remain errors for explicit
component additions on an existing Actor. Both paths translate the exported
`state.attachment.parent` reference before native attachment processing.

An editable struct in a compact Level draft keeps its exported member layout
under `value`. Edit the members in place, keeping the other members and any
required override flags. The shared importer accepts the compact form recursively
and retains the explicit codec form for existing documents. When a failure can
be traced to one edited property, its draft address includes the matching
member names present in the document. A full draft may expose properties that
are outside the optional scene-editing profile.

Level provider mechanics remain domain-owned; common HJSON source resolution,
transactions, persistence and readback are shared. Generated Level units carry a typed
source resolver for their original semantic Actor rows, so candidate errors report the
actual HJSON file and field location instead of the intermediate inline bundle.

The default `export_mode="committed"` and automatic import refresh publish the
workspace's accumulated successful HJSON commits and their actual native side
effects. Independent UE edits remain for explicit `incremental` or `full` export.
The common durable journal and publisher bind the consumption watermark to the
successful complete workspace publication; generated writeback is not a second
authored edit. Empty workspaces still initialize fully. See the common
[export contract](../hjson-authoring/07_ImplementationConsistency.md#current-entry-points).
For an existing valid directory workspace, typed empty intent stops before native
capture and execution-model preparation. A pending successful commit is consumed
by export; this no-op import does not advance its watermark. Current namespace,
source bytes and required schema/reference checks still run.

Supported ordinary component property edits select the addressed stable component
and lightweight Actor identity/state prerequisites before building requests. Both
native observations include that component's exported fields and actual collision
side effects, without reading every sibling component. Metadata transforms include
their attachment closure. Actor-wide edits and registered Blueprint component
property notifications that rerun construction include the complete affected Actor.
Known direct references and attachment relations expand that declared closure.
The same preflight Before observation is used for attributable readback after save
and reopen; actual values, rather than requested values, advance the baseline.
Component membership and attachment transforms use the semantic delta of these
scoped observations. The scalar property projection requires component property
input and actual changes represented by numeric or Boolean literals on both sides.

Component membership/reparent and supported Actor keyed create/remove operations
use current complete membership of their affected owners plus actual added/removed
unit evidence. Shared committed composition overlays those differences on the full
accepted baseline, including stable ordering and derived dependency paths. An empty
observation subset preserves an already accepted ordering binding with zero observed
members; it does not claim that unobserved workspace members disappeared. Deletion
includes known direct reference owners and publishes their actual native clearing.
These are attribution boundaries, not claims about arbitrary global notification
receivers: unrelated outside effects remain for explicit incremental/full export.
World/WorldSettings, partitioned Worlds, unsupported native classes, unresolved
collection identity and unclosed membership/attachment changes retain
their named broader path. Optional cache/projection failure does not select that
native business scope.

The inactive authoring scratch world initializes a native scene so reflected editor
property callbacks can inspect lighting/atmosphere state during preflight. It remains
outside engine world contexts, with audio, physics simulation, navigation, AI and FX
disabled. The same scratch owner releases the world after preparation/readback; native
property notifications are not skipped to work around missing preview context.
Native preview still needs an isolated owner context. Component updates keep
their lifecycle image/checkpoint as well as shared prepared-property OriginalValue
rollback and explicit original scene state. The lifecycle image is not counted as
additional business capture or exported changes to sibling components.

Persistent readback keeps the same semantic verifier. Besides the existing native
Light/PostProcess property case, a closed single-Level, non-streaming, non-partitioned
Engine-native scene can map StaticMesh/Light state and supported component properties
to an independently loaded saved package. This includes external mesh/material
references, CPD and collision state; current references and collision side effects
are still observed. The mapped property accessor is rebuilt for the loaded object.
Actor world transforms are derived from the persisted relative hierarchy without
running construction or substituting requested values. Unknown/Blueprint classes,
structure edits, multiple packages, unknown reference closures and mixed complex
PostProcess Settings keep the existing full reload path. This is internal selection,
with no import option or change to the default profile or persistence guarantees.
For the existing Intensity/AttenuationRadius case, companion ComponentState reads
on an unattached known Engine-native Light with a closed native component set use
the same isolated reader. Unrelated Blueprint actors do not turn this into a whole
World reload. Other fields, attachments and unknown affected owners retain the
existing broader eligibility checks and full fallback.

Semantic directory preparation also checks aggregate Actor updates against the
actual current capture at the Level native-input boundary. For an unattached native
StaticMeshActor with matching complete target selectors and no other Actor state or
property edit, strictly equal converted native inputs do not schedule an Actor
mutation. This accepts different decimal spellings of the same native double
without changing the common exact-decimal comparator or adding a tolerance.
Unknown classes, attachment, identity conflicts or conversion failures keep the
existing path; explicit native bundle behavior is unchanged.

During a native incremental capture, each request's actual owner is resolved once
for that capture. Strict snapshot overlay reports the indices whose observations
changed, so owner-closure expansion does not copy or scan every old observation
again. Current field/schema/value/reference checks and the forced semantic probes
remain; these local lookup results do not replace discovery of external edits.
For a matching snapshot membership token, a bounded weak-membership/int32 position
table can locate the prior entry without rebuilding a string-key map. Every current
request still checks its complete semantic and target identity at that position;
a mismatch uses the original exact lookup, and missing or duplicate entries reject
the candidate. Current owners, schema, values and references are still observed.
The table is replaced only after a successful capture, holds no UObject or snapshot
strong reference, and is cleared with the capture candidate on Stop/PreExit.
The successful observation candidate can transfer directly into the pending apply
candidate only when World identity/path, profile, facts and the complete sealed
snapshot storage match. This avoids rebuilding the same owner/schema indices from
the same BeforeCapture; otherwise the original preparation runs. Snapshot storage
uses copy-on-write for overlay/native-value release. The public snapshot separates
immutable authoring entries from bounded current native bindings; Level reads both
explicitly, while compatibility entry readers still return the current combined
entry. Replacing a binding releases the obsolete native storage and does not retain
an ancestor snapshot or an additional generation of whole probes.
When the current capture proves the complete safe Engine-native root/field/schema
subset, its unique indices feed candidate sealing directly. Unknown owners remain
in the complete snapshot and are fully probed, but do not invalidate an independently
proved native subset. After canonical consumers finish, each unique safe root and
field is checked again; incomplete membership or changed declarations use the
original index builder for the affected scope. Temporary weak
root/field indices are then cleared. With no changed owner, probe selection consumes
the ordered indices collected by actual observation and skips an empty closure pass;
real owner changes still expand the full closure. The public baseline-aware reader
may reuse a proven empty owned-array or builtin scalar authoring payload before encoding, while Level
continues to discover all current requests and observe current values and references.
This transfer does not restrict side effects to the edited IDs: collision profile
changes still observe enabled/type/response changes and any resulting definition
or unit membership changes. Unknown callbacks, Blueprint construction and incomplete
impact proofs retain the broader capture path.
Semantic-fact reuse compares the exact exported string spelling, including Actor
labels, selectors, context and tags. Native FName identity remains unchanged; it
cannot by itself prove that two exported text values have identical case.

Actor transforms and their component properties can be edited in one import.
Dependencies resolve the actual owning Actor even when the Actor and Component
use different exported selectors; the component snapshot follows its owner edit.
Actor/world and component/parent-relative transform snapshots declare their nested
spatial types to the common semantic comparator. Verification and saved/restored
readback accept native spatial roundoff and equivalent rotations; other fields and
collection identities retain their original equality rules. Authoring values do
not need manual rounding or readback-value substitution.

The same Level workspace exposes editable native `AWorldSettings` properties in
the World target's `properties.hjson`, grouped by native categories. Use the exported names, categories and typed values; UE's
GameMode Override is the native `DefaultGameMode` class property. World settings
use the existing recursive property codec, reflection apply, package transaction
and persistent readback. Unedited fields remain unchanged; no dormant typed World
mutation or separate WorldSettings workspace is required.

The World target also exposes `General.level_world.value`. Its
`streaming_levels` object is keyed by existing non-partitioned map package paths.
Each row declares `streaming_class`, `editor_visible`, and `transform` (world
translation in centimeters, rotation in pitch/yaw/roll degrees, scale). New rows
default to `LevelStreamingDynamic`, visible in the Editor, with an identity
transform. Dynamic subclasses additionally expose native `initially_loaded` and
`initially_visible`; omitted settings retain the current value or native class
default. Existing relation classes cannot be changed in place. Set a row to
`null` to unlink that map; omitting a row or writing an empty object is not a
deletion request. Unlinking retains the sub-map asset and its contents.

`streaming_volumes` is the ordered list of native LevelStreamingVolume Actor
paths in the current World's persistent map. Place volumes using the native
Place Actors candidate before referencing their paths. Omitting this field
retains its existing associations. An empty list clears them. The Level edit
updates `ULevelStreaming::EditorStreamingVolumes` and triggers the native
editor property-change handler to refresh reverse references. Volume usage and
preview/disable flags belong to the volume Actor's native reflected properties.

Actor hierarchy items expose `level`, their owning map package. Set it to the
persistent map or an associated loaded sub-map to move an Actor using UE's native
move operation, preserving its world transform. Native moves may replace the
Actor and its GUID; consume the refreshed workspace afterward. Source and target
map packages participate in the same save/rollback scope. Loaded hidden sub-map
Actors and Components remain editable. Sub-map saves remove and restore the
Editor streaming transform using native Level utilities, so repeated saves and
unlink/relink do not bake that offset into local map coordinates.

Editor visibility is separate from runtime initial flags. UE keeps associated
legacy sub-maps loaded in the Editor; this interface does not promise an unloaded
Editor sub-map while retaining its association. `world.streaming_levels` reports
actual loaded/visible state, Editor visibility, runtime requested flags, and
Dynamic initial flags separately. No PIE behavior is implied by Editor readback.

This query also returns the actual streaming class and bound volume Actors with
usage and flags. Optional `volume_points_cm` are world-coordinate objects with
three numeric `components`. Their `contains_points` results come directly from
`AVolume::EncompassesPoint` on each bound brush; null indicates unavailable
collision distance. These checks do not create a player or advance World time.
A runtime-instance read requires the resolved live game World; the query
rejects an Editor fallback as `streaming_runtime_world_unavailable`.

Ordinary maps become World Partition maps through the native conversion lifecycle
`policy:world-build:partition-convert/v1`, not a Level property update. It writes
`<source>_WP` with `ConversionSuffix` and preserves the source. A blank partitioned
map can instead be created by the existing WorldContext create policy. The conversion
wrapper uses the native UE converter and limits output ownership; see CMD T59 for
preconditions, destination collisions and unsupported custom conversion configuration.

For an existing World Partition map, `level_world.world_partition.streaming_enabled`
uses the native streaming setter. Other WP settings, including the default HLOD
Layer, use their existing reflected WorldPartition properties. Actor spatial
loading, RuntimeGrid and HLOD Layer use the Actor's exported native properties.
Partitioned Actors retain their persistent map ownership. Workspace export loads
and retains WP Actor descriptors for capture, including currently unloaded Actors.
HLOD Layer assets use the Reflection workspace; native HLOD generation and Editor
region-loader lifecycles use the public policies described in CMD T59. The opt-in
`world.partition.include_actor_descriptors` query reports unloaded Actor identity,
external package, membership and loading status without loading Actors for capture.
DataLayerAsset create/update uses the Reflection profile and `uai.world_data_layer.edit/1`.
`level_world.data_layers` is keyed by the existing asset's exact object path; each row
configures `initially_visible` and, for Runtime layers, `initial_runtime_state`.
Missing instances are created by the native Data Layer Editor subsystem. Omissions
preserve state; instance deletion, hierarchy and private/external layers are not
supported by this field. Actor membership uses the exported `DataLayers.DataLayerAssets`
property. The `data-layer-editor-state` session temporarily changes Editor loaded/visible
flags and restores them on close; it does not change initial/runtime state or user
loading preferences. Configuring
these properties alone does not establish generated HLOD content or runtime streaming.
Generated HLOD components remain inspectable, but their native Editor-managed
`bVisible` flag is excluded from persistent authoring and readback comparison.
Ordinary component visibility remains editable. Data Layer Actor preview preserves
reflected intent without scratch native notifications when layer membership is
involved; actual Actor notifications and durable reloaded verification still run.

For PrimitiveComponent `BodyInstance`, selecting a named collision profile uses
UE's native profile values for unedited ObjectType, CollisionEnabled and response
channels. Explicit changes are compared with the exported baseline: values that
agree with the chosen profile keep that profile, while conflicting custom values
use native custom-collision semantics. Level and Blueprint component templates
share this normalization through the common reflected-property operation owner,
using the actual instance/template baseline and an isolated preview. The complete
normalized struct remains available for readback diagnostics, whose consistency
differences are warnings. An unchanged exported response array is context, not a
request to restore old channels after selecting a profile. When the response array
itself changes, all explicitly retained entries are applied, including values equal
to the old baseline; omitted entries retain the selected profile's defaults.

After all Actor/Component input updates, Level imports publish the final bounds of
new or resized NavMeshBoundsVolume actors, process the world's pending native
navigation updates, and finish submitted generation work on registered navigation
data before capturing the save inventory. Automatically created navigation actors
and their completed updates are saved together, so reload does not recreate their
identity or require regeneration of an intermediate navigation state. Unchanged
bounds are not resubmitted for unrelated edits. The import retains the configured
navigation update policy and does not force a full navigation rebuild. This boundary
applies to directory and inline imports, including caller-controlled map saves.

Level Actor items also expose read-only `geometry_components` for attached
InstancedStaticMesh and SplineMesh components, including generated transient
components that are intentionally absent from editable workspace items. ISM
`instances` contain world translation, rotation (pitch/yaw/roll in degrees),
scale and instance index. SplineMesh `start/end` and tangents use world space
and centimeters; `world_transform` records the component transform.
`offsets` are separately tagged `spline_cross_section` and are not included
in the reported centerline endpoints. These observations are not authoring
properties and must not be copied into Level workspace structures.

Spline Component `SplineCurves` uses the shared `type: spline` property codec,
for both Blueprint component templates and Level instances. Its value contains
`schema: "uai.spline.points/1"` and a `points` array. Each point declares an
increasing `input_key`, `type`, local-space `position: [x,y,z]`, quaternion
`rotation: [x,y,z,w]`, and `scale: [x,y,z]`. Positions use centimeters.
Supported point types are `Linear`, `Constant`, `Curve`, `CurveClamped`, and
`CurveCustomTangent`; the last also declares local `arrive_tangent` and
`leave_tangent` vectors. Edit the exported property rather than introducing a
Level-specific spline structure. The common apply owner synchronizes native
spline state, marks points edited and rebuilds derived curves; rollback restores
the previous points and edited flag. Reparameterization tables and automatic
tangents are derived, not authoring input. Native closed-loop properties remain
separate from this points value.

Embedded RuntimeFloatCurve properties inside component structs use the shared
curve value contract. Follow their references in `definitions.hjson` for legal
interpolation, tangent and weight options and the key template; equal contracts
are defined once. Edit the curve under `channels.value`, preserving its declared
shape. The same definition exposes `value_templates.embedded` and
`value_templates.asset_reference` in either state. To switch forms, replace the
whole curve value with the chosen template, then supply its keys or a nonempty
`asset_reference.asset_path` pointing to a CurveFloat asset. Assigning a reference
preserves the inactive embedded curve and does not edit the referenced asset;
applying an embedded value clears the external reference after validation.
Coordinates use the native property's meaning: AudioComponent air-absorption
curves map normalized distance to frequency, so their coordinate is not seconds.
Native edit conditions still apply, including `bOverrideAttenuation` for
`AttenuationOverrides`.

Existing non-World-Partition map updates perform final readback within the shared
durable transaction. When editing the active map with unsaved changes, a rejected
update restores the prior in-memory state and the original disk file separately.
This lifecycle coverage does not extend to map creation or World Partition maps.

Native construction-script component replacement is resolved through the current
World/Actor/component identity for actual readback. Such component updates use
the existing persistent memory checkpoint for failure recovery rather than
writing rollback values through a replaced component's stale addresses.
Multiple property edits on one existing construction-script component are copied
before one whole-object native notification. Readback then resolves the current
component, so reconstruction cannot leave later edits on a retired instance.

For edited actors owning editor PCG components, the Level provider compile phase
settles native input refresh before staging the map. PCG's refresh, generation
and cleanup queues must all finish; map reload is not a substitute for refresh.
PCG-managed generated components and its non-user-managed World service Actor
are not editable authoring source. Generated meshes remain observable through
the Actor's read-only geometry projection.
The persistent path ends its own Undo recording before compile because native
PCG execution pauses while an editor transaction is recording. This includes
Level drafts that supply a published-package observer without a final readback
callback. Workspace rollback and package publication remain independent of the
Undo recording. The import log records the transaction state and elapsed time
under `operation_end_recording` and `pcg_refresh`.
The Level draft path also settled an editor graph with default asynchronous
spawner settings and a built-in engine mesh. This does not establish completion for
arbitrary graphs waiting on unrelated editor callbacks or nonresident assets.

Use `client.content_graph.diagnostics(...)` for explicit read-only diagnostics;
`ueagentinterfacecmd` exposes the same command-search, exact-detail and execution surface.
T13 remains the shared recursive initialization owner: do not use or invent `level_apply_folder`
or another Level-specific HJSON ingress.
