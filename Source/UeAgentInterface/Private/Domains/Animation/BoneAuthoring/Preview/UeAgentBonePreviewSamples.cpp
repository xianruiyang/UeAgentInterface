#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentFormulaPlayback.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedPhysics.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentContactSurface.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionAnalysis.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMarkerReadback.h"
#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelSource.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"
#include "Engine/World.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "Components/SkeletalMeshComponent.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneOutput.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneTargetInputs.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowCurve.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneMotionEnvelope.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalProjection.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMarkerGroups.h"
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneRelations.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalTracking.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentVelocityTime.h"
#include "Animation/AnimSequence.h"
#include "Domains/Animation/Authoring/UeAgentAnimationSequenceStructure.h"
#include "Animation/Skeleton.h"
#include "Algo/BinarySearch.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieScenePossessable.h"
#include "Sections/MovieSceneSkeletalAnimationSection.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include "Algo/Reverse.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionContact.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"

namespace UE::UAI::BoneAuthoring::Preview
{
using namespace Input;
using namespace Source;
namespace
{
struct FAction
{
	FInputSelection Selection;
	int32 ChannelId = INDEX_NONE;
	int32 Predecessor = INDEX_NONE;
	int32 AngularProjection = INDEX_NONE;
	FString DriveGroup;
	int MarkerSlot = INDEX_NONE;
	double Weight = 1.;
	Models::FOperation Operation;
	FObject Local, Parent;
	Models::FCandidate Path, Timing;
	Trajectory::FTargetTrack Track;
	TArray<Trajectory::FRetainedGoalChange> GoalChanges;
};
// Bound curves cannot change their range. Keep the active action IDs in
// compiled order, even when a left limit or an added witness rewinds time.
// Only the owner moves this cursor, before dispatching immutable samples.
struct FActionSchedule
{
	struct FActionEdge { FRational At; int32 Action; bool Start; };
	TArray<FActionEdge> Events;
	TArray<int32> Active, External, Boundary;
	int32 Cursor=0;

