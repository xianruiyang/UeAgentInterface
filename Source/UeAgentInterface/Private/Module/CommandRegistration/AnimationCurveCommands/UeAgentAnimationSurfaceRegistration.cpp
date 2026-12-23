#include "Module/CommandRegistration/Active/UeAgentActiveCommandComposition.h"
#include "Core/Contract/UeAgentCommandJson.h"
#include "Domains/Animation/Analysis/UeAgentAnimationSurfaceAnalysis.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::Module::CommandRegistration::AnimationSurfaceQuery
{
    using namespace Active;
    using namespace CommandContract;
    using namespace CommandEdge;
    namespace
    {
        const FString Command = TEXT("animation.sequence.surface_intersections");
        const FString Owner = TEXT("animation-sequence-surface-analysis");

        FUeAgentCommandDeclaration Declaration()
        {
            FUeAgentCommandDeclaration D;
            D.CommandId = Command;
            D.PublicOwner = Owner;
            D.PythonNamespace = TEXT("animation");
            D.PythonFunction = TEXT("sequence_surface_intersections");
            D.ContractVersion = 2;
            D.Availability = EUeAgentCommandAvailability::Enabled;
            D.SideEffect = EUeAgentCommandSideEffect::None;
            D.StateLayers = {TEXT("editor_state")};
            D.InputFields = {
                {TEXT("sequence"), TEXT("string"), true, false, TEXT("AnimSequence package or object path.")},
                {TEXT("skeletal_mesh"), TEXT("string"), true, false, TEXT("Target SkeletalMesh package or object path.")},
                {TEXT("lod"), TEXT("integer"), true, false, TEXT("Zero-based target mesh render LOD.")},
                {TEXT("start_frame"), TEXT("number"), false, false, TEXT("Inclusive first model frame, default 0.")},
                {TEXT("end_frame"), TEXT("number"), false, false, TEXT("Inclusive last model frame, default sequence endpoint.")},
                {TEXT("step_frames"), TEXT("number"), false, false, TEXT("Spacing in model frames, default 1. Fractional frames are supported.")},
                {TEXT("event_limit"), TEXT("integer"), false, false, TEXT("Number of strongest events to return per kind, default 12. Zero returns counts.")},
                {TEXT("tolerance_cm"), TEXT("number"), false, false, TEXT("Positive linear geometric tolerance in cm, default 0.00001.")},
                {TEXT("volume_error_cm3"), TEXT("number"), false, false, TEXT("Target interval width for overlap volume in cubic centimeters per pose, default 1.")},
                {TEXT("volume_max_refinements"), TEXT("integer"), false, false, TEXT("Maximum four-way boundary refinements per pose, default 2048. Zero uses the initial patches.")}
            };
            D.ResultFields = {
                {TEXT("sequence"), TEXT("string"), true, false, TEXT("Resolved sequence.")},
                {TEXT("skeletal_mesh"), TEXT("string"), true, false, TEXT("Resolved target mesh.")},
                {TEXT("lod"), TEXT("integer"), true, false, TEXT("Analyzed render LOD.")},
                {TEXT("coverage"), TEXT("object"), true, false, TEXT("Sample range, grid, geometry, candidate counts and deformation limits.")},
                {TEXT("crossing_pair_samples"), TEXT("number"), true, false, TEXT("Transverse triangle-pair observations across samples.")},
                {TEXT("coplanar_pair_samples"), TEXT("number"), true, false, TEXT("Positive-area coplanar triangle-pair observations.")},
                {TEXT("contact_pair_samples"), TEXT("number"), true, false, TEXT("Remaining point or edge contacts excluding shared indexed features.")},
                {TEXT("crossings"), TEXT("object"), true, false, TEXT("Grouped events ranked by peak summed intersection length in cm.")},
                {TEXT("local_crossing_review"), TEXT("object"), true, false, TEXT("Transverse contours ranked by each side's affected share of its skin-weighted area, with geometric review priority, uncertainty and omitted counts.")},
                {TEXT("coplanar_overlaps"), TEXT("object"), true, false, TEXT("Grouped events ranked by peak summed coplanar area in cm2.")},
                {TEXT("overlap_volume"), TEXT("object"), true, false, TEXT("Closed-shell coverage, overlap and occupied-union bounds in cm3, sampled peak overlap as a percentage of the same pose's occupied volume, and overlap-boundary bone evidence.")}
            };
            D.Errors = {{TEXT("animation_surface_analysis_failed"), TEXT("See the affected argument and reason for an unavailable input or sample.")}};
            D.Purpose.Summary = TEXT("Measure self-intersections on the CPU-skinned triangle surface of a SkeletalMesh playing an AnimSequence.");
            D.Purpose.Target = TEXT("One animation sequence and one compatible skeletal mesh render LOD.");
            D.Purpose.Preconditions = {TEXT("Editor, uai:query, readable render geometry and default skin weights.")};
            D.Purpose.ParameterGuidance = TEXT("Select sequence, skeletal_mesh and lod. Set start_frame, end_frame or step_frames to examine a frame range or subframes.");
            D.Purpose.ResultGuidance = TEXT("Read local_crossing_review for local structural review by affected share on each side. Read overlap_volume.relative_overlap for whole-shape overlap, and crossings for the absolute line-length ranking.");
            D.Purpose.FailureGuidance = TEXT("Check the indicated asset, render LOD or frame bounds.");
            D.Purpose.SideEffectGuidance = TEXT("Read-only analysis with an unregistered transient skinning component. No authored state is changed.");
            D.Purpose.MinimumExample = TEXT("client.animation.sequence_surface_intersections(sequence, skeletal_mesh, 0, step_frames=2)");
            D.Purpose.Keywords = {TEXT("animation"), TEXT("mesh"), TEXT("self intersection"), TEXT("penetration"), TEXT("clipping")};
            D.Purpose.Synonyms = {TEXT("animation surface collision"), TEXT("self penetration"), TEXT("coplanar overlap")};
            D.Purpose.RelatedFlows = {TEXT("animation.sequence.pose.sample")};
            return D;
        }

        class FHandler final : public IUeAgentExactCommandHandler
        {
        public:
            const FString& GetCommandId() const override { return Command; }
            const FString& GetPublicOwner() const override { return Owner; }
            FUeAgentCommandResult Submit(const FUeAgentCommandRequest& Request, const Contract::FUeAgentCallerContext& Caller,
                const TSharedRef<Contract::IUeAgentCancellationSignal>& Cancellation) override
            {
                Contract::FDiagnostic Error;
                TSharedPtr<FJsonObject> Params;
                if (!Caller.IsValid() || !Caller.GetAuthorityScopes().Contains(TEXT("uai:query")) || !IsInGameThread())
                    Error = Contract::FDiagnostic::Failure(TEXT("animation_surface_analysis_failed"), TEXT("The query requires editor game-thread access and uai:query authority."));
                else if (Json::TryParseObject(Request.GetParamsJson(), Params, Error))
                {
                    auto Result = MakeShared<FJsonObject>();
                    FString Payload;
                    if (AnimationSurface::Analyze(*Params, [&]{ return Cancellation->IsCancelled(); }, *Result, Error) &&
                        Json::TryCanonicalize(Result, Payload, Error)) return FUeAgentCommandResult::Success(Request, MoveTemp(Payload));
                }
                return FUeAgentCommandResult::Failure(Request, TEXT("{}"), MoveTemp(Error));
            }
        };

        class FContribution final : public IUeAgentActiveCommandContribution
        {
        public:
            const FString& GetContributionId() const override { return Owner; }
            void CollectDeclarations(TArray<FUeAgentCommandDeclaration>& Out) const override { Out.Add(Declaration()); }
            bool CreateHandlers(TSharedRef<const CommandRegistry::FUeAgentImmutableCommandRegistry>,
                TArray<TSharedRef<IUeAgentExactCommandHandler>>& Out, Contract::FDiagnostic& Error) const override
            {
                Out.Add(MakeShared<FHandler>()); Error.Reset(); return true;
            }
        };

        const FUeAgentActiveCommandContributionFactoryRegistration Registration(TEXT("animation-sequence-surface-analysis"),
            [](TSharedPtr<IUeAgentActiveCommandContribution>& Out, Contract::FDiagnostic& Error)
            {
                Out = MakeShared<FContribution>(); Error.Reset(); return true;
            });
    }
}
