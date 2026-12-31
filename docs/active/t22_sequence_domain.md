# T22 Sequence HJSON domain

Use a folder candidate to open a Level Sequence creation draft, or open a saved Sequence by package. Edit time range, bindings, tracks, sections and keys in the business files and save with `asset.apply`. Native track eligibility on a bound property or Widget Animation is available from `timeline.track_candidates`. For a new Level Sequence, first apply its scene bindings and reopen it. Then submit `animation.hjson` with any new AnimSequence creation drafts. An unresolved new sequence now reports `animation_sequence_unavailable` on the animation field. Keep the animation draft while establishing the binding.

## Authoring native bone motion on a skeletal binding

A Level Sequence can drive a bound skeletal mesh from a separate `SkeletonDefinition` asset without a Control Rig track. The definition holds joint coordinates and calibration. The Sequence holds editable targets, timing, contacts and follow settings. The generated AnimSequence holds local bone tracks and plays through UE's normal animation system.

**Normal authoring uses motion curves and an independent collision review.** Choose the actual mesh and definition, author each bone's position, rotation or scale over its own active spans, and specify only intentional contact locks. A missing scene requires no calibration of masses, motors or contact materials. A physical asset on a skeletal mesh does not select dynamic playback.

Use the output's `motion_solver` field to distinguish the following paths. A draft capture exposes it in the binding's `bone_preview_coverage`. A published output exposes it in `readback[].result.motion[]`.

| Value | Meaning |
| --- | --- |
| `formula` | Evaluate independent parent-local transforms, predict calibrated passive motion and fit position and orientation curves through joint-limited IK. Fixed marker locks can use the same fit. Surface contacts, impacts and external drives use the general tracker. No scene integration, gravity, friction or automatic separation. |
| `surface_relations` | The requested surface relationships support a kinematic pose and motion solution. Inspect the actual relationship coverage. |
| `archived_physics` | Legacy requests that explicitly select a scene (even an empty `physics_scene`), avoidance, effort, drive groups or physical-only intents, or require a dynamic relation response. This choice can affect the full batch. Dedicated physics inspection is separate. |

Preserve an existing take before changing its representation. Create an ordinary draft from its transform goals, motion spans, contacts and desired prop tracks. Leave physical-only requests in the archived copy. A `base.source` of `sequence` provides the incoming pose. Use `keep_native` only where later values must be prescribed. An omitted base starts at the reference pose.

### Passive motion inside an IK chain

In formula motion a position goal can leave several bends available. The solver retains the passive joint prediction inside the constrained IK step and fits a time guide to internal rotations, including position-only chains. At an active joint limit, the next prediction can keep velocity along the boundary. Ordinary fixed markers allow a free preference sweep. The emitting pass aligns the guide with the authored channels, estimates a pose with the marker and active goals together, then restores the original hard rows and measures the actual constraints. No estimate replaces acceptance. Surface contacts, release impulses and external dependencies do not use this independent preference sweep.

On a non-looping take, a declared three-point `support_chain` with a driven endpoint can also provide evidence of a sustained rest after an approach. The solver softly resists drift of the undriven pivot across the measured bend plane. This uses existing task variables only. It does not infer the floor, attach the pivot to a surface, or write a new target. Use an explicit contact when the point must stay fixed. Check the approach as well as the hold on the reopened animation.

### Definition and binding

Sequence export and bone authoring resolve a new binding's name from the same native object ID. In UE 5.7 and later the name belongs to the possessable or spawnable. The track container can have an empty legacy name even when the actor resolves. A saved bone alias keeps its existing ID mapping. For ambiguous names, use the exported animation binding that identifies the intended actor or component.

For a complete reference in one query, use `asset.find` with `source="ue"`, `want="rules"`, `text="frames"` and `select={"mesh": mesh_object_path}` at the definition's `skeleton-definition.hjson` address with `key=["bones"]`. The `rule.frames` map is keyed by native bone name. Read `parent` and `in_mesh` before using `reference_component` or `reference_local`. The component transforms are composed in parent order using the selected reference. Use each bone's rules for calibration details. Bounds come from the selected mesh. The optional `select.component` takes a real actor or mesh component reference and returns the matching `component` and `component_to_world`. `reference_coordinates` gives values on the open axes of the calibrated joint. Read them with `joint_basis_xyzw` and `zero_local`. They are distinct from positions in the reference component frame.

Optional `select.surface={bones:["A","B"],toward:[0,0,-1]}` on the frames query returns `rule.surface` instead of a full pose table. For each named bone this selects the LOD0 vertex with greatest projection along the component direction among vertices dominated by that bone. Tied skin weights can belong to both bones. The lookup uses the chosen reference pose and normalized linear blend skinning. The result gives the render vertex, its reference component position in cm, the equivalent rigid local offset and the bone-local weighted anchors for measuring that material point after baking. A bone without a dominated vertex has no entry. A directional extreme need not be the desired contact patch. Changes in orientation or local skinning can move support elsewhere.

Choose `output.sample_rate` for a new animation independently of the Sequence display rate. The clip range includes both endpoints. Formula loops carry the opening velocity backwards at each sample's actual distance from the closing endpoint. A quintic blend limits the fit to at most six sample intervals and half a clip. The same linear prediction includes net root travel. Joint limits and hard constraints still apply. Inspect the last several samples of each driven chain as well as the endpoint velocities. The applied motion row reports `solve_ms` and `iterations` from the clip, separately from package setup, apply and readback time. A direct path can require zero iterations.

Create a definition with the folder's `SkeletonDefinition` candidate. Set `create.inputs.skeleton` to the real USkeleton and optionally set `target_mesh` to the mesh used for calibration. Open `skeleton-definition.hjson`. The entries under `bones` use native bone names. At a bone's address, `rules` gives its components, axes and units, and `relations` identifies its real parent, children and dependent rules. Editing a definition changes this editor asset. The native skeleton's separate bone-table operation retains its own purpose.

Start from the skeleton or mesh reference pose. A bone's `zero_pose` is relative to its parent. `joint_basis` uses that zero pose's local axes. Select `hinge` for a measured single axis, `ball` for twist and two swing coordinates, or `orientation` for a whole quaternion. Open translation and scale axes explicitly. Calibrated bounds, derived components and coupled regions belong to the definition. A named target mesh restricts the definition to that mesh. Check the actual mesh and its retargeted pose when choosing movable components. Missing calibration leaves the affected measurement unknown.

<details>
<summary>Archived physical definitions, scene and force intents</summary>

The settings in this section apply to explicit dynamics requests. Skip them for formula motion.

Use one `animation.hjson` for every interacting binding on this Level Sequence. Each rig owns its definition, independent target intervals and native output under `bone_animation.<alias>`. Supply the physical scene once beside `bone_animation`. The SDK and the draft use the same Sequence binding aliases. Keep the spelling and case returned by the search.

**Calibrate once in `skeleton-definition.hjson`.** Cover the entire rig, including components outside this action. Declare supported degrees of freedom, coupled joint domains, locks and genuinely free axes. At `bones/<name>` use `rules` with the bound mesh. Read `frame.reference_component` in mesh component space and `frame.reference_local` in parent space. With authored physics the single-bone rule also resolves `physics`. Check contributing bodies, inertia, drive capacity, passive joints and material origins before raising tracking gains.

| Definition entry | Physical meaning |
| --- | --- |
| `physics.bodies.<id>` | Attach measured mass to `bone`. Select the native setup or name explicit local `shapes` with provenance in `source`. Use measured `mass_kg` or `density_kg_m3`, optional `com_cm` and `inertia_kg_m2` about the COM in order xx, yy, zz, xy, xz, yz. `surface` selects `mesh` or `shapes`. The selected mesh carries force through actual skin weights. A proxy must not carry the same load twice. |
| `physics.profiles.<id>` | `kind` is `rotary` (N·m) or `linear` (N). Give nonnegative magnitudes `negative_max` and `positive_max`. Optional `usage` is a fraction in [0,1]. `response:{k,d}` uses SI proportional and damping gains per radian or metre. Optional `hold:{k,d,margin_k}` requests rest and margin forces within the same budget. |
| `physics.task_response` | Optional common spatial response, with independently optional `linear` (N/m, N·s/m) and `angular` (N·m/rad, N·m·s/rad, unit chord for directions). Each takes nonnegative `{k,d}` or `{frequency_hz,damping_ratio,effective_mass}`. Use a positive frequency and effective mass (rotational inertia for rotation), and a nonnegative damping ratio. Only the supplied channel replaces per-motor gains for that measurement. Local joint coordinates, transforms relative to their parent, screen projections, explicit efforts, passive forces and motor budgets are unchanged. |
| `physics.joints["<bone>.<coordinate>"]` | A `drive` names the reusable profile. `natural` is the preferred coordinate, `mechanical_rest` the passive spring's rest, and `response_span` the scale of the response, in the axis units. Passive response does not require an active motor. Share a real transmission where appropriate. Do not assign separate full force budgets to each target. |
| `physics.sizing` | Optional estimation inputs `density_kg_m3`, `support_g`, `frequency_hz`, `damping_ratio`. Zero `support_g` leaves inferred joints unpowered. Legacy definitions without a physics block use finite estimates at binding time. Review their provenance before treating them as calibrated. An explicit definition can intentionally leave joints passive. |
| `physics.sites.<id>` | A bone-local material frame. Name `bone` and give `translation_cm`, optionally unit `rotation` in xyzw order or independent `normal` (Z) and `tangent` (X). Check its resolved axes on the bound mesh before relying on a surface direction. |
| `physics.regions.<id>` | Mesh example: `{body:"pad",source:"mesh",lod:0,seed_site:"inner",radius_cm:2}`. Analytic example: `{body:"pad",source:"shape",shape:"core",planes:[{normal:[1,0,0],offset_cm:4}]}`. A region selects an observation surface. Check the resolved face set, area and alternatives. It does not grant that surface any extra load or establish contact. |
| `physics.sets.<id>` | Use `members:[{id:"a",bone:"ArmA",axes:{close:"+angle"}},{id:"b",bone:"ArmB",axes:{close:"-angle"}}]` for an explicit group. Preserve member IDs across edits. A `chain:{from,to}` or `branch:{root,exclude}` is resolved on the real hierarchy. Signed aliases select the axis and direction on each member. A mirror basis alone does not specify them. |
| `physics.actuators.<id>` | Example: `{profile:"turn",transmission:{"ArmA.angle":1,"ArmB.angle":-1}}` for one physical source. A set shares an authored request. It need not share a motor. Keep independently powered joints independent. |
| `physics.load_cases` and `physics.provenance` | Use `{down:[0,0,-1],pose:{"ArmA.angle":18},payloads:{box:{bone:"TipA",com_cm:[5,0,0],mass_kg:2}}}` as a named static load case. Record source and kind, e.g. `"sites.pad":{kind:"estimated",source:"..."}`. Query the selected definition's `skeleton-definition.hjson` at `["physics",collection,id]` with `want="rules"` for resolved inputs and availability. A static load estimate does not certify dynamic tracking. |