	// A saved playback has authoring operations, but no fitted paths. Both use
	// the same release and handoff rules, without evaluating a curve to draw a dot.
	bool bSourceOnly = false;
	const FTimeWindow& RangeOf(const FAction& A) const
	{
		return bSourceOnly ? A.Operation.Use.Range : A.Path.Use.Range;
	}
	void Build(TConstArrayView<FAction> Actions, bool bFromSource = false)
	{
		bSourceOnly = bFromSource;
		Cursor=0;
		Events.Reset();
		Active.Reset();
		External.Reset();
		for (int32 I=0; I<Actions.Num(); ++I)
		{
			const auto& A=Actions[I];
			if (A.Selection.Reference.Kind==EReferenceKind::ExternalBone) External.Add(I);
			const auto Range=RangeOf(A);
			// Invalid pairs must still reach SampleTarget's existing diagnostic.
			if (!(Range.Begin<Range.End) || (!bSourceOnly && !Motion::SameTarget(A.Path,A.Timing)))
			{
				Active.Add(I);
				continue;
			}
			Events.Add({Range.Begin,I,true});
			Events.Add({Range.End,I,false});
		}
		Events.Sort([](const FActionEdge& A,const FActionEdge& B){return A.At<B.At;});
	}
	TConstArrayView<int32> At(FRational Time,bool Left)
	{
		auto Passed=[&](const FActionEdge& E){return Left ? E.At<Time : E.At<=Time;};
		auto Update=[&](const FActionEdge& E,bool Forward) {
			const int32 I=Algo::LowerBound(Active,E.Action);
			if (E.Start==Forward) Active.Insert(E.Action,I);
			else Active.RemoveAt(I,1,EAllowShrinking::No);
		};
		while (Cursor && !Passed(Events[Cursor-1])) Update(Events[--Cursor],false);
		while (Cursor<Events.Num() && Passed(Events[Cursor])) Update(Events[Cursor++],true);
		return Active;
	}
	// The release sample still belongs to the outgoing curve. A successor
	// on the same authored channel takes ownership of a shared knot.
	TConstArrayView<int32> FormulaAt(FRational Time, bool Left, TConstArrayView<FAction> Actions)
	{
		At(Time, Left);
		if (Left || !Cursor || !(Events[Cursor-1].At == Time)) return Active;
		Boundary = Active;
		for (int J = Cursor-1; J >= 0 && Events[J].At == Time; --J)
		{
			if (Events[J].Start) continue;
			const int K = Events[J].Action;
			if (!Active.ContainsByPredicate([&](int I) {
				return (Actions[I].ChannelId == Actions[K].ChannelId || Actions[I].Predecessor == K)
				       && RangeOf(Actions[I]).Begin == Time;
			})) Boundary.Insert(K, Algo::LowerBound(Boundary, K));
		}
		return Boundary;
	}
};
using FSignal=Dynamics::FRatioSignal;
struct FRole
{
	bool AutoAvoidance = DefaultAutoAvoidance;
	bool PhysicalSkin = false;
	TArray<Relations::FRequest> RelationRequests;
	TOptional<double> AutoContactGapCm;
	bool Periodic = false;
	TOptional<FTransform> LoopDelta;
	const Output::FSampleGrid* OutputGrid=nullptr;
	bool StepInterpolation = false;
	TUniquePtr<Output::FSampleGrid> DraftGrid;
	int32 DraftIntervals=0;
	TSharedPtr<TStrongObjectPtr<UAnimSequence>> DraftPlayback;
	TArray<int> MeshLods;
	FNode Row;
	FInputSnapshot Meta;
	TRange<FFrameNumber> Playback;
	FBinding *Bound = nullptr;
	FDefinitionInput *Definition = nullptr;
	TArray<FAction> Actions;
	FActionSchedule Schedule;
	FMarkerPlan Markers;
	TArray<Solve::Hard::FContact> Contacts;
	TArray<Solve::Hard::FFixed> MeshReferenceTranslations;
	TArray<FTemporaryRuleSet> Groups;
	TArray<FTimeWindow> GroupTimes;
	TArray<FSignal> Signals;
	TArray<Dynamics::FEffortRange> Effort;
	Input::FAssistance Assistance;
	TArray<FRational> Grid;
	TMap<FRational, FFrameTime> Observations;
	FNativeClip Output;
	FConstraintProgram Program;
	Trajectory::FNativeLayout Layout;
	Models::FFollowProfile Follow;
	TUniquePtr<Models::FBatch> Batch;
	TArray<FRational> FollowEdges;
	TArray<FRational> SoftSamples;
	int32 NextFollowEdge = 0;
	TArray<int32> ToFrozen;
	int64 NextHistoryFrame = 0;
	double GravityZ = 0.;
	TSet<FRational> Needed;
	bool Prepared = false, Persistent = false, ReferenceOnly = false;
};
bool Bad(AssetEdit::FIssue &Issue, const FPath &Key, FString Why)
{
	Issue = {TEXT("animation_bone_preview_unavailable"), MoveTemp(Why), Key};
	Issue.File = TEXT("animation.hjson");
	return false;
}
TArray<FString> Keys(const FNode &Node)
{
	TArray<FString> Names;
	if (const auto O = Node.Object())
		UaiJson::GetKeys(O->Values, Names);
	Names.Sort();
	return Names;
}
bool SampleTimes(FSourceValidator &V, FRole &R, int32 First, int32 Last)
{
	const auto F = R.Output.Rate;
	R.Grid.Reserve(Last - First + 1);
	for (int32 I = First; I <= Last; ++I)
	{
		FRational Offset, At;
		if (!FRational{I, 1}.Scale(F.Denominator, F.Numerator, Offset) || !R.Meta.Window.Begin.Add(Offset, At))
			return V.Fail(R.Row.At(TEXT("range")), TEXT("Sample time exceeds the native clock."));
		R.Grid.Add(At);
	}
	return true;
}
bool PrepareRole(FSourceValidator &V, FRole &R, TArray<FBindingRequest> &Requests);
bool SetDraftSupport(FSourceValidator& V,FRole& R,int32 First,int32 Last)
{
	R.Grid.Reset();
	if (!SampleTimes(V,R,First,Last)) return false;
	R.NextHistoryFrame=First;
	R.NextFollowEdge=Algo::LowerBound(R.FollowEdges,R.Grid[0]);
	R.Output.NativeStart=R.Grid[0];
	auto& Scope=R.Output.PreviewCoverage.GetValue();
	Scope.Support={R.Grid[0],R.Grid.Last()};
	R.DraftGrid->Window=Scope.Support;
	R.DraftGrid->Intervals=Last-First;
	FRational A,B;
	if (!V.Clock.AtRate(R.Grid[0],V.Clock.Tick,A) || !V.Clock.AtRate(R.Grid.Last(),V.Clock.Tick,B) ||
		A.Denominator!=1 || B.Denominator!=1 || A.Numerator<MIN_int32 || B.Numerator>MAX_int32)
		return V.Fail(R.Row.At(TEXT("output")),TEXT("The playback section boundaries do not land on native Sequence ticks."));
	R.Output.Ticks=TRange<FFrameNumber>(FFrameNumber(int32(A.Numerator)),FFrameNumber(int32(B.Numerator)));
	return true;
}
bool Grid(FSourceValidator &V, FRole &R, const TMap<FRational, FFrameTime> &Observations,
          TArray<FBindingRequest>& Requests,bool Retry,bool& Local)
{
	const auto O = R.Row.At(TEXT("output")), Rate = O.At(TEXT("sample_rate"));
	FFrameRate F = V.Clock.Display;
	if (Rate.Object())
		F = FFrameRate(Rate.At(TEXT("numerator")).Value->AsNumber(), Rate.At(TEXT("denominator")).Value->AsNumber());
	const auto Asset = O.At(TEXT("anim_sequence"));
	UAnimSequence* Existing=nullptr;
	if (Asset.Text() && FPackageName::DoesPackageExist(FPackageName::ObjectPathToPackageName(Asset.Value->AsString())))
	{
		Existing = LoadObject<UAnimSequence>(nullptr, *Asset.Value->AsString());
		if (!Existing || !Existing->GetDataModel())
			return V.Fail(Asset, TEXT("Existing output has no native data model."));
		FNativePhase::Observe(Existing);
		const auto NativeRate = Existing->GetDataModel()->GetFrameRate();
		R.StepInterpolation=Existing->Interpolation==EAnimInterpolationType::Step;
		if (Rate.Object() && int64(F.Numerator) * NativeRate.Denominator != int64(NativeRate.Numerator) * F.Denominator)
			return V.Fail(Rate, TEXT("Requested rate differs from the native output."));
		F = NativeRate;
	}
	R.Output.Rate = F;
	FRational Negative = R.Meta.Window.Begin, Length, Count;
	Negative.Numerator = -Negative.Numerator;
	if (!R.Meta.Window.End.Add(Negative, Length) || !V.Clock.AtRate(Length, F, Count) || Count.Denominator != 1 ||
	    Count.Numerator < 1 || Count.Numerator >= MAX_int32)
		return V.Fail(R.Row.At(TEXT("range")),
		              TEXT("The native animation requires a positive integral number of sample intervals."));
	int32 First = Count.Numerator, Last = 0;
	for (const auto &P : Observations)
	{
		if (!R.Meta.Window.Contains(P.Key))
			continue;
		FRational Delta, Index;
		if (!P.Key.Add(Negative, Delta) || !V.Clock.AtRate(Delta, F, Index))
			return V.Fail(O, TEXT("Output frame exceeds native clock precision."));
		const int32 Lower = Index.Numerator / Index.Denominator;
		First = FMath::Min(First, Lower);
		// A key already has its two one-sided rate/shape stencils below.
		// Only a genuine subframe needs the other interpolation endpoint.
		Last = FMath::Max(Last, Lower + int32(Index.Numerator % Index.Denominator != 0));
		R.Observations.Add(P);
	}
	if (R.Observations.IsEmpty())
		return true;
	auto *Bound = V.Bindings.Find(R.Output.Alias);
	if (!Bound || !Bound->Mesh)
		return V.Fail(R.Row, TEXT("The selected binding has no native skeletal mesh."));
	if (!PrepareRole(V,R,Requests)) return false;
	auto& Scope=R.Output.PreviewCoverage.Emplace();
	Scope.ExistingProfile=Existing!=nullptr;
	const int32 Intervals=int32(Count.Numerator);
	// A released channel carries velocity from previous accepted samples.
	if (First>0) Scope.Expansion=TEXT("motion_history");
	First=0;
	if (Retry || R.Periodic)
	{
		// Circular references have no independent incoming side.
		Scope.Expansion=Retry ? TEXT("local_support") : TEXT("loop");
		First=0;
		Last=Intervals;
	}
	else
	{
		// Preserve output interpolation on both sides of the observation.
		Last=int32(FMath::Min(int64(Intervals),int64(Last)+2));
	}
	TStrongObjectPtr<UAnimSequence> Clip(NewObject<UAnimSequence>(GetTransientPackage(),NAME_None,RF_Transient));
	Clip->SetSkeleton(Bound->Mesh->GetSkeleton());
	if (R.StepInterpolation) Clip->Interpolation=EAnimInterpolationType::Step;
	Contract::FDiagnostic Diagnostic;
	auto Valid = [&](int32 N) {
		return UeAgentAnimationAuthoring::ValidateSamplingEndpoint(Existing ? *Existing : *Clip.Get(),F,N,
		                                                           !Rate.Object(),Rate.Object().IsValid(),Diagnostic,
		                                                           nullptr,Existing==nullptr);
	};
	if (!Valid(int32(Count.Numerator)))
		return V.Fail(Rate.Object() ? Rate : R.Row.At(TEXT("range")), Diagnostic.PublicMessage, *Diagnostic.Code);
	if (Last - First != Count.Numerator && !Valid(Last - First))
	{
		Scope.Expansion=TEXT("compression_grid");
		// A small cut can end between compression samples although the complete authored window is valid.
		// Use the smallest directly validated native span, preserving every requested time and output key.
		int32 Step = int32(Count.Numerator), Remaining = Step;
		auto Reduce = [&](int32 Factor) {
			while (Remaining % Factor == 0)
				Remaining /= Factor;
			while (Step % Factor == 0 && Valid(Step / Factor))
				Step /= Factor;
		};
		for (int32 P = 2; int64(P) * P <= Remaining; ++P)
			if (Remaining % P == 0)
				Reduce(P);
		if (Remaining > 1)
			Reduce(Remaining);
		int32 LengthFrames = int32(FMath::DivideAndRoundUp(int64(Last - First), int64(Step)) * Step);
		if (!Valid(LengthFrames))
			LengthFrames = int32(Count.Numerator);
		Last = int32(FMath::Min(Count.Numerator, int64(First) + LengthFrames));
		First = Last - LengthFrames;
	}
	Local |= First!=0 || Last!=Intervals;
	R.DraftIntervals=Intervals;
	R.DraftGrid=MakeUnique<Output::FSampleGrid>();
	R.DraftGrid->Rate=F;
	R.DraftGrid->ReadCandidate=[Profile=TStrongObjectPtr<UAnimSequence>(Existing)](const FNativeClip& Native,TConstArrayView<FRational> Times,
	                                                     Output::FSampleGrid::FPlayedLocals& Locals,AssetEdit::FIssue& Issue) {
		return Output::ReadDraftCandidate(Native,Profile.Get(),Times,Locals,Issue);
	};
	R.OutputGrid=R.DraftGrid.Get();
	return SetDraftSupport(V,R,First,Last);
}
bool PrepareActions(FSourceValidator& V, FRole& R, const FNode& Row, const FSourceValidator::FExpanded& Expanded,
                    TArray<FBindingRequest>& Requests)
{
	for (const auto &T : Keys(Row.At(TEXT("targets"))))
	{
		const auto Target = Row.At(TEXT("targets")).At(T);
		TMap<const FJsonValue*, TSharedPtr<const Models::FRigidKnots>> Paired;
		for (const auto *C : {TEXT("position"), TEXT("orientation"), TEXT("scale")})
		{
			const auto Channel = Target.At(C);
			if (!Channel.Object())
				continue;
			FInputSelection Selection;
			if (!PrepareInput(V, Row, Channel.Key, Selection, R.Meta, Requests))
				return false;
			if (const auto* ChannelSpec=Expanded.Find(T)) Selection.Goal.Physical=*ChannelSpec;
			const int32 ChannelId = R.Actions.Num();
			for (const FString &Span : Keys(Channel.At(TEXT("active"))))
			{
				const auto Actions = Channel.At(TEXT("active")).At(Span).At(TEXT("actions"));
				for (const FString &Action : Keys(Actions))
				{
					FAction A;
					A.Selection = Selection;
					A.ChannelId = ChannelId;
					if (auto G=Target.At(TEXT("drive_group")); G.Text()) A.DriveGroup=G.Value->AsString();
					if (Channel.At(TEXT("weight")).Number())
						A.Weight = Channel.At(TEXT("weight")).Value->AsNumber();
					if (!Models::PrepareOperation(V, Row, Actions.At(Action).At(TEXT("model")).At(TEXT("path")).Key,
					                              A.Operation, A.Local, A.Parent))
						return false;
					if (A.Operation.Rigid)
					{
						auto& Shared = Paired.FindOrAdd(Actions.At(Action).Value.Get());
						if (!Shared) Shared = A.Operation.Rigid;
						else A.Operation.Rigid = Shared;
					}
					if (!R.Markers.Groups.IsEmpty()) A.MarkerSlot = R.Markers.Find(T,C);
					R.Actions.Add(MoveTemp(A));
				}
			}
		}
	}
	return true;
}
bool PrepareRole(FSourceValidator &V, FRole &R, TArray<FBindingRequest> &Requests)
{
	FNode Row = R.Row;
	const FString Alias = Row.Key[1];
	auto *Bound = V.Bindings.Find(Alias);
	if (!Bound || !Bound->Mesh)
		return V.Fail(Row, TEXT("No unique native mesh on this binding."));
	R.Bound = Bound;
	if (!V.BindingDefinition(Row.At(TEXT("skeleton_definition")), *Bound, R.Definition))
		return false;
	// Record the source while it is being resolved, including roles
	// discovered via another binding. Do not enqueue an observation-only turn.
	if (R.Definition)
	{
		FNativePhase::Observe(R.Definition->Asset);
		FNativePhase::Observe(R.Definition->Skeleton);
	}
	FSourceValidator::FExpanded Expanded;
	if (!V.ExpandTargets(Row,Expanded)) return false;
	if (!V.Assistance(Row.At(TEXT("assistance")), R.Meta.Window, R.Assistance)) return false;
	const auto Avoidance = Row.At(TEXT("auto_avoidance"));
	if (!ReadAutoAvoidance(Avoidance.Value, R.AutoAvoidance))
		return V.Fail(Avoidance, TEXT("auto_avoidance must be a boolean."));
	const auto Gap = Row.At(TEXT("auto_contact_gap_cm"));
	if (!ReadAutoContactGap(Gap.Value, R.AutoContactGapCm))
		return V.Fail(Gap, TEXT("Supply a finite nonnegative contact gap in centimeters."));
	if (R.AutoAvoidance) R.Output.TargetContactGapCm = R.AutoContactGapCm;

	if (!Relations::Read(V,Row,R.Meta.Window,R.RelationRequests)) return false;
	R.PhysicalSkin |= !R.RelationRequests.IsEmpty();
	if (R.AutoAvoidance || R.PhysicalSkin) R.MeshLods.Add(0);
	// The native observation precedes rule compilation. Only mesh-dependent declarations request a skin source.
	const TSharedPtr<FJsonObject> *Couplings = nullptr;
	if (R.AutoAvoidance && R.Definition->Fields->TryGetObjectField(TEXT("couplings"), Couplings))
		for (const auto &Entry : (*Couplings)->Values)
		{
			const TSharedPtr<FJsonObject> *Rule = nullptr;
			FString Type;
			int32 Lod;
			if (Entry.Value->TryGetObject(Rule) && (*Rule)->TryGetStringField(TEXT("type"), Type) &&
			    Type == TEXT("hand_intersection") && (*Rule)->TryGetNumberField(TEXT("lod"), Lod) && Lod >= 0)
				R.MeshLods.AddUnique(Lod);
		}
	R.Output.Alias = Alias;
	R.Output.Binding = Bound->Id;
	R.Output.NativeStart=R.Grid.IsEmpty()?R.Meta.Window.Begin:R.Grid[0];
	R.Output.Mesh = Bound->Mesh;
	// The new section is the only skeletal writer for this component inside its window.
	// Retain the complete mesh pose, including native bones with no authored channel.
	auto *Request = Requests.FindByPredicate([&](const auto &P) { return P.Alias == Alias; });
	if (!Request)
	{
		Request = &Requests.AddDefaulted_GetRef();
		Request->Alias = Alias;
	}
	Request->Definition = Row.At(TEXT("skeleton_definition")).Value->AsString();
	Request->bReferenceBase = Row.At(TEXT("base")).At(TEXT("source")).Named({TEXT("reference")});
	if (!Row.At(TEXT("base")).Value) Request->bReferenceBase=true;
	Request->Bones.Reset();
	for (const auto &B : Bound->Mesh->GetRefSkeleton().GetRawRefBoneInfo())
		Request->Bones.Add(B.Name);
	R.Meta.Owner = Alias;
	if (!ReadMarkerGroups(V, Row, R.Meta.Window, R.Markers)) return false;
	if (!PrepareActions(V, R, Row, Expanded, Requests)) return false;
	for (const FString &Name : Keys(Row.At(TEXT("contacts"))))
	{
		const auto Contact = Row.At(TEXT("contacts")).At(Name);
		FInputSelection Sel;
		const int32 First = R.Contacts.Num();
		if (!PrepareInput(V, Row, Contact.Key, Sel, R.Meta, Requests) ||
		    !Solve::Hard::FContact::ReadSet(V, Contact, Sel, R.Meta.Window, R.Contacts))
			return false;
		for (int32 I = First; I < R.Contacts.Num(); ++I)
		{
			const auto& C = R.Contacts[I];
			if (!R.Markers.Groups.IsEmpty()) R.Markers.Contacts.Add(R.Markers.Find(Name, TEXT("contact")));
			if (!C.Material) continue;
			if (C.Material->FromLOD >= 0) R.MeshLods.AddUnique(C.Material->FromLOD);
			if (C.Material->TargetLOD >= 0 && C.Reference.Kind == EReferenceKind::SameTreeBone)
				R.MeshLods.AddUnique(C.Material->TargetLOD);
		}
	}
	// PrepareInput can select the same bone through several targets. Collect each actual retained span once.
	R.Meta.Retained.Reset();
	for (const FString &Bone : Keys(Row.At(TEXT("bones"))))
		for (const auto &Field : Keys(Row.At(TEXT("bones")).At(Bone)))
		{
			const auto Node = Row.At(TEXT("bones")).At(Bone).At(Field);
			const auto Follow = Node.At(TEXT("follow"));
			for (const auto &Id : Keys(Follow))
			{
				const auto Span = Follow.At(Id);
				FTimeWindow W;
				if (!V.Range(Span.At(TEXT("range")), &R.Meta.Window, W))
					return false;
				R.FollowEdges.AddUnique(W.Begin);
				R.FollowEdges.AddUnique(W.End);
				const auto Segments = Span.At(TEXT("stiffness")).At(TEXT("segments"));
				if (Segments.Value)
					for (int J = 0; J < Segments.Value->AsArray().Num(); ++J)
					{
						FTimeWindow S;
						if (!V.Range(Segments.At(J).At(TEXT("range")), &W, S))
							return false;
						R.FollowEdges.AddUnique(S.Begin);
						R.FollowEdges.AddUnique(S.End);
					}
			}
			const auto Keep = Node.At(TEXT("keep_native"));
			if (Keep.Value)
				for (int32 I = 0; I < Keep.Value->AsArray().Num(); ++I)
				{
					FRetainedComponent K{FName(*Bone), FName(*Field)};
					if (!V.Range(Keep.At(I), &R.Meta.Window, K.Window))
						return false;
					R.Meta.Retained.Add(K);
				}
		}

	for (const FString &Name : Keys(Row.At(TEXT("temporary_limits"))))
	{
		const auto N = Row.At(TEXT("temporary_limits")).At(Name);
		FTimeWindow W;
		if (!V.Range(N.At(TEXT("range")), &R.Meta.Window, W))
			return false;
		R.Groups.Add({Name, N.Object().Get()});
		R.GroupTimes.Add(W);
	}
	for (const FString &Name : Keys(Row.At(TEXT("limit_signals"))))
	{
		FSignal S;
		S.Name = FName(*Name);
		const auto K = Row.At(TEXT("limit_signals")).At(Name).At(TEXT("keys"));
		for (int32 I = 0; I < K.Value->AsArray().Num(); ++I)
		{
			FRational T;
			if (!V.Time(K.At(I).At(TEXT("at")), T))
				return false;
			S.Keys.Emplace(T, K.At(I).At(TEXT("value")).Value->AsNumber());
		}
		R.Signals.Add(MoveTemp(S));
	}
	for (const FString& Motor:Keys(Row.At(TEXT("effort"))))
	{
		const auto Entries=Row.At(TEXT("effort")).At(Motor);
		for (const auto& Name:Keys(Entries))
		{
			auto& E=R.Effort.AddDefaulted_GetRef();
			E.Receiver=Motor;
			const auto S=Entries.At(Name), U=S.At(TEXT("usage"));
			if (!V.Range(S.At(TEXT("range")),&R.Meta.Window,E.Window)) return false;
			if (U.Number()) E.Usage=U.Value->AsNumber();
			else E.Signal=FName(*U.Value->AsString());
		}
	}
	auto AddWindow = [&](const FTimeWindow &W) {
		R.FollowEdges.AddUnique(W.Begin);
		R.FollowEdges.AddUnique(W.End);
	};
	for (const auto &A : R.Actions)
	{
		AddWindow(A.Operation.Use.Range);
		for (const auto &Key : A.Operation.Keys)
			if (Key.LockedTime)
				R.SoftSamples.AddUnique(*Key.LockedTime);
	}
	for (const auto &C : R.Contacts)
		AddWindow(C.Window);
	for (const auto& E:R.Effort) AddWindow(E.Window);
	for (const auto& Group : R.Markers.Groups) AddWindow(Group.Window);
	for (const auto &W : R.GroupTimes)
		AddWindow(W);
	for (const auto &K : R.Meta.Retained)
		AddWindow(K.Window);
	if (!R.Signals.IsEmpty())
	{
		// The freeze schedule needs the same compiled users as the solver.
		// Keep the whole curve for interpolation across group boundaries.
		FCompiledSkeletonDefinition Full;
		TArray<FName> Names;
		for (const auto& S : R.Signals) Names.Add(S.Name);
		if (!FCompiledSkeletonDefinition::Compile(*R.Definition->Asset,R.Bound->Mesh,{},Full,V.Issue) ||
		    !FConstraintProgram::Compile(MoveTemp(Full),*R.Definition->Fields,R.Groups,Names,R.Program,V.Issue))
			return false;
		for (int I=R.Signals.Num()-1; I>=0; --I)
		{
			const auto& Users=R.Program.SignalUsers[I];
			if (R.Effort.ContainsByPredicate([&](const auto& E){return E.Signal==R.Signals[I].Name;}))
			{
				for (const auto& K:R.Signals[I].Keys) R.FollowEdges.AddUnique(K.Key);
				continue;
			}
			if (Users.IsEmpty()) { R.Signals.RemoveAt(I); continue; }
			for (const auto& K : R.Signals[I].Keys)
				if (Users.ContainsByPredicate([&](int User) {
					if (User<0) return true; // derived coordinate
					const int Group=R.Program.Rules[User].Group;
					if (Group==INDEX_NONE) return true;
					const auto& W=R.GroupTimes[Group];
					return W.Begin<=K.Key && K.Key<=W.End;
				})) R.FollowEdges.AddUnique(K.Key);
		}
	}
	for (const auto& T : R.SoftSamples) R.FollowEdges.AddUnique(T);
	R.FollowEdges.Sort();
	V.Bindings.CollectTrackBindings(*Bound, R.Output.TrackBindings);
	return true;
}
void SelectOwner(FInputSnapshot &Snap, const FRole &R)
{
	Snap.Owner = R.Output.Alias;
	Snap.Window = R.Meta.Window;
	Snap.Retained = R.Meta.Retained;
}
bool Inside(const FTimeWindow &W, FRational At, bool Left)
{
	return Left ? W.ContainsLeftLimit(At) : W.Contains(At);
}
struct FAccepted
{
	const FCompiledSkeletonDefinition *Tree = nullptr;
	TArray<FTransform> Local;
	FTransform ComponentWorld;
	TMap<int32, FTransform> Component;
	FTransform Get(int32 J)
	{
		if (auto *Found = Component.Find(J))
			return *Found;
		const int32 P = Tree->Bones[J].Parent;
		const auto Value = P == INDEX_NONE ? Local[J] : Local[J] * Get(P);
		Component.Add(J, Value);
		return Value;
	}
};
using FConfirmed = TMap<FString, FAccepted>;
bool Confirm(FConfirmed &Frames, const FReference &Ref, FTransform &World)
{
	if (Ref.Kind != EReferenceKind::ExternalBone)
		return false;
	auto *Pose = Frames.Find(Ref.Binding);
	if (!Pose)
		return false;
	if(!Pose->Tree)return false;
	const int32 *J = Pose->Tree->IndexByName.Find(Ref.Bone);
	if (!J)
		return false;
	World = Ref.Anchor * (Pose->Get(*J) * Pose->ComponentWorld);
	return true;
}
// Same channel, two time laws. Prepare an exit before the first step so the
// predecessor does not brake to rest merely because the author split the action.
bool SameMotionReference(const FAction& A, const FAction& B)
{
	const auto& X = A.Selection.Reference;
	const auto& Y = B.Selection.Reference;
	return X.Kind == Y.Kind && X.Binding == Y.Binding && X.Bone == Y.Bone && X.Anchor.Equals(Y.Anchor, 1.e-9);
}
bool StopsAtEnd(const Models::FOperation& Op)
{
	FString Mode;
	return Op.HoldBegin.IsSet() || (Op.Intent && Op.Intent->TryGetStringField(TEXT("handoff"), Mode) && Mode == TEXT("stop"));
}
FVector EdgeRate(const Models::FOperation& Op, bool Start)
{
	const int I = Start ? 0 : Op.Keys.Num()-1, Step = Start ? 1 : -1;
	const auto& K = Op.Keys[I];
	double Length = 0.;
	FVector Direction = FVector::ZeroVector;
	for (int J=I+Step; Op.Keys.IsValidIndex(J); J+=Step)
	{
		const FVector Delta = Models::Data::Difference(Op.Use, Op.Keys[J-Step].Value, Op.Keys[J].Value, 3, Op.Axes);
		Length += Delta.Size();
		if (Direction.IsNearlyZero()) Direction = Delta.GetSafeNormal();
		if (!Op.Keys[J].LockedTime) continue;
		const double Dt = Op.Keys[J].LockedTime->AsDouble() - K.LockedTime->AsDouble();
		return Dt != 0. ? Direction * (Length / Dt) : FVector::ZeroVector;
	}
	return FVector::ZeroVector;
}
// Labels locate editable channels and diagnostics. They must not determine
// residual accumulation, the guide order or the IK branch selected at a tie.
// Set the order once before assigning marker slots, predecessors or pointers.
void OrderFormulaActions(TArray<FAction>& Actions, const FNode& Targets)
{
	TMap<int32, FString> Ties;
	auto Tie = [&](const FAction& A) -> const FString& {
		if (const auto* Cached = Ties.Find(A.ChannelId)) return *Cached;
		// Only concurrent curves on the same channel need a data tie-break.
		const auto Target = Targets.At(A.Operation.Use.SelectionSource[3]);
		auto& Text = Ties.Add(A.ChannelId);
		FJsonSerializer::Serialize(Target.Object().ToSharedRef(),
		    TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text));
		return Text;
	};
	Ties.Reserve(Actions.Num());
	Actions.StableSort([&](const FAction& A, const FAction& B) {
		const auto& X = A.Operation.Use;
		const auto& Y = B.Operation.Use;
		if (X.Bone != Y.Bone) return X.Bone.LexicalLess(Y.Bone);
		if (X.Channel != Y.Channel) return X.Channel.LexicalLess(Y.Channel);
		if (X.Range.Begin != Y.Range.Begin) return X.Range.Begin < Y.Range.Begin;
		if (X.Range.End != Y.Range.End) return X.Range.End < Y.Range.End;
		if (A.Selection.Reference.Kind != B.Selection.Reference.Kind)
			return A.Selection.Reference.Kind < B.Selection.Reference.Kind;
		if (A.Weight != B.Weight) return A.Weight < B.Weight;
		return A.ChannelId != B.ChannelId && Tie(A).Compare(Tie(B), ESearchCase::CaseSensitive) < 0;
	});
}
void PlanPassages(TArray<FAction>& Actions)
{
	TMap<FRational,TArray<int32>> Ending;
	for (int I=0; I<Actions.Num(); ++I)
		if (Actions[I].Weight > 0. && (Actions[I].Selection.Goal.Mode == EGoalMode::Exact ||
		                               Actions[I].Selection.Goal.Mode == EGoalMode::Direction ||
		                               Actions[I].Selection.Goal.Mode == EGoalMode::CameraProjection))
			Ending.FindOrAdd(Actions[I].Operation.Use.Range.End).Add(I);
	for (auto& B : Actions)
	{
		const auto& Next = B.Operation;
		const auto* Candidates = Ending.Find(Next.Use.Range.Begin);
		if (!Candidates || B.Weight <= 0.) continue;
		int Prior = INDEX_NONE;
		bool Ambiguous = false;
		for (const int J : *Candidates)
		{
			const auto& A = Actions[J];
			if (A.Selection.Goal.Mode != B.Selection.Goal.Mode ||
			    (A.Selection.Goal.Mode == EGoalMode::Direction &&
			     !A.Selection.Goal.DirectionAxis.Equals(B.Selection.Goal.DirectionAxis, 1.e-9))) continue;
			if (A.Selection.Goal.Mode == EGoalMode::CameraProjection &&
			    (A.Selection.Goal.CameraHFovDegrees != B.Selection.Goal.CameraHFovDegrees ||
			     A.Selection.Goal.CameraAspect != B.Selection.Goal.CameraAspect)) continue;
			if (A.ChannelId == B.ChannelId) { Prior = J; Ambiguous = false; break; }
			const auto& Prev = A.Operation;
			if (Prev.Use.Bone != Next.Use.Bone || Prev.Use.Channel != Next.Use.Channel ||
			    Prev.Axes != Next.Axes || !A.Selection.Anchor.Equals(B.Selection.Anchor, 1.e-9)) continue;
			Ambiguous |= Prior != INDEX_NONE;
			Prior = J;
		}
		if (Prior == INDEX_NONE || Ambiguous) continue;
		auto& A = Actions[Prior];
		auto& Prev = A.Operation;
		const bool Same = SameMotionReference(A, B);
		if (Same && Prev.Rigid && Next.Rigid &&
		    !Prev.Rigid->Poses.Last().GetRotation().Equals(Next.Rigid->Poses[0].GetRotation(), 1.e-7)) continue;
		if (Same && Models::Data::Difference(Next.Use, Prev.Keys.Last().Value, Next.Keys[0].Value, 3, Next.Axes).Size() > 1.e-5)
			continue; // distinct authored poses at the cut
		B.Predecessor = Prior;
		if (StopsAtEnd(Prev) || Models::Data::Child(Prev.Intent, TEXT("handoff"))) continue;
		const FVector In = EdgeRate(Prev, false), Out = EdgeRate(Next, true);
		if (In.IsNearlyZero() || Out.IsNearlyZero()) continue;
		// Different frames have no common chord until the accepted pose is known.
		if (!Same) { Prev.ExitHint = In; continue; }
		const FVector Tangent = .5 * (In.GetSafeNormal() + Out.GetSafeNormal());
		if (Tangent.Size() >= 1.e-5)
			Prev.ExitHint = Tangent * FMath::Min(In.Size(), Out.Size());
	}
}
// Bind the two native goal types to a single immutable curve and time law.
// Use the shared knot identity after sorting/windowing, never bone or target names.
void PairRigidActions(TArray<FAction>& Actions)
{
	TMap<const Models::FRigidKnots*, int32> Turns;
	for (int32 I = 0; I < Actions.Num(); ++I)
	{
		const auto& Op = Actions[I].Operation;
		if (Op.Rigid && Op.Use.Channel == TEXT("orientation")) Turns.Add(Op.Rigid.Get(), I);
	}
	for (auto& A : Actions)
	{
		auto& Op = A.Operation;
		if (!Op.Rigid || Op.Use.Channel != TEXT("position")) continue;
		const auto* Index = Turns.Find(Op.Rigid.Get());
		if (!Index) continue;
		A.AngularProjection = *Index;
		auto& Turn = Actions[*Index];
		if (Op.ExitHint || Turn.Operation.ExitHint)
		{
			Op.AngularExitDegS = Turn.Operation.ExitHint.Get(FVector::ZeroVector);
			if (!Op.ExitHint) Op.ExitHint = FVector::ZeroVector;
		}
		Turn.Predecessor = INDEX_NONE;
	}
}
bool BindAction(FRole& R, FInputSnapshot& Snap, FAction& A, AssetEdit::FIssue& Issue)
{
	auto& Op = A.Operation;
	if (Op.bPeriodicTravel && R.LoopDelta)
	{
		const auto* First = Snap.Times.Find(Op.Use.Range.Begin);
		const auto* Last = Snap.Times.Find(Op.Use.Range.End);
		const auto* P = First ? First->Poses.Find(Snap.Owner) : nullptr;
		const auto* Q = Last ? Last->Poses.Find(Snap.Owner) : nullptr;
		if (P && Q)
		{
			const auto X = Op.Keys[0].Value, Y = Op.Keys.Last().Value;
			const FVector From = P->ComponentWorld.TransformPosition(FVector(X.X, X.Y, X.Z));
			const FVector To = Q->ComponentWorld.TransformPosition(FVector(Y.X, Y.Y, Y.Z));
			Op.bPeriodic = (To - From).Equals(R.LoopDelta->GetTranslation(), 1.e-4);
		}
	}
	Op.Use.Role = TEXT("path");
	Op.Path = nullptr;
	Models::FCandidate Path, Timing;
	if (!R.Batch->Run(Op, A.Local, A.Parent, Path, Issue)) return false;
	Op.Use.Role = TEXT("timing");
	Op.Path = &Path;
	const bool Ready = R.Batch->Run(Op, A.Local, A.Parent, Timing, Issue);
	Op.Path = &A.Path;
	if (!Ready) return false;
	A.Path = MoveTemp(Path);
	A.Timing = MoveTemp(Timing);
	if (!A.Track.Bind(R.Layout, Snap, A.Selection.Anchor, A.Selection.Reference, A.Selection.Goal,
	                  A.Path, A.Timing, A.Weight, Issue)) return false;
	if (A.AngularProjection == INDEX_NONE) return true;
	auto& Turn = R.Actions[A.AngularProjection];
	Turn.Path = A.Path;
	Turn.Timing = A.Timing;
	Turn.Path.Use = Turn.Timing.Use = Turn.Operation.Use;
	Turn.Path.Use.Role = TEXT("path");
	Turn.Timing.Use.Role = TEXT("timing");
	Turn.Path.Dimensions = 4;
	Turn.Path.Unit = Models::Data::Unit(Turn.Path.Use);
	for (int32 I = 0; I < Turn.Path.Points.Num(); ++I)
		Turn.Path.Points[I].Value = Turn.Operation.Keys[I].Value;
	Turn.Operation.Path = &Turn.Path;
	return Turn.Track.Bind(R.Layout, Snap, Turn.Selection.Anchor, Turn.Selection.Reference, Turn.Selection.Goal,
	                       Turn.Path, Turn.Timing, Turn.Weight, Issue);
}
bool CompileRole(FSourceValidator &V, FRole &R, FInputSnapshot &Snap, bool Formula)
{
	const double Start = FPlatformTime::Seconds();
	SelectOwner(Snap, R);
	const auto &Frozen = Snap.Bindings[Snap.Owner];
	auto &Program = R.Program;
	FCompiledSkeletonDefinition Full;
	bool UseFrozenTree=false;
	TMap<int32,FTransform> NativeTranslations;
	if(!FNativePhase::Native([&]
	{
		UseFrozenTree=Frozen.Skeleton.Bones.Num()==R.Definition->Skeleton->GetReferenceSkeleton().GetRawBoneNum();
		if(Program.SignalNames.IsEmpty() && !UseFrozenTree && !FCompiledSkeletonDefinition::Compile(*R.Definition->Asset,R.Bound->Mesh,{},Full,V.Issue))
			return false;
		auto* Mesh=R.Bound->Mesh;
		auto* Skeleton=Mesh->GetSkeleton();
		for(const auto& Bone:Frozen.Skeleton.Bones)
			if(Bone.Frame.SlideAxes && Bone.MeshIndex!=INDEX_NONE &&
			   Skeleton->GetBoneTranslationRetargetingMode(Bone.SkeletonIndex)==EBoneTranslationRetargetingMode::Skeleton)
				NativeTranslations.Add(Bone.SkeletonIndex,Mesh->GetRefSkeleton().GetRefBonePose()[Bone.MeshIndex]);
		R.Batch=MakeUnique<Models::FBatch>(Snap,V.Sequence.GetPathName(),R.Row.At(TEXT("skeleton_definition")).Value->AsString(),
		                                  Skeleton->GetPathName(),*R.Definition->Fields);
		if(auto* Component=R.Bound->Component;Component && Component->GetWorld())
			R.GravityZ=Component->GetWorld()->GetGravityZ();
		return true;
	}))return false;
	if (Program.SignalNames.IsEmpty())
	{
		if(UseFrozenTree)Full=Frozen.Skeleton;
		if (!FConstraintProgram::Compile(MoveTemp(Full), *R.Definition->Fields, R.Groups, {}, Program, V.Issue))
			return false;
	}
	auto &Layout = R.Layout;
	if (!Layout.Bind(Program, Frozen, V.Issue))
		return false;
	R.ToFrozen.Init(INDEX_NONE, Program.Skeleton.Bones.Num());
	for (int J = 0; J < Layout.ToProgram.Num(); ++J)
	{
		const int32 B = Layout.ToProgram[J];
		R.ToFrozen[B] = J;
		const auto &Bone = Program.Skeleton.Bones[B];
		const FTransform* Native=NativeTranslations.Find(Bone.SkeletonIndex);
		if(!Native)continue;
		FJointCoordinates Ref;
		FPoseResidual Remainder;
		FString Why;
		if (!ReadLocalPose(Bone.Frame, *Native, Ref, Remainder, Why))
			return Bad(V.Issue, R.Row.Key, Why);
		for (int32 Axis = 0; Axis != 3; ++Axis)
			if (Bone.Frame.SlideAxes & (1 << Axis))
			{
				auto &Lock = R.MeshReferenceTranslations.AddDefaulted_GetRef();
				Lock.Field = {B, EJointComponent(int(EJointComponent::SlideX) + Axis)};
				Lock.Value = Ref;
				Lock.Source = {TEXT("retargeting"), Bone.Frame.Name.ToString(), TEXT("skeleton")};
				Lock.MeshReferenceTranslation = true;
			}
	}
	if (!R.Follow.Compile(V, R.Row, *R.Definition->Fields, Program))
		return false;
	R.Actions.RemoveAll([&](const FAction &A) {
		for (auto At : R.Needed)
			if (Inside(A.Operation.Use.Range, At, At == R.Meta.Window.End))
				return false;
		for (const auto &Point : R.Observations)
			if (A.Operation.Use.Range.Contains(Point.Key))
				return false;
		return true;
	});
	if (Formula) OrderFormulaActions(R.Actions, R.Row.At(TEXT("targets")));
	// Local previews remove out-of-window actions. Compile the slot map in
	// exactly the retained action order used by the trajectory graph.
	if (!R.Markers.Groups.IsEmpty())
	{
		for (const auto& Action : R.Actions) R.Markers.Actions.Add(Action.MarkerSlot);
		for (auto& Group : R.Markers.Groups)
			for (auto& Term : Group.Terms)
			{
				if (Term.Second == INDEX_NONE) continue;
				const int FirstIndex = R.Markers.Actions.IndexOfByKey(Term.First);
				const int SecondIndex = R.Markers.Actions.IndexOfByKey(Term.Second);
				Term.Comparable = FirstIndex != INDEX_NONE && SecondIndex != INDEX_NONE && FirstIndex != SecondIndex;
				if (!Term.Comparable) continue;
				const auto& First = R.Actions[FirstIndex].Selection;
				const auto& Second = R.Actions[SecondIndex].Selection;
				const auto& L = First.Reference;
				const auto& H = Second.Reference;
				Term.Comparable = First.Goal.Mode == EGoalMode::CameraProjection &&
				                  Second.Goal.Mode == EGoalMode::CameraProjection &&
				                  L.Kind == H.Kind && L.Binding == H.Binding && L.Bone == H.Bone &&
				                  L.Anchor.Equals(H.Anchor,1.e-9);
			}
	}
	if (Formula) PlanPassages(R.Actions);
	PairRigidActions(R.Actions);
	for (auto &A : R.Actions)
		if ((!A.Operation.Rigid || A.Operation.Use.Channel != TEXT("orientation")) &&
		    !BindAction(R, Snap, A, V.Issue)) return false;
	R.Schedule.Build(R.Actions);
	for (const auto &S : Frozen.Sections)
		R.Output.ReplacedSources.AddUnique(S.Source);
	for (const auto &P : Snap.Bindings)
		R.Output.ExternalIds.Add(P.Key, P.Value.Id);
	for (const auto &B : Frozen.Skeleton.Bones)
	{
		auto &Track = R.Output.Tracks.AddDefaulted_GetRef();
		Track.Name = B.Frame.Name;
		if (R.Persistent)
			Track.Joint = Program.Skeleton.Bones[Program.Skeleton.IndexByName.FindChecked(Track.Name)].Frame;
	}
	R.Output.SolveMs += (FPlatformTime::Seconds() - Start) * 1000.;
	return true;
}
bool PrepareReadback(FSourceValidator &V, FRole &R, const TArray<FRole> &Roles, const Output::FSampleGrid &Grid,
                     FInputSnapshot &Snap, FEnsureTime Ensure,const Collision::FSceneObservation& GeometryScene,
                     const Collision::FContactSurfaces& MaterialSurfaces)
{
	using namespace Readback;
	const double Begin = FPlatformTime::Seconds();
	auto &C = *(R.Output.MotionReadback = MakeShared<FContext>());
	R.Output.ContactTickRate = V.Clock.Tick;
	SelectOwner(Snap, R);
	C.Selected.Add(Grid.Window);
	C.Full=true;
	C.LoopDelta=R.LoopDelta;
	if (!R.Markers.Groups.IsEmpty())
	{
		C.Markers = R.Markers;
		TSet<FRational> Times;
		auto Include = [&](FRational T) { if (R.Markers.Contains(T)) Times.Add(T); };
		for (const auto& T : R.FollowEdges) Include(T);
		for (const auto& W : C.Selected) { Include(W.Begin); Include(W.End); }
		for (int I=0; I<R.Grid.Num(); ++I)
		{
			Include(R.Grid[I]);
			FRational Mid;
			if (I && Trajectory::Midpoint(R.Grid[I-1],R.Grid[I],Mid)) Include(Mid);
		}
		C.MarkerTimes = Times.Array();
		C.MarkerTimes.Sort();
	}
	auto Frame = [&](FRational T) -> Readback::FObservation * {
		if (auto *Known = C.Frames.Find(T))
			return Known;
		if (!Snap.Times.Contains(T) && !Ensure(T))
			return nullptr;
		const auto *F = Snap.Times.Find(T);
		const auto *Saved = F ? F->Poses.Find(R.Output.Alias) : nullptr;
		if (!Saved)
			return nullptr;
		auto &O = C.Frames.Add(T);
		O.Component = Saved->ComponentWorld;
		return &O;
	};
	auto Series = [&](const FTimeWindow &Scope, const FAction *Action, const Solve::Hard::FContact *Contact,
	                  bool AngularContact = false) {
		TArray<FTimeWindow> Windows;
		for (auto W : C.Selected)
		{
			W.Begin = FMath::Max(W.Begin, Scope.Begin);
			W.End = FMath::Min(W.End, Scope.End);
			if (W.Begin < W.End || (Contact && W.Begin == W.End))
				Windows.Add(W);
		}
		for (const auto &W : Windows)
		{
			auto &S = C.Series.AddDefaulted_GetRef();
			S.Bone = Action ? Action->Selection.Bone : Contact->Bone;
			S.Anchor = Action ? Action->Selection.Anchor : Contact->From;
			S.Ref = Action ? Action->Selection.Reference : Contact->Reference;
			if (Action) S.Goal=Action->Selection.Goal;
			if (!C.Markers.Groups.IsEmpty() && !AngularContact)
				S.MarkerSlot = Action ? Action->MarkerSlot :
				                        C.Markers.Contacts[int32(Contact - R.Contacts.GetData())];
			S.Source = FString::Join(Action ? Action->Operation.Use.Source : Contact->Source, TEXT("."));
			if (Action && Action->Operation.Rigid) S.RigidSource = Action->Operation.Rigid->Source;
			S.RefLabel = FString::Printf(TEXT("%d/%s/%s"), int(S.Ref.Kind), *S.Ref.Binding, *S.Ref.Bone.ToString());
			S.Axes = Action ? Action->Track.Goal.Axes : (AngularContact || !Contact->Axes) ? 7 : Contact->Axes;
			if (Contact && !AngularContact && Contact->Mode != Solve::Hard::EContactMode::Fixed)
				S.SoftContact = MakeShared<Solve::Hard::FContact>(*Contact);
			S.Channel = Action ? (Action->Selection.Channel == TEXT("orientation") ? EChannel::Orientation
			                      : Action->Selection.Channel == TEXT("scale")     ? EChannel::Scale
			                                                                       : EChannel::Position)
			                   : (AngularContact ? EChannel::Orientation : EChannel::Position);
			S.Contact = Contact != nullptr;
			S.PeakKnown = S.Contact;
			if (Action && Action->Timing.Timing && S.RigidSource.IsEmpty())
			{
				S.PlanPeak = Action->Timing.Timing->Peak;
				S.PeakKnown = true;
			}
			if (Action && Action->Timing.Envelope && S.RigidSource.IsEmpty())
				S.Limits = Action->Timing.Envelope->Limits;
			S.ExternalProduct =
			    S.Ref.Kind == EReferenceKind::ExternalBone && Roles.ContainsByPredicate([&](const FRole &P) {
				    return P.Output.Alias == S.Ref.Binding && P.Persistent;
			    });
			TSet<FRational> Times;
			Times.Add(W.Begin);
			Times.Add(W.End);
			for (int I = Algo::LowerBound(R.Grid, W.Begin); I < R.Grid.Num() && R.Grid[I] <= W.End; ++I)
				Times.Add(R.Grid[I]);
			TMap<FRational, FString> Edges;
			const auto Critical = [&](FRational T, const FString &Label, bool Exact = true) {
				if (T < W.Begin || T > W.End)
					return;
				if (Exact)
					Times.Add(T);
				if (!Label.IsEmpty())
					Edges.FindOrAdd(T) += Label;
				int Hi = Algo::LowerBound(R.Grid, T);
				for (int J = FMath::Max(0, Hi - 1); J <= Hi && J + 1 < R.Grid.Num(); ++J)
				{
					FRational Sum, Half;
					if (R.Grid[J].Add(R.Grid[J + 1], Sum) && Sum.Scale(1, 2, Half) && W.Begin < Half && Half < W.End)
						Times.Add(Half);
				}
			};
			Critical(W.Begin, {});
			Critical(W.End, {});
			if (Action)
			{
				for (const auto &K : Action->Operation.Keys)
					if (K.LockedTime)
						Critical(*K.LockedTime, {});
				if (auto Law = Action->Timing.Timing)
				{
					// Reuse native grid/half-grid times either side of an untimed
					// knot. An extra nearly coincident tick would bias rate reports.
					if (Action->Operation.Rigid)
						for (int I = 0; I < Law->KeySeconds.Num(); ++I)
						{
							FRational D, T;
							if (!Action->Operation.Keys[I].LockedTime && FRational::Decimal(Law->KeySeconds[I], D) &&
							    Law->Window.Begin.Add(D, T)) Critical(T, {}, false);
						}
					for (const auto &P : Law->Pieces)
						for (double X : {P.Begin, P.Begin + P.AccelTime, P.End - P.BrakeTime, P.End})
						{
							FRational D, T;
							if (FRational::Decimal(X, D) && Law->Window.Begin.Add(D, T))
								Critical(T, {}, false);
						}
				}
			}
			for (const auto &K : R.Output.VelocityKeys)
				if (K.Impact)
					Critical(K.At, TEXT("hard impact "));
			for (const auto &K : R.Contacts)
			{
				Critical(K.Window.Begin, FString::Join(K.Source, TEXT(".")) + TEXT(" established "));
				Critical(K.Window.End, FString::Join(K.Source, TEXT(".")) + TEXT(" released "));
			}
			const bool Material = S.SoftContact && S.SoftContact->Material;
			if (Material)
			{
				const int Lo = FMath::Max(0, Algo::LowerBound(R.Grid, W.Begin) - 1);
				for (int J = Lo; J + 1 < R.Grid.Num() && R.Grid[J] < W.End; ++J)
				{
					FRational Half;
					if (Trajectory::Midpoint(R.Grid[J], R.Grid[J+1], Half) && W.Begin < Half && Half < W.End)
						Times.Add(Half);
				}
			}
			// Reference markers are measurements on this common playback clock.
			if (S.MarkerSlot != INDEX_NONE)
				for (int J=Algo::LowerBound(C.MarkerTimes,W.Begin); J<C.MarkerTimes.Num() && C.MarkerTimes[J]<=W.End; ++J)
				{
					const auto T=C.MarkerTimes[J];
					Times.Add(T);
				}
			auto Sorted = Times.Array();
			Sorted.Sort();
			if (Material)
			{
				TArray<FRational> Missing;
				for (auto T : Sorted) if (!Snap.Times.Contains(T)) Missing.Add(T);
				if (!Missing.IsEmpty() && !Ensure.Batch(Missing)) return false;
			}
			if (Material && S.SoftContact->Material->ReviewMesh)
			{
				const auto& M=*S.SoftContact->Material;
				auto* Request=C.RigidReviews.FindByPredicate([&](const FRigidReview& P) {
					return P.Binding==S.Ref.Binding && P.FromLOD==M.FromLOD && P.TargetLOD==M.TargetLOD;
				});
				if (!Request)
				{
					Request=&C.RigidReviews.AddDefaulted_GetRef();
					Request->Binding=S.Ref.Binding;
					Request->FromLOD=M.FromLOD;
					Request->TargetLOD=M.TargetLOD;
					Request->Source=GeometryScene.Meshes.FindRef({R.Output.Alias,M.FromLOD});
					if (S.Ref.Kind==Input::EReferenceKind::ExternalBinding) Request->Target=MaterialSurfaces.RigidLOD(S.Ref.Binding,M.TargetLOD);
				}
				// The material anchor can be offset and rotated. Read the
				// component transform directly, before applying that anchor.
				auto Root=S.Ref;
				Root.Anchor=FTransform::Identity;
				for (const auto T : Sorted)
				{
					if (Request->World.Contains(T)) continue;
					auto& Slot=Request->World.Add(T);
					const auto* Time=Snap.Times.Find(T);
					FTransform World;
					if (Request->Target && Time && Snap.ReferenceWorld(Root,*Time,{},World)) Slot=World;
				}
			}
			for (auto T : Sorted)
			{
				auto &P = S.Points.AddDefaulted_GetRef();
				P.Time = T;
				P.Boundary = Edges.FindRef(T);
				if (auto *O = Frame(T);
				    O && S.Ref.Kind != EReferenceKind::SameTreeBone && !O->External.Contains(S.Source))
				{
					FTransform X;
					const auto* Member=S.Ref.Kind==EReferenceKind::ExternalBone ?
					    Roles.FindByPredicate([&](const auto& P) {
						    return P.Prepared && P.Output.Alias==S.Ref.Binding && P.Meta.Window.Begin<=T && T<=P.Meta.Window.End;
					    }) : nullptr;
					const auto* Other=Snap.Times[T].Poses.Find(S.Ref.Binding);
					if (!Member)
					{
						if (Snap.ReferenceWorld(S.Ref,Snap.Times[T],{},X)) O->External.Add(S.Source,X);
					}
					else if (Other && Member->Persistent) O->External.Add(S.Source,Other->ComponentWorld);
					else if (Other && Member->ReferenceOnly)
					{
						// The upstream action is part of the solve, but has no
						// product to reload. Preserve its selected native curve.
						FConfirmed Frames;
						auto& Ref=Frames.Add(Member->Output.Alias);
						Ref.Tree=&Snap.Bindings.FindChecked(Member->Output.Alias).Skeleton;
						Ref.ComponentWorld=Other->ComponentWorld;
						const int Hi=Algo::LowerBound(Member->Grid,T);
						if (!Member->Grid.IsValidIndex(Hi)) return false;
						const int Lo=Member->Grid[Hi]==T ? Hi : Hi-1;
						if (Lo<0) return false;
						const double A=Lo==Hi ? 0. : (T.AsDouble()-Member->Grid[Lo].AsDouble())/
						    (Member->Grid[Hi].AsDouble()-Member->Grid[Lo].AsDouble());
						for (const auto& Track : Member->Output.Tracks)
						{
							auto Key=[&](int K) { return FTransform(FQuat(Track.Rotations[K]),FVector(Track.Positions[K]),FVector(Track.Scales[K])); };
							Ref.Local.AddDefaulted_GetRef().Blend(Key(Lo),Key(Hi),Member->StepInterpolation ? 0.f : float(A));
						}
						if (Confirm(Frames,S.Ref,X)) O->External.Add(S.Source,X);
					}
				}
				if (Action)
				{
					Models::FSample L, G;
					if (Action->Timing.SampleTime(T, T == Scope.End, L) &&
					    Action->Path.SamplePath(L.Value.X, T == Scope.End, G))
					{
						P.Arc = L.Value.X;
						P.Plan = G.Value;
						P.PlanKnown = Input::Relation::Normalize(S.Goal,P.Plan);
						// Arc speed is neither linear speed nor angular speed.
						if (Action->Operation.Rigid && P.PlanKnown)
						{
							S.PlanPeak = FMath::Max(S.PlanPeak, G.Velocity.Size() * FMath::Abs(L.Velocity.X));
							S.PeakKnown = true;
						}
					}
				}
				else
				{
					const auto &Offset = Contact->AcceptedEntryOffset.Get(Contact->Offset);
					P.Plan = Value(S.Channel, Offset, FTransform::Identity);
					P.PlanKnown = !Contact->Keep || Contact->AcceptedEntryOffset.IsSet();
				}
			}
			for (int I = 1; I < S.Points.Num(); ++I)
			{
				const auto &A = S.Points[I - 1];
				const auto &B = S.Points[I];
				auto &D = S.Intervals.AddDefaulted_GetRef();
				if (!Action || !A.PlanKnown || !B.PlanKnown)
					continue;
				Models::FSample P, L;
				FRational Sum, Mid;
				if (S.Goal.Mode!=Input::EGoalMode::Exact)
					D.Tangent=(FVector(B.Plan)-FVector(A.Plan)).GetSafeNormal();
				else if (Action->Path.SamplePath((A.Arc + B.Arc) * .5, false, P))
					D.Tangent = P.Velocity.GetSafeNormal();
				if (A.Time.Add(B.Time, Sum) && Sum.Scale(1, 2, Mid) && Action->Timing.SampleTime(Mid, false, L))
				{
					D.Braking = L.Acceleration.X < -1.e-10;
					if (!Action->Timing.Timing)
					{
						S.PlanPeak = FMath::Max(S.PlanPeak, L.Velocity.X);
						S.PeakKnown = true;
					}
				}
				if (I > 1 && D.Tangent.Dot(S.Intervals[I - 2].Tangent) < -1.e-6)
					S.Points[I - 1].Boundary += TEXT("planned turn ");
			}
		}
		return true;
	};
	for (const auto &A : R.Actions)
		if (!Series(A.Operation.Use.Range, &A, nullptr)) return false;
	for (const auto &K : R.Contacts)
	{
		if ((K.Axes || K.Mode != Solve::Hard::EContactMode::Fixed) && !Series(K.Window, nullptr, &K)) return false;
		if (K.Orientation && !Series(K.Window, nullptr, &K, true)) return false;
	}
	if (!C.Markers.Groups.IsEmpty()) Diagnostics::FMarkerReadback::BindLinks(C,R.Program.Skeleton);
	if (C.LoopDelta && R.Grid.Num() > 1)
	{
		Frame(R.Grid[0]);
		Frame(R.Grid[1]);
		Frame(R.Grid[R.Grid.Num() - 2]);
		Frame(R.Grid.Last());
	}
	C.PrepareMs = (FPlatformTime::Seconds() - Begin) * 1000.;
	return true;
}
// Curves, joint limits and kinematic contacts share the ordinary authoring
// path. A physics asset on a mesh, or calibration on its definition, is not
// an instruction to run a dynamical scene.
bool NeedsArchivedScene(const FRole& R)
{
	if (!R.Prepared) return false;
	if (R.AutoAvoidance || !R.Effort.IsEmpty()) return true;
	return R.Actions.ContainsByPredicate([](const FAction& A) {
		const auto& Spec = A.Selection.Goal.Physical;
		return !A.DriveGroup.IsEmpty() || (Spec && Spec->Kind != EPhysicalKind::Transform);
	});
}

// Conditional geometry only. Never constrain a target or claim an
// infeasibility proof. The measured lengths may change on a sliding rig.
struct FCurveReach
{
	struct FPeak
	{
		int Parent = INDEX_NONE, Middle = INDEX_NONE, Child = INDEX_NONE;
		double Time = 0., Gap = 0., Length = 0., Floor = 0.;
	};
	FPeak Pair, Miss;

