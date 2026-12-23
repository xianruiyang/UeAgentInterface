# T56 Animation curve command authority

For Blend Space choose the 1D or 2D folder factory and supply `create.inputs.skeleton`. Edit its axes and samples in the draft and commit with `asset.apply`. Native sampling still uses `animation.blend_space.sample`.

Current default methods:

```python
client.animation.blend_space_sample(...)
client.animation.sequence_pose_sample(...)
client.animation.sequence_root_motion_analyze(...)
client.animation.sequence_surface_intersections(...)
```

For unknown command names or parameter shapes, follow [public command discovery](../../../../UeAgentInterfaceCMD/docs/PYTHON_SDK_AND_CLI.md#command-discovery). The animation-curve command owner delegates durable
mutations and read/sample analysis to the common services and native mechanics.
The SDK contains no animation, sampling, timebase, or spatial conversion
business.

The common descriptor-to-command projection preserves each parameter's full
schema through the manifest and generated SDK. Read it on demand with
`ueagentinterfacecmd describe animation.sequence.pose.sample --parameter input`
or `uai.describe_command(...)`; `--pointer /properties/time_point` selects the
point shape. The same metadata path covers root-motion ranges and other domains.
Input diagnostics include the failed keyword's `expected` constraint without
changing validation rules or error codes.

BlendSpace definitions, AnimSequence bone tracks/curves/events/metadata, and
Montage structure use ordinary HJSON workspace export/import. Missing Montage
targets can be created with `import_inline`. Their former typed mutations and
asset `read` commands are dormant compatibility identities, not default named
SDK methods. Pose, root-motion and BlendSpace sampling remain separate active
queries; workspace export does not replace evaluation.

AnimSequence pose/root-motion query points use the exact native clock
`animation_sequence:<full UObject path>` and the asset's native frame rate.
Root-motion analysis requires explicit lower and upper points; open bounds are
not an implicit full-animation range. Obtain duration/frame rate from the current
asset document and specify the intended interval. Semantic time errors identify
the required clock/rate/bounds rather than reporting a missing readback.

`animation.sequence.pose.sample` reads raw bone tracks by default. The optional
`input.skeletal_mesh` selects compressed playback of the saved AnimSequence on
a compatible target mesh. The observed state identifies the mesh and reports
`sample_mode=compressed` and `pose_space=bone_local`. Each selected transform
is relative to its mesh parent. Unavailable compressed playback returns a diagnostic.

Timebase/frame and semantic_frame_id/unit/basis_evidence/conversion_chain remain
explicit. Terminal writes require independent persisted readback. Prewrite
failures leave no residue; unknown state is reconciled. Cleanup is bounded to
owned fixtures and independently verified.

## Animated surface intersections

`animation.sequence.surface_intersections` evaluates one AnimSequence on an explicit
SkeletalMesh and render LOD. Both assets accept UE package or object paths.

```python
result = client.animation.sequence_surface_intersections(
    sequence="/Game/UAI/Animation/WalkCycleSol/AS_Manny_WalkCycleSol",
    skeletal_mesh="/Game/Characters/Mannequins/Meshes/SKM_Manny_Simple",
    lod=0, start_frame=0, end_frame=12, step_frames=0.5, event_limit=4,
)
```

Frames use the sequence data model's rate. The defaults sample the whole
sequence at one-frame steps, including both endpoints. A single frame uses
equal bounds. Positive fractional steps can examine motion between earlier
samples. Each result covers precisely the sampled poses. `coverage` gives the
frame rate, range, step, sample count, triangle count, degenerate face samples
skipped and number of candidate triangle pairs.

`coverage.timing_seconds.total` measures server wall time. The game thread
finishes pending compression for the selected sequence only, then poses and
skins each sample. `compression_ready_at_load` and `compression_ready_at_scan`
in `coverage` report UE's compressed-data validity flag at those two points.
Neither flag identifies forced raw playback or a retargeting override.
`load_and_build` includes `compression_within_setup`, topology, the initial BVH
and pose setup. `pose_and_skin` is the sampled UE work. Independent geometry
tasks have private scratch arrays. `coverage.geometry_lanes` is the batch width,
limited by sample count, workers and available memory. Aggregation uses
sample order. `geometry_wall` measures elapsed geometry time. Stage counters
(`bounds_and_refit`, `traversal_and_intersections`, `volume_and_boundary_bones`
and fold work) may overlap across samples. Do not add these to elapsed time.
`aggregation_and_witnesses` accounts for remaining assembly. SDK calls also
include dispatch, serialization and transport.

Crossings require a transverse intersection segment. Coplanar overlaps require
positive area; other point and edge contacts are counted separately.
Ordinary shared indexed edges and vertices are omitted. Folded or overlapping
faces can still report within a single connected shell or bone region.
`tolerance_cm` defaults to 0.00001 and controls plane, segment and degeneracy
tests. The minimum coplanar area is its square in cm².

Each face gets the bone with the largest sum of its three vertices' skin
weights. Consecutive sampled hits with the same bone pair and kind form one
event. Each kind returns its total event count and the strongest `event_limit`
events (default 12). Each event gives its start, end and peak frame, the peak
pair count, and either summed intersection length (cm) or summed overlapping
area (cm²) at that pose. These sums count triangle pairs and can include
coincident contributions. The peak witness identifies the largest contributing
pair by render triangle, section and mesh-component-space position in cm.

When both crossing triangles can be located, `peak_witness.material_hint` maps their shared **posed** midpoint back to two possibly different **reference** points. Each side uses its triangle's barycentric coordinates, interpolated dominant influence (`from_bone`, `target_bone`, and corresponding `*_skin_share`) and inverse bind matrix. `from_cm` and `target_cm` are in those bones' reference frames. An event's region label or integral weight ranking can differ from the local owner at this one point.

`face_radius_cm` is the larger of the two maximum distances to the three reference vertices. It measures the faces' extent, not penetration or required clearance. For distinct owners with opposing, oriented render normals the optional `direction` is the unit difference of target and source normals in the target bone's posed rotation frame. Check the selected side before using it. A fold or reversed normal may give an unsuitable separation direction. No direction is inferred from an unoriented or degenerate pair. These fields neither change collision classification nor enable correction.

For each side of a crossing event, `peak_line_bones_a` and `peak_line_bones_b`
rank the six largest bone contributions at the event peak. Each segment's cm
are distributed by the mesh skin weights interpolated at its midpoint, the
integral average for linear weights along a segment. Side A/B follow the
reported bone regions, with render triangle order breaking ties within one
region. `crossings.sampled_bone_influence` accumulates the same evidence
across all sampled crossings, allocating half of each segment to each side.
Each fraction uses the full score across all bones in its group. Bone weights
describe mesh participation and do not diagnose which animation key caused it.

`adjacent_skin_folds` is the compatibility name for local folds on **any bone pair**. `raw_length_cm` sums the original transverse crossings over the sampled poses. `accepted_length_cm` sums the proven fold portions and `effective_length_cm` sums the remainder. The ordinary `crossings` events and `local_crossing_review` consume the effective segments. Closed-shell volume uses the original posed geometry.

The query uses the requested mesh and LOD. `adjacent_skin_folds.physics_asset` identifies the mesh's effective PhysicsAsset. Each side's barycentric coordinates map the posed intersection back to its reference triangle. For each interval the admissible path length is `scale_multiplier` (currently 1) times the smaller of `half_thickness_a_cm` and `half_thickness_b_cm`, taken from the local reference-scaled collision shapes. A path can follow the continuous reference surface or pass through a verified mating region with facing surfaces, positive overlapping area and a gap within geometric precision. This also covers separately weighted parts and nonadjacent bones. Reference-position proximity or an oblique intersection alone supplies no mating path.

Each `bone_pairs` row gives its `part_a`, `part_b` and sampled lengths. Optional `accepted_witness` and `retained_witness` describe representative original lines. Each records the frame, render triangles, posed endpoints in mesh-component cm, barycentric coordinates on both sides, and its own raw, accepted and effective lengths. Both witnesses can refer to the same partly accepted line. `event_limit` limits the listed rows. The counts and measured lengths cover the full selection.

Read `intervals[]` in order from the original line's start (fraction 0) to its end (1). Each interval has `from_fraction`, `to_fraction` and `classification`. A `verified_reference_path` includes `shape_a`, `shape_b`, the two half-thicknesses and a certified `surface_path_upper_cm`. A `reference_distance_exceeds_scale` interval has a proven distance lower bound above the local scale. `missing_reliable_local_shape`, `no_certified_reference_path` and `unproven_at_geometric_precision` identify different evidence gaps. All of these retained portions contribute to the effective length.

### Local crossing review

`local_crossing_review` ranks actual transverse contours by their affected
share on each side. Its `event_limit` is independent of the absolute length
ranking in `crossings`. Each row supplies a witness triangle on each sheet,
position in cm, sampled interval and the reviewed pose. The
`event_counts` and `omitted_counts` cover the full sampled range even at
limit zero. Coplanar contact stays in its original contact category.

Segment ends first join across corresponding material faces and edges on
both sheets at the geometric tolerance. For two unpaired ends on verified
sheets, exact orientation tests can identify a unique shared pair of source
vertex, edge or face features and establish each endpoint's position along
its measured segment. Only two previously empty slots can be joined by this
supplement. Ambiguous matches remain unresolved. Unique shared triangle pairs
continue a contour between consecutive samples. Ambiguous continuations and
split or merged contours start separate observations. Each side's line
determines a normalized bone-weight mixture. The support area is the posed
area of that shell weighted by this mixture. A resolved overlap-boundary
patch contributes to the lower affected area when its interior changes
across this contour alone. Connected whole active faces can contribute when
their boundary reaches one identified side. Competing owners, coincident
active sheets and unresolved clipping area contribute to the possible area.
An incomplete contour keeps a full-support upper bound. Open or unusable
shells can supply a crossing witness with unavailable local extent.

The two area percentages divide the affected bounds by each side's own
support area. `priority_review` means at least one side has a lower bound
of 5% or more. `light_observation` means both upper bounds are at most 1%.
For a sole closed contour between exactly two verified embedded shells, the
existing common-volume upper bound also bounds the event's share of each
shell volume. When both volume shares are at most 0.1%, a broad thin
overlap is recorded as a light observation with its area evidence intact.
`regular_review` means the larger of the two area percentages lies wholly
between 1% and 5%. `above_light_extent_unresolved` means at least one
side is proven above 1%, while the available evidence leaves open whether
the event reaches 5%. `extent_unresolved` means that a greater-than-light
extent has yet to be established. In the bounded list, confirmed priority
events come first. Both above-light categories follow, ranked together by
the larger certified side lower bound. Then come the remaining unresolved
events and light observations.

Across consecutive matched samples, `priority` reports the strongest
established degree. A priority sample qualifies the event for priority
review. A sample above 1% keeps that evidence visible even when another
sample has unknown extent. If the latter could reach 5%, the event's upper
degree remains unresolved. Light observation requires all matched samples
to qualify. `peak_frame`, its side measurements and `peak_sample_priority`
identify the actual representative sample. `sample_counts` retains the
other samples' individual classifications.

When the full event list omits confirmed above-light events, a positive
`event_limit` also returns up to two compact `omitted_locators`. The first is
next in the full list's order. The second maximizes the smaller of the two
sides' certified affected areas in cm² at the representative sample. This
selection exposes a broader footprint alongside small high-percentage
regions. The area selection requires positive lower bounds on both sides
and leaves the severity classification unchanged. A single event selected
both ways carries both `selection` reasons. Located events still count in
`omitted_counts`. For details, repeat the same mesh and LOD at `peak_frame`
with a larger limit and match the two render triangle IDs or the witness
position in mesh component space (cm). Each side's `lead_line_bone` names
the strongest skin-weight contributor along that contour. Side intervals
describe the representative sample. With a zero limit, only counts are
returned for local events.

Per-side areas distinguish directly cut patches, connected whole faces and
adjacent whole-face components withheld for competing owners or an uncertain
frontier. These last two diagnostic areas can be shared by observations and
are excluded from every affected lower bound. Endpoint counts distinguish
missing continuations from ambiguous ones.
These are structural review priorities. A broad patch can occupy a very
thin layer, especially where the local volume share is unavailable. Judging
visible impact requires the shot's camera, pose and view.

### Shared occupied volume

`overlap_volume.coverage` gives the scope of the volume result. A shell must
have two oppositely oriented faces on every edge and one connected face fan
at each vertex. Render seams may be joined when their verified source points,
reference positions and ordered global skin influences match. The query checks
that the rejoined vertices actually coincide in each pose. It reports open,
nonmanifold, inconsistently oriented and pose-excluded shells. A result with
`verified_closed_subset_only` covers just those shells. With
`no_verified_closed_shell`, the numerical volume fields are absent.

The volume in cm³ counts each point once wherever the sum of the absolute
integer winding numbers of the eligible shells is at least two. This includes
complete containment by another shell and same-shell folds with winding
magnitude at least two. Oppositely oriented layers within one shell can cancel
in its winding number. Contact alone occupies zero volume. When a positive
upper bound still accompanies zero lower bound, positive volume remains
unresolved at the reported precision.

The algorithm integrates the boundary of the occupied region. On a triangle
cut by another surface it divides the face along the intersecting plane, or
the edges of a coplanar triangle. It integrates disjoint inner polygons with
a verified winding classification and shares coincident boundary contributions.
Any uncovered strip, unclassified area and numerical allowance remain in the
volume bounds. Complete containment uses the same winding classification.
`volume_error_cm3` sets a target interval width per pose (default 1 cm³).
`volume_max_refinements` limits fallback four-way subdivisions per pose
(default 2048). The fallback handles faces where no polygon was resolved or
the local partition exceeded 64 regions. Increasing its budget only refines
those faces. A face with more than 128 cutters keeps its full uncertainty.
`samples_within_error` and `widest_sample_interval_cm3` report actual precision.

`sampled_peak_lower_cm3` and `sampled_peak_upper_cm3` bound the sampled
peak for the reported shell coverage. Their maximizing frames can differ.
`relative_overlap` reports what percentage of the occupied solid overlaps.
For each pose, the denominator is the volume in cm³ occupied at least once by
that pose's eligible closed shells. The numerator is the volume occupied at
least twice. Every location counts once in each applicable measure. Both
integrals reuse the same classified face patches. A verified closed subset
therefore gives a percentage for that subset. Multiplying every length by
ten multiplies both volumes by a thousand and leaves their ratio unchanged.

For a pose with overlap bounds [NL, NU] and occupied bounds [DL, DU], the
percentage lies between 100 NL/DU and the lesser of 100 and 100 NU/DL.
This requires DL > 0. The relative summary counts poses with a missing
closed shell or an unproved positive denominator. Its peak bounds maximize
the per-pose lower and upper percentages separately over measurable samples.
`lower_bound_pose` and, when different, `upper_bound_pose` give the
corresponding frames, both volumes and the percentage at each frame.
`peak_evidence` carries the same measures at the absolute volume's lower
peak. `upper_volume_peak_pose` gives them when its upper peak is elsewhere.
Bone influence scores describe the measured overlap lines or boundary area.

`possible_events` groups consecutive sampled poses with a positive upper
bound. Each run reports how many sampled poses have a positive lower bound.
`peak_evidence` describes the lower-bound peak frame. The boundary bone
scores use resolved triangle-patch area in cm² weighted by the interpolated
skin influences. They rank measured area contributions globally and list up to
twelve shells observed on the boundary, largest resolved area first. A containing shell may occupy the region
without supplying its boundary and then has no boundary bone score.
`unresolved_face_area_cm2` gives the surface area still unclassified.
Peak-frame diagnostics count faces cut in their interiors, failed winding probes
on uncut faces, saturated cutter lists, partitions that reached the region limit,
and total and unclassified polygon regions. `shared_vertex_opposite_ray_pairs`
counts pairs whose intersection was certified to be their shared vertex alone.

The query uses UE sequence pose evaluation and native CPU skinning of enabled
render sections with the LOD's default weights. Cloth simulation, morph target
displacement, Deformer Graph, post-process animation, physics and material WPO
are outside this coverage. It builds connectivity and a BVH once and refits
the BVH per pose. Time grows with samples, vertices, faces and overlapping BVH
candidates. Densely overlapping geometry can still produce quadratic candidate
counts. Bound the frame range for interactive queries on large meshes.