**Set initial conditions and boundaries.** On a Sequence use `asset.find(want="addable", where={"kind":"participant"}, template=True)` and insert the selected `entry` at `into`. Use `want="existing"` for configured entries. Query `rules` at the returned address for the binding and body fields. Check resolution in the binding world. Discovery of a name alone says nothing about mass or blocking geometry.

| `physics_scene` member | Meaning |
| --- | --- |
| `participants.<alias>.base` | `free` by default. A free root or object can fall. `fixed` holds the base at entry. `prescribed` supplies the measured moving boundary. These last two permit external reaction. Rig entries already participate through `bone_animation`. List any free prop you need to simulate. A passive reference in a goal alone does not create a dynamic participant. |
| `participants.<alias>` | For a prop use its native physical data or measured body fields as above. Named local shapes take `kind` and `radius_cm` for a sphere, `radius_cm` and `half_length_cm` for a capsule, `half_cm` for a box, `points_cm` for a convex, or a plane on a stationary boundary. Free object motion writes to its binding by default. Use `output.binding` for a separate unowned destination. |
| `participants.<alias>.material` | Optional overrides for `static_friction` ≥ `friction` ≥ 0 (dimensionless) and `restitution` in [0,1]. Missing values inherit the available material. Omitted static friction rises to kinetic friction when needed. Applies across the selected participant. |
| `initial.<alias>` | Optional world `position_cm`, unit quaternion `rotation` in xyzw order, `linear_cm_s`, `angular_rad_s`. On a rig, `joints` and `rates` select local coordinates in degrees or cm and corresponding units per second. This sets the entry only. Inspect `sources` for the actual pose and incoming speed. |
| `environment`, `gravity_m_s2` | `world_static` uses available blocking simple geometry in the binding world. `none` explicitly isolates participants. Default acceleration is [0,0,-9.80665]. There is no invented floor or automatic balance force. |
| `fields.<name>` | `kind` is `force_n`, `torque_nm`, `gravity_replace_m_s2` or `acceleration_add_m_s2` over a half-open `range`, or `impulse_ns` at one `at`. Set `on` to a binding or a selector with `binding`, optional `part` or `bone` and local `point_cm`. Use `space` world, binding or bone. Supply `value` as a triple or `{keys:[{at,value},...]}`. A field-level `region` distributes a total with `distribution` uniform, mass or weighted. For `gravity_replace_m_s2`, `coverage` denotes the nested mass fraction [0,f] of each part. Higher signed integer `priority` (default 0) covers its fraction first. Where the highest priorities tie, average their accelerations for that slice. Sample weights distribute the share across the field’s sites. `acceleration_add_m_s2` always adds to the result. |
| `min_step_hz`, `verify_replay` | Integration starts with at most 1/240 s. The adaptive clock can grow to 1/60 s. A positive finite `min_step_hz` also bounds each step by the reciprocal of that frequency. Contacts, input changes and error estimates can shorten steps. Output keys use their own rate. Optional replay checks accepted efforts without rerunning feedback. Check decoded playback separately. |

**Generate contact.** Approach and close on the actual shape. Maintain an inward request if carrying a load. Open to release. The contact search, normal response, tangential forces and separation run with both settings of `auto_avoidance`. Native materials use UE combine modes. An authored friction override mixes each friction coefficient geometrically with its counterpart. An authored restitution override selects the larger restitution. Static friction can stop the two-dimensional relative slip only inside the static disk. Otherwise the sliding impulse uses the kinetic disk. Each disk radius is its coefficient times the normal impulse. There is no shear without compression. A load can slip, turn or fall. Two branches of one tree use the same law.

Use known correspondence, intentionally fixed attachments and programmed moving boundaries only when the authored motion calls for them. A mechanically articulated object uses a skeletal binding with its own definition and degrees of freedom. A rigid mesh does not acquire moving joints by being declared free.

</details>

### Surface relations

Use `bone_animation.<binding>.relations.<id>` for a relationship that does not have a hand-authored list of material point pairs. The definition's `physics.sets` can select a named branch with `{branch:{root:"<bone>"}}`. Check the selected members, their material surfaces and the actual joint permissions before reuse. A branch selector grants no new actuator or output permissions. References belong to the selected Sequence.

| Field | Runtime contract |
| --- | --- |
| `from`, `to` | Use `{set:"…"}` or `{region:"…"}` on a defined rig. Omitted binding uses this binding. A bare `{binding:"…"}` selects a different bound object. Use an actual participant for a moving load. |
| `pattern` | `fit` asks opposed surfaces to meet. `interleave` asks ordered branches to pass through gaps. `wrap` asks a powered part to enclose an object. Check the supported pairings below. |
| `range`, `hold` | Display frames, including supported subframes. `range` defaults to the binding window. `hold` defaults to `[end, end]`. Give an interval to sustain the request. Matching the whole range requests a static arrangement on the pose path. Earlier end leaves time to disengage. Actual impacts and separations can differ. |
| `order`, `coverage` | Optional ordered subset such as `[{from:"m1"},{to:"n1"}]` for interleaving, or a map such as `{"from.m1":0.06}` of side-qualified members or regions to fractions in [0,1]. Geometry and motion bounds can keep those preferences from being satisfied. |
| `result` | A same-binding relation defaults to `pose`. A bare other object requests a physical response. An explicit `response`, scene or participating contact can also select the physical path. Inspect the actual receipt. |

**Pose path.** This path serves relations on the same skeleton when there is no `physics_scene`, no explicit physical contact and no response request in the participating batch. The solver estimates local frames and branch sections from frozen geometry, selects an arrangement, solves shared joint coordinates, plans approach and release, then checks the native trajectory. A named order can only refine a usable arrangement. An unordered selection does not establish that the desired crossing exists. A later release edit can retain an identical validated prefix. Inspect the actual `retained_prefix_keys`.

The motion record in `readback[].result.motion[]` for the generated asset carries `relation_review`. In `relations[]`, read `time_s`, `cross_section`, `alternations`, `band_cm` and `regions` together. `covered_cm2` measures opposed faces within a distance band around the observed material. `unknown_cm2` and uncovered patches matter even if a nearest gap is tiny. `material_motion` follows sampled witnesses through a hold and release. Check `max_slip_cm`, `max_hold_gap_cm`, `lost_hold_samples` and `reentered`. Use `motion_checks` for raw to decoded changes in direction and speed. Look at front and side views, timing and mesh self-intersection separately. A pose-only result has no contact-force evidence.