	void Observe(const FRole& R, const Solve::Follow::FAccepted& Pose, TConstArrayView<int32> Active,
		TConstArrayView<Solve::FGoalSample> Samples)
	{
		const auto& Bones = R.Program.Skeleton.Bones;
		TMap<int32, FVector> Targets;
		TSet<int32> Ambiguous;
		for (int I = 0; I < Active.Num(); ++I)
		{
			const auto& G = R.Actions[Active[I]].Track.Goal;
			if (G.Channel != Solve::EGoalChannel::Position || G.Spec.Mode != EGoalMode::Exact ||
				G.Axes != 7 || !G.Anchor.GetTranslation().IsZero()) continue;
			FTransform Ref = Samples[I].FrozenReferenceWorld;
			if (G.ReferenceBone != INDEX_NONE)
			{
				const auto* F = Pose.World.Find(G.ReferenceBone);
				if (!F) continue;
				Ref = G.ReferenceAnchor * *F;
			}
			const auto& V = Samples[I].Expected.Value;
			if (Targets.Contains(G.Bone)) Ambiguous.Add(G.Bone);
			Targets.Add(G.Bone, Ref.TransformPositionNoScale(FVector(V.X, V.Y, V.Z)));
		}
		for (int B : Ambiguous) Targets.Remove(B);
		for (const auto& Goal : Targets)
		{
			const int C = Goal.Key, B = Bones[C].Parent;
			const auto* T = Targets.Find(B);
			const auto* K = Pose.World.Find(B);
			const auto* F = Pose.World.Find(C);
			if (!T || !K || !F) continue;
			const double L = FVector::Distance(K->GetLocation(), F->GetLocation());
			const double Gap = FMath::Abs(FVector::Distance(*T, Goal.Value) - L);
			if (Gap > Pair.Gap) Pair = {INDEX_NONE, B, C, Pose.Time.AsDouble(), Gap, L};
			const int A = Bones[B].Parent;
			const auto* H = Pose.World.Find(A);
			const double Error = FVector::Distance(*T, K->GetLocation());
			if (!H || Error <= Miss.Gap) continue;
			const FVector Axis = F->GetLocation() - H->GetLocation();
			const FVector V = *T - H->GetLocation(), U = K->GetLocation() - H->GetLocation();
			const double D = Axis.Size();
			double Lower = FMath::Abs(V.Size() - U.Size());
			if (D > UE_DOUBLE_SMALL_NUMBER)
			{
				const FVector N = Axis / D;
				const double Along = U.Dot(N), Requested = V.Dot(N);
				const double Radial = (U - Along * N).Size() - (V - Requested * N).Size();
				Lower = FMath::Sqrt(FMath::Square(Along - Requested) + Radial * Radial);
			}
			Miss = {A, B, C, Pose.Time.AsDouble(), Error, L, Lower};
		}
	}

	void Report(FRole& R) const
	{
		if (Pair.Gap < .001 && Miss.Gap < .001) return;
		auto Report = MakeShared<FJsonObject>();
		const auto& Bones = R.Program.Skeleton.Bones;
		for (const auto* P : {&Pair, &Miss})
		{
			if (P->Middle == INDEX_NONE) continue;
			auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("bone"), Bones[P->Middle].Frame.Name.ToString());
			Row->SetStringField(TEXT("child"), Bones[P->Child].Frame.Name.ToString());
			Row->SetNumberField(TEXT("at_s"), P->Time);
			if (P == &Pair)
			{
				Row->SetNumberField(TEXT("actual_length_cm"), P->Length);
				Row->SetNumberField(TEXT("distance_mismatch_cm"), P->Gap);
				Report->SetObjectField(TEXT("max_pair_mismatch"), Row);
			}
			else
			{
				Row->SetStringField(TEXT("parent"), Bones[P->Parent].Frame.Name.ToString());
				Row->SetNumberField(TEXT("error_cm"), P->Gap);
				Row->SetNumberField(TEXT("fixed_endpoints_length_only_floor_cm"), P->Floor);
				Report->SetObjectField(TEXT("max_middle_error"), Row);
			}
		}
		R.Output.CurveReach = Report;
	}
};

// Eliminate the time dimension in the low-dimensional chart of each
// competing orientation. A row couples only three adjacent instants.
// The normal matrix has five diagonals irrespective of clip duration.
struct FCorrectionWindow
{
	struct FPoint
	{
		int32 Step;
		double Time;
		FVector Error;
	};
	TMap<int32, TArray<FPoint>> Tracks;
	TMap<int32, TArray<FPoint>> Internal;
	FCurveReach Reach;
	TMap<int32, FVector> Previous;
	int32 Step = 0;

	// Dwell is inferred only on declared supports with a driven, settled
	// extremity and a passive bend. Work in the measured world frame; the
	// chord and the two links define the lateral direction, not a world axis.
	struct FSupportSample
	{
		int32 Step;
		double Time;
		FVector Base, Middle, End;
		double Weight;
	};
	struct FSupport
	{
		int32 Base, Middle, End;
		TArray<FSupportSample> Samples;
	};
	TArray<FSupport> Supports;
	TMap<int32,TArray<Solve::Tracking::FCurveDwell>> Dwells;
	int32 HeldSamples = 0;

	void ObserveSupports(const FRole& R, TConstArrayView<int32> Active, double Time,
		const TMap<int32,FTransform>& World)
	{
		for (auto& S : Supports)
		{
			double Weight = 0.;
			for (int J : Active)
			{
				const auto& G = R.Actions[J].Track.Goal;
				if (G.Bone == S.Middle || (G.Bone == S.Base && G.Channel == Solve::EGoalChannel::Orientation))
				{
					Weight = 0.;
					break;
				}
				if (G.Bone == S.End && G.IsPoint() && G.Axes == 7)
					Weight = FMath::Max(Weight, G.Weight);
			}
			const auto* A = World.Find(S.Base);
			const auto* B = World.Find(S.Middle);
			const auto* C = World.Find(S.End);
			if (Weight > 0. && A && B && C)
				S.Samples.Add({Step, Time, A->GetLocation(), B->GetLocation(), C->GetLocation(), Weight});
		}
	}