**Archived physical path.** Same-binding poses can supply references to available finite drives. A fixed base and `keep_native` components can carry reactions. Query the Sequence binding for the last physical attempt as described in [archived physical playback and response measurements](#archived-physical-response). Examine `rule.physical_response.relation_response` for reference channels, unpowered directions, actual base and prescribed motion. For a free object, the source-side drive responds to moving surface distances. Where the base is deformable, its material sample can adjust the available joints as well. Contact anywhere on the outer rim alone cannot establish a fit. It cannot directly move the object. Contact impulses, friction, geometry and gravity determine whether the object remains in place. Match `surface_guides`, `guided_links`, `unresolved_surfaces`, `no_authorized_motor` and `last_physical_sample` to the selected surfaces. Inspect the object trajectory, actual sampled loads, unloading, slide and `reopened` at the same times. For compatible single-node objects, `last_physical_sample[].surface_gap_mm` gives a signed nearest gap per measured bone. When the ordered base has a usable skinned patch, `support_sample_gap_mm` separately reports a tracked material sample on it. A loaded outer edge can coexist with an open central patch. These values cover the last physical sample only. Check the actual area and load distribution during approach and hold on the reopened paths.

For `physical_replay`, match `state.frame` to the requested time before assigning an observed load to a pose. The nearest preceding record may be earlier. A stored impulse is not a force measurement at an arbitrary instant. Compare native results in world or component space at matched times. Use visible, scale-appropriate distances for authoring and shot review. Keep numerical safeguards inside the solver. A millimetre-scale observation band on a human-sized subject measures the extent of close contact at that time. Evaluate drift across the hold separately and keep the specified joint limits and explicit lock tolerances.

Do not infer support for an arbitrary cross-rig arrangement from a successfully parsed reference. The same-rig pose path and the guided surface-to-object response have different participants. Manually paired contacts retain their explicit correspondence and existing lock semantics.

### Target and contact fields

Target names address editable channels. In formula mode the compiler orders retained
actions by bone, channel, time interval, reference kind and weight before planning
transfers or generating the IK guide. Concurrent ties use the target contents.
Renaming a target alone therefore leaves the numerical solve order unchanged.
Update any explicit references to that name when editing a marker group.

For a newly created sequence, pass the returned folder candidate to `open.create` unchanged if it has no required inputs. Apply the **directory** after filling the binding in `movie_scene.hjson`. For an existing sequence, select the actual business document. A selection can include both a new AnimSequence directory and the existing sequence's `animation.hjson`.

In `animation.hjson`, set `bone_animation.<binding>.skeleton_definition` to the definition and give the binding a display-frame `range`. Write those fields to the draft before asking for a target template. Search with `where={"kind":"bone","binding":binding}` to disambiguate a bone. Use the returned address and the component rules to select available variables. A target template starts in the mesh reference pose. Query the authored channel at an actual frame to align a goal with its current base, bone-local anchor and reference.

| Field within the binding | Authoring meaning |
| --- | --- |
| `base.source` | Starts at reference when omitted. Use `sequence` for the section's initial pose. Prescribe later channel values only where retention is intentional. |
| `auto_avoidance` | Defaults to false. Omit it for ordinary motion. True selects legacy physical avoidance for the joint request. The saved sequence can be inspected independently with either setting. |
| `auto_contact_gap_cm` | Optional clearance request in cm for the legacy response. It does not change the independent detector or move the ordinary formula pose. |
| `targets.<name>` | For a native marker choose `bone` and optionally a bone-local `frame` with `translation_cm` and unit `rotation_xyzw`. `reference` defaults to component space. Use `{space:"sequence_world"}` or a `{binding,bone?}` marker when required. `reference.frame` offsets the reference itself. The default `position` is a three-vector in cm, `orientation` a unit xyzw quaternion, and `scale` three positive ratios. Each channel has its own `active.<span>.actions.<action>.keys` with ordered `value` and optional locked `at`. Position and scale may select axes. Duplicate exact same-anchor, same-axis drivers give both source locations. |
| `targets.<name>.relation` | For archived drive requests, select one `bone`, `site`, `region` or `set`. A named frame replaces `frame`. Put the law under `relation:{kind,...,active:{...}}` instead of sibling transform channels. Timing belongs to each span and action. A typed `reference` may name a binding plus a site or a region. A moving reference participates in the measurement and does not give the requesting side control of the reference. |
| Archived scalar relations | A `local_axis` value is in degrees or cm, using a joint's local scalar or a set's signed alias. It has no spatial reference. `surface_gap` and `region_gap` take signed cm relative to a surface, positive outside. The latter needs a region on at least one side. `motor_fraction` takes a named `actuator` and a signed number in [−1,1] with no source selector or reference. Scalar `keys[].value` and handoff velocity are numbers. |
| Archived vector relations | `aim` drives a local `axis` toward a point in cm. `inside` supplies a centre and `radius_cm` or `min_cm` and `max_cm`. `relative_velocity` and `relative_spin` take cm/s and deg/s. `force` and `torque` take N and N·m with `basis` of `reference`, `site` or `surface`. A surface basis requires a selected counterpart. These efforts spend joint capacity. External forces belong in `physics_scene.fields`. |
| `targets.<name>.overrides.<member_id>` | Change `weight`, `drive_group`, local `axis` or named `active` spans. A matching span replaces that whole span. Use `{omit:true}` alone to exclude one member. For a group effort, weights split one total request. The saved authoring document keeps a single target and its exceptions. |
| `position.mode` | Default `exact`. With `direction`, rotate the anchor's local `direction_axis` toward a reference-space unit vector, leaving roll free. `distance` uses the first value in cm. `axis_range` projects on reference `axis` in cm. With `min` or `max`, only the violated side has a cost. Without bounds, track the first value. Use three values for every key and zero-fill unused components. |
| `camera_projection` | On `position`, use `[x,y,0]` in normalized image coordinates from the top left. Set `camera_hfov_deg` and `camera_aspect` (width/height). Use `reference.frame` for the optical transform, +X forward, +Y right, +Z up. The ray has no depth target. A behind-camera point is missing. `occluded:true`, `missing:true` or zero `confidence` suppresses an observation. Use independent names and ranges for visibility changes or simultaneous views. Formula IK scales residuals and Jacobians by the visible width and height at the initial depth divided by group length. These scales stay fixed during the sample's line search while perspective is recomputed on each trial. An initially visible marker cannot reduce cost by passing behind the camera. Consecutive compatible observations carry the projected relative velocity, including depth rate. |
| Soft marker contacts | Choose `mode` on a named contact. `touch` pairs the two points. `avoid` penalizes only a shortfall along the target normal. `slide` tracks normal gap and tangential `velocity`. `roll` tracks surface slip using the marker as centre when `radius_cm` is positive, otherwise use the material point. `direction` is the target-frame normal (+Z by default), `gap` is in cm, velocity in cm/s and `angular_velocity` in degrees/s. `release` carries incoming motion unless `release_velocity` or angular speed specifies the first outgoing interval. End the previous contact and its lock at the transfer time. Start the new marker in its own target frame. Only explicit locks add equalities and `release` never overrides an overlapping lock. |
| Coupled patches | Set `mode:"patch"` on one contact with named `pairs`. Coordinates in `from_cm` and `target_cm` are in the two specified local frames. Each optional `from_lod` or `target_lod` binds its side to the nearest reference triangle and tracks its material point. On this skeleton, `from_surface_bone` or `target_surface_bone` per pair selects the skin support while coordinates stay in the group frame. Without a LOD that side uses the calibrated anchor. For a rigid target use a static mesh component or the actor's rigid mesh root. Distinct moving parts need their own bindings and times. |
| Pair law | `stick` (default) tracks the two material points. Use three non-collinear correspondences to describe a face and more groups for parts moving independently. `slide` and `avoid` use the local target `direction` and signed `gap` in cm. For a rigid `target_lod`, `fit` seeks the surface and `outside` resists inward travel. Both use the actual nearest triangle, so omit `target_cm` and `direction`. A changing nearest point cannot establish no slip. Each positive `weight` is relative to its own group. `grip` scales matching of paired velocities and tangential motion. It defaults to zero for sliding or fitting within a patch. |
| Finite support | With `from_lod` and a positive `support_cm`, use `slide` or `fit` to bring the leading surface to the requested gap. Use `avoid` or `outside` only to resist excess approach. The support includes the projected centre and nearby skin vertices owned by the selected bone in the reference pose. A skinned `target_lod` contributes its opposing support. A rigid `fit` or `outside` queries the target triangles. Sparse supporting faces also contribute skin-interpolated interior samples. The sample set is finite. Positive requested clearance adds a soft restoring term near the inner half of the gap for measured closest surfaces and one-sided guards. At zero gap the additional term resists penetration only. A signed negative request has no extra term. Changing support has no material tangent velocity. Add fixed `stick` pairs to transport grip. Read support counts and the signed physical distances separately from the residual. |
| Region | Clip reference triangles by interpolated skin dominance, then project the hint onto the nearest owned portion. Other bones still contribute their actual skin transforms. `from_skin_share` and `target_skin_share` describe the centre. A `*_secondary_only` flag means no dominant portion exists for that joint. Check the snap and the surface before using it as an attachment. |
| Transfer | Read `soft_contact_readback[].native.capture` at the engaged midpoint for nearest-surface, sliding and support contacts. For a plane check `signed_cm` and `tangent_cm` together. Separated supports can have the right projected gap. For a rigid nearest hit check `target_face`. Reuse `pair` in the same frames with the same LODs, preserving the intended group weight and time range. A capture identifies a correspondence, not a confirmed contact. Check `native_engaged_patches` for coverage, worst residual, degeneration and reversal after applying. |
| Shape between keys | `key_error_cm` and `between_keys_error_cm` measure the worst point on the native grid and inside its intervals. For complete brackets, `from_chord_cm` and `target_chord_cm` measure departure from the two endpoint paths in world space, `relative_chord_cm` measures the departure of their difference. A common bend cancels. The peaks may be on different points or at different times. Missing coverage is not a measured zero. |
| Timing and verification | `clearance_cm` adds outward space at intermediate ramp weights and leaves the held gap unchanged. Supply a direction for fixed correspondences when asking for a gap or a clearance. A patch is soft, even with automatic avoidance off. Declare exact locks separately. Compare `soft_contact_readback[].native.engaged` and `native_engaged_patches` on the saved motion. For each fully engaged pair, `selected_distance_cm` gives the actual distance between the selected points or the unsigned distance to the nearest rigid surface. With a specified paired normal, `tangent_offset_cm` gives absolute lateral offset. These measure the instantaneous support winners, which can change over time. A small normal gap and small drift can coexist with a large lateral miss. Check observed versus scheduled ticks, worst simultaneous stick error and any reversal of the point layout. Missing orientation data means the correspondence did not establish a plane. Check the actual surfaces and frames on both sides of each transition separately. |
| Whole object review | For a rigid mesh binding with both LODs, choose `review_mesh:true` on the patch. The default is off. After publication, `motion[].native_mesh_reviews[]` compares the full skinned surface against the transformed rigid mesh over the union of requested times for each binding and LOD pair. Check `scheduled`, `measured`, `complete` and the four sample counts for crossings, coplanar contact, touch and containment. A peak witness gives one render segment per dominant bone and the two local `from_cm` and `target_cm` locations. Segment length is independent of penetration depth. This optional measurement neither moves a key nor enables automatic avoidance. |
| Moving surfaces | For `slide` or `avoid`, set a positive `target_radius_cm` in physical centimetres and put the target origin at the sphere centre. An offset shifts the centre. Omit the radius or set it to zero for a plane. Each sample uses the actual position and rotation of the reference. A slide with zero `velocity` favours no slip. Supply local cm/s to prescribe slip. The solver tracks the chord between surface projections. `tangent_travel_cm` sums actual travel, while `tangent_error_cm_s` compares it to requested velocity. Check `normal_gap_error_cm` and actual skin clearance separately. |
| Contact ramps | Soft contact residual gains `strength` and `grip` default to 1. The latter multiplies only slide/roll tangent tracking. Zero grip allows free sliding. Optional `fade_in_s` and `fade_out_s` in seconds ramp soft gains from and to zero. All four parameters are finite and nonnegative. Explicit locks and separately requested marker-group tolerances remain independent. Each interval uses the middle gain. Rigid prop tracks supply reference transforms and remain authored separately. Keep their times, centre and spin identical when publishing. |
| `events` and ranges | Named events live at the document root. Display frames may be fractional. An event reference is `{event:"grip"}` and an exact native tick is `{tick:"10000"}`. At 30 display fps and 24,000 ticks/s, frame 12.5 and tick 10,000 are the same instant. Ranges are left-inclusive and right-exclusive. The shared end pose and both one-sided velocities still matter. |
| `bones.<bone>.<component>` | `follow.<span>` selects a rest pose, stiffness and optional rate drive. Use `keep_native` only for an intentionally prescribed native range. The solver tracks positions and orientations through the allowed coordinates, including shared ancestors. Tracking error is allowed. |
| `effort.<motor or group>.<span>` | Archived drive path. Give `range` and `usage` within [0,1]. Use the more specific setting, taking the lower value on equal-priority overlaps. `drive_group` on the target selects available drives. Target weight and stiffness cannot raise the effort ceiling. |
| `contacts.<name>` | For `mode:"fixed"` (default) set `range`, `from:{bone,frame?}`, a target marker and `lock:{position:["x","y","z"],orientation:true}` or a subset. Position locks use the target's axes. `offset:"keep"` captures the actual relative pose on entry, including displacement from either bone origin. The default aligns the markers. `arrival:"match"` matches relative velocity, and `"impact"` permits a velocity change. Release carries the last accepted pose into the following interval. |
| `temporary_limits`, `limit_signals` | Active axis limits, couplings and named support anchors intersect the definition's rules on the same candidate. A load signal supplies a value to a consuming rule. Use `rules` and `relations` at the rule to trace its source. |

### Simultaneous soft marker groups

Under one binding, `marker_groups.<name>` references existing target channels and soft contacts by their exact local names. Use `asset.find` with `want="rules"` and `text="marker_groups"` on the binding for an editable example. A group can combine different markers or the position and orientation of the same marker. Set `range` in display frames or shared events within the binding. Omission inherits the binding range.

```hjson
marker_groups: {
  grip: {
    range: [4, 12]
    targets: {tool: {position: 0.2, orientation: 2}}
    contacts: {pad_a: 0.1, pad_b: 0.1}
    depth_order: {front_first: {near: "front_view", far: "rear_view", gap_cm: 1, tolerance_cm: 0.1}}
  }
}
```

Each member uses a positive tolerance. Position, distance, distance outside an axis band and contact error use cm. Orientation uses degrees, direction uses unit-vector chord length and projection uses normalized screen distance. A `touch` measures point displacement, `slide` and `roll` measure normal gap error and `avoid` measures clearance shortfall. To request separation over time, use a later group with `avoid` or an axis band. The `release` velocity event and explicit hard locks retain their own meaning. Marker agreement alone gives no evidence of mesh contact.

Each optional `depth_order` pair names two `camera_projection` targets with the same optical reference. The separation is far X minus near X in that frame. Only a shortfall below `gap_cm` (default 0) contributes error. Both projections must be observable. This measures axial order independently of image overlap and visibility.

Read this as a simultaneous playback measurement. The output's `motion[].marker_groups.<name>` reports per-member peaks and sources, `worst_observed_term`, `max_ratio`, `satisfied_s`, `interrupted_s`, `longest_interruption_s` and `missing_s`. The common grid includes native keys, half intervals and declared boundaries. Each adjacent span needs all members measured together at both ends. Handoffs use the incident action's plan and actual playback at the stated instant. Two passing endpoints support a sampled span only. Missing sides break interruption runs and carry `first_missing_reason` on the affected member. Unknown names, absent channels, inactive spans and unobservable poses are distinguished. Soft deviations and unavailable observations do not reject publication.

### Independent surface review

Review the saved animation separately. Use the animation frame rate and the actual playback mesh and LOD. Review the retained tracks as well as generated channels. Local seam exemptions, mesh hierarchy refits and batched triangle tests remain active in detection. A reported crossing has no power to adjust intent, move keys, reject a save or enable the archived solver.

<details>
<summary>Legacy self-contact and automatic avoidance observations</summary>


At a possible self-contact, the physical surface query maps each side of a skinned intersection back to the same render LOD using its barycentric coordinates. It uses the bound component's effective PhysicsAsset, including a component override, and the reference-scaled local shape on each side. For any bone pair, a portion is accepted when its reference-surface path is proven within the smaller local half-thickness. The path can follow a continuous surface or cross a verified mating region between separate parts, including a seam with no shared skin weights. Portions with missing shape or path evidence, and unresolved portions at geometric precision, remain effective. The independent query describes the same interval classifications. [Animated surface intersections](t56_animation_curve_command_migration.md#animated-surface-intersections)

In a captured frame, `bone_collisions[].adjacent_skin_fold_pair` is a representative surface pair. The compatibility name covers any bone relationship. Its `skeletal_mesh`, `lod` and `physics_asset` identify the geometry used. The pair's `raw_length_cm`, `accepted_length_cm` and `effective_length_cm` sum its measured crossings. The nested `witness` describes one original crossing, with its own lengths, triangle IDs, world-space endpoints in cm and per-side barycentric coordinates. When present, `retained_witness` and `partial_witness` show an effective crossing and a partly accepted crossing. Read each witness's `intervals` for the complete partition of that line.

When the observed crossing is fully accepted, ordinary spacing can still find a feature outside the accepted region, including on the same triangles. `surface_pair_distance_lower_cm` preserves the raw lower bound of zero at the intersection. Where reported, `outside_feature_distance_cm`, `outside_triangle_0` and `outside_triangle_1` describe the measured outside feature. Check `outside_search_complete` before using the distance as a completed closest-feature result. In the two-triangle mating example, the full 30 cm crossing of triangles 0/1 was accepted and the nearest outside feature on triangles 0/1 measured 5.543301 cm.

Where present, `hand_intersection` and `hand_avoidance_observations` describe the specified LOD, region partition and thresholds. Check coverage and the longest observed segment. A residual surface crossing is evidence to examine. It cannot by itself prove a joint conflict. A segment on an open mesh supplies no penetration depth. Read `physical_response.contacts` for the actual exchange of momentum, including when optional avoidance is off.

</details>

For a separate read-only review, call `animation.sequence.surface_intersections` on the saved AnimSequence with its matching skeletal mesh and LOD. Its frame range and fractional step select discrete samples for self-intersection only. It does not change the solve window, inspect an external prop or change the animation. Absence of solver observations says nothing about crossings in playback.

For a grasp, author the prop motion, approach and local closure in compatible frames. Compare several points on the intended contact regions at the same instant. Inspect both separation and sliding. A hand close to a prop does not establish coverage. For two branches of one skeleton, use the saved mesh for self-intersection review. For separate objects inspect both tracks and the corresponding surfaces.

The following example uses a stationary support and a chosen anchor. These settings belong inside the existing rig entry. For a free body omit the attachment and add that body under `physics_scene.participants`.

```hjson
{
  "targets": {
    "reach": {
      "bone": "hand_l",
      "position": {"active": {"approach": {"range": [4, 10], "actions": {"move": {
        "keys": [{"value": [32, -18, 95]}, {"value": [35, -18, 95]}],
        "timing": {"limits": {"speed_max": 90, "accel_max": 900}}
      }}}}}
    }
  },
  "contacts": {"hold": {
    "range": [10, 14],
    "from": {"bone": "hand_l", "frame": {"translation_cm": [2, 0, 0]}},
    "target": {"binding": "Carrier"},
    "lock": {"position": ["x", "y", "z"]},
    "offset": "keep"
  }},
  "bones": {"index_01_l": {"swing_y": {"follow": {"release": {
    "range": [14, 18],
    "stiffness": {"value": 0.5},
    "response": {"settle_seconds": 0.5}
  }}}}}
}
```

### Timing and follow response

An action starts at its first target. One key holds from onset. Omitted first and last times on a moving action mean the action bounds. An early final key holds in the authored reference until the action ends. A final action ending early holds through the rest of the active span. Interior actions must abut. Holds do not add source keys or stretch the moving portion of the speed profile. A successor owns the shared sample, otherwise release follows the last active sample. Each channel keeps its own schedule.

For a chain reach, authors can specify the distal bone origin relative to an ancestor. Common rigid motion above that reference cancels. The solver uses the remaining coordinates that affect the goal, respects the calibrated limits and leaves any unreachable distance in the tracking diagnostics. A parent-local rotation on another branch can run and release independently. The default follow response carries the terminal rate of each free step. When IK, a limit or the loop fit changes a coordinate, its next rate comes from accepted motion.

When position and orientation compete on the same chain, formula IK first estimates the required correction from the authored curves with joint limits active. The correction is measured relative to each action's requested turn. Neighboring samples share a cost on changes of correction velocity. A steady offset or steady angular correction rate has no curvature cost. Intermediate joints can trade rotation without much endpoint displacement, so their weakly observed angular coordinates also receive guidance. The final constrained solve uses these as soft preferences. Neither sweep modifies the keys or locks an extra channel.

This time coupling is for ordinary exact curves. Direct local animation does not need it. The pilot skips a binding with any contact, external bone reference, external follow, captured rest, custom response, gravity or drive. Those paths still use their own constraint and follow logic. The time solve is banded across each uninterrupted run. It does not bake or filter a provisional clip.

For neighboring full XYZ bone-origin targets, inspect `formula_reach_before_compression` in the preview or apply result when present. `max_pair_mismatch` compares requested separation with the solved segment length. `max_middle_error` reports the worst tracked intermediate origin and the shortest possible error at that instant if its solved parent and child origins and segment lengths remain fixed. This lower bound ignores angular limits. The two peaks may occur at different times. Sliding joints or moving endpoints can change both measurements. Neither is a rejection or an estimate of how much improvement a new solve guarantees.

For a support change, inspect the reopened clip from the front at normal and reduced speed. Compare lateral reversals and frame-to-frame velocity changes above the shared joint, the achieved rotation against its target, and the position error on each branch. A steadier torso can come at the cost of a larger miss at a guide. Inspect contact and surface intersections separately.

Actions can independently select `path` and `timing` models, and follow spans can select a `follow` model. Query the field's `rules` for providers compatible with this binding and range. The default is `theory`. Regenerating a selected external model requires the provider to be available.

* `timing.profile` defaults to `hermite` (quintic endpoints). With `beta`, set `accel_frames` and `brake_frames` in display frames. An optional `peak_speed` requests a peak. `handoff:"stop"` requests zero exit speed in the action reference. A moving reference can therefore have nonzero world velocity at the stop.
* In formula playback, abutting compatible exact goals or direction goals on the same local axis use their path directions and rates to plan the exit. At the shared sample, the incoming action rebuilds its entry from achieved anchor motion relative to its new frame. For direction the measured rate is the relative angular velocity crossed with the axis, expressed in the new reference. The solver uses the unit-vector residual and leaves axial spin available to follow. Position and direction never inherit each other's tangent. Matching the same channel takes precedence over an unambiguous matching anchor. A held value, stop, reversal or cut between distinct values in the same reference does not imply a through tangent. Check the resulting speed on the saved animation.
* An optional `timing.limits` takes one or more positive finite `speed_max`, `accel_max`, `brake_max`, `normal_accel_max`. Position uses cm/s and cm/s², orientation °/s and °/s², and scale log-ratio/s and log-ratio/s². Choose tangential rise and braking from the intended action and lateral acceleration from the allowable turn at speed. Omitted bounds leave that quantity unrestricted. The planner checks the full candidate curve, including external curves, and can adjust unlocked derivatives. Locked keys, events and requested peaks stay in place. An unresolved interval reports its time range.
* `stiffness` in [0,1] sets the preference to hold a posture. A time span can override the reusable default. It remains a preference at 1. A `response` may specify `settle_seconds` or a pair of `period_seconds` and `peak_ratio`. Those are tuning inputs. Check actual joint limits, the moving parent and other active goals.
* A signed `drive` in a named follow interval requests a rate. Use degrees/s for scalar rotation, a local rotation vector in degrees/s for orientation, or cm/s for translation. With formula motion this is a kinematic preference. Independent detection supplies no support or force.
* Use `rest:"entry"` to remember the coordinate reached at entry. For example, close with `close:{range:[10,17],drive:80,stiffness:{value:0.6}}`, then hold with `hold:{range:[17,21],rest:"entry",stiffness:{value:0.8}}`. Keep the relative pose while needed. Release changes intent and leaves the acquired velocity in place.

### Native output and diagnosis

A frame query reads the current source or its draft base. When the draft reports a pending pose, use a Level Sequence capture with the draft and the required display frame to evaluate the authored motion. The transient preview computes the supporting native keys and entry history. It writes no animation asset.

A geometric impossibility report (`animation_bone_hard_conflict`) identifies the lock sources, the time and incompatible bounds. Supported proofs cover explicit position locks beyond the length bounds of one chain, a parent-relative orientation lock outside the joint’s angular range, and incompatible explicit orientation locks in a common frame. Joint limits and explicit angular locks both remain hard. Ordinary target errors, velocity discrepancies and residual surface crossings are diagnostics. Native write and save issues identify the affected operation and asset separately.

<a id="archived-physical-response"></a>

<details>
<summary>Archived physical playback and response measurements</summary>

These traces require a retained dynamics run. A formula preview does not populate them.

Check the last recorded attempt for the selected binding. At its `bone_animation/<alias>` address ask for `rules` with `text="physical_response"`. The result is in `rule.physical_response`. Use `text="physical_replay"` at the same address, optionally with `where.frame`, for available step evidence under the same `rule.physical_response`. A cached attempt has a version and a lifetime. Check its source, phase and covered times before comparing it with a new draft. A cancelled run can describe a prefix only.

* Inspect `sources`, `collision_scene`, calibrated or inferred masses and actual free/boundary motion. A static mesh that is only a visual reference may never carry a load. Missing shapes, missing skin and an unmeasured interval are coverage gaps.
* Compare requested drive and actual joint effort, held posture, saturation and active stops. A command is a preference with finite authority. It cannot accelerate an isolated centre of mass without an external reaction. An insufficient drive, a missing support and a surface that slides require different author edits.
* Read `contacts.pairs` by `binding_a`, `binding_b` and the two material regions. `normal_ns` and `friction_ns` sum impulse magnitudes. `normal_on_b_ns` and `friction_on_b_ns` are signed vector sums applied to B, reversed on A. Add fields and gravity before comparing with momentum change. Check `loaded_s`, `longest_s`, `sticking`, `sliding`, `slip_m_s` and the actual coefficients. The counts are point observations. Accumulated impulses are in N·s, not newtons. A large normal reaction alone never establishes a secure grip.
* `rolling_normal_ns` is already included in the normal totals and the signed vector on B. It records a reaction at the end of an approach step. That arrival establishes no duration of support and receives no tangential impulse during the preceding gap. A pair with only arrivals omits `min_entry_mm` and `max_entry_mm`. `peak_reaction.at_s` is the step start. Add `step_s` for an arrival. Compare `before_m_s`, `target_m_s` and `after_m_s` along the normal at that witness. For a grip check the ensuing loaded interval, measured slip and native object motion.
* Inspect native transforms after save and reopen. Compare the material points on both sides of an event, intervening keys and half frames. Include the object's translation, rotation and any moving parent. Report unsupported or unmeasured regions. A marker report only checks specified markers.
* Use `steps_attempted`, `impact_steps`, `projection_passes`, `gather_ms`, `projection_ms`, `sweep_ms` and the worker and native timings to locate cost. Sub-timers overlap their parents. Measure submission through reopen separately.

An optional `physics_scene.refine:true` requests additional controller response trials. `refine_range:[start,end]` bounds the editable control window. Trials start at a common accepted state and rerun physics. A cached prefix must carry the same pose, motion, load and contact history. Loop fitting and explicit avoidance may also request trials. They cannot make an unattainable motion exact by rewriting output keys.

#### Physical contact, events and native coverage

The physical step advances the connected bodies together. Surface pairs retain independent discovery and refresh times. A certified swept separation can postpone a narrow search. A supported patch still applies pressure and friction on every mechanical step, even while its material coordinates can be transported. An uncertain approach, a loss of support, a new material feature or an invalid motion bound requires fresh work. Compare the remaining load, sliding velocity and continuity of the material under load. Counts of touching faces cannot establish support. An absent contact at a single edge cannot establish a clear interval.

Use `physics.layers` only for an additional material domain. The motion view lists `layers.<binding>.<layer>` and separates body motion, a prescribed one-way boundary, and an inertial sheet with feedback. A shared layer label creates no extra lock. A permanent cover can subtract only a proven duplicate. Inspect `uncovered` before interpreting an empty result. The body track can preserve a sheet's reaction while `native_surface_written` is false.

For moving supports evaluate both sides in the same moving frame. A specified incoming lock can trigger earlier drive preparation, bounded by the active directions and motor ratings. A keep lock captures the actual relative pose. Check the incoming velocity and the first free step after release. In the timing view `controller` reports real trials when used. Seam errors describe the accepted trajectory. Neither a short search nor a singular response proves a conflict. Inspect `reopened.continuous` separately from point samples and codec measurements. `unknown` or `inconclusive` intervals are outside the proof, even if all evaluated samples passed.

In `result.motion`, the optional `ordinary_avoidance_residuals` groups observed residuals by surface pair and measurement type. Each row names `surface_a` and `surface_b`, the first and last observation times, the observation count, and the peak time and side. `max_triangle_segment_cm` measures one intersection segment on a triangle pair. `max_coplanar_area_cm2`, `max_negative_gap_cm` and `containment` describe separate observations. The first and last times can span gaps. An open surface crossing alone provides no penetration depth. `hard_interval_coverage` identifies the scope of the hard measurements separately.

All physical participants advance on a common clock. A relative target reads the moving frame and its velocity from the same state. A goal cannot create an external reaction on its reference. A connection, applied field or material contact can. Compare the last accepted state and the first unsuccessful trial if a numerical or native operation fails. A numerical diagnostic is not a geometric proof.

</details>

### Delivery, trajectory and pose diagnostics

`inter_sample_rates` in the motion readback reports the observed coverage and the largest warning relative to the position tolerance divided by `min(local dt, 1/60 s)`. It names the source row, time, side, measured rate and reference in the same units. Analytic curve measurements report contributions from native or reference drive and from the joint tangent. A packed-neighbor measurement uses the difference in residual between sampled poses. A rate warning or missing rate observation is advisory. Explicit `timing.limits` apply to the authored target curve. An explicit `arrival:"match"` requests relative speed matching at that event.

Omit `output` to save only the authoring data. To write an existing AnimSequence, set `output.anim_sequence` and a nonnegative integer `start_frame` in its native frame grid. To create a new asset, select its `Animation Sequence` creation draft and the authoring file together, set the real skeleton in `create.inputs`, and start at zero. A new asset uses the Sequence display rate unless `sample_rate:{numerator,denominator}` is supplied. Existing assets retain their actual rate. A source window must span a whole number of native intervals and fit the destination. A platform compression grid conflict reports the field and offending interval. Local writes merge the affected bone components and verify shared endpoints, outside neighbors and retained tracks against native playback.

Depending on the draft, `check` can report pending measurements. For quick inspection use `motion_analysis` and a transient Sequence preview at selected frames. Verify the native proposal with actual interpolation and compression. Keep target errors, hard joint evidence and native operation failures separate. If native playback differs from the integrated state, inspect the output clock, moving reference and encoding before changing the intent.

For a draft capture, inspect the frame's `bone_preview_coverage` per binding. Compare `support_start_s` and `support_end_s` against the authored interval. `draft_local` uses the enclosing native keys and neighbours, extending to earlier contact captures when needed. A loop or coupled binding can require `draft_window`. Check `compression_settings`, `rate_numerator`, `rate_denominator`, `reused_playback_pairs`, `expanded_for`, `native_keys`, `witnesses`, `compressed_times`, `transient_playback_measured` and `unmeasured_surfaces`. Preview uses the same improvement schedule on the selected support as formal solving. Different support, boundaries or compression can still change the result. `accepted_improvements` counts replacements of the retained candidate after its first selection, across weight changes. Preview does not publish a clip. Its `formal` flag stays false even when the support spans the entire draft.

On a frame with a bone draft, `camera_reference` uses the render camera in Sequence world coordinates. When `camera_projection_supported` is true, copy the reference to the target and put `camera_hfov_deg` and `camera_aspect` on `position`. Use the uncropped frame. Update the parameters for moving cameras and lens changes. A `camera_source` of `viewport_fallback` describes the current viewport, which can differ from the intended shot. This metadata does not change either camera.

Use `asset.find` with `want="rules"`, `source="draft"` and `text="motion_analysis"` on the binding or a selected bone or target. The source index identifies the editable keys. The analysis of authored motion does not run a trajectory solve. Use `bone_motion_analysis` on a preview frame. After submission, follow the same interval through planned targets, solved markers and native readback in `readback[].result.motion[].motion_analysis`. Compare `at_author_peak_per_s` before interpreting a difference between peaks at different times. Read `worst_ordinary_avoidance_by_metric` for the largest observation in each unit. A missing layer has no measured error. `soft_contact_readback` covers the specified contact marker in its reference frame. A marker gap alone provides no evidence about crossings or area of contact on the mesh.

For a quick intent check use `where={"view":"intent","frame":f}` with `motion_analysis`. This reads the request at the display time before simulation. For the latest physical attempt use `text="physical_response"` on the binding, with `where.view` of `summary`, `drive`, `contacts`, `motion` or `timing`. Narrow to the edited target path, or use a display-frame `range:[a,b]`. A contacts view can also select a `participant`. Check the producer, observed coverage and age of that attempt. A cancelled attempt can contain a useful prefix. It cannot attest to publication.

<details>
<summary>Archived reaction and transfer diagnostics</summary>

Inspect both sides of a transfer together. Measure the duration of simultaneous compression, friction, cumulative tangential travel and the object's movement in each material frame. Reconstructing the origin in a bone frame measures gross relative motion, not slip of a particular surface point. For a replay use `text="physical_replay"` with `where.frame`. The last physical state, the verified native curves, and the actual reopened animation are distinct observations. A display query alone does not certify them.

For the worst accepted normal residual, request `text="physical_response"` without a compact `view`. Inspect `contacts.normal_peak` alongside `normal_complementarity_m_s`. `at_s` is the start of the offending step. The observation contains its duration, witness gap, surface names, incoming seed, prescribed impact floor, support above that floor, final relative normal rate and signed equation error. A positive signed error on a loaded rigid witness indicates excess opening speed relative to its row target. A negative value indicates excess closing speed. For a compressible patch, the error includes the pressure law. `unverified_peak_ns` scales the prior impulse by step duration without checking the new load. `transferred_peak_ns` records a limited warm start. Only accepted impulses contribute to momentum. A zero printed scalar may have been rounded. When support residuals would exceed the geometric and work budgets at once, `trial_outcomes.support_balance` counts shorter retries from the same accepted left state. No new impact or work is booked for a discarded trial.

</details>

For each populated motion metric inspect `matched_loss`. Its `worst_native` row compares the same source, marker, axis mask, reference and display frame. `sequence_error`, `candidate_error` and `native_error` measure deviation from the plan in the parent metric's units. `candidate_to_native` compares the two poses directly. `worst_author_key` adds `key_to_plan` and `key_to_native` at an explicit target key, or `worst_author_key_at_native_peak` identifies a shared row. Incoming and outgoing chord speeds use their respective elapsed seconds. Matched travel sums the observed path lengths across action intervals, which can overlap. Use the coverage counts before interpreting missing values or drawing conclusions about unobserved extremes.

`largest_retained_increase` locates a measured rise in error between retained candidates with a common goal, side and time. A change in the goal breaks the comparison. A lock, stiffness setting, limit or nearby crossing observed at the same time supplies context. Establish causality with evidence of the actual change. A later edit to an output sequence requires new measurements of that asset.

For a sudden turn, compare successive **velocity vectors** on the saved native key grid in the same reference space. Include the neighboring intervals and inspect the half-key playback separately. Use shortest relative rotations for angular velocity. Compare both the peak and RMS vector change, travel, target errors and surface residuals against the same input. A reversal can be reported separately from a velocity change. A quieter individual joint can still move a descendant abruptly.

For a standalone AnimSequence, call `asset.find` at its package with `source="ue"`, `want="rules"` and `text="motion_analysis"`. The result in `rule.motion_analysis` measures compressed playback. Optional `where.motion` accepts a target `skeletal_mesh`, `range_s`, `bones`, `top` (1–32 per metric) and `raw` (individual observations instead of grouped peaks). The default covers the sequence skeleton for the entire clip. Check playback, mesh coverage and unmeasured fields. `whole` uses native keys. `half` shares those decoded poses and includes midpoints and window edges. Frame numbers use the native rate. Parent-space angular motion is in degrees per second and component origin motion in cm per second. A short reversal ranks opposing projected motion. Consecutive changes rank the smaller of adjacent velocity changes. Slowdown ranks speed loss. These observations leave the intent judgment to the author.

For a support window supply `support.bone`, optional `offset_cm`, `reference_bone`, `normal`, and either `reference_s` or `origin_cm`. Drift, tangential slide and signed normal gap concern that reference only. To measure a seam separately supply `loop_delta`, the expected component transform to the next cycle. An empty object means identity. A single selected bone adds up to 32 step records and a remaining count for narrowing the window.

Add `support.surface_plane_cm` with a point on a plane, `support.normal` and the playback `skeletal_mesh` for a LOD0 linear skin measurement in the same reference frame. At each compressed sample, including half frames, the lowest signed distance is taken across vertices with maximum weight on the support bone, including ties and retaining all influences. The `surface` result names the minimum's vertex, vertex count, and minimum and maximum of this per-sample distance with their times. Negative means behind the selected plane. This is independent of rigid marker drift. Unavailable skin is reported as `surface_unmeasured`. Post-skin deformation and neighbouring regions are outside this measurement.

For archived avoidance requests only. With a target gap, the Sequence preview's collision readback includes `target_gap_cm` and `solved_contact_gaps`. Each measured sample identifies its surface pair, gap and numerical error. `reached` refers to that solved sample. Use the native result to check playback between keys and after compression.

For selected outputs with motion observations, read `readback[].result.motion[]` in the apply receipt. Compare planned, solved and independently reopened compressed motion at the same times and in the same marker frame. Review peak speed, duration near peak, braking and reverse travel, as well as response and contact drift over the observed window. The near-peak readback uses 90% of the planned moving peak by default. Impact, release and reference changes split the interval and preserve one-sided speeds. Read coverage when there are too few samples to bound an extremum or continuous deformation.

Compare the active target and actual playback in the same moving reference over the same time interval. Separate intended rate changes, impacts, releases and ordinary numerical jitter. Review the motion in component and world space before inferring the cause.

Use `output.loop_continuity:true` for a cycle. For a default action covering the whole cycle, closed orientations and positions share the incoming and outgoing tangent. At a moving boundary, automatic quintic timing limits the duration-weighted harmonic speed to twice the smaller adjacent arc speed. This keeps zero-acceleration boundaries monotone even across very unequal intervals. This also supports a translating cycle with matching position offset and identity rotation and scale. Two position keys suffice for uniform travel. A dwell or reversal still stops. Explicit timing, handoff, custom models and partial actions keep their own timing. Residual motion and coupled IK use the constrained end fit. Compare actual speeds on both sides with mid-cycle speeds. Both sides can agree at zero and still cause an unintended stop. Check the remaining seam on the saved track. Supply `output.loop_delta` to describe forward travel in Sequence world space with `translation_cm`, unit `rotation_xyzw` and positive `scale`. When continuity is enabled, the default transform is identity. With continuity omitted or `false`, a supplied delta only requests a seam measurement. Matching endpoint values alone never enable looping. If both fields are omitted the readback skips that measurement. Ordinary native playback needs no authoring solver.

## Editing motion on an existing Control Rig track

Search the Sequence with `client.asset.find(at=package, text=control_name, where={"kind": "rig_control"})`. Each hit identifies its binding, Rig and writable components. Pass the returned `at` directly to `client.asset.open(at=hit["at"])`. Use the target and control keys supplied by that hit in the resulting `animation.hjson`.

Each target has a display-frame `range` and a map of `controls`. Each writable component may have its own named `active` and `follow` intervals. An active interval contains named `actions`. Each action has ordered `keys` with a `value` and an optional locked `at`, plus an optional reference `space`. Distinct intervals have left-inclusive, right-exclusive ranges. The preceding action can still specify the shared boundary pose. The Sequence stores this authoring data alongside the native result so it can be reopened and edited.

To sample a component, extend the returned location's `key` by its component name and call `asset.find(at=location, want="rules", source="ue", where={"frame": 14.5})`. The rule reports units, the native control input limits and the model roles. Its sample identifies the driver, channel value and coordinate frame. A resolved editor-world binding also yields `world_position` in centimeters and `world_rotation` in degrees. The graph joint limits can be unknown even when the native control exposes input limits.

Choose an installed model from that component's `rule.models`. An action can select a path provider with `model: {path: {id: "<registered id>"}}`. The timing and follow roles have independent selections. An external Editor module registers an `IUeAgentSequenceMotionModel` modular feature and declares its roles in `Describe()`. Its `Solve()` result must supply finite values of the declared dimension at every requested native tick. The stock Editor provides `theory`. Saved native curves can play after the selected external provider is unloaded. Regeneration requires the selected provider to be available.

An action's `space` and a follow interval's `source` can name another control. With multiple Rig bindings, a qualified marker combines the target key, a slash and the control name. For example, the contact `{range:[6,15], from:"Rig A/Tip", target:"Rig B/Tip", lock:["position"]}` requests coincident control origins throughout the interval. Place that record under a named entry in the top-level `contacts` map. Set a follow interval's `stiffness` to `{value:0.35, segments:[{range:[15,20],value:0.85}]}` to change its response during the second interval. The theory model's default is 0.35.

Check the Rig's native drive switches when choosing controls. For example, Manny's `arm_l_fk_ik_switch` and `arm_r_fk_ik_switch` are Boolean channels in the existing MovieScene track. A hand IK control can reach its requested world position while a different Rig branch still drives the animated hand bone. Use the evaluated or baked bone pose for a physical contact check.

To measure a named contact at a frame, request `rules` at its `animation.hjson` key. Choose the actual bone names for the bound meshes. A bone-local offset can locate a point on the palm when the wrist bone origin is elsewhere.

```python
result = client.asset.find(
    at={"root": package, "file": "animation.hjson", "key": ["contacts", "PalmTouch"]},
    want="rules", source="ue",
    where={"frame": 18.5, "points": {"from": {"bone": "hand_l"}, "target": {"bone": "hand_r"}}},
)
result.raise_for_error()
sample = result.payload["rule"]["sample"]
```

`control_error_cm` measures the distance between the source control and the authored position marker. A named scene binding, including an animated prop component, supplies its evaluated world transform. A contact's position offset is in that target's local space and inherits its rotation and scale. For a prop surface, omit `where.points.target` to use that marker. An explicit bone point such as `{"bone":"hand_l","offset":[2,0,0]}` uses centimeters in the selected bone's local frame. Providing a target bone selects its own measured point. `point_distance_cm` reports the world-space distance between the selected points when they resolve. The result identifies unavailable endpoints, records whether the frame belongs to the contact range and leaves reachability unknown. Selecting points establishes the geometry to measure. Rig drive relationships, skin penetration and causes of a residual require their own evidence.

On UE's stock FK Control Rig in Replace mode, a control's `rules` can identify its `driven_bone`. External endpoint goals can use explicitly authored upstream `rotation.follow` intervals on the same skeleton. The solver fits shared joints against all their evaluated endpoints, within the exposed control input limits. A fit that misses an endpoint reports the remaining error and the frame. For a contact with subframe drift the solver first adjusts available native curve tangents, then inserts local samples where the measured residual persists.

Contact refinement checks the pieces beside a corrected sample and takes one native tick inside each contact end to preserve its motion with the marker. Subdivision stays within the affected intervals and has a finite sampling budget. A remaining measured residual reports the bone or control, reference, time and error through the existing issue. The positional refinement tolerance is 0.01 cm and the angular tolerance is 0.03 degrees. To compare relative velocity, sample the physical point and its evaluated marker at the same two times and divide their change in separation by elapsed seconds. Tick-scale estimates are sensitive to native transform precision.

Read the classification in a diagnostic's verification evidence. `proven_input_conflict` identifies contradictory fixed inputs or an authored native value outside an exposed hard limit. `candidate_violation` identifies a measured discrepancy in the current pose. `solver_not_converged` records the residual of the bounded solve. `constraint_unknown` names the missing constraint, mapping or evaluated pose. The location and native tick range identify the authoring entry to revisit.

A saved follow span's `rules` result can contain `collision_review`. Query its existing component or follow key with `source="ue"`. The review identifies the sampled native tick window, geometric witnesses, trial and verification costs, and any missing input. Collision checking uses the posed LOD 0 skin and eligible scene or referenced static mesh surfaces. Confirmed closed shells also support an enclosure check. A measured clear result applies to the inspected surfaces and sample times. An unavailable influence mapping, unreadable surface or overlapping unsupported instanced mesh is reported as unknown. Author-facing warnings locate coverage gaps. These observations belong to the readback. The saved runtime result uses ordinary MovieScene channels.

The automatic correction moves an eligible rotation or translation follow interval. It compares the actual affected skin with other skin regions and referenced static meshes or registered static mesh blockers for the Pawn channel. Locked poses and intended contacts remain constraints during trials. A Control Rig graph with an unverified influence returns `animation_collision_constraint_unknown`, even when the control itself has writable channels and the mesh exposes the corresponding bones for measurement. A follow span's `rules` result identifies its measured coverage. The field `measurement_source` identifies the last follow application. Reading the rule does not evaluate geometry again. Changes to a recorded obstacle's bound transform in the same Sequence can trigger local reevaluation. An edit with unbounded influence or an older observation without geometry provenance can report `stale_observation`. Regenerating the affected follow interval measures the current geometry.

The Manny shoe and ball verification used a stock FK rig, 11 evaluation times and the same mesh and motion track for both cases. The animation-file commit took 0.525 s with penetration and 0.416 s when clear. Continuous Game Thread work took 0.493 s and 0.401 s respectively. The saved AnimSequence uses ordinary skeletal playback. The basketball production Rig exposed writable hand controls and physical hand-bone readback, while the influence of its custom graph remained unknown. That Rig has no verified automatic skin correction in this case.

Use `client.asset.apply([draft], mode="check")` for preflight, or `client.asset.apply([draft])` to save generated Control Rig channels. To inspect an uncommitted edit, pass the draft root and the desired frames to the Level Sequence capture policy. The existing `rig.control_bake_context` and `bake_animation` operations export the persisted result to an AnimSequence.

A single commit can change a prop track in `movie_scene.hjson` and generate rig keys from `animation.hjson`. MovieScene edits run first. An explicit native key edit in a generated channel and time range returns `animation_native_intent_overlap` during commit preparation. A subsequent animation edit can regenerate a previously overwritten window when its complete native key data still matches the original backup. Other differences return `animation_native_curve_changed` with the control, axis, range and first differing key.

In an existing workspace, `client.asset.open(at=hit["at"])` refreshes the selected business file against the saved Sequence. To check and save only its animation edits, use `client.asset.apply([str(Path(draft) / "animation.hjson")], mode="check")`, then the same call with `mode="commit"`. The independent native readback covers the generated channels. An unselected MovieScene file keeps its own editing baseline, pending edits and recovery information. To use a locally edited prop track together with the animation change, select both files in the same call or pass the draft directory.

An address inside `movie_scene.hjson` selects that business file for refresh. Native edits elsewhere in the same file can still produce conflicts and affect synchronization cost. A transport timeout during a commit leaves its outcome uncertain. Read back the saved Sequence and the transaction result before retrying. Operation-backed draft capture has its own cancellation and cleanup receipt.

## Existing workspace carrier and domain mechanics

Discover the current command with positive keywords through
`client.query.command_search(...)`, then read its exact usage with
`client.query.command_usage(...)`. Do not use a separate authoring-schema
command or a static template as the authoring contract.

The explicit workspace flow exports the target with
`workspace = client.content_graph.export_workspace(...)`. The exported HJSON is the source
of truth for editable fields and their type/value definitions. Edit the ordinary
HJSON files, then submit the directory through
`workspace.import_changes()`. Hidden workspace files retain
machine identity and concurrency information; callers do not edit them or
supply `expected_revision`.

For a workspace exported by `content_graph.export_workspace`, `workspace.import_changes()` uses `content_graph.import_workspace`. The authoring drafts above use `asset.apply`.
Exported directories support existing-asset edits. Inline and single-file
sources are reserved for missing targets. Missing-target initialization now
requires `structure`; the retired `fields` model is rejected before creation.
Initialization uses the common transaction through save, reload and final readback. The
verified inline case includes possessable bindings, root and bound float
tracks, sections and keys. If staging or final readback fails, creation
restores the original absence of the asset in memory, the registry and on disk.
The Sequence provider owns its domain mechanics,
while common source resolution, validation, transaction, persistence and
readback remain shared infrastructure.

## Missing-root Level Sequence

Submit the complete document through
`client.content_graph.import_inline(target, document)`. For destination
`/Game/Example/LS_New.LS_New`, the following authors an empty one-second
sequence at 30 display frames per second; these are chosen example values,
not a claim about UE factory defaults:

```hjson
schema: "uai.sequence.edit/1"
root: {
  type: "/Script/LevelSequence.LevelSequence"
  structure: {
    display_rate: { numerator: "30", denominator: "1" }
    tick_resolution: { numerator: "24000", denominator: "1" }
    playback_range: {
      clock_id: "level_sequence:/Game/Example/LS_New.LS_New"
      state: "authored"
      lower: {
        kind: "inclusive"
        point: {
          clock_id: "level_sequence:/Game/Example/LS_New.LS_New"
          tick: "0"
          rate: { numerator: "24000", denominator: "1" }
          state: "authored"
        }
      }
      upper: {
        kind: "exclusive"
        point: {
          clock_id: "level_sequence:/Game/Example/LS_New.LS_New"
          tick: "24000"
          rate: { numerator: "24000", denominator: "1" }
          state: "authored"
        }
      }
    }
    bindings: []
    root_tracks: []
  }
}
```

Every `clock_id` is `level_sequence:` followed by the destination's full
object path. Point rates must equal `tick_resolution`; the playback range
requires both bounds. Replace the example destination consistently.
Creation uses `structure`, not `create`, `fields` or a root `operation`.
Export the created asset to obtain its ordinary editable workspace.

## Existing assets

A creation draft can include scene bindings in its first save. Under `movie_scene.bindings`, supply a named entry with `binding_kind: possessable`, the actor or component's public `object_ref`, and `tracks: {}`. A component binds relative to its owning actor. An old component locator authored relative to the editor world can leave `object_ref` absent in a fresh export. Enter the original component's exact public path in that field and apply. The repair retains its binding identity, existing tracks and keys.

For a scene component's movement, select the native 3D Transform track using `timeline.track_candidates` with the bound component and `property_path="Transform"`. The UE 5.6 double-vector track on `RelativeLocation` animates the reflected field while its component's world transform can remain unchanged. A named contact sample exposes the bound `target_component` path, registration, relative and world locations at the same frame.

Existing Level Sequence root properties use the common category and type/value
format. For example, `AssetUserData` is an editable array and accepts a null
slot. Root-property import saves and reloads the asset before returning;
unedited MovieScene properties are preserved. An unchanged workspace is
rejected as having no explicit changes. This root-property path does not
establish support for arbitrary timeline structure edits. Existing non-float
tracks do not block root-property edits; an AudioTrack case has been verified.
Ordinary directory editing supports existing String, Bool, Integer, Byte, Float, Double, Color,
FloatVector, DoubleVector and supported Transform scalar channels.
ObjectPath channels also support the reference contract described below.
`track_kind` reports the native class name and must remain unchanged; it is not a
creation selector. Eligibility uses the actual supported native channel proxy,
not a fixed track-class list. Unknown channels, channel overrides and unsupported
constraint contexts are rejected rather than omitted.
Root scalar tracks use a readable `root_tracks` map; each binding has a `tracks`
map. Existing tracks support `display_name` edits, deletion by removing an entry,
and clearing with an empty map. Readable aliases remain unique even when duplicate
display names collide with a literal numeric suffix. Captured track identity stays
hidden and is separate from its display name. Query `timeline.track_candidates`
for the target context, then add a track entry with its returned `name` (and `select`
only if the name is ambiguous). Import the new track without `sections`, read its
refreshed native section/channel template, and edit sections in the next import.
The old Float/class initialization list is not a creation catalog for workspaces.
Discovery checks property compatibility without creating temporary tracks or
running section factories. Bound properties use the exact track type or their
`SequencerTrackClass` override. Unbound Blueprint track candidates use ancestry
and class tags. The selected class must satisfy the native scene, sequence
and section-context rules before creation.
Section templates retain the created track's native context. An omitted new section
range uses its native factory range, not the sequence playback range; specify
`range` for the intended span. Explicit empty ranges follow native reload cleanup.
Each track contains a readable `sections` map; each section contains its
categorized `properties`, using the common reflected `type`/`value` contract.
Track records likewise expose `properties`; recursive sparse edits preserve
omitted native fields. `object_property_definitions` links each track, section
and native section template to centralized definitions. `DisplayName` is excluded
from reflected properties: rename only through `display_name`. `SectionRange`
likewise stays under `range`, and native channels and type context have no second
reflected write path. Float verification covers evaluation options, track tint,
section active state, native new-section defaults, independent reload and late
failure recovery, preserving unrelated properties, channels and real bindings.
Existing track Group Conditions support sparse Operator edits and explicit null
clear, with readable enum definitions, nested condition preservation, independent
reload and late-failure recovery of the complete owned graph. Creating a condition
from a name on an empty single-owned field remains unsupported by the current
array-only candidate context; fixture initialization is not public creation evidence.
Nested owned `properties` use the same category/property-name `type`/`value` rows
as outer properties. Central definition references resolve within the ordinary
definitions file; hidden identity files are not needed to interpret these rows.
Fixed structs with no actionable
members, including the current easing/timecode shapes, are omitted through the
shared property projection; their native state is preserved. Empty growable
containers and selectable null owned references remain visible. This does not
establish editing native details controls outside the reflected field contract.
Each section also contains its
`range` and a `channels` map keyed by native readable names. Each channel contains
a `keys` map. Channels are fixed native members: adding or removing channel names
is rejected before writing. Edit or clear the keys inside the chosen channel.
The collection references `channel_definitions` and `key_definitions` indexed by readable track and channel
name, and `section_definitions` indexed by readable track name. Resolve the selected
key or section definition. The section template contains the
complete native channel set with empty keys, with identical templates deduplicated.
Add a map entry
using that template, remove an existing entry to delete it, or use an empty map
to clear the channel. Omitted record fields are preserved, including nested
`time` and `rate` members. Machine key identities and clock identity stay hidden.
Import preserves existing key values, interpolation, tangents and binding GUIDs;
the native channel orders keys by time. Value edits, moves across a neighboring
key, add/remove, and public clear followed by reload and new addition have been
verified through independent disk reload and fresh export. Section add/remove,
range updates, and clear followed by reload and new addition use the same
ordinary collection contract. Existing sections keep their full channel state,
and unrelated tracks and binding GUIDs are preserved. Omitted section fields
retain captured values; new sections use the exported template and inherited
clock defaults. Section, channel and key identities stay hidden, and separate per-section
or per-key files are no longer parallel write surfaces. Separate per-track structure
files have likewise exited in favor of the enclosing track collection. Ordinary
`section.keys` has exited; both single- and multi-channel sections use
`section.channels.<name>.keys`.
Section bounds support `open`, `inclusive` and `exclusive` independently on
each side. An open bound omits `point`; changing its kind to open removes the
captured point, while explicitly including a contradictory point is rejected.
Changing back to a bounded kind uses the exported template and inherited clock
defaults, so a sparse point can provide just its tick. Missing fields in an
unchanged branch retain their existing values. The shared section definition
lists the allowed kinds and required members.
Native-menu-created infinite Float sections support ordinary key editing and
range changes through save/reload, preserving the original bound objects in
the same world context. This does not establish saving or restarting that world.
Existing Float track rename/delete/clear has been verified through independent
reload, preserving survivor channels and unrelated bindings, including original
actor/component references in the same preview world. These checks do not establish
other channel types, binding structural edits, arbitrary
collection reordering, or saving/restarting the bound world.
New-track creation uses the separate candidate-based path described above.
If staging or final readback fails, saved root-property updates restore the
prior unsaved in-memory state and the original disk contents separately.
The same recovery has been verified for existing key-value, cross-order
key-time, key add/remove, section add/remove and open-range updates rejected after save and reload, including
owned track and section state. Track rename/deletion recovery also verifies the
desired saved and reloaded state before rejection, then separately restores the
complete dirty in-memory owned state and the different original disk contents.

Float and Double share numeric key capture and handle-preserving mutation.
Double values retain native double precision; capture does not narrow them to
float. The shared ScalarKey/ScalarSection definitions describe editable fields,
while new sections inherit their native type from the captured parent track.
Each numeric key exposes editable interpolation and tangent fields in `properties`,
using the common reflected struct codec and exported property/enum definitions.
`value_lexeme` remains the sole key-value field; `properties.fields.Value` is rejected.
Sparse property edits preserve omitted native fields, including nested tangent
members. New keys use native defaults and the selected channel's exported key
template. This follows native key-details assignment; it does not implicitly run
the separate whole-channel auto-tangent menu operation. Property edits, curve
evaluation changes, invalid-input rejection and post-save/reload recovery have
dedicated numeric-channel verification.

Each numeric channel also exposes `default` and `properties`. Set a default with
`{ is_set: true, value_lexeme: "6.25" }`; clear it with `{ is_set: false }`.
An omitted default preserves its current state. Clearing removes the prior value;
explicitly supplying a value with `is_set: false` is rejected. An unset default is
distinct from zero and does not restore the section's original default. Native
Float/Double precision is retained. Channel `properties` exposes only
`PreInfinityExtrap` and `PostInfinityExtrap` through shared enum definitions;
private key storage and a second default-value property are not editable.
The channel definition describes these branches and native defaults. A mixed
Transform case verifies default set/clear and no-key evaluation, extrapolation
outside both ends of the key range, independent reload and late failure recovery.
Other channels, keys and bindings remain intact; Float native checks also verify
that changing settings preserves the original key handle and complete value.

String channels use `value_type: string` and exact text in `value_lexeme`, including
empty strings, Unicode, quotes and newlines. They share the same key collection,
time, native templates and transaction path. A set empty-string default differs
from an unset default. String channels expose no invented tangent or extrapolation
properties. Mixed String/Float/Bool public editing, native section templates,
independent reload, complete non-target state and real bindings have been verified;
late recovery observes persisted edited text before rejection and restores the
original dirty memory and distinct disk state.

ObjectPath keys use `value_type: object_ref` (or `class_ref` for native class
properties) and `value: { path: "..." }`; `value: { path: null }` is a valid null
key. Resolve the centralized `value_definition` for the allowed class. Do not
also supply `value_lexeme`. Defaults use `{ is_set: true, value: { path: "..." } }`
or `{ is_set: false }`. Native null defaults mean unset, so `true` with a null
reference is rejected. New references use the shared property codec's resolution
and class checks; unchanged references, including existing dangling soft paths,
are preserved without capture loading them. New missing or wrong-class references
are rejected. Native section templates inherit the track's class context.
External asset-reference edits, null keys, time/collections/defaults, independent
reload and late recovery have been verified with complete non-target state and
real bindings preserved. Class-valued tracks also have public directory verification
using registered native classes: valid and wrong-class selection, class metadata,
null keys, defaults and section templates persist through independent reload.
Sequence-owned references and cross-world loading are outside this coverage.

Bool channels use the same key collection, time, default and transaction path.
Their keys use `value_type: boolean` and `value_lexeme: "true"` or `"false"`;
numeric coercion and invented key tangent properties are rejected. A set default
of false differs from an unset default. Resolve the exported `LevelSequenceScalar*`
definitions by their actual readable refs; each native channel supplies its own
key defaults. A mixed Bool/Float asset has verified key edits, movement, deletion,
clear/re-add, default set/clear, native section-template creation, evaluation,
independent reload and late recovery with unrelated state and real bindings intact.
Bool extrapolation follows native UE behavior: Linear returns the endpoint value,
and CycleWithOffset follows its cycle path rather than performing numeric offsets.
Integer channels share the same primitive path with `value_type: integer` and
strict signed int32 decimal lexemes for keys and defaults. Fractions, exponents,
booleans and overflow are rejected before writing. `bInterpolateLinearKeys` is
editable through channel properties; evaluation retains UE's native rounding and
extrapolation behavior. A mixed Integer/Float/Bool case verifies boundaries,
negative values, key collections, default set/clear, interpolation, native section
templates, independent reload and late recovery.

Byte channels without an Enum use integer key/default lexemes in `0..255`.
With an Enum, keys use `value_type: enum` and native enum names in `value_lexeme`;
defaults use the same names. Resolve `value_lexeme_definition` for the shared
enum type and candidates. Unknown names, numeric substitutes and out-of-range
bytes are rejected. Existing unnamed values export an empty name: leaving it
unchanged or omitted preserves the captured native value, while choosing a valid
name replaces it. New values cannot use that empty preservation form. If native
zero is unnamed, `value_lexeme_requires_selection` marks the key template as
requiring an explicit enum selection. New sections inherit the track's Enum;
editing does not replace its enum type. Named selection, unnamed old-value
preservation, byte bounds, defaults, native templates, independent reload and
late recovery have been verified. The enum fixture uses a registered native Enum;
Sequence-owned embedded enum objects are not covered.
Color and Vector tracks reuse the same Float/Double value, key, default and
transaction path. New Vector sections inherit the captured track's actual 2–4
channel dimension; missing or invalid dimension context is rejected before native
section creation. Color uses its native four-channel layout. Mixed Color,
two-channel FloatVector and three-channel DoubleVector edits and section templates
have verified complete unaffected channels, real bindings and independent reload;
Vector late recovery observes the edited clean reloaded state before rejection
and restores dirty memory and the distinct original disk state. This does not
establish arbitrary property-track support or validate every candidate-based
track creation context.
A mixed Float/Double asset has verified Double value/time changes, key deletion
and addition, clear/re-add, and new Double sections through active export/import
and independent reload. Existing interpolation, tangents, defaults, non-target
Float/Double state and real bindings in the same world remain intact. Double late
failure recovery observes the saved change before rejection and restores dirty
memory and original disk separately.

Transform sections use the same proxy enumeration and numeric mutation path for
nine named Double channels and the Float Weight channel. A mixed asset has
verified selected-channel value/time and key collection edits, clear/re-add,
creation directly from the exported section template, independent reload and late
failure recovery. The other channels, full tangents/defaults, TransformMask,
non-target objects and real bindings are preserved. Constraint channels, channel
overrides and unsupported value types are not silently skipped. These Transform
editing checks do not establish new-track creation; creation uses the separate
candidate-based path described above.

The thin CLI uses the same current command contract. Use command discovery and
usage for its invocation details; there is no Python-side Sequence/HJSON
business implementation.