	void FitDwells(const FSupport& S)
	{
		const auto& P = S.Samples;
		const double Response = 1. / Solve::Tracking::FSettings{}.Omega;
		for (int I = 0; I + 1 < P.Num(); )
		{
			const auto& Start = P[I];
			const double L = (Start.Middle - Start.End).Size();
			const auto Folded = [](const FSupportSample& X) {
				const FVector U = (X.Base-X.Middle).GetSafeNormal(), V = (X.End-X.Middle).GetSafeNormal();
				return FMath::Abs(U.Dot(V)) < .65;
			};
			if (L < UE_SMALL_NUMBER || !Folded(Start)) { ++I; continue; }
			int End = I;
			while (End + 1 < P.Num())
			{
				const auto& A = P[End];
				const auto& B = P[End+1];
				const double Dt = B.Time-A.Time;
				if (A.Step+1 != B.Step || Dt <= 0. || !Folded(B) ||
				    FVector::Dist(B.End, A.End) > L * .1 * Dt ||
				    FVector::Dist(B.End, Start.End) > .012 * L ||
				    FVector::Dist(B.Middle, Start.Middle) > .22 * L) break;
				++End;
			}
			const int First = I;
			I = End + 1;
			const double Span = P[End].Time - Start.Time;
			if (Span < 4. * Response) continue;

			// A slow terminal alone is not evidence of a new support. Require
			// a preceding approach and a settled interior point as well.
			int Approach = First;
			while (Approach > 0 && P[Approach-1].Step+1 == P[Approach].Step &&
			       Start.Time-P[Approach].Time < 6. * Response) --Approach;
			if (FVector::Dist(Start.Middle, P[Approach].Middle) < L * .15) continue;
			FVector Anchor = FVector::ZeroVector, Axis = FVector::ZeroVector;
			double Duration = 0.;
			for (int K = First+1; K <= End; ++K)
			{
				const auto& A = P[K-1];
				const auto& B = P[K];
				const double Dt = B.Time-A.Time;
				if (FVector::Dist(A.Middle, B.Middle) > .12 * L * Dt) continue;
				const FVector Lateral = FVector::CrossProduct(B.Middle-B.Base, B.End-B.Middle).GetSafeNormal();
				Axis += Lateral * Dt;
				Anchor += (A.Middle + B.Middle) * (.5 * Dt);
				Duration += Dt;
			}
			if (Duration < FMath::Max(Response*2., Span*.25) || Axis.Size() < Duration*.9) continue;
			Anchor /= Duration;
			Axis.Normalize();
			// The pivot can settle before the commanded end does. Locate that
			// event in the bend plane, without mistaking lateral drift for
			// continued approach. Fit the lateral rest value with an entry
			// observation as well as the steady part of the interval.
			int Arrival = First;
			while (Arrival > Approach)
			{
				const auto& A = P[Arrival-1];
				const FVector Delta = A.Middle - Anchor;
				if (!Folded(A) || (Delta - Axis * Axis.Dot(Delta)).Size() > .1 * L) break;
				--Arrival;
			}
			const double Contact = P[Arrival].Time;
			Anchor += Axis * (Axis.Dot(P[Arrival].Middle - Anchor) / 3.);
			// Ease both velocity and displacement into the fitted plateau.
			// A moving end, new active input or an opening chain releases it.
			const double Fade = 3. * Response;
			for (int J = Approach; J <= End; ++J)
			{
				const auto& A = P[J];
				if (!Folded(A) || A.Time < Contact-Fade) continue;
				const double In = FMath::SmoothStep(0., 1., (A.Time-Contact+Fade)/Fade);
				const double Out = P[End].Step + 1 == Step ? 1. : FMath::SmoothStep(0., 1., (P[End].Time-A.Time)/Fade);
				const double W = In * Out;
				if (W <= 0.) continue;
				Dwells.FindOrAdd(A.Step).Add({S.Middle, FMath::Lerp(A.Middle, Anchor, W), Axis, A.Weight * W});
				++HeldSamples;
			}
		}
	}


	// An independent pilot may not capture contacts, consume a stateful
	// provider twice, or evaluate another binding against a different pose.
	bool Prepare(const FRole& R)
	{
		if (R.Contacts.ContainsByPredicate([](const auto& C) {
				return C.Mode != Solve::Hard::EContactMode::Fixed || C.Keep || C.Impact ||
				       C.HasReleaseVelocity || C.HasAngularVelocity;
			}) || !R.Schedule.External.IsEmpty() || R.Needed.Num() < 3 ||
			R.Follow.Gravity != 0. || R.Follow.Spans.ContainsByPredicate([](const auto& S) {
				return S.External || S.Custom || S.CaptureEntry || S.DriveRate || S.Gravity;
			})) return false;
		TSet<int32> Drivers;
		const auto& Bones = R.Program.Skeleton.Bones;
		for (const auto& Action : R.Actions)
		{
			const auto& Goal = Action.Track.Goal;
			if (!Goal.IsFormulaCurve()) return false;
			if (Goal.Channel != Solve::EGoalChannel::Position || Goal.Weight <= 0.) continue;
			// Common ancestors cancel for a relative pair. A nonzero
			// local marker can also be moved by the endpoint's own spin.
			TSet<int32> Other;
			for (int B = Goal.ReferenceBone; B != INDEX_NONE; B = Bones[B].Parent) Other.Add(B);
			int B = Goal.IsMarker() && Goal.Anchor.GetTranslation().IsZero() ? Bones[Goal.Bone].Parent : Goal.Bone;
			for (; B != INDEX_NONE && !Other.Contains(B); B = Bones[B].Parent) Drivers.Add(B);
			for (int J = Goal.ReferenceBone; J != INDEX_NONE && J != B; J = Bones[J].Parent) Drivers.Add(J);
		}
		for (int K = 0; K < R.Actions.Num(); ++K)
		{
			const auto& G = R.Actions[K].Track.Goal;
			// A complete frame supplies its own continuous turn. Feeding the pilot's
			// angular miss back as another aim amplifies it by the squared lever
			// of its own positional marker. Only fit the free upstream joints.
			if (G.Channel == Solve::EGoalChannel::Orientation && G.Weight > 0. && Drivers.Contains(G.Bone) &&
			    !R.Actions[K].Operation.Rigid)
				Tracks.Add(K);
			if (G.Channel != Solve::EGoalChannel::Orientation || G.Weight <= 0.) continue;
			for (int B = Bones[G.Bone].Parent; B != INDEX_NONE && B != G.ReferenceBone; B = Bones[B].Parent)
				if (Drivers.Contains(B)) Internal.FindOrAdd(B);
		}
		// Position-only chains also have an internal null space. An
		// explicitly driven orientation is skipped while it is active.
		for (int B : Drivers) Internal.FindOrAdd(B);
		for (const auto& Link : R.Program.Geometry)
			if (Link.Kind == EGeometryRule::SupportChain && Link.Bones.Num() == 3 &&
			    Drivers.Contains(Link.Bones[1]) && !R.Periodic)
				Supports.Add({Link.Bones[0],Link.Bones[1],Link.Bones[2],{}});
		return !Tracks.IsEmpty() || !Internal.IsEmpty();
	}

	static void Fit(TArrayView<FPoint> P, double Omega)
	{
		const int N = P.Num();
		if (N < 3) return;
		struct FBand { double D = 0., A = 0., B = 0.; FVector V = FVector::ZeroVector; };
		TArray<FBand> M;
		M.SetNum(N);
		// Integrate distance to the constrained pilot and squared change
		// of angular rate using the actual (possibly irregular) clock.
		for (int I = 0; I < N; ++I)
		{
			const double H = (P[FMath::Min(N-1,I+1)].Time - P[FMath::Max(I-1,0)].Time) * .5;
			M[I].D += H;
			M[I].V = P[I].Error * H;
			if (I == 0 || I+1 == N) continue;
			const double U = 1. / (P[I].Time - P[I-1].Time);
			const double V = 1. / (P[I+1].Time - P[I].Time);
			const double W = 1. / (H * FMath::Square(Omega * Omega));
			M[I-1].D += W * U * U;
			M[I].D += W * FMath::Square(U + V);
			M[I+1].D += W * V * V;
			M[I].A -= W * U * (U + V);
			M[I+1].A -= W * V * (U + V);
			M[I+1].B += W * U * V;
		}
		// Banded Cholesky, three right-hand sides. Keep the feasible
		// observations untouched if the time grid loses precision.
		for (int I = 0; I < N; ++I)
		{
			auto& X = M[I];
			if (I >= 2)
			{
				X.B /= M[I-2].D;
				X.A -= X.B * M[I-1].A;
				X.V -= M[I-2].V * X.B;
			}
			if (I > 0)
			{
				X.A /= M[I-1].D;
				X.V -= M[I-1].V * X.A;
			}
			X.D -= X.A * X.A + X.B * X.B;
			if (!(X.D > 0.) || !FMath::IsFinite(X.D)) return;
			X.D = FMath::Sqrt(X.D);
			X.V /= X.D;
		}
		for (int I = N-1; I >= 0; --I)
		{
			FVector V = M[I].V;
			if (I+1 < N) V -= M[I+1].V * M[I+1].A;
			if (I+2 < N) V -= M[I+2].V * M[I+2].B;
			M[I].V = V / M[I].D;
			if (M[I].V.ContainsNaN()) return;
		}
		for (int I = 0; I < N; ++I) P[I].Error = M[I].V;
	}

	void Solve()
	{
		for (const auto& S : Supports) FitDwells(S);
		Supports.Reset();
		Previous.Reset();
		Step = 0;
		for (auto* Group : {&Tracks, &Internal})
		for (auto& Track : *Group)
		{
			auto& P = Track.Value;
			int First = 0;
			for (int J = 1; J <= P.Num(); ++J)
			{
				if (J < P.Num() && P[J].Step == P[J-1].Step + 1 && P[J].Time > P[J-1].Time &&
					FVector::DistSquared(P[J].Error, P[J-1].Error) < UE_DOUBLE_PI * UE_DOUBLE_PI) continue;
				// Task correction keeps the authored response. Unobserved
				// internal angles can share momentum over a longer interval.
				Fit(MakeArrayView(P).Slice(First, J - First),
					Solve::Tracking::FSettings{}.Omega * (Group == &Internal ? .65 : 1.));
				First = J;
			}
			Algo::Reverse(P);
		}
	}
};

// The shared boundary pose has now passed IK and limits. Only the incoming
// derivative can change; the value at the shared sample stays exactly as authored.
bool EnterAction(FRole& R, FAction& A, const FFormulaPlayback& Player, const Solve::FGoalSample& Sample,
                 FInputSnapshot& Snap, const TArray<FRole>& Roles, const TArray<TUniquePtr<FFormulaPlayback>>& Players,
                 AssetEdit::FIssue& Issue, bool Pilot)
{
	const auto& Prev = R.Actions[A.Predecessor];
	const auto& Before = Player.Before();
	const auto& At = Player.Accepted();
	if (!Before || Before->Time < Prev.Operation.Use.Range.Begin) return true;
	const double H = Before->Time.AsDouble() - At.Time.AsDouble();
	if (!(H < 0.)) return true;
	const auto& G = A.Track.Goal;
	const auto* Current = At.World.Find(G.Bone);
	const auto* Last = Before->World.Find(G.Bone);
	if (!Current || !Last) return true;
	auto E = MakeShared<Motion::FEntryState>();
	E->PreviousActive = E->SameAnchorChannel = true;
	E->SameReference = SameMotionReference(Prev, A);
	E->ContinuingAxes = Prev.Track.Goal.Axes & G.Axes;
	E->PreviousStop = StopsAtEnd(Prev.Operation);
	if (const auto End = Models::Data::Child(Prev.Operation.Intent, TEXT("handoff")))
	{
		FVector4d V(0,0,0,0);
		if (Models::Data::ReadValue(End->TryGetField(TEXT("velocity")), 3, V))
			E->PreviousExplicitVelocity = FVector(V.X, V.Y, V.Z);
	}
	using namespace Solve::Velocity;
	E->Anchor = Anchor(Body(*Current, *Last, H), G.Anchor);
	if (G.IsDirection()) E->DirectionAxis = G.Spec.DirectionAxis;
	if (G.IsProjection())
	{
		const double F = .5 / FMath::Tan(.5 * FMath::DegreesToRadians(G.Spec.CameraHFovDegrees));
		E->Projection = FVector2D(F, -F * G.Spec.CameraAspect);
	}
	const auto& Ref = A.Selection.Reference;
	if (G.ReferenceBone != INDEX_NONE)
	{
		const auto* X = At.World.Find(G.ReferenceBone);
		const auto* Y = Before->World.Find(G.ReferenceBone);
		if (!X || !Y) return true;
		E->NextReference = Anchor(Body(*X, *Y, H), G.ReferenceAnchor);
	}
	else if (Ref.Kind == EReferenceKind::Component)
		E->NextReference = Anchor(Body(At.Component, Before->Component, H), Ref.Anchor);
	else if (Ref.Kind == EReferenceKind::SequenceWorld)
		E->NextReference.World = Ref.Anchor;
	else
	{
		FTransform Old;
		bool Found = false;
		if (Ref.Kind == EReferenceKind::ExternalBone)
			for (int I=0; I<Roles.Num(); ++I)
			{
				if (!Players[I] || Roles[I].Output.Alias != Ref.Binding) continue;
				const auto* B = Roles[I].Program.Skeleton.IndexByName.Find(Ref.Bone);
				if (!B) continue;
				if (const auto* Pose = Players[I]->AcceptedAt(Before->Time))
					if (const auto* X = Pose->World.Find(*B)) { Old = Ref.Anchor * *X; Found = true; }
			}
		const auto* Tick = Snap.Times.Find(Before->Time);
		if (!Found && (!Tick || !Snap.ReferenceWorld(Ref, *Tick, {}, Old))) return true;
		E->NextReference = Body(Sample.FrozenReferenceWorld, Old, H);
	}
	Models::FSample Initial;
	if (!A.Path.SamplePath(0., false, Initial)) return true;
	const FVector Rate = Motion::RelativeRate(*E, A.Operation.Use, G.Axes);
	E->FitIncomingDirection = !E->PreviousStop && Rate.Dot(Initial.Velocity) > 1.e-6;
	A.Operation.ActualEntry = E;
	if (!BindAction(R, Snap, A, Issue)) return false;
	if (!Pilot && A.Timing.Timing)
	{
		const auto& Entry = A.Timing.Timing->Entry;
		UE_LOG(LogTemp, Verbose, TEXT("Formula passage %s t=%.6f measured=%.5f requested=%.5f used=%.5f"),
		       *FString::Join(A.Operation.Use.Source, TEXT(".")), At.Time.AsDouble(),
		       Entry.MeasuredAlong, Entry.Requested, Entry.Used);
	}
	return true;
}
bool SolveCurveSweep(TArray<FRole>& Roles, FInputSnapshot& Snap, AssetEdit::FIssue& Issue,
	TArray<FCorrectionWindow>& Windows, bool Pilot)
{
	TArray<TUniquePtr<FFormulaPlayback>> Players;
	Players.SetNum(Roles.Num());
	TArray<FNativeClip> Estimates;
	if (Pilot) Estimates.SetNum(Roles.Num());
	TMap<FRational,TArray<int32>> ByTime;
	for (int I = 0; I < Roles.Num(); ++I)
	{
		auto& R = Roles[I];
		if (!R.Prepared) continue;
		if (Pilot)
		{
			if (Windows[I].Tracks.IsEmpty() && Windows[I].Internal.IsEmpty()) continue;
			Estimates[I].Alias = R.Output.Alias;
			Estimates[I].Rate = R.Output.Rate;
			Estimates[I].Window = R.Output.Window;
		}
		R.Output.Solver = TEXT("formula");
		Players[I] = MakeUnique<FFormulaPlayback>(R.Layout, R.Periodic ? R.LoopDelta : TOptional<FTransform>{});
		if (R.Periodic)
			for (const auto& Action : R.Actions)
				if (Action.Operation.bPeriodic) Players[I]->MarkPeriodic(Action.Track.Goal);
		for (const auto At : R.Needed) ByTime.FindOrAdd(At).Add(I);
	}
	TArray<FRational> Times;
	ByTime.GetKeys(Times);
	Times.Sort();
	for (const auto At : Times)
	{
		auto& Pending = ByTime.FindChecked(At);
		TMap<FString, const Solve::Follow::FAccepted*> Solved;
		while (!Pending.IsEmpty())
		{
			if (FNativePhase::Cancelled()) return false;
			auto Waits = [&](const FReference& Ref) {
				return Ref.Kind == EReferenceKind::ExternalBone && Pending.ContainsByPredicate(
					[&](int J){ return Roles[J].Output.Alias == Ref.Binding; });
			};
			int Slot = Pending.IndexOfByPredicate([&](int I) {
				auto& R = Roles[I];
				const bool Left = At == R.Meta.Window.End;
				for (int K : R.Schedule.FormulaAt(At, Left, R.Actions))
					if (Waits(R.Actions[K].Selection.Reference)) return false;
				for (const auto& C : R.Contacts)
					if (Inside(C.Window, At, Left) && Waits(C.Reference)) return false;
				return true;
			});
			// Feedback loops have no first participant. Begin the sweep on
			// the frozen reference, then use each accepted pose immediately.
			if (Slot == INDEX_NONE) Slot = 0;
			const int I = Pending[Slot];
			Pending.RemoveAt(Slot, 1, EAllowShrinking::No);
			auto& R = Roles[I];
			SelectOwner(Snap, R);
			const auto* Instant = Snap.Times.Find(At);
			const auto* Native = Instant ? Instant->Poses.Find(Snap.Owner) : nullptr;
			if (!Native) return Bad(Issue, R.Row.Key, TEXT("Missing frozen binding pose for formula playback."));
			auto Confirmed = [&](const FReference& Ref, FTransform& Out) {
				if (Ref.Kind != EReferenceKind::ExternalBone) return false;
				const auto* Other = Solved.FindRef(Ref.Binding);
				if (!Other) return false;
				const int K = Roles.IndexOfByPredicate([&](const FRole& X){ return X.Output.Alias == Ref.Binding; });
				const auto* B = Roles[K].Program.Skeleton.IndexByName.Find(Ref.Bone);
				const auto* World = B ? Other->World.Find(*B) : nullptr;
				if (!World) return false;
				Out = Ref.Anchor * *World;
				return true;
			};
			Solve::Hard::FFrame Frame;
			Frame.At = At;
			Frame.Left = At == R.Meta.Window.End;
			Frame.ComponentWorld = Native->ComponentWorld;
			Frame.Snapshot = &Snap;
			Frame.StopRequested = [](){ return FNativePhase::Cancelled(); };
			Frame.IncludeRetainedStartsInPose = true;
			Frame.Fixed = R.MeshReferenceTranslations;
			for (int J = 0; J < R.GroupTimes.Num(); ++J)
				if (Inside(R.GroupTimes[J], At, Frame.Left)) Frame.Influence.ActiveRuleGroups.Add(J);
			for (const auto& S : R.Signals) Frame.Signals.Add(S.Name, S.Value(At));
			for (int J = 0; J < R.Contacts.Num(); ++J)
			{
				FTransform World;
				if (Confirmed(R.Contacts[J].Reference, World)) Frame.ConfirmedReferences.Add(J, World);
			}
			TArray<Solve::FGoal> Goals;
			TArray<Solve::FGoalSample> Samples;
			TArray<int32> Active;
			auto& Window = Windows[I];
			auto& Control = Players[I]->CorrectionGuide;
			Control.Pilot = Pilot;
			Control.Internal.Reset();
			Control.Dwells.Reset();
			if (auto* AtRest = Window.Dwells.Find(Window.Step)) Control.Dwells = MoveTemp(*AtRest);
			if (!Pilot)
				for (auto& T : Window.Internal)
					if (!T.Value.IsEmpty() && T.Value.Last().Step == Window.Step)
						Control.Internal.Add(T.Key, T.Value.Pop(EAllowShrinking::No).Error);
			auto& Guide = Control.Errors;
			Guide.Reset();
			Control.FramePositions.Reset();
			Control.AutoFrameTurns.Reset();
			for (int K : R.Schedule.FormulaAt(At, Frame.Left, R.Actions))
			{
				const auto& T = R.Actions[K].Track;
				Solve::FGoalSample Sample;
				const auto State = T.Sample(At, Frame.Left || T.Path->Use.Range.End == At, Sample, Issue);
				if (State == Motion::ETargetState::Invalid) return false;
				if (State != Motion::ETargetState::Active || T.Goal.Weight <= 0. || T.Goal.Spec.bMissing || T.Goal.Spec.bOccluded) continue;
				Confirmed(T.Reference, Sample.FrozenReferenceWorld);
				if (const FVector* Prior = Window.Previous.Find(K)) Sample.PreviousRotationError = *Prior;
				if (!Pilot && !Window.Tracks.IsEmpty())
				{
					auto& Offset = Guide.AddDefaulted_GetRef();
					if (auto* Track = Window.Tracks.Find(K); Track && !Track->IsEmpty() && Track->Last().Step == Window.Step)
						Offset = Track->Pop(EAllowShrinking::No).Error;
				}
				if (const auto& Rigid = R.Actions[K].Operation.Rigid)
				{
					if (T.Goal.IsPoint()) Control.FramePositions.Add(Samples.Num());
					else if (Rigid->AutoOrientationWeight) Control.AutoFrameTurns.Add(Samples.Num());
				}
				Active.Add(K);
				Goals.Add(T.Goal);
				Samples.Add(MoveTemp(Sample));
			}
			// Estimate the continuous, unconstrained preference before fixed
			// locks join otherwise independent chains. The emitting pass always
			// carries the complete original contact contract.
			const bool CarryContacts = !Pilot || (Window.Tracks.IsEmpty() && Window.Internal.IsEmpty());
			if (CarryContacts) Frame.Contacts = MoveTemp(R.Contacts);
			const bool Emit = !Pilot && R.Grid.IsValidIndex(R.Output.SolvedSamples) && R.Grid[R.Output.SolvedSamples] == At;
			auto& Clip = Pilot ? Estimates[I] : R.Output;
			if (!Players[I]->Step(Frame, *Native, MoveTemp(Goals), Samples, R.Follow, *R.Batch, Clip, Emit, Issue)) return false;
			for (int J=0; J<Active.Num(); ++J)
			{
				auto& A = R.Actions[Active[J]];
				if (A.Predecessor == INDEX_NONE || A.Operation.Use.Range.Begin != At) continue;
				const double Start = FPlatformTime::Seconds();
				if (!EnterAction(R, A, *Players[I], Samples[J], Snap, Roles, Players, Issue, Pilot)) return false;
				Clip.SolveMs += (FPlatformTime::Seconds() - Start) * 1000.;
			}
			// Record only the offset introduced by solving. The requested turn
			// is already in the curve and must not itself be damped or delayed.
			auto& Previous = Window.Previous;
			Previous.Reset();
			const auto& Accepted = Players[I]->Accepted().World;
			if (!Pilot) Window.Reach.Observe(R, Players[I]->Accepted(), Active, Samples);
			if (Pilot)
			{
				Window.ObserveSupports(R, Active, At.AsDouble(), Accepted);
				TSet<int32> Driven;
				for (int K : Active)
				{
					const auto& G = R.Actions[K].Track.Goal;
					if (G.Channel == Solve::EGoalChannel::Orientation) Driven.Add(G.Bone);
				}
				for (auto& T : Window.Internal)
				{
					if (Driven.Contains(T.Key)) continue;
					const auto& Local = Players[I]->Accepted().Local[T.Key];
					FQuat Q = Local.Orientation;
					Q.EnforceShortestArcWith(FQuat::Identity);
					const bool Free = R.Program.Skeleton.Bones[T.Key].Frame.Rotation == EJointRotation::Orientation;
					T.Value.Add({Window.Step, At.AsDouble(), Free ? Q.ToRotationVector() : Local.Rotation * (UE_DOUBLE_PI / 180.)});
				}
			}
			for (int J = 0; J < Active.Num(); ++J)
			{
				const auto& G = R.Actions[Active[J]].Track.Goal;
				if (G.Channel != Solve::EGoalChannel::Orientation) continue;
				const auto* Target = Accepted.Find(G.Bone);
				const auto* RefBone = Accepted.Find(G.ReferenceBone);
				if (!Target || (G.ReferenceBone != INDEX_NONE && !RefBone)) continue;
				const auto& S = Samples[J];
				const FQuat Ref = RefBone ? (G.ReferenceAnchor * *RefBone).GetRotation() : S.FrozenReferenceWorld.GetRotation();
				const auto& V = S.Expected.Value;
				FQuat Offset = Ref.Inverse() * (G.Anchor * *Target).GetRotation() * FQuat(V.X, V.Y, V.Z, V.W).Inverse();
				Offset.Normalize();
				Offset.EnforceShortestArcWith(FQuat::Identity);
				const FVector Error = Offset.ToRotationVector();
				Previous.Add(Active[J], Error);
				if (Pilot)
					if (auto* Track = Window.Tracks.Find(Active[J]))
						Track->Add({Window.Step, At.AsDouble(), Error});
			}
			++Window.Step;
			if (CarryContacts) R.Contacts = MoveTemp(Frame.Contacts);
			Solved.Add(Snap.Owner, &Players[I]->Accepted());
		}
	}
	for (int I = 0; I < Roles.Num(); ++I)
		if (Players[I])
		{
			auto& Clip = Roles[I].Output;
			if (Pilot)
			{
				const double Begin = FPlatformTime::Seconds();
				Windows[I].Solve();
				Clip.SolveMs += Estimates[I].SolveMs + (FPlatformTime::Seconds() - Begin) * 1000.;
				Clip.Iterations += Estimates[I].Iterations;
				Clip.FK += Estimates[I].FK;
			UE_LOG(LogTemp, Display, TEXT("Formula guide binding=%s curves=%d samples=%d iterations=%d pilot_ms=%.2f support_samples=%d"),
			       *Clip.Alias, Windows[I].Tracks.Num(), Estimates[I].WindowFrames, Estimates[I].Iterations, Estimates[I].SolveMs, Windows[I].HeldSamples);
				continue;
			}
			Windows[I].Reach.Report(Roles[I]);
			UE_LOG(LogTemp, Display, TEXT("Formula motion binding=%s native=%d local=%d ik=%d iterations=%d solve_ms=%.2f"),
			       *Clip.Alias, Clip.SolvedSamples, Players[I]->DirectSamples(),
			       Clip.WindowFrames - Players[I]->DirectSamples(), Clip.Iterations, Clip.SolveMs);
		}
	return true;
}

bool SolveCurves(TArray<FRole>& Roles, FInputSnapshot& Snap, AssetEdit::FIssue& Issue)
{
	TArray<FCorrectionWindow> Windows;
	Windows.SetNum(Roles.Num());
	bool Pilot = false;
	for (int I = 0; I < Roles.Num(); ++I)
		if (Roles[I].Prepared) Pilot |= Windows[I].Prepare(Roles[I]);
	if (Pilot && !SolveCurveSweep(Roles, Snap, Issue, Windows, true)) return false;
	return SolveCurveSweep(Roles, Snap, Issue, Windows, false);
}

bool Watch(FSourceValidator &V, FRole &R, FInputSnapshot &Snap)
{
	SelectOwner(Snap, R);
	const auto &Frozen = Snap.Bindings[Snap.Owner];
	for (const auto &Observation : R.Observations)
	{
		auto &Watches = R.Output.Watch.Add(Observation.Value.AsDecimal());
		R.Output.CollisionTimes.Add(Observation.Value.AsDecimal(),Observation.Key);
		const int32 Hi = FMath::Clamp(Algo::LowerBound(R.Grid, Observation.Key), 0, R.Grid.Num() - 1);
		const int32 Lo = R.Grid[Hi] == Observation.Key ? Hi : FMath::Max(0, Hi - 1);
		const double Alpha = Lo == Hi ? 0.
		                              : (Observation.Key.AsDouble() - R.Grid[Lo].AsDouble()) /
		                                    (R.Grid[Hi].AsDouble() - R.Grid[Lo].AsDouble());
		TMap<int32, FTransform> Components;
		auto TrackComponent = [&](auto &&Self, int32 J) -> FTransform {
			if (const auto *Found = Components.Find(J))
				return *Found;
			const auto &T = R.Output.Tracks[J];
			auto Local = [&](int32 I) {
				return FTransform(FQuat(T.Rotations[I]), FVector(T.Positions[I]), FVector(T.Scales[I]));
			};
			FTransform M;
			M.Blend(Local(Lo), Local(Hi), R.StepInterpolation ? 0. : Alpha);
			const int32 Parent = Frozen.Skeleton.Bones[J].Parent;
			if (Parent != INDEX_NONE)
				M = M * Self(Self, Parent);
			Components.Add(J, M);
			return M;
		};
		const bool Formula = R.Output.Solver == TEXT("formula");
		const auto Selected = Formula ? R.Schedule.FormulaAt(Observation.Key, Observation.Key == R.Meta.Window.End, R.Actions)
		                              : R.Schedule.At(Observation.Key, false);
		for (int32 Id : Selected)
		{
			const auto& A=R.Actions[Id];
			Solve::FGoalSample G;
			const auto State = A.Track.Sample(Observation.Key, Formula && A.Path.Use.Range.End == Observation.Key, G, V.Issue);
			if (State == Motion::ETargetState::Invalid)
				return false;
			if (State == Motion::ETargetState::Active)
			{
				auto &W = Watches.AddDefaulted_GetRef();
				W.Bone = A.Selection.Bone;
				W.Goal = A.Selection.Goal;
				W.Channel = FName(*A.Selection.Channel);
				W.Anchor = A.Selection.Anchor;
				W.Reference = A.Selection.Reference;
				W.Desired = G.Expected.Value;
				W.Axes = A.Track.Goal.Axes;
				W.Action = FString::Join(A.Track.Goal.Source, TEXT("."));
				const auto &Saved = Snap.Times[Observation.Key].Poses[Snap.Owner];
				const int32 Index = Frozen.Skeleton.IndexByName[W.Bone];
				W.SavedBoneWorld = Saved.NativeComponent[Index] * Saved.ComponentWorld;
				W.TrackBoneWorld = TrackComponent(TrackComponent, Index) * Saved.ComponentWorld;
			}
		}
	}

	return true;
}

// One point per spatial anchor and reference class, even when a rigid target
// contributes two channels. Keep the activity mask, not a pose per frame.
struct FControlIndex
{
	TMap<TTuple<FName, FVector, bool>, int32> Ids;

	template<typename T>
	int32 FindOrAdd(const T& Goal, FActiveControls& Controls, int32 Count)
	{
		if (Input::Relation::Missing(Goal.Goal)) return INDEX_NONE;
		const auto Kind = Goal.Reference.Kind;
		const bool Local = Kind != EReferenceKind::SequenceWorld && Kind != EReferenceKind::Component;
		const FVector Offset = Goal.Anchor.GetTranslation();
		const auto Key = MakeTuple(Goal.Bone, Offset, Local);
		if (const auto* Id = Ids.Find(Key)) return *Id;
		const int32 Id = Controls.Anchors.AddDefaulted();
		auto& Point = Controls.Anchors[Id];
		Point.Bone = Goal.Bone;
		Point.Offset = Offset;
		Point.bLocal = Local;
		Point.Samples.Init(false, Count);
		Ids.Add(Key, Id);
		return Id;
	}
};
} // namespace

void CollectDraftControls(const FCapture& Data, TConstArrayView<FFrameTime> Ticks, TArray<FActiveControls>& Out)
{
	for (const auto& Clip : Data.Clips)
	{
		auto& Controls = Out.AddDefaulted_GetRef();
		Controls.Binding = Clip.Binding;
		Controls.Alias = Clip.Alias;
		FControlIndex Index;
		for (int32 I = 0; I < Ticks.Num(); ++I)
			if (const auto* Watch = Clip.Watch.Find(Ticks[I].AsDecimal()))
				for (const auto& W : *Watch)
				{
					const int32 Id = Index.FindOrAdd(W, Controls, Ticks.Num());
					if (Id != INDEX_NONE) Controls.Anchors[Id].Samples[I] = true;
				}
	}
}

// Capture of a saved take needs the authored schedule but never another solve,
// native pose freeze, collision pass or re-evaluation of the intended curve.
bool CollectActiveControls(ULevelSequence& Sequence, const FJsonObject& Document, const FString& SavedAlias,
                           const UMovieSceneSkeletalAnimationSection* SavedSection, TConstArrayView<FFrameTime> Ticks,
                           TArray<FActiveControls>& Out, AssetEdit::FIssue& Issue)
{
	FBindings Bindings(Sequence);
	FSourceValidator V(Sequence, Issue, Bindings);
	V.Authoring = {Document.TryGetField(TEXT("bone_animation")), {TEXT("bone_animation")}};
	const FObject* Events = nullptr;
	if (Document.TryGetObjectField(TEXT("events"), Events)) V.Events = *Events;
	if (!V.Authoring.Object() || V.Authoring.Object()->Values.IsEmpty() ||
	    (SavedSection && !V.Authoring.At(SavedAlias).Object()))
		return V.Fail(V.Authoring, TEXT("Choose a Level Sequence with bone_animation source for the captured binding."),
		              TEXT("active_controls_source_absent"));

	TArray<FRole> Roles;
	bool Formula = !Document.HasField(TEXT("physics_scene"));
	for (const FString& Name : Keys(V.Authoring))
	{
		if (SavedSection && Name != SavedAlias) continue;
		FRole& R = Roles.AddDefaulted_GetRef();
		R.Row = V.Authoring.At(Name);
		R.Bound = Bindings.Find(Name);
		if (!R.Bound || !R.Bound->Mesh)
			return V.Fail(R.Row, TEXT("Cannot resolve the active control binding on this sequence."));
		R.Meta.Owner = Name;
		const auto Avoidance = R.Row.At(TEXT("auto_avoidance"));
		if (!ReadAutoAvoidance(Avoidance.Value, R.AutoAvoidance))
			return V.Fail(Avoidance, TEXT("auto_avoidance must be a boolean."));
		FSourceValidator::FExpanded Expanded;
		TArray<FBindingRequest> Requests;
		if (!V.Range(R.Row.At(TEXT("range")), nullptr, R.Meta.Window) ||
		    !V.ExpandTargets(R.Row, Expanded) ||
		    !PrepareActions(V, R, R.Row, Expanded, Requests))
			return false;
		R.Prepared = true;
		Formula &= !NeedsArchivedScene(R) && Keys(R.Row.At(TEXT("relations"))).IsEmpty() &&
		           Keys(R.Row.At(TEXT("effort"))).IsEmpty();
	}

	for (auto& R : Roles)
	{
		FRational Shift;
		if (SavedSection)
		{
			const auto Output = R.Row.At(TEXT("output"));
			const auto Asset = Output.At(TEXT("anim_sequence"));
			const auto* Anim = Cast<UAnimSequence>(SavedSection->GetAnimation());
			if (!Asset.Text() || !Anim || !Anim->GetDataModel() ||
			    FPackageName::ObjectPathToPackageName(Asset.Value->AsString()) != Anim->GetOutermost()->GetName())
				return V.Fail(Output, TEXT("The animation being played is not this binding's authored output."),
				              TEXT("active_controls_output_mismatch"));
			const auto Start = Output.At(TEXT("start_frame"));
			const auto Rate = Anim->GetDataModel()->GetFrameRate();
			FRational Offset;
			const FRational First{Start.Number() ? -int64(Start.Value->AsNumber()) : 0, 1};
			if (!First.Scale(Rate.Denominator, Rate.Numerator, Offset) || !R.Meta.Window.Begin.Add(Offset, Shift))
				return V.Fail(Output, TEXT("Cannot map the native animation origin to the control timeline."));
		}

		if (Formula)
		{
			OrderFormulaActions(R.Actions, R.Row.At(TEXT("targets")));
			PlanPassages(R.Actions);
		}
		R.Schedule.Build(R.Actions, true);
		auto& Controls = Out.AddDefaulted_GetRef();
		Controls.Binding = R.Bound->Id;
		Controls.Alias = R.Bound->Alias;
		FControlIndex Index;
		TArray<int32> Slots;
		for (const auto& A : R.Actions)
			Slots.Add(Index.FindOrAdd(A.Selection, Controls, Ticks.Num()));

		for (int32 I = 0; I < Ticks.Num(); ++I)
		{
			double Tick = Ticks[I].AsDecimal();
			if (SavedSection)
			{
				// Use the player's mapping, including loops. Restore exact native
				// tick boundaries lost to the float subframe of a seconds transform.
				Tick = SavedSection->MapTimeToAnimation(Ticks[I], V.Clock.Tick) * V.Clock.Tick.AsDecimal();
				if (FMath::Abs(Tick - FMath::RoundToDouble(Tick)) < V.Clock.Tick.AsDecimal() * FLT_EPSILON)
					Tick = FMath::RoundToDouble(Tick);
			}
			FRational Frame, Relative, Time;
			if (!FRational::Decimal(Tick, Frame) ||
			    !Frame.Scale(V.Clock.Tick.Denominator, V.Clock.Tick.Numerator, Relative) || !Relative.Add(Shift, Time))
				return V.Fail(R.Row, TEXT("Cannot resolve control time at the requested frame."));
			const auto Active = Formula ? R.Schedule.FormulaAt(Time, Time == R.Meta.Window.End, R.Actions)
			                            : R.Schedule.At(Time, false);
			for (int32 Id : Active)
				if (Slots[Id] != INDEX_NONE) Controls.Anchors[Slots[Id]].Samples[I] = true;
		}
	}
	return true;
}
static bool SampleWindow(ULevelSequence &Source,const FJsonObject &Document,TConstArrayView<FFrameTime> Ticks,FCapture &Out,
                         AssetEdit::FIssue &Issue,const TMap<FString,Output::FSampleGrid>* Outputs,bool Retry,bool& Local,FReferenceView* Inspect=nullptr)
{
	const TSharedPtr<FJsonObject> *BoneRows = nullptr;
	if (!Document.TryGetObjectField(TEXT("bone_animation"), BoneRows) || (*BoneRows)->Values.IsEmpty())
		return true;
	if (Outputs)
		for (const auto &Entry : *Outputs)
			if (!(*BoneRows)->HasField(Entry.Key))
				return Bad(Issue, {TEXT("bone_animation"), Entry.Key},
				           TEXT("Selected native output has no authored binding."));
	TUniquePtr<FBindings> Bound;
	TUniquePtr<FSourceValidator> Validator;
	TRange<FFrameNumber> Playback;
	FString SourcePath;
	if(!FNativePhase::Native([&]
	{
		FNativePhase::Observe(&Source);
		SourcePath=Source.GetOutermost()->GetName();
		Bound=MakeUnique<FBindings>(Source);
		Validator=MakeUnique<FSourceValidator>(Source,Issue,*Bound);
		if(auto* Movie=Source.GetMovieScene()){Playback=Movie->GetPlaybackRange();return true;}
		return Bad(Issue,{},TEXT("Missing native MovieScene."));
	}))return false;
	auto& Bindings=*Bound;
	auto& V=*Validator;
	const TSharedPtr<FJsonObject> *Events = nullptr;
	if (Document.TryGetObjectField(TEXT("events"), Events))
		V.Events = *Events;
	TMap<FRational, FFrameTime> Observations;
	for (auto Tick : Ticks)
	{
		FRational Frame, At;
		if (!FRational::Decimal(Tick.AsDecimal(), Frame) ||
		    !Frame.Scale(V.Clock.Tick.Denominator, V.Clock.Tick.Numerator, At))
			return Bad(Issue, {}, TEXT("Invalid native capture time."));
		Observations.Add(At, Tick);
	}
	TArray<FRole> Roles;
	ON_SCOPE_EXIT
	{
		FNativePhase::Native([&]
		{
			for(auto& R:Roles)R.Batch.Reset();
			Validator.Reset();Bound.Reset();return true;
		},true);
	};
	TMap<FString, int32> Indices;
	TArray<FBindingRequest> Requests;
	TSet<FRational> Times;
	FNode Rows{MakeShared<FJsonValueObject>(*BoneRows), {TEXT("bone_animation")}};
	V.Authoring=Rows;
	V.Definitions.Reserve((*BoneRows)->Values.Num());
	for (const auto &Name : Keys(Rows))
	{
		auto &R = Roles.AddDefaulted_GetRef();
		R.Row = Rows.At(Name);
		if (!V.LoopSettings(R.Row.At(TEXT("output")),R.LoopDelta,R.Periodic)) return false;
		R.Playback=Playback;
		R.Output.Alias = Name;
		Indices.Add(Name, Roles.Num() - 1);
		if (!V.Range(R.Row.At(TEXT("range")), nullptr, R.Meta.Window))
			return false;
		R.Output.Window = R.Meta.Window;
		if (Inspect)
		{
			if (Inspect->At<R.Meta.Window.Begin || Inspect->At>R.Meta.Window.End) continue;
			R.Output.Rate=V.Clock.Display;
			FRational Length,Frames;
			const auto Start=R.Meta.Window.Begin;
			if (!Inspect->At.Add({-Start.Numerator,Start.Denominator},Length) ||
			    !V.Clock.AtRate(Length,V.Clock.Display,Frames) || Frames.AsDouble()>=MAX_int32 ||
			    !SampleTimes(V,R,0,int32(Frames.Numerator/Frames.Denominator))) return false;
			if (R.Grid.Last()<Inspect->At) R.Grid.Add(Inspect->At);
		}
		else if (Outputs)
		{
			R.Output.Rate = V.Clock.Display;
			if (const auto *G = Outputs->Find(Name))
			{
				if (G->Window.Begin != R.Meta.Window.Begin || G->Window.End != R.Meta.Window.End ||
				    !G->Rate.IsValid() || G->Intervals <= 0)
					return V.Fail(R.Row.At(TEXT("range")),
					              TEXT("The resolved output and the selected source window differ."));
				R.Persistent = true;

				R.OutputGrid = G;

				R.StepInterpolation = G->StepInterpolation;
				R.Output.Rate = G->Rate;
				if (!SampleTimes(V, R, 0, G->Intervals))
					return false;
			}
		}
		else
		{
			const TSharedPtr<FJsonObject>* PhysicalSettings=nullptr;
			bool Whole=false,Extra=false;
			if (Document.TryGetObjectField(TEXT("physics_scene"),PhysicalSettings))
				(*PhysicalSettings)->TryGetBoolField(TEXT("refine"),Whole);
			R.Row.Object()->TryGetBoolField(TEXT("auto_avoidance"),Extra);
			if (!FNativePhase::Native([&]{return Grid(V,R,Observations,Requests,Retry || Whole || Extra || R.LoopDelta.IsSet(),Local);})) return false;
		}
		for (const auto &P : R.Observations)
			Times.Add(P.Key);
	}
	// A second authored binding is not itself a joint solve. Start
	// at the visible draft supports. Only an overlapping moving bone
	// reference needs both full histories, including transitive sources.
	auto Intersects=[&](const FRole& R,const FTimeWindow& W,const FTimeWindow& Source) {
		const auto& Window=R.DraftGrid ? R.DraftGrid->Window : R.Meta.Window;
		if (W.Begin==W.End)
			return Window.Begin<=W.Begin && W.Begin<=Window.End && Source.Contains(W.Begin);
		return FMath::Max3(Window.Begin,W.Begin,Source.Begin)<FMath::Min3(Window.End,W.End,Source.End);
	};
	if (!Outputs && Local && Roles.Num()>1)
	{
		TArray<int> Visit;
		TBitArray<> Joint(false,Roles.Num());
		for (int I=0; I<Roles.Num(); ++I) if (Roles[I].DraftGrid) Visit.Add(I);
		for (int J=0; J<Visit.Num(); ++J)
		{
			const int I=Visit[J];
			auto& R=Roles[I];
			if (!R.Bound && !FNativePhase::Native([&]{return PrepareRole(V,R,Requests);})) return false;
			auto Include=[&](const FReference& Ref,const FTimeWindow& W) {
				if (Ref.Kind!=EReferenceKind::ExternalBone) return true;
				const int* Other=Indices.Find(Ref.Binding);
				if (!Other || *Other==I || !Intersects(R,W,Roles[*Other].Meta.Window)) return true;
				for (int K : {I,*Other})
				{
					if (Joint[K]) continue;
					Joint[K]=true;
					auto& Member=Roles[K];
					if (Member.DraftGrid && Member.DraftGrid->Intervals!=Member.DraftIntervals)
					{
						Member.Output.PreviewCoverage->Expansion=TEXT("joint_bindings");
						if (!SetDraftSupport(V,Member,0,Member.DraftIntervals)) return false;
					}
					Visit.Add(K);
				}
				return true;
			};
			for (const auto& A : R.Actions) if (!Include(A.Selection.Reference,A.Operation.Use.Range)) return false;
			for (const auto& C : R.Contacts) if (!Include(C.Reference,C.Window)) return false;
		}
		Local=Roles.ContainsByPredicate([](const FRole& R) {
			return R.DraftGrid && R.DraftGrid->Intervals!=R.DraftIntervals;
		});
	}
	TArray<TPair<int32, FRational>> Pending;
	auto NeedOne = [&](int32 I, FRational At) {
		if (Roles[I].Needed.Contains(At))
			return;
		Roles[I].Needed.Add(At);
		Pending.Emplace(I, At);
		Times.Add(At);
	};
	// A draft starts with its dependency-expanded support. Formal and
	// referenced grids still start at the actual authored beginning.
	auto Need = [&](int32 I, FRational At) {
		auto &R = Roles[I];
		const auto Rate = R.Output.Rate;
		for (;;)
		{
			FRational Offset, T;
			if (!FRational{R.NextHistoryFrame, 1}.Scale(Rate.Denominator, Rate.Numerator, Offset) ||
			    !R.Meta.Window.Begin.Add(Offset, T) || At < T)
				break;
			NeedOne(I, T);
			++R.NextHistoryFrame;
		}
		NeedOne(I, At);
	};
	for (int32 I = 0; I < Roles.Num(); ++I)
		for (auto At : Roles[I].Grid)
			Need(I, At);
	// A participating mechanism can be driven exclusively by contact.
	// No pointing/lock edge is required to bring its independent joints
	// and mass into the same problem. Do not grant it an output here.
	const TSharedPtr<FJsonObject>* Physics=nullptr;
	const TSharedPtr<FJsonObject>* Actors=nullptr;
	if (!Pending.IsEmpty() && Document.TryGetObjectField(TEXT("physics_scene"),Physics) &&
		(*Physics)->TryGetObjectField(TEXT("participants"),Actors))
	{
		for (int I=0;I<Roles.Num();++I)
		{
			auto& R=Roles[I];
			if (!(*Actors)->HasField(R.Output.Alias) || !R.Grid.IsEmpty()) continue;
			if (!R.Output.Rate.IsValid()) R.Output.Rate=V.Clock.Display;
			NeedOne(I,R.Meta.Window.Begin);
		}
	}
	for (int32 P = 0; P < Pending.Num(); ++P)
	{
		const auto [Id, At] = Pending[P];
		auto &R = Roles[Id];
		if (!R.Prepared)
		{
			if (!R.Bound && !FNativePhase::Native([&]{ return PrepareRole(V,R,Requests); })) return false;
			R.Prepared = true;
			// Referenced authored actions without their own destination still
			// supply variables. Give them a private grid, never a new output.
			if (R.Grid.IsEmpty())
			{
				R.ReferenceOnly=true;
				FRational Neg=R.Meta.Window.Begin,Duration,Count;
				Neg.Numerator=-Neg.Numerator;
				if (!R.Meta.Window.End.Add(Neg,Duration) || !V.Clock.AtRate(Duration,R.Output.Rate,Count) ||
				    !SampleTimes(V,R,0,int32(Count.Numerator/Count.Denominator))) return false;
				if (R.Grid.Last()<R.Meta.Window.End) R.Grid.Add(R.Meta.Window.End);
				for (auto T : R.Grid) NeedOne(Id,T);
			}
			// A short action can be entirely between the output keys of
			// both roles. Discover its participant before freezing either.
			auto Join=[&](const FReference& Ref,const FTimeWindow& W) {
				if (Ref.Kind!=EReferenceKind::ExternalBone) return;
				const auto* Other=Indices.Find(Ref.Binding);
				if (!Other) return;
				const auto& Span=Roles[*Other].Meta.Window;
				if (Intersects(R,W,Span)) NeedOne(*Other,FMath::Max(Span.Begin,W.Begin));
			};
			for (const auto& A : R.Actions) Join(A.Selection.Reference,A.Operation.Use.Range);
			for (const auto& C : R.Contacts) Join(C.Reference,C.Window);
			// Only a real earlier tick can supply an incoming physical velocity.
			TOptional<FRational> Before, After;
			V.Clock.AdjacentTicks(R.Grid[0],Playback,Before,After);
			if (Before) Times.Add(*Before);
		}
		while (R.NextFollowEdge < R.FollowEdges.Num() && R.FollowEdges[R.NextFollowEdge] <= At)
			NeedOne(Id, R.FollowEdges[R.NextFollowEdge++]);
		const bool Left = At == R.Meta.Window.End;
		auto Link = [&](const FReference &Ref, const FPath &Path, const FTimeWindow &Window) {
			if (Ref.Kind != EReferenceKind::ExternalBone)
				return;
			const int32 *RefId = Indices.Find(Ref.Binding);
			if (!RefId || !Inside(Roles[*RefId].Meta.Window, At, Left))
				return;
			Need(*RefId, At);
		};
		for (const auto &A : R.Actions)
			if (Inside(A.Operation.Use.Range, At, Left))
				Link(A.Selection.Reference, A.Operation.Use.Source, A.Operation.Use.Range);
		for (const auto &C : R.Contacts)
			if (Inside(C.Window, At, Left))
			{
				if (C.Keep)
					Need(Id, C.Window.Begin);
				Link(C.Reference, C.Source, C.Window);
			}
	}
	if (Pending.IsEmpty()) return true;
	TMap<FString, TSet<FName>> External;
	TSet<FString> SurfaceObjects, ContactObjects;
	Collision::FContactSurfaces MaterialSurfaces;
	auto ExternalRef = [&](const FReference &Ref, bool ObserveSurface, bool Contact = false) {
		if (Ref.Kind == EReferenceKind::ExternalBinding || Ref.Kind == EReferenceKind::ExternalBone)
		{
			auto &Bones = External.FindOrAdd(Ref.Binding);
			if (ObserveSurface)
			{
				SurfaceObjects.Add(Ref.Binding);
				if (Contact) ContactObjects.Add(Ref.Binding);
			}
			if (Ref.Kind == EReferenceKind::ExternalBone)
				Bones.Add(Ref.Bone);
		}
	};
	for (const auto &R : Roles)
		if (R.Prepared)
		{
			for (const auto& C : R.Contacts) MaterialSurfaces.Request(C);
			for (auto At : R.Needed)
			{
				const bool Left = At == R.Meta.Window.End;
				for (const auto &A : R.Actions)
					if (Inside(A.Operation.Use.Range, At, Left))
						ExternalRef(A.Selection.Reference, R.AutoAvoidance);
				for (const auto &C : R.Contacts)
					if (Inside(C.Window, At, Left))
						ExternalRef(C.Reference, R.AutoAvoidance, true);
			}
			for (const auto &Point : R.Observations)
				for (const auto &A : R.Actions)
					if (A.Operation.Use.Range.Contains(Point.Key))
						ExternalRef(A.Selection.Reference, R.AutoAvoidance);
		}
	const bool HasRelations = Roles.ContainsByPredicate([](const FRole& R){return R.Prepared && !R.RelationRequests.IsEmpty();});
	const bool UseScene = Inspect || Document.HasField(TEXT("physics_scene")) || Roles.ContainsByPredicate(NeedsArchivedScene);
	const bool Formula = !UseScene && !HasRelations;
	// Defer work that requires live components until the complete request is known.
	// Formula playback only observes mesh data explicitly requested by material anchors.
	if (UseScene || HasRelations)
		for (auto& R : Roles)
		{
			if (!R.Prepared) continue;
			const TSharedPtr<FJsonObject>* DefinitionPhysics=nullptr;
			const TSharedPtr<FJsonObject>* PhysicsBodies=nullptr;
			if (R.Definition->Fields->TryGetObjectField(TEXT("physics"),DefinitionPhysics) &&
				(*DefinitionPhysics)->TryGetObjectField(TEXT("bodies"),PhysicsBodies))
				for (const auto& Item:(*PhysicsBodies)->Values)
				{
					const TSharedPtr<FJsonObject>* Spec=nullptr;
					if (Item.Value->TryGetObject(Spec) && Dynamics::UsesSkin(**Spec)) { R.PhysicalSkin=true; break; }
				}
			R.PhysicalSkin |= Dynamics::NeedsProjection(*R.Definition->Fields);
			if (R.PhysicalSkin) R.MeshLods.AddUnique(0);
		}
	Dynamics::FSceneSources PhysicalSources;
	PhysicalSources.UseWorld = UseScene;
	const TSharedPtr<FJsonObject>* SceneSettings=nullptr;
	if (Document.HasField(TEXT("physics_scene")))
	{
		if (!Document.TryGetObjectField(TEXT("physics_scene"),SceneSettings)) return Bad(Issue,{TEXT("physics_scene")},TEXT("Expected a physical scene object."));
		if ((*SceneSettings)->HasField(TEXT("environment")))
		{
			FString Mode;
			if (!(*SceneSettings)->TryGetStringField(TEXT("environment"),Mode) ||
				(Mode!=TEXT("none") && Mode!=TEXT("world_static")))
				return Bad(Issue,{TEXT("physics_scene"),TEXT("environment")},TEXT("Choose world_static or none."));
			PhysicalSources.UseWorld=Mode!=TEXT("none");
		}
		const TSharedPtr<FJsonObject>* Participants=nullptr;
		if ((*SceneSettings)->HasField(TEXT("participants")))
		{
			if (!(*SceneSettings)->TryGetObjectField(TEXT("participants"),Participants))
				return Bad(Issue,{TEXT("physics_scene"),TEXT("participants")},TEXT("Use a map keyed by binding alias."));
			for (const auto& KV:(*Participants)->Values)
			{
				const FString& KVName = UaiJson::Name(KV.Key);
				const TSharedPtr<FJsonObject>* Params=nullptr;
				if (!KV.Value->TryGetObject(Params))
					return Bad(Issue,{TEXT("physics_scene"),TEXT("participants"),KVName},TEXT("Expected participant settings."));
				if (Indices.Contains(KVName)) continue;
				PhysicalSources.Requested.Add(KVName,*Params);
				const TSharedPtr<FJsonObject>* OutRow=nullptr;
				FString Destination;
				if ((*Params)->TryGetObjectField(TEXT("output"),OutRow) && (*OutRow)->TryGetStringField(TEXT("binding"),Destination) &&
					!Destination.IsEmpty() && Destination!=KVName)
				{
					External.FindOrAdd(Destination);
					if (!Requests.ContainsByPredicate([&](const auto& R){return R.Alias==Destination;}))
						Requests.AddDefaulted_GetRef().Alias=Destination;
				}
				External.FindOrAdd(KVName);
				if (!Requests.ContainsByPredicate([&](const auto& R){return R.Alias==KVName;}))
					Requests.AddDefaulted_GetRef().Alias=KVName;
			}
		}
	}
	Requests.RemoveAll([&](FBindingRequest &Req) {
		const int32 *Id = Indices.Find(Req.Alias);
		if (Id && Roles[*Id].Prepared)
			return false;
		const auto *Selected = External.Find(Req.Alias);
		if (!Selected)
			return true;
		Req.Bones = Selected->Array();
		return false;
	});
	Collision::FSceneObservation GeometryScene;
	FVisitObject GeometryObserver;
	if (Inspect) PhysicalSources.UseWorld=false;
	if (PhysicalSources.UseWorld || !PhysicalSources.Requested.IsEmpty() || !MaterialSurfaces.IsEmpty() || !SurfaceObjects.IsEmpty() || Roles.ContainsByPredicate([](const FRole &R) { return !R.MeshLods.IsEmpty(); }))
		GeometryObserver = [&](FRational At, const FString &Alias, UObject &Object, const FFrozenPose &Actual) {
			if (!Formula && !PhysicalSources.Observed.Contains(Alias))
			{
				auto* Live=PhysicalSources.UseWorld ? Bindings.Find(Alias) : nullptr;
				PhysicalSources.Capture(Alias,Object,Live?Live->Object:nullptr);
			}
			MaterialSurfaces.Capture(Alias, Object);
			const int *Id = Indices.Find(Alias);
			const FRole *Role = Id && Roles[*Id].Prepared ? &Roles[*Id] : nullptr;
			const bool Survey = Role && Role->AutoAvoidance;
			const bool Body = !Survey && SurfaceObjects.Contains(Alias);
			const TConstArrayView<int> Lods = Role ? TConstArrayView<int>(Role->MeshLods) : TConstArrayView<int>();
			if (Lods.IsEmpty() && !Body) return;
			const bool PhysicsSkin = Role && Role->PhysicalSkin;
			auto *Bound = (Survey || PhysicsSkin) ? Bindings.Find(Alias) : nullptr;
			GeometryScene.Capture(At, Alias, Object, Actual, Bound ? Bound->Component : nullptr, Lods, Survey, Body,
			                      ContactObjects.Contains(Alias),PhysicsSkin);
		};
	FInputSnapshot Captured;
	const auto &First = Roles[Pending[0].Key];
	Captured.Owner = First.Output.Alias;
	Captured.Window = First.Meta.Window;
	const double Start = FPlatformTime::Seconds();
	FString Why;
	auto ReportRoleFailure = [&](const FRole &Role, const TCHAR *Stage, TOptional<FRational> At = {}, bool DuringSolve = true) {
		if (UE_LOG_ACTIVE(LogUaiBoneCollisionWitness,Verbose) && FNativePhase::Cancelled())
			UE_LOG(LogUaiBoneCollisionWitness,Verbose,TEXT("Cancelled binding=%s stage=%s schedule_t=%.12g current_stage_incomplete=1"),
			       *Role.Output.Alias,Stage,At ? At->AsDouble() : -1.);
		if (DuringSolve && !FNativePhase::Cancelled() && Issue.Code != TEXT("operation_cancelled") &&
		    Issue.Code != TEXT("animation_bone_hard_conflict"))
		{
			if (!Issue.ConstraintEvidence) Issue.ConstraintEvidence = MakeShared<FJsonObject>();
			auto& Evidence = *Issue.ConstraintEvidence;
			const TSharedPtr<FJsonObject>* Previous=nullptr;
			auto Bounds=Evidence.TryGetObjectField(TEXT("window"),Previous) ? *Previous : MakeShared<FJsonObject>();
			Bounds->SetStringField(TEXT("binding"),Role.Output.Alias);
			Bounds->SetStringField(TEXT("stage"),Stage);
			if (!Issue.Code.IsEmpty()) Bounds->SetStringField(TEXT("cause_code"),Issue.Code);
			Bounds->SetNumberField(TEXT("begin_s"),Role.Meta.Window.Begin.AsDouble());
			Bounds->SetNumberField(TEXT("end_s"),Role.Meta.Window.End.AsDouble());
			if (At) Bounds->SetNumberField(TEXT("schedule_s"),At->AsDouble());
			Evidence.SetObjectField(TEXT("window"),Bounds);
			if (Issue.Code.IsEmpty()) Issue.Code=TEXT("animation_bone_preview_unavailable");
			Issue.bPreparationIncomplete=true;
			if (Issue.Key.IsEmpty()) Issue.Key = Role.Row.Key;
			if (Issue.Message.IsEmpty()) Issue.Message = FString::Printf(TEXT("Trajectory preparation is incomplete during %s. %s"),Stage,*Why);
			return false;
		}
		if (!Issue.Code.IsEmpty() && !Issue.Message.IsEmpty())
			return false;
		FString Message = FString::Printf(TEXT("Bone animation failed during %s for binding %s."),
		                                  Stage, *Role.Output.Alias);
		if (At)
		{
			FRational Frame;
			if (V.Clock.AtRate(*At, V.Clock.Display, Frame))
				Message += FString::Printf(TEXT(" Processing display frame %.12g (%.12g seconds)."),
				                           Frame.AsDouble(), At->AsDouble());
		}
		if (!Why.IsEmpty())
			Message += TEXT(" ") + Why;
		if (Issue.Code.IsEmpty())
			return Bad(Issue, Role.Row.Key, MoveTemp(Message));
		Issue.Message = MoveTemp(Message);
		return false;
	};
	auto Run = [&](FInputSnapshot &Snap, FEnsureTime Ensure) {
		Out.FreezeMs = (FPlatformTime::Seconds() - Start) * 1000.;
		for (auto &R : Roles)
			if (R.Prepared)
			{
			if (!CompileRole(V,R,Snap,Formula))
					return ReportRoleFailure(R, TEXT("binding preparation"), {}, false);
				if (!MaterialSurfaces.BindAll(R.Output.Alias, GeometryScene, R.Contacts, Issue))
					return ReportRoleFailure(R, TEXT("material contact binding"), {}, false);
				if (!R.Markers.Groups.IsEmpty())
					while (R.Markers.Contacts.Num()<R.Contacts.Num()) R.Markers.Contacts.Add(INDEX_NONE);
				if (!Formula && Dynamics::NeedsProjection(*R.Definition->Fields))
				{
					const auto Mesh=GeometryScene.Meshes.FindRef({R.Output.Alias,0});
					if (!FNativePhase::Native([&]{
						return Dynamics::ProjectDefinition(R.Program,*R.Definition->Fields,
							R.Bound->Component,R.Bound->Mesh,Mesh.Get(),Issue);
					})) return false;
				}
			}
		TArray<Dynamics::FParticipant> Physical;
		if (!Formula) for (int I=0; I<Roles.Num(); ++I)
		{
			auto& R=Roles[I];
			if (!R.Prepared) continue;
			auto& Part=Physical.AddDefaulted_GetRef();
			Part.Program=&R.Program;
			Part.Producer=R.OutputGrid && !R.OutputGrid->SourcePackage.IsEmpty()?R.OutputGrid->SourcePackage:SourcePath;
			Part.Preview=!Outputs;
			Part.NativeTranslations=R.MeshReferenceTranslations;
			if (R.PhysicalSkin)
			{
				Part.Mesh=GeometryScene.Meshes.FindRef({R.Output.Alias,0});
				Part.FoldShapes=GeometryScene.FoldShapes.FindRef({R.Output.Alias,0});
			}
			Part.Follow=&R.Follow;

			Part.Batch=R.Batch.Get();
			Part.Definition=R.Definition->Fields.Get();
			Part.Loop=R.LoopDelta;
			Part.Periodic=R.Periodic;
			Part.Contacts=R.Contacts;
			Part.Retained=R.Meta.Retained;
			Part.Effort=R.Effort;
			Part.Assistance=R.Assistance;
			Part.Signals=R.Signals;
			Part.Source=R.Row.Object().Get();
			Part.Relations=R.RelationRequests;
			Part.Clip=&R.Output;
			Part.ReferenceOnly=R.ReferenceOnly;
			Part.ToTrack=R.ToFrozen;
			Part.Times=R.Grid;
			Part.Edges=R.FollowEdges;
			for (const auto& S : Part.Assistance.Spans)
			{
				Part.Edges.AddUnique(S.Window.Begin);
				Part.Edges.AddUnique(S.Window.End);
			}
			for (const auto& A:R.Actions)
			{
				// A third-party predictor can change without a draft edit.
				for (const auto& Source:{A.Local,A.Parent}) if (Source)
					for (const auto& Entry:Source->Values)
					{
						const TSharedPtr<FJsonObject>* Model=nullptr;
						FString Id;
						if (Entry.Value->TryGetObject(Model) && (*Model)->TryGetStringField(TEXT("id"),Id) && Id!=TEXT("theory"))
							Part.Unversioned=true;
					}
				Part.Edges.Add(A.Operation.Use.Range.Begin);
				Part.Edges.Add(A.Operation.Use.Range.End);
			}
			for (const auto& C:R.Contacts) { Part.Edges.Add(C.Window.Begin); Part.Edges.Add(C.Window.End); }
			Part.Groups=R.GroupTimes;
			Part.Gravity=R.GravityZ*.01;
			for (const auto& A:R.Actions) { Part.Tracks.Add(&A.Track); Part.DriveGroups.Add(A.DriveGroup); }
			R.Output.AutoAvoidance=R.AutoAvoidance;
		}
		if (Inspect) return Dynamics::GenerateReference(Document,Physical,Snap,PhysicalSources,*Inspect,Issue);
		if (Formula && !SolveCurves(Roles, Snap, Issue)) return false;
		if (Formula || !Physical.IsEmpty())
		{
			if (!Formula && !UseScene && Relations::IsKinematic(Document,Physical))
			{
				for (auto& A : Physical) A.Clip->Solver = TEXT("surface_relations");
				if (!Relations::GeneratePose(Physical,Snap,Issue)) return false;
			}
			else if (!Formula)
			{
				for (auto& A : Physical) A.Clip->Solver = TEXT("archived_physics");
				if (!Dynamics::Generate(Document,Physical,Snap,PhysicalSources,Issue)) return false;
			}
			for (int I=0; I<Roles.Num(); ++I)
			{
				auto& R=Roles[I];
				if (!R.Prepared || !R.DraftGrid) continue;
				Output::FSampleGrid::FPlayedLocals Played;
				const auto& Proof=R.Output.PlayedPhysics;
				const auto& Times=Proof ? Proof->Checks : R.Grid;
				auto Decode=[&](TConstArrayView<FRational> TimesToRead)
				{
					return FNativePhase::Native([&]{return R.OutputGrid->ReadCandidate(R.Output,TimesToRead,Played,Issue);});
				};
				if (!Decode(Times)) return false;
				if (Proof && !Proof->Review(R.Output,Played,false,R.OutputGrid->StepInterpolation,Issue,Decode)) return false;
				R.DraftPlayback=Played.Decoder;
				auto& Scope=*R.Output.PreviewCoverage;
				Scope.CompressedTimes=Played.Num();
				Scope.Compressed=R.DraftPlayback.IsValid() && Played.Num()>=R.Grid.Num();
				Scope.SoftMeasured=true;
			}
		}
	if (Outputs)
		for (auto &R : Roles)
			if (R.Persistent && !PrepareReadback(V, R, Roles, Outputs->FindChecked(R.Output.Alias), Snap, Ensure, GeometryScene, MaterialSurfaces))
				return ReportRoleFailure(R, TEXT("native output readback preparation"));
		for (auto &R : Roles)
			if (!R.Grid.IsEmpty() && !R.ReferenceOnly)
			{
				if (!Watch(V, R, Snap))
					return ReportRoleFailure(R, TEXT("playback verification"));
				R.Output.CollisionPrepareMs = GeometryScene.PrepareByBinding.FindRef(R.Output.Alias);
				R.Output.CollisionSceneQueries = GeometryScene.QueriesByBinding.FindRef(R.Output.Alias);
				UE_LOG(LogTemp,Verbose,TEXT("Bone playback solver=%s binding=%s control_ms=%.3f geometry_setup_ms=%.3f readback_setup_ms=%.3f auto_avoidance=%d"),
					*R.Output.Solver,*R.Output.Alias,R.Output.SolveMs,R.Output.CollisionPrepareMs,
					R.Output.MotionReadback ? R.Output.MotionReadback->PrepareMs : 0.,R.AutoAvoidance);
				if (R.DraftGrid)
				{
					if (!R.DraftPlayback || !R.Output.PreviewCoverage || !R.Output.PreviewCoverage->Compressed)
						return Bad(V.Issue,R.Row.Key,TEXT("Missing measured native preview playback."));
					// A unique transient decoder can transfer its strong reference
					// without dereferencing or registering any UObject off thread.
					if (R.DraftPlayback.IsUnique() && !Out.Playback.Contains(R.Output.Alias))
						Out.Playback.Add(R.Output.Alias,MoveTemp(*R.DraftPlayback));
					else if (!FNativePhase::Native([&]{Out.Playback.Add(R.Output.Alias,*R.DraftPlayback);return true;})) return false;
				}
				TArray<Diagnostics::FActionView> AnalysisActions;
				for (const auto& A : R.Actions)
				{
					AnalysisActions.Add({&A.Operation,&A.Path,&A.Timing,A.Selection.Goal,nullptr,&A.GoalChanges});
					if (A.AngularProjection == INDEX_NONE || !A.Timing.Timing) continue;
					const auto& K = A.Operation.Use.SelectionSource;
					auto Row = MakeShared<FJsonObject>();
					Row->SetStringField(TEXT("target"), K[3]);
					Row->SetStringField(TEXT("span"), K[6]);
					Row->SetStringField(TEXT("action"), K[8]);
					Row->SetNumberField(TEXT("radius_cm"), A.Operation.Rigid->RadiusCm);
					Row->SetNumberField(TEXT("arc_peak_cm_s"), A.Timing.Timing->Peak);
					Row->SetArrayField(TEXT("frames"), A.Timing.Timing->PassageFrames(A.Operation, V.Clock.Display));
					R.Output.TransformPassages.Add(MakeShared<FJsonValueObject>(Row));
				}
				Diagnostics::Capture(R.Output,R.Follow,R.Program,V.Clock.Display,AnalysisActions,R.Meta.Retained,R.Contacts,&Snap);
				Out.Clips.Add(MoveTemp(R.Output));
			}
		return true;
	};
	// Move the sampled values into the caller only after the isolated player has been released.
	const bool Sampled = Captured.Capture(Source, Bindings, Requests, Times.Array(), false, Why, Run, GeometryObserver);
	if (FNativePhase::Cancelled())
	{
		Issue = {TEXT("operation_cancelled"), TEXT("Bone animation sampling was cancelled."), {}};
		return false;
	}
	if (!Sampled)
		return Issue.Code.IsEmpty() ? ReportRoleFailure(First,TEXT("capture native trajectory inputs")) : false;
	Out.Seeks = Captured.SeekCount;
	Out.AdditionalSeeks = Captured.AdditionalSeeks;
	Out.AdditionalSeekMs = Captured.AdditionalSeekMs;
	return true;
}
bool InspectReference(ULevelSequence& Source,const FJsonObject& Document,FReferenceView& View,AssetEdit::FIssue& Issue)
{
	FCapture Scratch;
	bool Local=false;
	return SampleWindow(Source,Document,{},Scratch,Issue,nullptr,false,Local,&View);
}
bool Sample(ULevelSequence &Source,const FJsonObject &Document,TConstArrayView<FFrameTime> Ticks,FCapture &Out,
            AssetEdit::FIssue &Issue,const TMap<FString,Output::FSampleGrid>* Outputs)
{
	bool Local=false;
	if (SampleWindow(Source,Document,Ticks,Out,Issue,Outputs,false,Local)) return true;
	if (Outputs || !Local || FNativePhase::Cancelled() || Issue.Code==TEXT("operation_cancelled")) return false;
	// A short transient clip has different codec support and incoming
	// history. Its failure does not certify anything about the full draft.
	UE_LOG(LogTemp,Display,TEXT("Expanding draft support after local measurement: %s"),*Issue.Message);
	Out={};
	Issue={};
	return SampleWindow(Source,Document,Ticks,Out,Issue,nullptr,true,Local);
}
} // namespace UE::UAI::BoneAuthoring::Preview
