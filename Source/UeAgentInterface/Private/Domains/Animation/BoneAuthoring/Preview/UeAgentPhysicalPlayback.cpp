#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentRelationResponse.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalHistory.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalSchedule.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSweepHistory.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentDependentLinks.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentIslandFrontier.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSwitchTime.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentDurationResponse.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentResponseSpace.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPhysicalObjectTracks.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedPhysics.h"

#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalProjection.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentMotionReference.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentIntentSurface.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
#include "Dom/JsonObject.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentEffortWindow.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalLoads.h"
#include "Algo/BinarySearch.h"
#include "Algo/Count.h"
#include "Async/ParallelFor.h"
#include "UeAgentAssetEdit.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPhysicalRules.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalAttachments.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "Utilities/UeAgentThreadCpuTiming.h"
#include "HAL/PlatformMemory.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Playback
{
using namespace Input;
using FObject=TSharedPtr<FJsonObject>;

static FObject Child(const FJsonObject& O,const TCHAR* K)
{
	const FObject* V=nullptr;
	return O.TryGetObjectField(K,V) ? *V : nullptr;
}
static FTransform Metric(FTransform T)
{
	T.SetTranslation(T.GetTranslation()*.01);
	return T;
}
static FTransform Native(FTransform T)
{
	T.SetTranslation(T.GetTranslation()*100.);
	return T;
}
static bool Fail(AssetEdit::FIssue& Issue,FString Message,TArray<FString> Path,const TCHAR* Code=TEXT("animation_physics_input"))
{
	Issue={Code,MoveTemp(Message),MoveTemp(Path)};
	Issue.File=TEXT("animation.hjson");
	return false;
}

static double Duration(FRational Left,FRational Right)
{
	const double H=Right.AsDouble()-Left.AsDouble();
	if (H>1.e-7) return H;
	// Form a small difference in exact clock units before conversion.
	FRational Delta;
	return Right.Add({-Left.Numerator,Left.Denominator},Delta)?Delta.AsDouble():H;
}

static bool Split(FRational Left,FRational Right,int Num,int Den,FRational& T)
{
	if (Num==0) { T=Left; return true; }
	if (Num==Den) { T=Right; return true; }
	FRational A,B;
	if (Left.Scale(Den-Num,Den,A) && Right.Scale(Num,Den,B) && A.Add(B,T) && T>Left && T<Right) return true;
	// Products of exact, unrelated authored and contact denominators
	// can overflow while a strictly interior time is still representable.
	return Left<Right && FSwitchTime::Earlier(Left,Right,double(Num)/Den,T);
}

// Only the authored values on the nominal clock are independent of the
// mechanical state. Store a bounded tile. Each impact or stability split
// off that clock still samples the original curve at its exact rational time.
// Do not predict a reference pose, a velocity correction or an effort here.
struct FIntentTile
{
	struct FKey
	{
		Models::FSample Sample;
		Motion::ETargetState State=Motion::ETargetState::Inactive;
	};
	struct FEvent
	{
		FRational Time;
		int Index;
		bool Add;
	};
	TArray<FEvent> Events;
	TArray<int> Active,Display,TrackAt,TimeAt,Offsets;
	TArray<FKey> Keys;
	TArray<FRational> Instants,Ends;
	int First=0,Last=0,Next=0;
	int64 Used=0,Direct=0;
	double BatchMS=0.;
	bool Compile(const FParticipant& Part,AssetEdit::FIssue& Issue)
	{
		for (int I=0;I<Part.Tracks.Num();++I)
		{
			const auto* T=Part.Tracks[I];
			if (!Motion::SameTarget(*T->Path,*T->Timing))
				return Fail(Issue,TEXT("Invalid physical intention sample."),T->Goal.Source);
			if (T->Goal.Channel==Solve::EGoalChannel::Scale) { Display.Add(I); continue; }
			const auto& Span=T->Path->Use.Range;
			if (Span.Begin>=Span.End) continue;
			Events.Add({Span.Begin,I,true});
			Events.Add({Span.End,I,false});
		}
		Events.Sort([](const FEvent& A,const FEvent& B)
			{ return A.Time!=B.Time ? A.Time<B.Time : A.Index<B.Index; });
		return true;
	}
	// Maintain declaration order, including when a shorter retry or a
	// second physical pass moves the cursor backwards through a handoff.
	void Seek(FRational At)
	{
		auto Apply=[&](const FEvent& E,bool Forward)
		{
			const int Where=Algo::LowerBound(Active,E.Index);
			if (Forward==E.Add) Active.Insert(E.Index,Where);
			else Active.RemoveAt(Where,1,EAllowShrinking::No);
		};
		while (Next>0 && At<Events[Next-1].Time) Apply(Events[--Next],false);
		while (Next<Events.Num() && Events[Next].Time<=At) Apply(Events[Next++],true);
	}
	bool Prime(const FParticipant& Part,TConstArrayView<FRational> Clock,int Index,double Step)
	{
		if (Events.IsEmpty() || (Index>=First && Index<Last)) return true;
		First=Last=Index;
		Instants.Reset();
		Ends.Reset();
		Keys.Reset();
		TrackAt.Reset();
		TimeAt.Reset();
		Offsets.Reset();
		if (Clock.Num()<4) return true;
		const double Begin=FPlatformTime::Seconds();
		while (Last<Clock.Num() && Instants.Num()<1024)
		{
			const FRational A=Clock[Last-1],B=Clock[Last];
			const double Span=(B.AsDouble()-A.AsDouble())/Step;
			if (!(Span>0.) || Span>1024) break;
			const int Count=FMath::Max(1,FMath::CeilToInt(Span-1.e-10));
			const int Offset=Instants.Num();
			if (Offset+Count>1024) break;
			const int Start=TrackAt.Num();
			for (int I=0;I<Count;++I)
			{
				FRational T;
				FRational End;
				if (!Split(A,B,I,Count,T) || !Split(A,B,I+1,Count,End)) break;
				Ends.Add(End);
				Seek(T);
				if (TrackAt.Num()+Active.Num()>65536) break;
				Offsets.Add(TrackAt.Num());
				TrackAt.Append(Active);
				for (int K=0;K<Active.Num();++K) TimeAt.Add(Offset+I);
				Instants.Add(T);
			}
			if (Instants.Num()!=Offset+Count)
			{
				Instants.SetNum(Offset,EAllowShrinking::No);
				Ends.SetNum(Offset,EAllowShrinking::No);
				Offsets.SetNum(Offset,EAllowShrinking::No);
				TrackAt.SetNum(Start,EAllowShrinking::No);
				TimeAt.SetNum(Start,EAllowShrinking::No);
				break;
			}
			++Last;
		}
		const int N=TrackAt.Num();
		if (N<512) return true;
		Offsets.Add(N);
		Keys.SetNum(N);
		const auto Stop=FNativePhase::StopPredicate();
		ParallelFor(TEXT("UaiIntentSamples"),N,64,[&](int I)
		{
			if (Stop && Stop()) return;
			const auto* T=Part.Tracks[TrackAt[I]];
			auto& K=Keys[I];
			K.State=Motion::SampleTarget(*T->Path,*T->Timing,Ends[TimeAt[I]],true,K.Sample);
		},EParallelForFlags::None);
		BatchMS+=1000.*(FPlatformTime::Seconds()-Begin);
		return !FNativePhase::Cancelled();
	}
	TConstArrayView<int> Find(FRational At,FRational End,const FKey*& Samples)
	{
		if (!Keys.IsEmpty())
		{
			const int Row=Algo::BinarySearch(Instants,At);
			if (Row>=0 && Ends[Row]==End)
			{
				const int Count=Offsets[Row+1]-Offsets[Row];
				Used+=Count;
				Samples=Keys.GetData()+Offsets[Row];
				return {TrackAt.GetData()+Offsets[Row],Count};
			}
		}
		Seek(At);
		Direct+=Active.Num();
		return Active;
	}
};

struct FAssembly
{
	FScene& Scene;
	FModel& Model;
	FState& State;
	FStep& Step;
	int32 Owner=INDEX_NONE;
	FDrive Drive;
	Guidance::FControl Aid;
	TSharedPtr<const TArray<FString>> ActionNames;
	TArray<int32> AdvanceFrom;
	TArray<double> AssistUntil;
	void RememberActions()
	{
		auto Names=MakeShared<TArray<FString>>();
		Names->Reserve(Part.Tracks.Num());
		for (int I=0;I<Part.Tracks.Num();++I) Names->Add(FPhysicalVersion::ActionId(Part,I));
		ActionNames=Names;
		// A path entry ends one action, not necessarily the authority of
		// its source's active interval. Only join abutting entries with an
		// identical measurement, reference, group and active owner.
		if (!Aid.Sensors.Num()) return;
		AdvanceFrom.Init(INDEX_NONE,Part.Tracks.Num());
		AssistUntil.SetNum(Part.Tracks.Num());
		TMap<FString,TArray<int32>> Families;
		for (int I=0;I<Part.Tracks.Num();++I)
		{
			const auto& T=*Part.Tracks[I];
			const auto& U=T.Path->Use;
			AssistUntil[I]=U.Range.End.AsDouble();
			if (T.Goal.Spec.Mode!=EGoalMode::Exact || T.Goal.Spec.bMissing || T.Goal.Spec.bOccluded) continue;
			int Actions=U.Source.Num()-2;
			while (Actions>0 && U.Source[Actions]!=TEXT("actions")) --Actions;
			if (Actions<=0 || Actions+1>=U.Source.Num()) continue;
			FString Id;
			for (int K=0;K<Actions;++K) Id+=FString::FromInt(U.Source[K].Len())+TEXT(":")+U.Source[K];
			if (const auto& F=T.Goal.Spec.Physical) Id+=FString::FromInt(F->Member.Len())+TEXT(":")+F->Member;
			Families.FindOrAdd(Id).Add(I);
		}
		for (auto& Group:Families)
		{
			auto& V=Group.Value;
			V.Sort([&](int I,int J){return Part.Tracks[I]->Path->Use.Range.Begin<Part.Tracks[J]->Path->Use.Range.Begin;});
			for (int K=V.Num()-2;K>=0;--K)
			{
				const int I=V[K],J=V[K+1];
				const auto& A=*Part.Tracks[I];const auto& B=*Part.Tracks[J];
				const auto& X=A.Goal;const auto& Y=B.Goal;
				if (!(A.Path->Use.Range.End==B.Path->Use.Range.Begin) ||
					X.Bone!=Y.Bone || X.Channel!=Y.Channel || X.ReferenceBone!=Y.ReferenceBone ||
					X.Axes!=Y.Axes || !X.Anchor.Equals(Y.Anchor,1.e-10) || !X.ReferenceAnchor.Equals(Y.ReferenceAnchor,1.e-10) ||
					A.Reference.Kind!=B.Reference.Kind || A.Reference.Binding!=B.Reference.Binding ||
					A.Reference.Bone!=B.Reference.Bone || !A.Reference.Anchor.Equals(B.Reference.Anchor,1.e-10) ||
					Part.DriveGroups[I]!=Part.DriveGroups[J] || X.Spec.Physical.IsValid()!=Y.Spec.Physical.IsValid()) continue;
				if (X.Spec.Physical && (X.Spec.Physical->Kind!=EPhysicalKind::Transform ||
					Y.Spec.Physical->Kind!=EPhysicalKind::Transform)) continue;
				AdvanceFrom[J]=I;
				AssistUntil[I]=AssistUntil[J];
			}
		}
	}
	void ResumeControls(const FDriveMemory& Saved)
	{
		Aid.Committed=Saved.Help;
		Aid.Invalidate();
		Drive.Accepted=Saved.Gains;
		if (ActionNames==Saved.Actions || (ActionNames && Saved.Actions && *ActionNames==*Saved.Actions)) return;

		// The same prefix can be recorded with a different subset of
		// tracks. Transport each controller and actuator response by the
		// identity used by the version comparison. Joint-only gains have
		// negative indices in the (unchanged) mechanical basis.
		TMap<FString,int> Present;
		if (ActionNames) for (int I=0;I<ActionNames->Num();++I) Present.Add((*ActionNames)[I],I);
		auto Resolve=[&](int Old)
		{
			return Saved.Actions && Saved.Actions->IsValidIndex(Old)
				?Present.FindRef((*Saved.Actions)[Old],INDEX_NONE):INDEX_NONE;
		};
		Aid.Committed.Gates.Init(Guidance::FGate{},Aid.Sensors.Num());
		for (int I=0;I<Saved.Help.Gates.Num();++I)
		{
			const int Slot=Resolve(I);
			if (Aid.Committed.Gates.IsValidIndex(Slot)) Aid.Committed.Gates[Slot]=Saved.Help.Gates[I];
		}
		for (int I=Drive.Accepted.Num()-1;I>=0;--I)
		{
			auto& Sample=Drive.Accepted[I];
			if (Sample.Track<0) continue;
			Sample.Track=Resolve(Sample.Track);
			if (Sample.Track<0) Drive.Accepted.RemoveAt(I,1,EAllowShrinking::No);
		}
	}
	FRelationResponse Relations;
	FIntentTile Tile;
	TArray<FRow> EndLocks;
	TArray<Diagnostics::FGoalResponse> Observed;
	TArray<TPair<int32,FVector>> Sensitivity;
	int TargetOffset=0;
	FRuleLines Lines;
	double EndFraction=0.;
	TMap<int32,int32> EndMisses;
	int32 TopCount=0,TopId=INDEX_NONE;
	FAttachments Joints;
	bool Check=false;
	FLog Stats;
	double FixedResidual=0.;
	FString FixedAxis;
	TSharedPtr<FJsonObject> EntryChanges;
	int32 Base=INDEX_NONE, Begin=0;
	FTransform Component=FTransform::Identity;
	TArray<int32> Dofs;
	TArray<uint16> Masks;
	TBitArray<> PhysicalPath;
	TArray<FTransform> Originals;
	TArray<FJointCoordinates> Local;
	TArray<FRow>& Rows;
	TUniquePtr<FRuleCandidate> Rules;
	const FParticipant& Part;
	const FInputSnapshot& Snap;
	AssetEdit::FIssue& Issue;
	const FCompiledSkeletonDefinition& Tree;
	const FDefinition& Def;

	FAssembly(FScene& W,const FParticipant& P) :
		Scene(W),Model(W.Model),State(W.State),Step(W.Step),Rows(W.Rows),
		Part(P),Snap(W.Snap),Issue(W.Issue),Tree(P.Program->Skeleton),Def(*Tree.Physical) {}

	bool Bad(FString Message,const TCHAR* Code=TEXT("animation_physics_input"))
	{
		return Fail(Issue,MoveTemp(Message),{TEXT("bone_animation"),Part.Clip->Alias},Code);
	}
	bool Build()
	{
		const auto& Alias=Part.Clip->Alias;
		if (!Tile.Compile(Part,Issue)) return false;
		if (Part.Times.IsEmpty()) return Bad(TEXT("No output times on the physical binding."));
		const auto* Frozen=Snap.Bindings.Find(Alias);
		const auto* At=Snap.Times.Find(Part.Times[0]);
		const auto* Initial=At ? At->Poses.Find(Alias) : nullptr;
		if (!Frozen || !Initial) return Bad(TEXT("Missing the initial binding pose."));
		Component=Metric(Initial->ComponentWorld);
		Owner=Scene.Bind(Alias,true,Part.Times);
		if (Owner==INDEX_NONE) return false;
		auto& Site=Scene.Sites[Owner];
		Base=Site.Base;
		if (const auto Out=Child(*Part.Source,TEXT("output"))) Out->TryGetStringField(TEXT("anim_sequence"),Site.Output);
		Begin=Model.Links.Num();
		Dofs.Init(INDEX_NONE,Def.Coordinates.Num());
		Local.SetNum(Tree.Bones.Num());
		Originals.SetNum(Tree.Bones.Num());
		Masks.Init(0,Tree.Bones.Num());
		PhysicalPath.Init(false,Tree.Bones.Num());
		Rules=MakeUnique<FRuleCandidate>(*Part.Program);
		for (int B=0; B<Tree.Bones.Num(); ++B)
		{
			const auto& Bone=Tree.Bones[B];
			const auto& Frame=Bone.Frame;
			const int T=Part.ToTrack[B];
			const auto& Rest=Originals[B]=!Frozen->bReferenceBase && Initial->NativeLocal.IsValidIndex(T)
				? Initial->NativeLocal[T] : Frame.ReferenceLocal;
			FString Why;
			FPoseResidual R;
			if (!ReadLocalPose(Frame,Rest,Local[B],R,Why)) return Bad(MoveTemp(Why));
			// A suppressed zero coordinate has no dynamic column. Native
			// codec drift on it cannot be removed by reducing the time step:
			// decode into the same joint chart used by the physical links.
			bool FixedFields=false;
			for (int K=0; K<int(EJointComponent::ScaleX); ++K)
			{
				const auto Key=EJointComponent(K);
				if (Key==EJointComponent::Orientation || !Frame.IsOpen(Key) ||
					!IsPermanentZero(*Part.Program,{B,Key})) continue;
				if (Def.ByBone[B].ContainsByPredicate([&](int Id){return Def.Coordinates[Id].Component==Key;})) continue;
				const double Extra=RuleCompiler::ReadScalar(Local[B],Key);
				const double SI=FMath::Abs(Extra)*(Key>=EJointComponent::SlideX?.01:UE_DOUBLE_PI/180.);
				if (SI>FixedResidual)
				{
					FixedResidual=SI;
					FixedAxis=Frame.Name.ToString()+TEXT(".")+ComponentName(Key).ToString();
				}
				RuleCompiler::WriteScalar(Local[B],Key,0.);
				Masks[B]|=uint16(1)<<K;
				FixedFields=true;
			}
			if (FixedFields && !BuildLocalPose(Frame,Local[B],Originals[B],Why)) return Bad(MoveTemp(Why));
			const bool Animated=!Def.ByBone[B].IsEmpty();
			const int N=Model.AddLink(Bone.Parent<0 ? Base : Begin+Bone.Parent,Metric(Animated ? Frame.ZeroLocal : Rest));
			Site.Nodes.Add(Frame.Name,N);
			if (!Animated) continue;
			auto& Link=Model.Links[N];
			Link.Basis=Frame.Basis;
			Link.Rotation=Frame.Rotation;
			if (Frame.Rotation==EJointRotation::Orientation)
				Local[B].Rotation=RotationLog(Local[B].Orientation)*(180./UE_DOUBLE_PI);
			Link.FixedTurn=Local[B].Rotation*(UE_DOUBLE_PI/180.);
			Link.FixedSlide=Local[B].Slide*.01;
			for (int I:Def.ByBone[B])
			{
				const auto& C=Def.Coordinates[I];
				(C.IsLinear()?Link.FixedSlide:Link.FixedTurn)[C.Dimension]=0.;
				const int J=Dofs[I]=Model.AddAxis(N,C.IsLinear(),C.Dimension);
				auto& Axis=Model.Axes[J];
				Axis.Rest=C.Rest;
				Axis.K=C.Spring;
				Axis.D=C.Damping;
				const auto OwnedAxis=Frame.Rotation==EJointRotation::Orientation && !C.IsLinear() ? EJointComponent::Orientation : C.Component;
				Masks[B]|=uint16(1)<<int(OwnedAxis);
			}
		}
		for (const auto& D:Part.Program->Derived)
			Masks[D.Target.Bone]|=uint16(1)<<int(D.Target.Component);
		BindDependent(Model,*Part.Program,Local,Dofs,Begin,Scene.Uncovered,Alias);
		for (const auto& E:Def.Elements)
		{
			auto& Bound=Model.Elements.Add_GetRef(E);
			for (auto& G:Bound.Gears) G.Coordinate=Dofs[G.Coordinate];
		}
		for (auto Body:Def.Bodies)
		{
			Body.Bone+=Begin;
			Scene.AddBody(Owner,MoveTemp(Body));
		}
		return true;
	}
	// Rigid ancestors are just as necessary for replay as actuated axes.
	// A previously authored rotation on that path would move every descendant
	// even if all newly written joint angles were decoded losslessly.
	void IncludeNode(int Node)
	{
		int B=Node-Begin;
		if (!PhysicalPath.IsValidIndex(B)) return;
		while (B>=0 && !PhysicalPath[B])
		{
			PhysicalPath[B]=true;
			B=Tree.Bones[B].Parent;
		}
	}
	TArray<FIntentPort> Sensors;
	TArray<double> Shares, Totals, Areas;
	bool BindSensors(const TArray<TUniquePtr<FAssembly>>& Rigs,const FContactGeometry& Geometry)
	{
		Sensors.SetNum(Part.Tracks.Num());
		Shares.Init(1.,Sensors.Num());
		Areas.Init(0.,Sensors.Num());
		TMap<FString,int> Pools;
		for (int I=0;I<Sensors.Num();++I)
		{
			const auto& Track=*Part.Tracks[I];
			const auto& G=Track.Goal;
			const auto* S=G.Spec.Physical.Get();
			if (!S) continue;
			auto& P=Sensors[I];
			P.Geometry=&Geometry;
			P.From.Node=Begin+G.Bone;
			P.From.Owner=Owner;
			if (!S->Coordinate.IsEmpty())
			{
				const int* C=Def.Index.Find(S->Coordinate);
				if (!C) return Fail(Issue,TEXT("No physical coordinate ")+S->Coordinate,G.Source);
				P.Axis=Dofs[*C];
			}
			if (!S->Actuator.IsEmpty())
			{
				P.Motor=Drive.Motors.IndexOfByPredicate([&](const FActuator& M){return M.Id==S->Actuator;});
				if (P.Motor<0 || (!Part.DriveGroups[I].IsEmpty() && Drive.Motors[P.Motor].Group!=Part.DriveGroups[I]))
					return Fail(Issue,TEXT("This actuator is not available to the selected drive group."),G.Source);
			}
			if (S->Effort() && !S->Member.IsEmpty()) P.Pool=Pools.FindOrAdd(S->Name,Pools.Num());
			P.To.Node=G.ReferenceBone>=0 ? Begin+G.ReferenceBone:Scene.Resolve(Track.Reference.Binding,Track.Reference.Bone);
			P.To.Owner=G.ReferenceBone>=0?Owner:Scene.Index.FindRef(Track.Reference.Binding,INDEX_NONE);
			P.To.Whole=Track.Reference.Bone.IsNone() && G.ReferenceBone<0;
			auto Area=[&](FIntentArea& A,const FString& Name)
			{
				if (Name.IsEmpty()) return true;
				for (const auto& R:Rigs) if (R->Owner==A.Owner)
				{
					A.Region=R->Def.Regions.Find(Name);
					if (!A.Region || !A.Region->Surface) return false;
					A.Base=R->Begin;
					A.Node=A.Base+A.Region->Bone;
					for (const auto& Corner:A.Region->Surface->Corners)
						for (const auto& W:Corner.Weights) R->IncludeNode(A.Base+W.Bone);
					if (!A.Region->Surface->Analytic) return !A.Region->Surface->Pieces.IsEmpty();
					for (const auto& B:R->Def.Bodies) if (B.Id==A.Region->Body)
						for (const auto& Shape:B.Shapes) if (Shape.Id==A.Region->Shape) { A.Shape=&Shape;return true; }
				}
				return false;
			};
			if (!Area(P.From,S->Region)||!Area(P.To,S->OtherRegion))
				return Fail(Issue,TEXT("The selected region must be present in the live physical binding."),G.Source);
		}
		Relations.BindContact(Part,Scene,Begin,Geometry,Drive,Dofs);
		for (const auto& E:Relations.Envelopes)
		{
			IncludeNode(E.Port.From.Node);
			for (const auto& Link:E.Links) IncludeNode(Link.Node);
		}
		Totals.Init(0.,Pools.Num());
		return true;
	}
	void ShareLoad(TConstArrayView<int> Selected)
	{
		if (Totals.IsEmpty()) return;
		Totals.Init(0.,Totals.Num());
		for (int I:Selected) if (Sensors[I].Pool>=0)
		{
			const auto& P=Sensors[I];const auto& S=*Part.Tracks[I]->Goal.Spec.Physical;
			Areas[I]=S.ShareByArea?FSurfaceReading::Area(Scene,P.From):S.Share;
			Totals[P.Pool]+=Areas[I];
		}
		for (int I:Selected) if (Sensors[I].Pool>=0)
		{
			const int Pool=Sensors[I].Pool;
			if (Totals[Pool]>0.) Shares[I]=Areas[I]/Totals[Pool];
			else
			{
				int Count=0;
				for (int K:Selected) Count+=Sensors[K].Pool==Pool;
				Shares[I]=1./Count;
			}
		}
	}
	void SelectPaths(const FContactGeometry& Geometry)
	{
		for (const auto& B:Def.Bodies) IncludeNode(Begin+B.Bone);
		for (int B=0; B<Masks.Num(); ++B) if (Masks[B]) IncludeNode(Begin+B);
		for (const auto* T:Part.Tracks)
		{
			if (T->Goal.Channel==Solve::EGoalChannel::Scale) continue;
			IncludeNode(Begin+T->Goal.Bone);
			if (T->Goal.ReferenceBone>=0) IncludeNode(Begin+T->Goal.ReferenceBone);
		}
		for (const auto& Proxy:Geometry.Proxies)
		{
			if (Proxy.Site!=Owner || Proxy.Skin<0) continue;
			for (const auto& Vertex:Geometry.Skins->Patches[Proxy.Skin].Skin)
				for (const auto& W:Vertex) IncludeNode(W.Node);
		}
	}
	struct FHold
	{
		FRuleScalar Field;
		FJointCoordinates Default,Entry;
		TArray<const Models::FFollowSpan*> Ranges;
		const Models::FFollowSpan* Captured=nullptr;
		double Stiffness=0.,Last=0.;
		double Offset=0.,TargetSpeed=0.,Response=0.;
		bool AutoHold=false;
		double Assist=0.;
	};
	struct FAllowance
	{
		const FEffortRange* Window=nullptr;
		const FRatioSignal* Signal=nullptr;
	};
	struct FMotorTime
	{
		TArray<FAllowance> Group,Self;
	};
	TArray<FMotorTime> Windows;
	TArray<FHold> Holds;
	TArray<int> SignalIds;
	bool HasPrediction=false;
	int64 Predicted=0,RateResponses=0;
	Solve::Follow::FHistory PredictionHistory;

	bool PrepareDrive()
	{
		Drive.Bind(Def,Dofs,Model.Axes.Num());
		const auto& Profile=*Part.Follow;
		HasPrediction=Profile.Spans.ContainsByPredicate([](const Models::FFollowSpan& Span){return Span.External;});
		for (const auto& Joint:Def.Coordinates)
		{
			auto& Hold=Holds.AddDefaulted_GetRef();
			const auto& Frame=Tree.Bones[Joint.Bone].Frame;
			const auto Field=Frame.Rotation==EJointRotation::Orientation && !Joint.IsLinear()
				? EJointComponent::Orientation : Joint.Component;
			Hold.Field={Joint.Bone,Field};
			const auto* K=Profile.Stiffness.Find(Hold.Field);
			Hold.Stiffness=K ? *K : Profile.DefaultStiffness;
			if (const auto* Rest=Profile.Rest.Find(Hold.Field)) Hold.Default=*Rest;
			else
			{
				FPoseResidual Residual;
				FString Why;
				if (!ReadLocalPose(Frame,Frame.ReferenceLocal,Hold.Default,Residual,Why)) return Bad(MoveTemp(Why));
			}
			if (Joint.NaturalAuthored && Field!=EJointComponent::Orientation)
				(Joint.IsLinear()?Hold.Default.Slide:Hold.Default.Rotation)[Joint.Dimension]=Joint.Natural/Joint.ToSI();
			if (Field==EJointComponent::Orientation)
			{
				FVector R=RotationLog(Hold.Default.Orientation);
				bool Custom=false;
				for (int FrameAxis:Def.ByBone[Joint.Bone])
				{
					const auto& PartAxis=Def.Coordinates[FrameAxis];
					if (!PartAxis.IsLinear() && PartAxis.NaturalAuthored) {R[PartAxis.Dimension]=PartAxis.Natural;Custom=true;}
				}
				if (Custom) Hold.Default.Orientation=ExpRotation(R);
			}
			for (const auto& Span:Profile.Spans) if (Span.Field==Hold.Field) Hold.Ranges.Add(&Span);
		}
		for (const auto& Curve:Part.Signals) SignalIds.Add(Part.Program->SignalNames.IndexOfByKey(Curve.Name));
		Windows.SetNum(Drive.Motors.Num());
		for (const auto& E:Part.Effort)
		{
			const auto* Curve=E.Signal.IsNone()? nullptr : Part.Signals.FindByPredicate([&](const FRatioSignal& S){return S.Name==E.Signal;});
			if (!Curve && !E.Signal.IsNone()) return Bad(TEXT("Unknown effort signal: ")+E.Signal.ToString());
			const int Motor=Drive.Motors.IndexOfByPredicate([&](const FActuator& M){return E.Receiver==M.Id;});
			if (Motor>=0) Windows[Motor].Self.Add(FAllowance{&E,Curve});
			else if (const auto* Group=Def.DriveGroups.Find(E.Receiver))
				for (int I:*Group) Windows[I].Group.Add(FAllowance{&E,Curve});
			else return Bad(TEXT("Unknown effort motor or group: ")+E.Receiver);
		}
		return true;
	}
	bool Maintain(FRational At,FRational End)
	{
		const double H=Duration(At,End);
		Solve::Follow::FParameters PredictedState;
		if (HasPrediction)
		{
			// Use the same user model batch and boundary as the authoring path.
			// The prediction is a preferred rest, never a pose write or impulse.
			auto& History=PredictionHistory;
			if (!History.Previous || History.Previous->Time!=At)
			{
				History.Before=MoveTemp(History.Previous);
				auto& Boundary=History.Previous.Emplace();
				Boundary.Time=At;
				Boundary.Local=Local;
			}
			Solve::Tracking::FSettings Settings;
			TArray<int32> Moving;
			if (!Part.Follow->Sample(*Part.Batch,At,End,History,Settings,PredictedState,Moving,Issue)) return false;
			Predicted+=PredictedState.ModelPrediction.Num();
		}
		auto Rate=[&](const TArray<FAllowance>& Items,double Default)
		{
			double X=2.;
			for (const auto& E:Items) if (E.Window->Window.Contains(At))
				X=FMath::Min(X,E.Signal?E.Signal->Value(At):E.Window->Usage);
			return X>1. ? Default : X;
		};
		for (int M=0;M<Windows.Num();++M)
			Drive.Usage[M]=Rate(Windows[M].Self,Rate(Windows[M].Group,Drive.Usage[M]));
		for (int I=0;I<Dofs.Num();++I)
		{
			const int J=Dofs[I];
			const auto* Gains=Drive.HoldGains(J);
			const auto& Joint=Def.Coordinates[I];
			auto& Hold=Holds[I];
			double Strength=Hold.Stiffness,Speed=0.;
			const auto* Rest=&Hold.Default;
			const bool IsQuat=Hold.Field.Component==EJointComponent::Orientation;
			const Models::FFollowSpan* Active=nullptr;
			for (const auto* Span:Hold.Ranges)
				if (Span->Window.Contains(At)) { Active=Span; break; }
			if (Active)
			{
				if (Hold.Captured!=Active)
				{
					Hold.Captured=Active;
					Hold.Entry=Local[Joint.Bone];
				}
				if (Active->Rest) Rest=&Active->Rest.GetValue();
				else if (Active->CaptureEntry || Active->DriveRate) Rest=&Hold.Entry;
				if (Active->Stiffness) Strength=*Active->Stiffness;
				for (const auto& K:Active->Segments) if (K.Key.Contains(At)) { Strength=K.Value; break; }
				if (Active->DriveRate) Speed=(*Active->DriveRate)[IsQuat?Joint.Dimension:0]*Joint.ToSI();
			}
			const auto* Prediction=HasPrediction ? PredictedState.ModelPrediction.Find(Hold.Field) : nullptr;
			if (Prediction) Rest=Prediction;
			double Delta=(Joint.IsLinear()?Rest->Slide:Rest->Rotation)[Joint.Dimension]*Joint.ToSI()-State.Q[J];
			const double Elapsed=Active ? At.AsDouble()-Active->Window.Begin.AsDouble() : 0.;
			if (IsQuat)
			{
				const FQuat Target=!Prediction && Active && Active->DriveRate ? ExpRotation(*Active->DriveRate*(Elapsed*Joint.ToSI()))*Rest->Orientation : Rest->Orientation;
				Delta=RotationLog(Target*Local[Joint.Bone].Orientation.Inverse())[Joint.Dimension];
			}
			else if (!Prediction) Delta+=Speed*Elapsed;
			Hold.Response=Strength;
			Hold.Offset=Delta;
			Hold.TargetSpeed=Speed;
			Hold.AutoHold=false;
			Hold.Last=0.;
			if (!Gains) continue;
			double KHold=Strength*Gains->HoldK,DHold=Strength*Gains->HoldD;
			if (Active && Active->Response && Strength>0.)
			{
				const auto& R=Part.Follow->ResponseCache.Resolve({*Active->Response,Strength,H});
				// This gain used to be divided by an isolated scalar step.
				// It now enters the common implicit response exactly once.
				if (FMath::IsFinite(R.LinearK) && FMath::IsFinite(R.LinearD) && R.LinearK>0.)
				{
					KHold=Step.ResponseMass[J]*R.LinearK;
					DHold=Step.ResponseMass[J]*R.LinearD;
					++RateResponses;
				}
			}
			double Compensation=0.;
			if (Strength>0. && Gains->LoadFraction>0.)
			{
				for (int B=0;B<Model.Bodies.Num();++B)
				{
					const auto& Body=Model.Bodies[B];
					if (!Model.Links[Body.Bone].Path.Contains(J)) continue;
					const auto& Offset=Scene.Loads[B];
					Compensation-=Step.Columns[J].At(Step.Centers[B].P)|(Scene.Gravity*Body.Mass+Offset.GravityForce);
					Compensation-=Step.Columns[J].Angular|Offset.GravityMoment;
					Step.DependentColumns(Model,Body.Bone,[&](int I,const FTwist& Axis,double Gain)
					{
						if (I!=J) return;
						Compensation-=Gain*((Axis.At(Step.Centers[B].P)|(Scene.Gravity*Body.Mass+Offset.GravityForce))
							+(Axis.Angular|Offset.GravityMoment));
					});
				}
				for (const auto& R:Scene.Rows) if (R.Impact==0. && R.Seed!=0. &&
					(R.Category==FRow::ECategory::Friction || R.Category==FRow::ECategory::Contact))
					for (const auto& E:R.J) if (E.Column==J) Compensation-=R.Seed*E.Value/H;
				Compensation*=Strength*Gains->LoadFraction;
			}
			const double Extra=Strength*Gains->MarginK*Lines.Margin[I];
			Hold.Last=KHold*Delta+DHold*(Speed-State.V[J])+Extra+Compensation;
			const FDrive::FColumn Axis{J,FVector::XAxisVector};
			if (Gains->Automatic.Enabled && !Gains->ExplicitHold && Strength>0. && !(Active && Active->Response))
			{
				// Inherit the authored automatic controller on a local
				// unkeyed hold. An explicit zero hold still means zero.
				auto& Task=Drive.Signals.AddDefaulted_GetRef();
				Task.Port=Drive.HoldPort[J];
				Task.First=Drive.Observations.Add(Axis); Task.Last=Task.First+1;
				Task.Secondary=true;Task.Common=true;Task.Auto=Gains->Automatic;
				Task.Error.X=Delta;Task.Rate.X=Speed;Task.Weight=Strength;
				Task.Track=-2-J;
				Hold.AutoHold=true;
				Hold.Assist=Extra+Compensation;
				Task.Supply=Hold.Assist/Strength;
				if (Active) Task.Span=Duration(Active->Window.Begin,Active->Window.End);
			}
			else Drive.Posture(Drive.HoldPort[J],MakeArrayView(&Axis,1),Delta,Speed,KHold,DHold,Extra+Compensation);
		}
		for (const auto& Feature:Def.Posture)
		{
			double Value=Feature.Rest,FeatureSpeed=0.,Strength=1.;
			TArray<FDrive::FColumn,TInlineAllocator<16>> Terms;
			for (const auto& Term:Feature.Terms)
			{
				const int I=Def.Index.FindChecked(Term.Id);
				const auto& Axis=Def.Coordinates[I];
				if (!(Axis.Span>0.)) { ++Drive.Unscaled; Strength=0.;break; }
				const auto& H0=Holds[I];
				const double Scale=Term.Coefficient/Axis.Span;
				Strength=FMath::Min(Strength,H0.Response);
				Value+=Scale*H0.Offset;FeatureSpeed+=Scale*H0.TargetSpeed;
				Terms.Add({Dofs[I],FVector(Scale,0.,0.)});
			}
			if (Strength>0.) Drive.Posture(0,Terms,Value,FeatureSpeed,Strength*Feature.K,Strength*Feature.D);
		}
		return true;
	}

	bool Initialize()
	{
		if (!PrepareDrive() || !Lines.Prepare(*Part.Program,Def,Dofs,Issue) || !Joints.Prepare(Part,Scene,Owner)) return false;
		if (!Relations.Prepare(Part,Snap,Drive,Dofs,Issue)) return false;
		if (Scene.Settings) Scene.Settings->TryGetBoolField(TEXT("verify_replay"),Check);
		for (const auto& G:Part.DriveGroups) if (!G.IsEmpty() && !Def.DriveGroups.Contains(G))
			return Bad(TEXT("Unknown drive_group: ")+G);
		for (int I=0; I<Dofs.Num(); ++I)
		{
			const auto& C=Def.Coordinates[I];
			const auto& Value=Local[C.Bone];
			State.Q[Dofs[I]]=C.IsLinear() ? Value.Slide[C.Dimension]*.01 :
				Tree.Bones[C.Bone].Frame.Rotation==EJointRotation::Orientation ? RotationLog(Value.Orientation)[C.Dimension]
				: FMath::DegreesToRadians(Value.Rotation[C.Dimension]);
		}
		// Joint velocities are one-sided in each joint's own chart, independent
		// of the component's native translation. Explicit rates override per axis.
		if (const auto& Prior=Scene.Sites[Owner].Incoming; Prior.IsSet())
		{
			const auto& Old=Snap.Times.FindChecked(*Prior).Poses.FindChecked(Part.Clip->Alias);
			const double H=Part.Times[0].AsDouble()-Prior->AsDouble();
			for (int B=0;B<Tree.Bones.Num();++B)
			{
				const int Track=Part.ToTrack[B];
				if (Def.ByBone[B].IsEmpty() || !Old.NativeLocal.IsValidIndex(Track)) continue;
				const auto& F=Tree.Bones[B].Frame;
				FPoseResidual E;
				FJointCoordinates Prev;
				FString Why;
				if (!ReadLocalPose(F,Old.NativeLocal[Track],Prev,E,Why)) return Bad(MoveTemp(Why));
				for (int I:Def.ByBone[B])
				{
					const auto& J=Def.Coordinates[I];
					const int D=J.Dimension;
					const double DX=J.IsLinear() ? (Local[B].Slide[D]-Prev.Slide[D])*.01 :
						F.Rotation==EJointRotation::Orientation ? RotationLog(Local[B].Orientation*Prev.Orientation.Inverse())[D] :
						FMath::DegreesToRadians(FMath::UnwindDegrees(Local[B].Rotation[D]-Prev.Rotation[D]));
					State.V[Dofs[I]]=DX/H;
				}
			}
		}
		const auto Init=Scene.Settings ? Child(*Scene.Settings,TEXT("initial")) : nullptr;
		const auto Entry=Init ? Child(*Init,*Part.Clip->Alias) : nullptr;
		if (Entry)
		{
			for (const TCHAR* Key:{TEXT("joints"),TEXT("rates")})
			{
				if (!Entry->HasField(Key)) continue;
				const auto Map=Child(*Entry,Key);
				if (!Map) return Bad(TEXT("Expected a map of initial coordinates or rates."));
				for (const auto& KV:Map->Values)
				{
					const FString& KVName = UaiJson::Name(KV.Key);
					const int32* Id=Def.Index.Find(KVName);
					double X;
					if (!Id || KV.Value->Type!=EJson::Number || !KV.Value->TryGetNumber(X) || !FMath::IsFinite(X))
						return Scene.Bad(Part.Clip->Alias,TEXT("initial"),TEXT("Unknown coordinate or invalid initial value: ")+KVName);
					auto& A=FCString::Strcmp(Key,TEXT("joints"))==0 ? State.Q : State.V;
					A[Dofs[*Id]]=X*Def.Coordinates[*Id].ToSI();
				}
			}
		}
		return SettleEntry();
	}

	void ReadCoordinates()
	{
		for (int I=0; I<Dofs.Num(); ++I)
		{
			const auto& C=Def.Coordinates[I];
			auto& P=Local[C.Bone];
			(C.IsLinear() ? P.Slide : P.Rotation)[C.Dimension]=State.Q[Dofs[I]]/C.ToSI();
		}
		for (int I=0; I<Tree.Bones.Num(); ++I)
		{
			if (Masks[I] && Tree.Bones[I].Frame.Rotation==EJointRotation::Orientation)
				Local[I].Orientation=ExpRotation(Local[I].Rotation*(UE_DOUBLE_PI/180.));
			Rules->SetPose(I,Local[I]);
		}
	}
	bool EvaluateBounds(FRational At,FRational End)
	{
		ReadCoordinates();
		// Include the explicit time variation of each boundary by evaluating
		// its signal at the end of this step, not at the preceding key.
		for (int I=0;I<SignalIds.Num();++I)
			if (SignalIds[I]>=0) Rules->SetSignal(SignalIds[I],Part.Signals[I].Value(End));
		for (int I=0; I<Part.Groups.Num(); ++I) Rules->SetGroup(I,Part.Groups[I].Contains(At));
		return Rules->EvaluateKnown(Issue);
	}

	// A violated starting pose has no elapsed physical time. Correct the
	// initial coordinates once, before building the first contact manifold.
	// In particular a CCD split must not demand the same finite angular
	// correction in an arbitrarily short dt. Never edit velocities here.
	bool SettleEntry() { return SettleAt(Part.Times[0]); }
	bool SettleAt(FRational At)
	{
		if (!EvaluateBounds(At,At)) return false;
		double Ratio=0.;
		Lines.Violation(*Part.Program,*Rules,nullptr,&Ratio);
		if (Ratio<=1.) return true;
		const auto Requested=State.Q;
		TArray<FRow> Bounds;
		for (int Pass=0;Pass<24 && Ratio>1.;++Pass)
		{
			Bounds.Reset();
			// Unit interval gives the original position errors and their
			// gradients. The full evaluator rechecks all coupled surfaces.
			if (!Lines.Build(*Part.Program,Def,*Rules,Dofs,State,1.,Bounds,false,Issue)) return false;
			const auto Before=State.Q;
			if (!Lines.ProjectEntry(Bounds,Model,State)) break;
			const auto Proposal=State.Q;
			double CandidateRatio=DBL_MAX;
			for (double Fraction=1.;Fraction>=1./64.;Fraction*=.5)
			{
				for (int J:Dofs) State.Q[J]=FMath::Lerp(Before[J],Proposal[J],Fraction);
				if (!EvaluateBounds(At,At)) return false;
				Lines.Violation(*Part.Program,*Rules,nullptr,&CandidateRatio);
				if (CandidateRatio<Ratio) break;
			}
			if (!(CandidateRatio<Ratio))
			{
				State.Q=Before;
				if (!EvaluateBounds(At,At)) return false;
				break;
			}
			Ratio=CandidateRatio;
		}
		// Leave unresolved constraints with the existing joint solver.
		// The certificate, prescribed contacts and clock are unmodified.
		for (int I=0;I<Dofs.Num();++I)
		{
			const int J=Dofs[I];
			const auto& C=Def.Coordinates[I];
			// Report the adjustment at the precision of the authored channel.
			if (FMath::Abs((State.Q[J]-Requested[J])/C.ToSI())<.5e-6) continue;
			if (!EntryChanges) EntryChanges=MakeShared<FJsonObject>();
			auto Values=MakeShared<FJsonObject>();
			Values->SetNumberField(TEXT("requested"),Requested[J]/C.ToSI());
			Values->SetNumberField(TEXT("applied"),State.Q[J]/C.ToSI());
			EntryChanges->SetObjectField(C.Id,Values);
		}
		return true;
	}
	bool Bound(FRational At,FRational End,double H,bool Trial,TArray<FRow>& Out,double& Miss)
	{
		if (!EvaluateBounds(At,End)) return false;
		if (!Trial && Joints.NeedsProof && (At==Part.Times[0] || Part.Edges.Contains(At) || Algo::BinarySearch(Part.Times,At)!=INDEX_NONE))
			if (!Joints.Certificates(Part,Scene,At,Local)) return false;
		if (!Trial)
		{
			if (!Lines.Build(*Part.Program,Def,*Rules,Dofs,State,H,Out,false,Issue)) return false;
			const int First=Out.Num();
			if (!Joints.Rows(Part,Scene,Dofs,At,End,H,false,Out)) return false;
			Lines.Substitute(State,H,Out,MakeArrayView(Out).RightChop(First),false);
			return true;
		}
		// Measure all exact end inequalities and attachments first. End
		// gradients are only needed if the common trial must be repeated.
		EndLocks.Reset();
		if (!Joints.Rows(Part,Scene,Dofs,At,End,H,true,EndLocks)) return false;
		int32 Witness=INDEX_NONE;
		const double Violation=Lines.Violation(*Part.Program,*Rules,&Witness,&EndFraction);
		if (EndFraction>1. && Witness>=0)
		{
			auto& Count=EndMisses.FindOrAdd(Witness);
			++Count;
			if (Count>TopCount) {TopCount=Count;TopId=Witness;}
		}
		EndFraction=FMath::Max(EndFraction,Joints.Error/FMotionResolution::Distance);
		Miss=FMath::Max3(Miss,Violation,Joints.Error);
		return true;
	}
	bool Linearize(double H,TArray<FRow>& Out)
	{
		if (!Lines.Build(*Part.Program,Def,*Rules,Dofs,State,H,Out,true,Issue)) return false;
		Lines.Substitute(State,H,Out,EndLocks,true);
		Out.Append(MoveTemp(EndLocks));
		return true;
	}
	// In the guide alone, a complete commanded rigid frame is a moving
	// boundary. Its six coordinates are not actuator columns in the real run.
	struct FBaseGuide
	{
		bool Active=false;
		FTransform Pose=FTransform::Identity;
		FVector Speed=FVector::ZeroVector,Spin=FVector::ZeroVector;
	};
	FBaseGuide BasisGuide;
	int DeferredGoals=0;
	// A free body can have several named frames ahead of the first
	// branching mass. Their relative transforms are a choice of frame,
	// not independent motors. Keep exactly six physical coordinates.
	struct FCarrierFrame
	{
		FTransform Adjustment=FTransform::Identity;
		TArray<FTransform,TInlineAllocator<4>> Local;
		TArray<FVector,TInlineAllocator<4>> Spins,Rates;
		FVector Rate=FVector::ZeroVector,Spin=FVector::ZeroVector;
		bool Active=false;
	};
	TArray<int32> Trunk,FrameTracks;
	int FrameClips=0;
	void BindCarrier()
	{
		if (!Part.Assistance.Requested() || Scene.Sites[Owner].Mode!=EBase::Free || Def.Bodies.IsEmpty()) return;
		TArray<int> Count;
		Count.Init(0,Tree.Bones.Num());
		for (const auto& Body:Def.Bodies)
			for (int B=Body.Bone;B>=0;B=Tree.Bones[B].Parent) ++Count[B];
		for (int B=0;B<Tree.Bones.Num();++B)
		{
			if (Count[B]!=Def.Bodies.Num() || !Def.ByBone[B].IsEmpty() ||
				Tree.Bones[B].Parent!=(Trunk.Num()?Trunk.Last():INDEX_NONE) ||
				!Originals[B].GetScale3D().Equals(FVector::OneVector,1.e-6) ||
				Model.Links[Begin+B].Map>=0 || Part.ToTrack[B]<0) continue;
			Trunk.Add(B);
		}
		if (Trunk.Num()<2) { Trunk.Reset(); return; }
		// A fixed attachment on an ancestor observes the split itself.
		// It must stay in the original chart.
		for (const auto& L:Joints.Links)
			if (Trunk.Contains(L.From-Begin) && L.From!=Begin+Trunk.Last()) { Trunk.Reset(); return; }
		for (int I=0;I<Part.Tracks.Num();++I)
		{
			const auto& G=Part.Tracks[I]->Goal;
			if (!Trunk.Contains(G.Bone) || G.Bone==Trunk[0] || G.ReferenceBone!=Tree.Bones[G.Bone].Parent ||
				G.Axes!=7 || !(G.Weight*G.Spec.Confidence>0.) || G.Spec.Mode!=EGoalMode::Exact ||
				G.Spec.bMissing || G.Spec.bOccluded || !G.Anchor.Equals(FTransform::Identity) ||
				!G.ReferenceAnchor.Equals(FTransform::Identity) ||
				(G.Spec.Physical && G.Spec.Physical->Kind!=EPhysicalKind::Transform)) continue;
			if (G.Channel==Solve::EGoalChannel::Orientation || G.Channel==Solve::EGoalChannel::Position) FrameTracks.Add(I);
		}
		if (FrameTracks.IsEmpty()) Trunk.Reset();
	}

	bool CarrierAt(FRational At,FCarrierFrame& Out)
	{
		if (Trunk.IsEmpty() || !Part.Assistance.Enabled(At)) return true;
		const int N=Trunk.Num();
		Out.Rates.Init(FVector::ZeroVector,N);
		Out.Spins.Init(FVector::ZeroVector,N);
		for (int B:Trunk) Out.Local.Add(Metric(Originals[B]));
		TArray<int,TInlineAllocator<4>> Written;
		Written.Init(0,N);
		for (int I:FrameTracks)
		{
			const auto& T=*Part.Tracks[I];
			Models::FSample Sample;
			if (Motion::SampleTarget(*T.Path,*T.Timing,At,true,Sample)!=Motion::ETargetState::Active) continue;
			const int J=Trunk.IndexOfByKey(T.Goal.Bone);
			const bool Angle=T.Goal.Channel==Solve::EGoalChannel::Orientation;
			const int Mask=Angle?1:2;
			if (Written[J]&Mask) continue;
			Written[J]|=Mask;
			const auto& V=Sample.Value;
			if (Angle)
			{
				Out.Local[J].SetRotation(FQuat(V.X,V.Y,V.Z,V.W).GetNormalized());
				Out.Spins[J]=Sample.Velocity*(UE_DOUBLE_PI/180.);
			}
			else
			{
				Out.Local[J].SetTranslation(FVector(V.X,V.Y,V.Z)*.01);
				Out.Rates[J]=Sample.Velocity*.01;
			}
			Out.Active=true;
		}
		if (!Out.Active) return true;
		// The frame still has real authored bounds. Clip in its own
		// chart against the same coupled evaluator used by the body.
		if (!EvaluateBounds(At,At)) return false;
		double Prior=0.;
		Lines.Violation(*Part.Program,*Rules,nullptr,&Prior);
		const auto Wanted=Out.Local;
		auto Candidate=[&](double Fraction,double& Ratio)
		{
			for (int J=1;J<N;++J)
			{
				if (!Written[J]) continue;
				const int B=Trunk[J];
				const auto& Frame=Tree.Bones[B].Frame;
				FJointCoordinates C;
				FPoseResidual Residual;
				FString Why;
				FTransform X;
				X.Blend(Originals[B],Native(Wanted[J]),Fraction);
				if (!ReadLocalPose(Frame,X,C,Residual,Why)) return Bad(MoveTemp(Why));
				if (!BuildLocalPose(Frame,C,X,Why)) return Bad(MoveTemp(Why));
				Rules->SetPose(B,C);
				Out.Local[J]=Metric(X);
			}
			if (!Rules->EvaluateKnown(Issue)) return false;
			Lines.Violation(*Part.Program,*Rules,nullptr,&Ratio);
			return true;
		};
		double Ratio=0.;
		if (!Candidate(1.,Ratio)) return false;
		if (Ratio>FMath::Max(1.,Prior))
		{
			++FrameClips;
			double Lo=0.,Hi=1.;
			for (int K=0;K<18;++K)
			{
				const double Mid=.5*(Lo+Hi);
				if (!Candidate(Mid,Ratio)) return false;
				(Ratio>FMath::Max(1.,Prior)?Hi:Lo)=Mid;
			}
			if (!Candidate(Lo,Ratio)) return false;
			for (auto& V:Out.Rates) V*=Lo;
			for (auto& V:Out.Spins) V*=Lo;
		}
		for (int B:Trunk) Rules->SetPose(B,Local[B]);
		if (!Rules->EvaluateKnown(Issue)) return false;
		FTransform Old=FTransform::Identity,Next=FTransform::Identity;
		for (int J=1;J<N;++J)
		{
			Old=Metric(Originals[Trunk[J]])*Old;
			const auto& X=Out.Local[J];
			Out.Rate+=Next.TransformVector(Out.Rates[J])+(Out.Spin^Next.TransformVector(X.GetTranslation()));
			Out.Spin+=Next.TransformVector(Out.Spins[J]);
			Next=X*Next;
		}
		// UE composes local * parent. E = V * next * old^-1 in
		// column notation. Therefore E * old == V * next for every
		// massive descendant and for every material point on it.
		Out.Adjustment=Old.Inverse()*Next;
		Out.Rate-=Out.Spin^Out.Adjustment.TransformVector(Old.GetTranslation());
		return true;
	}
	// Express the measured free pose in the named frames for viewing
	// and native readback. No physical body, load or velocity is replaced.
	void DescribeCarrier(const FCarrierFrame& C,TArray<FTransform>& World,TArray<FTwist>* Velocity) const
	{
		if (!C.Active) return;
		const int Top=Begin+Trunk[0];
		const auto E=World[Top];
		FTransform X=C.Adjustment.Inverse()*E;
		FVector W(0.),V(0.);
		if (Velocity)
		{
			const auto& U=(*Velocity)[Top];
			W=U.Angular-X.TransformVector(C.Spin);
			V=U.At(E.GetTranslation())-X.TransformVector(C.Rate)-(W^(E.GetTranslation()-X.GetTranslation()));
		}
		for (int J=0;J+1<Trunk.Num();++J)
		{
			const int Node=Begin+Trunk[J];
			if (J)
			{
				V+=X.TransformVector(C.Rates[J])+(W^X.TransformVector(C.Local[J].GetTranslation()));
				W+=X.TransformVector(C.Spins[J]);
				X=C.Local[J]*X;
			}
			World[Node]=X;
			if (Velocity) (*Velocity)[Node]={V+(X.GetTranslation()^W),W};
		}
	}
	bool GuideBase(FRational At,FRational End,double H)
	{
		BasisGuide={};
		if (Scene.Sites[Owner].Mode!=EBase::Free || Model.Links[Base].Axes.Num()!=6) return true;
		if (Joints.Links.ContainsByPredicate([&](const auto& L){return L.Input.ExplicitLock && L.Input.Window.Contains(At);})) return true;
		struct FPair
		{
			bool Position=false,Orientation=false;
			FTransform Frame=FTransform::Identity;
			FVector V=FVector::ZeroVector,W=FVector::ZeroVector;
		};
		FPair Pair;
		int Carrier=INDEX_NONE;
		Tile.Seek(At);
		for (int I:Tile.Active)
		{
			const auto& T=*Part.Tracks[I];
			const auto& G=T.Goal;
			const int Node=Begin+G.Bone;
			if (Model.Links[Node].Path.Num()!=6 || G.Axes!=7 || G.ReferenceBone>=0 || !(G.Weight*G.Spec.Confidence>0.) ||
				!G.Anchor.Equals(FTransform::Identity) || (G.Spec.Physical && G.Spec.Physical->Kind!=EPhysicalKind::Transform)) continue;
			FTransform F=FTransform::Identity;
			FTwist R;
			if (T.Reference.Kind==EReferenceKind::Component) Scene.Sites[Owner].Sample(End,F,R);
			else if (T.Reference.Kind!=EReferenceKind::SequenceWorld) continue;
			F=Metric(T.Reference.Anchor)*F;
			Models::FSample Target;
			if (Motion::SampleTarget(*T.Path,*T.Timing,End,true,Target)!=Motion::ETargetState::Active) continue;
			if (Carrier!=INDEX_NONE && Carrier!=Node) return true;
			Carrier=Node;
			if (G.Channel==Solve::EGoalChannel::Orientation)
			{
				if (Pair.Orientation) return true;
				Pair.Orientation=true;
				const auto& Q=Target.Value;
				Pair.Frame.SetRotation((F.GetRotation()*FQuat(Q.X,Q.Y,Q.Z,Q.W)).GetNormalized());
				Pair.W=R.Angular+F.TransformVectorNoScale(Target.Velocity*(UE_DOUBLE_PI/180.));
			}
			else if (G.Channel==Solve::EGoalChannel::Position)
			{
				if (Pair.Position || Input::Relation::Unitless(G.Spec.Mode) || Input::Relation::Band(G.Spec)) return true;
				Pair.Position=true;
				Pair.Frame.SetTranslation(F.TransformPosition(FVector(Target.Value)*.01));
				Pair.V=R.At(Pair.Frame.GetTranslation())+F.TransformVector(Target.Velocity*.01);
			}
		}
		if (!Pair.Position || !Pair.Orientation) return true;
		if (!Trunk.IsEmpty() && Carrier==Begin+Trunk[0])
		{
			FCarrierFrame C;
			if (!CarrierAt(End,C)) return false;
			if (C.Active)
			{
				Pair.V+=Pair.Frame.TransformVector(C.Rate)+(Pair.W^Pair.Frame.TransformVector(C.Adjustment.GetTranslation()));
				Pair.W+=Pair.Frame.TransformVector(C.Spin);
				Pair.Frame=C.Adjustment*Pair.Frame;
			}
		}
		const auto& Root=Model.Links[Base];
		const auto& Now=Step.World[Base];
		const FTransform LocalFrame=Step.World[Carrier].GetRelativeTransform(Now);
		const FTransform Wanted=LocalFrame.Inverse()*Pair.Frame;
		const FQuat Q=Root.Rest.GetRotation()*Root.Basis;
		const FVector Translation=Q.UnrotateVector(Wanted.GetTranslation()-Now.GetTranslation());
		const FVector Rotation=Q.UnrotateVector(RotationLog(Wanted.GetRotation()*Now.GetRotation().Inverse()));
		BasisGuide.Active=true;
		BasisGuide.Pose=Wanted;
		BasisGuide.Speed=Q.UnrotateVector(Pair.V+(Pair.W^(Wanted.GetTranslation()-Pair.Frame.GetTranslation())));
		BasisGuide.Spin=Q.UnrotateVector(Pair.W);
		for (int J:Root.Axes)
		{
			const auto& Axis=Model.Axes[J];
			auto& R=Rows.AddDefaulted_GetRef();
			R.Category=FRow::ECategory::Retained; R.Add(J,1.); R.Bilateral=true;
			R.Target=R.BoundarySpeed=(Axis.Slide?Translation:Rotation)[Axis.Dimension]/H;
		}
		return true;
	}
	void EndBase()
	{
		if (!BasisGuide.Active) return;
		for (int J:Model.Links[Base].Axes)
		{
			const auto& Axis=Model.Axes[J];
			State.V[J]=(Axis.Slide?BasisGuide.Speed:BasisGuide.Spin)[Axis.Dimension];
		}
	}
	// A fully observed local track describes a sampled path. The guide
	// should not first low-pass that path as a load on an isolated joint.
	// Split out its finite velocity impedance in chart coordinates. The
	// inertia of the whole subtree, passive coupling and every real bound
	// remain in the same tree solve. No such drive enters physical playback.
	struct FPathTerm
	{
		int Axis;
		double D,Source,Previous,PathRate,Weight;
	};
	TBitArray<> Moved;
	void GuidePaths(FRational At,double H,TArray<FPathTerm>& Terms)
	{
		Moved.Init(false,Observed.Num());
		for (int I=0;I<Observed.Num();++I)
		{
			const auto& G=Observed[I];
			if (!G.Count || G.Missing || G.Band || !G.HasReading || !(G.Weight>0.)) continue;
			const auto& Track=*Part.Tracks[G.Index-TargetOffset];
			const auto& Goal=Track.Goal;
			const int B=Goal.Bone;
			const bool Angle=Goal.Channel==Solve::EGoalChannel::Orientation;
			const auto* Profile=Drive.TaskResponse.Find(Angle);
			if (Goal.Spec.Mode!=EGoalMode::Exact || Goal.Axes!=7 || Goal.ReferenceBone<0 ||
				Goal.ReferenceBone!=Tree.Bones[B].Parent || !Goal.Anchor.Equals(FTransform::Identity) ||
				!Goal.ReferenceAnchor.Equals(FTransform::Identity) || (Profile && !Profile->Automatic.Enabled) ||
				(Goal.Spec.Physical && Goal.Spec.Physical->Kind!=EPhysicalKind::Transform)) continue;
			Models::FSample Previous;
			if (Motion::SampleTarget(*Track.Path,*Track.Timing,At,true,Previous)!=Motion::ETargetState::Active) continue;
			const auto& Frame=Tree.Bones[B].Frame;
			if (Frame.Rotation==EJointRotation::Orientation && Angle) continue;
			auto Coordinates=[&](const auto& X,FJointCoordinates& C)
			{
				auto P=Frame.ZeroLocal;
				if (Angle) P.SetRotation(FQuat(X.X,X.Y,X.Z,X.W).GetNormalized());
				else P.SetTranslation(FVector(X.X,X.Y,X.Z)*100.);
				FString Why;
				FPoseResidual Residual;
				return ReadLocalPose(Frame,P,C,Residual,Why);
			};
			FJointCoordinates Left,Right;
			auto Start=Previous.Value;
			if (!Angle) Start*=.01;
			if (!Coordinates(Start,Left) || !Coordinates(G.Target,Right)) continue;
			const double T=Profile && Profile->Automatic.Settle>0.?Profile->Automatic.Settle:.12;
			const double W=4.7438645/T;
			const double Blend=1.-FMath::Exp(-W*H);
			const double D=2.*W*(Profile?Profile->Automatic.Damping:1.)+H*W*W;
			for (int Id:Def.ByBone[B])
			{
				const auto& J=Def.Coordinates[Id];
				if (J.IsLinear()==Angle) continue;
				const int K=Dofs[Id];
				if (Step.Prescribed[K]) continue;
				const double A=(Angle ? Left.Rotation : Left.Slide)[J.Dimension]*J.ToSI();
				const double Z=(Angle ? Right.Rotation : Right.Slide)[J.Dimension]*J.ToSI();
				auto Distance=[&](double V){ return Angle?FMath::UnwindRadians(V):V; };
				const double Speed=(Distance(Z-A)+Blend*Distance(A-State.Q[K]))/H;
				const double C=G.Weight*D*Step.Diagonal[K];
				if (!(C>0.) || !FMath::IsFinite(Speed)) continue;
				Terms.Add({K,C,C*Speed,0.,Distance(Z-A)/H,G.Weight});
				Moved[I]=true;
			}
		}
	}
	void GuideTasks(FReferenceIncrement& Delta,double H)
	{
		for (int SourceId=0;SourceId<Observed.Num();++SourceId)
		{
			if (Moved[SourceId]) continue;
			const auto& G=Observed[SourceId];
			if (!G.Count || G.Missing || G.Band || !G.HasReading) continue;
			const auto& Goal=Part.Tracks[G.Index-TargetOffset]->Goal;
			const bool Angle=Goal.Channel==Solve::EGoalChannel::Orientation;
			const auto* Profile=Drive.TaskResponse.Find(Angle);
			const FVector Target=Angle?Guidance::InverseLeft(G.Error,G.Rate):G.Rate;
			for (int D=0;D<3;++D)
			{
				const int First=Delta.Terms.Num();
				double MeasuredRate=0.;
				for (int I=G.Start;I<G.Start+G.Count;++I)
				{
					const auto& E=Sensitivity[I];
					const double C=Angle?Guidance::InverseLeft(G.Error,ExpRotation(G.Error).RotateVector(E.Value))[D]:E.Value[D];
					if (FMath::Abs(C)<1.e-14) continue;
					Delta.Terms.Add({E.Key,C}); MeasuredRate+=C*State.V[E.Key];
				}
				const double Rate=Angle?Guidance::LogRate(G.Error,G.Rate,G.Rate-G.RateError)[D]:G.RateError[D];
				Delta.Add(Step,H,First,G.Error[D],G.Reference<0 ? Rate+MeasuredRate : Target[D],G.Weight,
					Profile?Profile->K:0.,Profile?Profile->D:0.,0.,Profile?&Profile->Automatic:nullptr,!Profile);
			}
		}
		Delta.Maintain(Drive,Step,H);
	}
	bool Request(FRational At,FRational End,FMeasureStep* Observation,bool Guide=false)
	{
		Drive.Begin(Duration(At,End));
		// The loaded mass of an isolated subtree is not the inertia seen by
		// a joint when nearby axes are free to counter-rotate. A unit impulse
		// on axis j changes its relative velocity by (M_h^-1)jj. Use that
		// driving-point inertia only for frequency-based sizing. Authored
		// gains, the physical tensor and all motor limits remain untouched.
		const auto Sizing=Def.Sizing.Get(FSizing{});
		const double Omega=2.*UE_DOUBLE_PI*Sizing.Frequency;
		for (auto& Motor:Drive.Motors)
		{
			auto& G=Motor.Profile;
			if (!G.Sized) continue;
			const double Inertia=Step.ResponseMass[Motor.Gears[0].Coordinate];
			G.K=G.HoldK=G.MarginK=Inertia*Omega*Omega;
			G.D=G.HoldD=2.*Inertia*Sizing.Damping*Omega;
		}
		Observed.Reset();
		Sensitivity.Reset();
		FTransform MeshFrame;
		FTwist MeshVelocity;
		Scene.Sites[Owner].Sample(At,MeshFrame,MeshVelocity);
		const FIntentTile::FKey* Cached=nullptr;
		const auto Selected=Tile.Find(At,End,Cached);
		if (!Guide) ShareLoad(Selected);
		for (int I=0;I<Selected.Num();++I)
		{
			const int Index=Selected[I];
			const auto* Track=Part.Tracks[Index];
			const auto& Goal=Track->Goal;
			if (Guide && ((Goal.Spec.Physical && (Goal.Spec.Physical->Kind!=EPhysicalKind::Transform ||
				!Goal.Spec.Physical->Region.IsEmpty() || !Goal.Spec.Physical->OtherRegion.IsEmpty())) ||
				(Goal.ReferenceBone<0 && Track->Reference.Kind!=EReferenceKind::Component && Track->Reference.Kind!=EReferenceKind::SequenceWorld)))
			{
				++DeferredGoals;
				continue;
			}
			Models::FSample Desired;
			const auto Result=Cached ? Cached[I].State : Motion::SampleTarget(*Track->Path,*Track->Timing,End,true,Desired);
			if (Cached) Desired=Cached[I].Sample;
			if (Result==Motion::ETargetState::Inactive) continue;
			if (Result!=Motion::ETargetState::Active) return Fail(Issue,TEXT("Invalid physical intention sample."),Goal.Source);
			FIntent Intent;
			Intent.Node=Begin+Goal.Bone;
			Intent.Measure=Goal.Spec;
			Intent.Group=Part.DriveGroups[Index];
			Intent.Check=Check;
			Intent.Anchor=Metric(Goal.Anchor);
			Intent.Weight=Goal.Weight*Goal.Spec.Confidence;
			Intent.Port=&Sensors[Index];
			Intent.Scene=&Scene;
			if (Goal.Spec.Physical && Goal.Spec.Physical->Effort()) Intent.Weight=Shares[Index];
			Intent.Mask=Goal.Axes;
			Intent.Rate=Desired.Velocity;
			if (Goal.Channel==Solve::EGoalChannel::Orientation)
			{
				Intent.Angular=true;
				// Active paths and explicit handoffs use degrees per second. The
				// quaternion is unitless and the physical twist is in radians/s.
				Intent.Rate*=UE_DOUBLE_PI/180.;
				Intent.Direction=FQuat(Desired.Value.X,Desired.Value.Y,Desired.Value.Z,Desired.Value.W).GetNormalized();
			}
			else if (Goal.Channel==Solve::EGoalChannel::Position)
			{
				const double Unit=Goal.Spec.Physical && Goal.Spec.Physical->Kind!=EPhysicalKind::Transform ? Goal.Spec.Physical->Scale() : Input::Relation::Unitless(Goal.Spec.Mode) ? 1. : .01;
				Intent.Mask=Input::Relation::Axes(Goal.Spec.Mode,Goal.Axes);
				Intent.Measure.Min*=Unit;
				Intent.Measure.Max*=Unit;
				Intent.Point=FVector(Desired.Value.X,Desired.Value.Y,Desired.Value.Z)*Unit;
				Intent.Rate*=Unit;
				if (Goal.Spec.Mode==EGoalMode::Direction) Intent.Point.Normalize();
			}
			else continue;
			if (Goal.ReferenceBone!=INDEX_NONE)
			{
				Intent.Reference=Begin+Goal.ReferenceBone;
				Intent.RelativeTo=Metric(Goal.ReferenceAnchor);
			}
			else if (Track->Reference.Kind==EReferenceKind::Component)
			{
				Intent.RelativeTo=Metric(Track->Reference.Anchor)*MeshFrame;
				Intent.ReferenceVelocity=MeshVelocity;
			}
			else if (Track->Reference.Kind==EReferenceKind::SequenceWorld)
				Intent.RelativeTo=Metric(Track->Reference.Anchor);
			else if (const int Other=Scene.Resolve(Track->Reference.Binding,Track->Reference.Bone); Other!=INDEX_NONE)
			{
				Intent.Reference=Other;
				Intent.RelativeTo=Metric(Track->Reference.Anchor);
			}
			else
			{
				const int Left=FMath::Max(0,Algo::UpperBound(Part.Times,At)-1);
				const int Right=FMath::Min(Left+1,Part.Times.Num()-1);
				const auto A=Part.Times[Left], B=Part.Times[Right];
				FTransform L,R;
				if (!Snap.ReferenceWorld(Track->Reference,Snap.Times.FindChecked(A),{},L) ||
					!Snap.ReferenceWorld(Track->Reference,Snap.Times.FindChecked(B),{},R))
					return Fail(Issue,TEXT("Missing physical reference trajectory."),Goal.Source);
				const double Dt=B.AsDouble()-A.AsDouble();
				const double Alpha=Dt>0. ? (At.AsDouble()-A.AsDouble())/Dt : 0.;
				Intent.RelativeTo.Blend(Metric(L),Metric(R),Alpha);
				if (Dt>0.)
				{
					auto& V=Intent.ReferenceVelocity;
					V.Angular=RotationLog(R.GetRotation()*L.GetRotation().Inverse())/Dt;
					V.Linear=(R.GetTranslation()-L.GetTranslation())*(.01/Dt)-(V.Angular^Intent.RelativeTo.GetTranslation());
				}
			}
			if (!Guide && Aid.Sensors.IsValidIndex(Index))
			{
				const bool Simple=Goal.Spec.Mode==EGoalMode::Exact && (!Goal.Spec.Physical ||
					(Goal.Spec.Physical->Kind==EPhysicalKind::Transform && Goal.Spec.Physical->Region.IsEmpty() &&
					Goal.Spec.Physical->OtherRegion.IsEmpty() && !Goal.Spec.Physical->Effort()));
				Aid.Sensors[Index]={Intent.Anchor,Intent.RelativeTo,Intent.ReferenceVelocity,
					AssistUntil[Index],Intent.Mask,Intent.Angular,Simple,Intent.Node,Intent.Reference,
					Intent.Angular?FVector4d(Intent.Direction.X,Intent.Direction.Y,Intent.Direction.Z,Intent.Direction.W):FVector4d(Intent.Point,0.),
					Intent.Rate,Goal.ReferenceBone<0 && Track->Reference.Kind!=EReferenceKind::Component &&
						Track->Reference.Kind!=EReferenceKind::SequenceWorld};
				// Read the last accepted gate at an action join. Do not
				// move memory in place, since this proposal may be retried.
				const int Previous=AdvanceFrom[Index];
				if (Previous>=0 && Aid.Authorized && Aid.Committed.Permitted &&
					Aid.Committed.Last<Track->Path->Use.Range.Begin.AsDouble() &&
					Aid.Committed.Last>=Part.Tracks[Previous]->Path->Use.Range.Begin.AsDouble())
				{
					Aid.Sensors[Index].Preceding=Previous;
					Aid.Pending=true;
				}
			}
			Intent.Sensitivity=&Sensitivity;
			const int BaseColumn=Sensitivity.Num();
			const int Before=Drive.Signals.Num();
			const auto Measured=Drive.Observe(Intent,Model,Step);
			for (int J=Before;J<Drive.Signals.Num();++J)
			{
				auto& Signal=Drive.Signals[J];
				Signal.Track=Index; Signal.Part=J-Before;
				const auto& Range=Track->Path->Use.Range;
				Signal.Span=Duration(Range.Begin,Range.End);
			}
			auto& Response=Observed.AddDefaulted_GetRef();
			Response.Index=TargetOffset+Index;
			Response.Node=Intent.Node;
			Response.Reference=Intent.Reference;
			Response.Columns=Measured.Columns;
			Response.Error=Measured.Error;
			Response.RateError=Measured.SpeedError;
			Response.Lever=Measured.Lever;
			Response.Missing=Measured.Missing;
			Response.Band=Measured.SatisfiedBand;
			Response.Target=Intent.Angular?FVector4d(Intent.Direction.X,Intent.Direction.Y,Intent.Direction.Z,Intent.Direction.W):FVector4d(Intent.Point,0.);
			Response.Observed=Measured.Reading;
			Response.HasReading=Measured.HasReading;
			Response.Rate=Intent.Rate;
			Response.Start=BaseColumn;
			Response.Count=Sensitivity.Num()-BaseColumn;
			Response.Weight=Intent.Weight;
			if (Observation) Observation->Add(Measured);
			Stats.PeakTracking=FMath::Max(Stats.PeakTracking,Measured.Error.Size());
			Stats.Lever=FMath::Max(Stats.Lever,Measured.Lever);
			Stats.Derivative=FMath::Max(Stats.Derivative,Measured.DifferentialError);
			Stats.Power=FMath::Max(Stats.Power,Measured.WorkError);
			if (Check) Stats.Checks+=Measured.Columns;
			Stats.Missing+=Measured.Missing;
			if (!Measured.Columns && !Measured.Missing && !Measured.SatisfiedBand)
			{
				++Stats.NoLeverage;
				auto& Counts=Stats.Unpowered.FindOrAdd(Tree.Bones[Goal.Bone].Frame.Name,FIntPoint::ZeroValue);
				if (Intent.Angular) ++Counts.Y;
				else ++Counts.X;
			}
		}
		if (!Guide)
		{
			Relations.Sample(Part,Dofs,Model,State,Step,Local,At,Drive);
			Relations.Guide(Scene,At,Selected,Drive);
			Joints.Suggest(Scene,At,Drive,Part.Clip->AutoAvoidance?Observation:nullptr);
		}
		if (!Maintain(At,End)) return false;
		return true;
	}
	// Only a visual branch can consume a ratio without a mechanical model.
	// Do not feed its pose, mass, or a scaled lever back into the step.
	struct FDisplay
	{
		int Bone;
		uint8 Mask=0;
		FVector Ratio=FVector::OneVector;
	};
	TArray<FDisplay> Display;
	int DisplaySamples=0,UnmappedSamples=0;
	bool SampleDisplay(FRational At)
	{
		Display.Reset();
		for (int Index:Tile.Display)
		{
			const auto* Track=Part.Tracks[Index];
			const auto& G=Track->Goal;
			Solve::FGoalSample Sample;
			// Half-open drive intervals have no force after release. The
			// terminal display key, however, represents the left-hand value.
			auto Status=Track->Sample(At,false,Sample,Issue);
			if (Status==Motion::ETargetState::Inactive && At==Part.Times.Last())
				Status=Track->Sample(At,true,Sample,Issue);
			if (Status==Motion::ETargetState::Inactive) continue;
			if (Status!=Motion::ETargetState::Active) return false;
			const int B=G.Bone;
			const auto& Bone=Tree.Bones[B];
			const auto& Frame=Bone.Frame;
			uint8 Axes=PhysicalPath[B]?0:(G.Axes&Frame.ScaleAxes);
			for (const auto& D:Part.Program->Derived)
				if (D.Target.Bone==B && D.Target.Component>=EJointComponent::ScaleX)
					Axes&=~(1<<(int(D.Target.Component)-int(EJointComponent::ScaleX)));
			if (Axes!=G.Axes) ++UnmappedSamples;
			if (!Axes) continue;
			const auto Reference=G.ReferenceBone>=0
				? (G.ReferenceAnchor*Step.World[Begin+G.ReferenceBone]).GetScale3D()
				: Sample.FrozenReferenceWorld.GetScale3D();
			const auto Parent=Step.World[Bone.Parent<0 ? Base : Begin+Bone.Parent].GetScale3D();
			const auto Den=Parent*Frame.ZeroLocal.GetScale3D()*G.Anchor.GetScale3D();
			auto* Row=Display.FindByPredicate([B](const FDisplay& R){return R.Bone==B;});
			if (!Row) Row=&Display.Add_GetRef(FDisplay{B});
			for (int K=0;K<3;++K) if (Axes&(1<<K))
			{
				double X=Sample.Expected.Value[K]*Reference[K]/Den[K];
				const auto C=EJointComponent(int(EJointComponent::ScaleX)+K);
				if (const auto* I=Rules->GetIntervals().Find({B,C}))
				{
					if (I->IsEmpty()) { ++UnmappedSamples; continue; }
					if (I->Lower) X=FMath::Max(X,*I->Lower);
					if (I->Upper) X=FMath::Min(X,*I->Upper);
				}
				if (!FMath::IsFinite(X) || !(X>0.)) { ++UnmappedSamples; continue; }
				Row->Ratio[K]=X;
				Row->Mask|=1<<K;
			}
			if (Row->Mask) ++DisplaySamples;
		}
		return true;
	}
	bool Emit(FRational At,const FContactGeometry& Geometry,const TArray<FLoadPatch>& Patches)
	{
		FCarrierFrame C;
		if (!CarrierAt(At,C)) return false;
		ReadCoordinates();
		if (!Rules->EvaluateKnown(Issue) || !SampleDisplay(At)) return false;
		const auto& Pose=Rules->GetPose();
		const auto& BaseTransform=Step.World[Base];
		const auto* Sample=Snap.Times.Find(At);
		const auto Parent=Sample ? Metric(Output::FObjectTracks::ComponentWorld(Scene,*Sample,Part.Clip->Alias)) : Component;
		TArray<FTransform> DisplayWorld;
		if (C.Active)
		{
			DisplayWorld=Step.World;
			DescribeCarrier(C,DisplayWorld,nullptr);
			Swap(Step.World,DisplayWorld);
		}
		if (Part.Clip->PlayedPhysics)
			Part.Clip->PlayedPhysics->Capture(Scene,Joints,Geometry,Patches,At,Parent);
		if (C.Active) Swap(Step.World,DisplayWorld);
		for (int B=0; B<Tree.Bones.Num(); ++B)
		{
			const int T=Part.ToTrack[B];
			if (T<0) continue;
			auto& Track=Part.Clip->Tracks[T];
			FTransform M=Originals[B];
			uint16 Own=Masks[B];
			if (Own)
			{
				FString Why;
				if (!BuildLocalPose(Tree.Bones[B].Frame,Pose[B],M,Why)) return Bad(MoveTemp(Why));
			}
			if (C.Active)
			{
				const int FrameIndex=Trunk.IndexOfByKey(B);
				if (FrameIndex>0) M=Native(C.Local[FrameIndex]);
				if (FrameIndex==0) M=Native(C.Adjustment.Inverse()*Metric(M));
			}
			if (Tree.Bones[B].Parent==INDEX_NONE)
			{
				if (Scene.Sites[Owner].Mode!=EBase::Prescribed || !BaseTransform.Equals(Parent,1.e-10))
				{
					M=Native((Metric(M)*BaseTransform).GetRelativeTransform(Parent));
					Own|=uint16(1)<<int(EJointComponent::Orientation);
					for (int K=0; K<3; ++K) Own|=uint16(1)<<(int(EJointComponent::SlideX)+K);
				}
			}
			if (PhysicalPath[B])
			{
				Own=uint16(1)<<int(EJointComponent::Orientation);
				for (int K=0; K<3; ++K)
				{
					Own|=uint16(1)<<(int(EJointComponent::SlideX)+K);
					Own|=uint16(1)<<(int(EJointComponent::ScaleX)+K);
				}
			}
			if (const auto* D=Display.FindByPredicate([B](const FDisplay& R){return R.Bone==B;}))
			{
				auto Value=M.GetScale3D();
				for (int K=0;K<3;++K) if (D->Mask&(1<<K))
				{
					Value[K]=Tree.Bones[B].Frame.ZeroLocal.GetScale3D()[K]*D->Ratio[K];
					Own|=uint16(1)<<(int(EJointComponent::ScaleX)+K);
				}
				M.SetScale3D(Value);
			}
			FQuat4f Q(M.GetRotation());
			if (!Track.Rotations.IsEmpty()) Q.EnforceShortestArcWith(Track.Rotations.Last());
			Track.Rotations.Add(Q);
			Track.Positions.Add(FVector3f(M.GetTranslation()));
			Track.Scales.Add(FVector3f(M.GetScale3D()));
			Track.Owned.Add(Own);
		}
		if (Part.Clip->PlayedPhysics) Part.Clip->PlayedPhysics->CompareSample(*Part.Clip,C.Active?DisplayWorld:Step.World,At);
		return true;
	}

	void Before(double H)
	{
		if (Stats.Steps==0 && !Dofs.IsEmpty())
		{
			const int J=Dofs[0];
			auto& First=Stats.First;
			First=MakeShared<FJsonObject>();
			First->SetStringField(TEXT("axis"),Def.Coordinates[0].Id);
			First->SetNumberField(TEXT("h"),H);
			First->SetNumberField(TEXT("q0"),State.Q[J]);
			First->SetNumberField(TEXT("v0"),State.V[J]);
			First->SetNumberField(TEXT("mass"),Step.Diagonal[J]);
			First->SetNumberField(TEXT("requested"),Drive.Request[J]);
			First->SetNumberField(TEXT("applied"),Drive.Output[J]);
			First->SetNumberField(TEXT("hold"),Holds[0].Last);
			if (Check)
			{
				auto Motors=MakeShared<FJsonObject>();
				for (int I=0;I<Drive.Motors.Num();++I)
				{
					auto M=MakeShared<FJsonObject>();
					M->SetNumberField(TEXT("requested"),Drive.RequestedMotor[I]);
					M->SetNumberField(TEXT("applied"),Drive.Actual[I]);
					M->SetNumberField(TEXT("usage"),Drive.Usage[I]);
					Motors->SetObjectField(Drive.Motors[I].Id,M);
				}
				First->SetObjectField(TEXT("motors"),Motors);
			}
		}
	}
	void After()
	{
		Drive.AcceptResponse();
		if (Stats.Steps==0 && Stats.First)
		{
			Stats.First->SetNumberField(TEXT("q1"),State.Q[Dofs[0]]);
			Stats.First->SetNumberField(TEXT("v1"),State.V[Dofs[0]]);
		}
		for (int J:Dofs) Stats.Unserved=FMath::Max(Stats.Unserved,FMath::Abs(Drive.Output[J]-Drive.Request[J]));
		bool Clipped=false;
		for (int I=0; I<Drive.Actual.Num(); ++I)
		{
			const auto& Motor=Drive.Motors[I];
			const double Capacity=Drive.Actual[I]>=0. ? Motor.Profile.Positive : Motor.Profile.Negative;
			if (Capacity>0.) Stats.MaxFraction=FMath::Max(Stats.MaxFraction,FMath::Abs(Drive.Actual[I])/Capacity);
			Stats.PeakEffort=FMath::Max(Stats.PeakEffort,FMath::Abs(Drive.Actual[I]));
			Clipped|=FMath::Abs(Drive.Actual[I]-Drive.RequestedMotor[I])>1.e-10;
		}
		Stats.Clipped+=Clipped;
		Stats.Stops+=Rows.ContainsByPredicate([](const FRow& R){return R.Category==FRow::ECategory::Limit && FMath::Abs(R.Impulse)>1.e-10;});
		Stats.PeakImpulseError=FMath::Max(Stats.PeakImpulseError,Step.MomentumError);
		Stats.PeakViolation=FMath::Max(Stats.PeakViolation,Step.Residual);
		Stats.Steps++;
	}
	void DescribeModel(FJsonObject& Report) const
	{
		Relations.Describe(Report,Part,Drive,Dofs);
		if (!Joints.Prescribed.IsEmpty())
		{
			TArray<TSharedPtr<FJsonValue>> Bindings;
			for (const auto& B:Joints.Prescribed)
			{
				const auto& C=Def.Coordinates[B.Joint];
				auto Item=MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("id"),Part.Program->Skeleton.Bones[C.Bone].Frame.Name.ToString()+TEXT(".")+ComponentName(C.Component).ToString());
				Item->SetStringField(TEXT("motion"),TEXT("prescribed"));
				Item->SetStringField(TEXT("output"),TEXT("preserve"));
				Item->SetNumberField(TEXT("start_s"),B.Window.Begin.AsDouble());
				Item->SetNumberField(TEXT("end_s"),B.Window.End.AsDouble());
				Bindings.Add(MakeShared<FJsonValueObject>(Item));
			}
			Report.SetArrayField(TEXT("prescribed_components"),MoveTemp(Bindings));
		}
		if (Def.Projection)
		{
			auto Estimate=MakeShared<FJsonObject>(*Def.Projection);
			Estimate->SetStringField(TEXT("servo_inertia"),TEXT("reciprocal_joint_mobility"));
			Report.SetObjectField(TEXT("physical_estimate"),Estimate);
		}
	}
	void Finalize(double Elapsed,double Drives,double Physics)
	{
		auto& Clip=*Part.Clip;
		Stats.DriveMS=Drives;
		Stats.PhysicsMS=Physics;
		Stats.ElapsedMS=Elapsed;
		Clip.SolveMs=Stats.ElapsedMS;
		Clip.PhysicalReport=Stats.Write();
		auto& Report=*Clip.PhysicalReport;
		if (DisplaySamples) Report.SetNumberField(TEXT("display_scale_samples"),DisplaySamples);
		if (UnmappedSamples)
		{
			Report.SetNumberField(TEXT("unmapped_scale_samples"),UnmappedSamples);
			Report.SetStringField(TEXT("scale_mapping"),TEXT("Unmapped scale axes retained in the draft. Use a calibrated sliding joint for mechanical extension."));
		}
		DescribeModel(Report);
		Relations.FinalSurfaces(Scene,Begin,Part,Report);
		if (Part.Preview) Report.SetBoolField(TEXT("preview"),true);
		if (Joints.GuideAttempts)
		{
			Report.SetNumberField(TEXT("guide_samples"),Joints.GuideAttempts);
			Report.SetNumberField(TEXT("guide_driven"),Joints.GuideDriven);
			Report.SetNumberField(TEXT("guide_missing"),Joints.GuideMissing);
			Report.SetNumberField(TEXT("guide_error_m"),Joints.GuideError);
		}
		if (Predicted) Report.SetNumberField(TEXT("predicted_preferences"),Predicted);
		if (RateResponses) Report.SetNumberField(TEXT("response_samples"),RateResponses);
		Clip.PhysicalReport->SetObjectField(TEXT("sources"),Scene.DescribeSources());
		if (Clip.PreviewCoverage)
		{
			Clip.PreviewCoverage->SolvingBones=Algo::CountIf(Masks,[](uint16 M){return M!=0;});
			Clip.PreviewCoverage->UpdatedBones=Algo::CountIf(Clip.Tracks,[](const Preview::FNativeTrack& T) {
				return T.Rotations.ContainsByPredicate([&](const FQuat4f& Q){return !Q.Equals(T.Rotations[0],1.e-6f);}) ||
					T.Positions.ContainsByPredicate([&](const FVector3f& V){return !V.Equals(T.Positions[0],1.e-5f);}) ||
					T.Scales.ContainsByPredicate([&](const FVector3f& V){return !V.Equals(T.Scales[0],1.e-6f);});
			});
		}
		Clip.PhysicalReport->SetNumberField(TEXT("participants"),Scene.Sites.Num());
		Clip.PhysicalReport->SetNumberField(TEXT("bodies"),Scene.Model.Bodies.Num());
		Clip.PhysicalReport->SetNumberField(TEXT("mass_entries"),Model.Slots);
		Clip.PhysicalReport->SetNumberField(TEXT("dof"),Scene.Model.Axes.Num());
		Clip.PhysicalReport->SetNumberField(TEXT("snapshot_seeks"),Snap.SeekCount);
		Clip.PhysicalReport->SetNumberField(TEXT("event_samples"),Scene.Clock.Num());
	}
};

// The columns that survived authorization determine which blocks can
// issue effort. Reference-only columns still contribute measured velocity.
// One signal may involve several skin supports or arbitrary transmissions.
static void DescribeCoupling(FStep& Step,const FModel& Model,const FDrive& Drive)
{
	if (Model.Blocks.Num()<2) return;
	for (const auto& T:Drive.Signals)
	{
		int Owner=INDEX_NONE;
		const auto& Port=Drive.Ports[T.Port];
		for (int I=T.First;I<T.Last;++I)
		{
			const auto& C=Drive.Observations[I];
			if (!C.Authorized) continue;
			for (const auto& P:Port.Projection[C.Axis]) if (P.Factor!=0.)
			{
				const auto& Act=Drive.Motors[P.Motor];
				if (Act.Gears.IsEmpty()) continue;
				const int B=Model.Axes[Act.Gears[0].Coordinate].Block;
				if (Owner<0) Owner=B;
				else if (B!=Owner) Step.Connections.AddUnique(FIntPoint(Owner,B));
			}
		}
		if (Owner<0) continue;
		for (int I=T.First;I<T.Last;++I)
		{
			const int B=Model.Axes[Drive.Observations[I].Axis].Block;
			if (B!=Owner) Step.Reads.AddUnique(FIntPoint(B,Owner));
		}
	}
}

struct FSimulation : FScene, FPassStats
{
	using FScene::FScene;
	FLoadProgram External;
	FContactGeometry Geometry;
	FContactLaw Contacts;
	TArray<TUniquePtr<FAssembly>> Rigs;
	double DriveMS=0., PhysicsMS=0., ReplayMS=0.;
	const uint64 CostEpoch = FPlatformTime::Cycles64();
	int64 Integrated=0, ProbeCalls=0;
	double IntegratedMS=0., ProbeMS=0., ReferenceMS=0., AssistMS=0., EmitMS=0., FitMS=0.;
	FStep Nominal;
	int64 LinearTransfers=0,MissedTransfers=0,SettledResponses=0;

	FSupportInterface::FCosts InterfaceCost;
	double MaxStep=1./60.;
	int StabilityCuts=0,Subdivision=1;
	double TrialMS=0.,GatherMS=0.,SweepMS=0.,AdvanceMS=0.,BoundaryMS=0.,SetupMS=0.;
	double CutMS=0.,CutSolveMS=0.,CutSweepMS=0.,CutGatherMS=0.;
	int64 CutTrials=0;
	int64 Attempts=0,Passes=0,Indeterminate=0,ReusedStart=0;
	FSwitchStats SwitchStats;
	// Actual first causes of discarded time proposals. Report by
	// topology, without exposing every attempted trajectory.
	TMap<FIntVector,int32> CutsByNode;
	// A retry belongs to exactly one unchanged left state. Keep totals for
	// every trial and a bounded sample of the longest sequence of retries.
	struct FTrialLedger
	{
		enum EReason {Accepted, Feedback, Impact, IndeterminateHit, Coordinates, Limits, Drift, Estimate, Branch, Approach, Support, Interrupted, Count};
		int64 Hits[Count]{},Rounds=0,Repeated=0;
		double WallMS[Count]{};
		int64 Sweeps[Count]{},Distances[Count]{},Surface[Count]{};
		static const TCHAR* Name(int I)
		{
			static const TCHAR* Names[]={TEXT("accepted"),TEXT("feedback"),TEXT("impact"),TEXT("uncertain"),
				TEXT("coordinates"),TEXT("constraint_refit"),TEXT("support_refit"),TEXT("estimate"),TEXT("switch"),TEXT("approach"),TEXT("support_balance"),TEXT("interrupted")};
			return Names[I];
		}
		void Add(const FTrialLedger& R,int Sign=1)
		{
			for (int I=0;I<Count;++I)
			{
				Hits[I]+=Sign*R.Hits[I];
				WallMS[I]+=Sign*R.WallMS[I];
				Sweeps[I]+=Sign*R.Sweeps[I];
				Distances[I]+=Sign*R.Distances[I];
				Surface[I]+=Sign*R.Surface[I];
			}
			Rounds+=Sign*R.Rounds;
			Repeated+=Sign*R.Repeated;
		}
		void Describe(FJsonObject& Out) const
		{
			auto Reasons=MakeShared<FJsonObject>();
			auto Times=MakeShared<FJsonObject>();
			auto Calls=MakeShared<FJsonObject>();
			for (int I=0;I<Count;++I) if (Hits[I])
			{
				Reasons->SetNumberField(Name(I),double(Hits[I]));
				Times->SetNumberField(Name(I),WallMS[I]);
				auto Item=MakeShared<FJsonObject>();
				Item->SetNumberField(TEXT("sweeps"),double(Sweeps[I]));
				Item->SetNumberField(TEXT("distance"),double(Distances[I]));
				Item->SetNumberField(TEXT("exact_surface"),double(Surface[I]));
				Calls->SetObjectField(Name(I),Item);
			}
			Out.SetObjectField(TEXT("trial_outcomes"),Reasons);
			Out.SetObjectField(TEXT("trial_outcome_ms"),Times);
			Out.SetObjectField(TEXT("trial_geometry_calls"),Calls);
			Out.SetNumberField(TEXT("projection_rounds"),double(Rounds));
			Out.SetNumberField(TEXT("same_feature_retries"),double(Repeated));
		}
	};
	FTrialLedger Ledger;
	struct FBalanceCost
	{
		int32 Opening=0,Closing=0;
		double MaxGap=0.,First=DBL_MAX,Last=0.,MinH=DBL_MAX;
	};
	TMap<FIntPoint,FBalanceCost> LoadedRetries;
	struct FTrialSample
	{
		int64 Id,Parent,Left;
		double At,Until,Cost;
		int64 Rounds;
		FTrialLedger::EReason Why;
		int A,B,FaceA,FaceB;
		int64 Sweeps,Distances,Surface;
	};
	TArray<FTrialSample,TInlineAllocator<12>> Chain,PeakChain;
	int64 LeftSerial=0,ParentTrial=0,LongestChain=0;
	FTrialLedger::EReason Outcome=FTrialLedger::Interrupted;
		double LastSlowReport=0.,WorstTrial=0.;
	struct FQueryMark
	{
		int64 Sweeps,Distances,Surface;
	};
	FQueryMark Queries() const
	{
		FQueryMark M{Geometry.SweepTests,Geometry.DistanceCalls,0};
		// Sample only after joining all narrow workers. Never charge a
		// batch's wall time once per worker or perturb it with atomics.
		if (Geometry.Skins) for (const auto& P:Geometry.Skins->Queries) M.Surface+=P.Value->ExactQueries;
		return M;
	}
	void AccountTrial(double At,double Until,double Began,int64 BeforePasses,const FQueryMark& Before)
	{
		++Ledger.Hits[Outcome];
		const bool Crossing=Outcome==FTrialLedger::Impact || Outcome==FTrialLedger::IndeterminateHit;
		const FCrossing Event=Crossing?LastProbe:FCrossing{};
		const auto End=Queries();
		const FTrialSample Current{Attempts,ParentTrial,LeftSerial,At,Until,
			1000.*(FPlatformTime::Seconds()-Began),Passes-BeforePasses,Outcome,
			Event.A,Event.B,Event.FaceA,Event.FaceB,End.Sweeps-Before.Sweeps,End.Distances-Before.Distances,End.Surface-Before.Surface};
		Ledger.WallMS[Outcome]+=Current.Cost;
		if (Outcome==FTrialLedger::Accepted) { ++Integrated; IntegratedMS+=Current.Cost; }
		if (Measure) { ++ProbeCalls; ProbeMS+=Current.Cost; }
		Ledger.Sweeps[Outcome]+=Current.Sweeps;
		Ledger.Distances[Outcome]+=Current.Distances;
		Ledger.Surface[Outcome]+=Current.Surface;
		if (Crossing && !Chain.IsEmpty())
		{
			const auto& Prior=Chain.Last();
			Ledger.Repeated+=Prior.A==Event.A && Prior.B==Event.B &&
				Prior.FaceA==Event.FaceA && Prior.FaceB==Event.FaceB && !Event.Uncertain;
		}
		if (Chain.Num()<12) Chain.Add(Current); else Chain.Last()=Current;
		if (Attempts-LeftSerial>=LongestChain)
		{
			LongestChain=Attempts-LeftSerial;
			PeakChain=Chain;
		}
		ParentTrial=Attempts;
	}
	double LargestMode=0.;
	int64 ShortSteps=0,ShortUnloaded=0;
	// Audit an estimated impact against the actual next material state.
	// A shortened step is not itself evidence of a new contact.
	FCrossing PendingHit;
	int64 ProbeArrivals=0,ProbePatch=0,ProbeFace=0,ProbeLoad=0,ProbeImpulse=0;
	int64 ShortGrowth=0,ShortGrowthFree=0;
	// Include the involved surfaces on an interrupted solve, including
	// partially built contacts. Never consume a stale row index.
	void ReportActivePairs() const
	{
		struct FWork {int Count=0,Pressed=0,Material=0,Touch=0;double Penetration=0.;};
		TMap<FIntPoint,FWork> Work;
		auto Name=[&](int I)
		{
			const auto& P=Geometry.Proxies[I];
			return Sites[P.Site].Alias+TEXT(".")+Model.Bodies[P.Body].Id+TEXT(".")+P.SurfaceName(*this);
		};
		for (int I=0;I<Geometry.Patches.Num();++I)
		{
			const auto& P=Geometry.Patches[I];
			auto& W=Work.FindOrAdd({P.A,P.B});
			++W.Count;
			W.Material+=P.Area>0. || P.AreaSlope>0.;
			W.Penetration=FMath::Max(-P.Point.Gap,W.Penetration);
			W.Touch+=P.Point.Gap<=FContactGeometry::DistanceEpsilon;
			if (!Contacts.MaterialRows().IsValidIndex(I)) continue;
			const auto& K=Contacts.MaterialRows()[I].State;
			if (P.A!=K.A || P.B!=K.B) continue;
			const int Row=Contacts.WitnessRow(I);
			if (Rows.IsValidIndex(Row) && Rows[Row].Category==FRow::ECategory::Contact && Rows[Row].Impulse>0.) ++W.Pressed;
		}
		Work.ValueSort([](const FWork& A,const FWork& B){return A.Count>B.Count;});
		int N=0;
		for (const auto& T:Work)
		{
			const auto& W=T.Value;
			UE_LOG(LogTemp,Display,TEXT("Physical pair %s / %s: candidates=%d at_surface=%d with_area=%d loaded=%d max_entry_mm=%.7g"),
				*Name(T.Key.X),*Name(T.Key.Y),W.Count,W.Touch,W.Material,W.Pressed,1000.*W.Penetration);
			if (++N>=6) break;
		}
	}
	void ObserveArrival()
	{
		if (PendingHit.A<0) return;
		bool Same=false,Load=false,Impact=false,Face=false;
		for (int I=0;I<Geometry.Patches.Num();++I)
		{
			const auto& C=Geometry.Patches[I];
			if (C.A!=PendingHit.A || C.B!=PendingHit.B) continue;
			Same=true;
			const bool Exact=C.Face==FIntPoint(PendingHit.FaceA,PendingHit.FaceB);
			Face|=Exact;
			if (!Exact) continue;
			const auto& R=Rows[Contacts.WitnessRow(I)];
			Load|=R.Impulse>0.;
			Impact|=R.Impact>0.;
		}
		++ProbeArrivals;
		ProbePatch+=Same;
		ProbeFace+=Face;
		ProbeLoad+=Load;
		ProbeImpulse+=Impact;
	}
	int64 SupportCuts=0,NearCuts=0,SlowCuts=0,LoadedCuts=0,RestingCuts=0;
	int64 Predictors=0;
	double PredictMS=0.;
	struct FCutCount { int Cuts=0,Touching=0,Loaded=0,Slow=0,Retry=0; };
	TMap<FIntPoint,FCutCount> MeshCuts;
	// Bounded rate history. Keep the first crossing of each scale so
	// a numerical failure can be traced back beyond its last sub-step.
	struct FRateEvent
	{
		int Axis;
		double Time,Step,From,To,Effort,Limit,Contact,Lock;
	};
	TArray<FRateEvent> Rates;
	double NextRate=1.;
	void ObserveRate(double At,double H)
	{
		double MaxV=0.;
		int Axis=INDEX_NONE;
		for (int I=0;I<State.V.Num();++I)
			if (FMath::Abs(State.V[I])>MaxV) { MaxV=FMath::Abs(State.V[I]); Axis=I; }
		if (!(MaxV>=NextRate) || !FMath::IsFinite(MaxV)) return;
		auto& E=Rates.Add_GetRef({Axis,At,H,Checkpoint.V[Axis],State.V[Axis],Tau[Axis],0.,0.,0.});
		for (const auto& Row:Rows) for (auto Term:Row.J) if (Term.Column==Axis)
		{
			double& Sum=Row.Category==FRow::ECategory::Limit ? E.Limit :
				Row.Category==FRow::ECategory::Lock || Row.Category==FRow::ECategory::Retained ? E.Lock:E.Contact;
			Sum+=Term.Value*Row.Impulse;
		}
		NextRate=MaxV*2.;
	}
	void Costs(FJsonObject& Report) const
	{
		if (!Reference.Nodes.IsEmpty())
		{
			auto Help=MakeShared<FJsonObject>();
			Help->SetNumberField(TEXT("nodes"),Reference.Nodes.Num());
			Help->SetNumberField(TEXT("low_confidence"),Reference.LowConfidence);
			for (const auto& A:Rigs) if (A->Aid.Owner>=0)
			{
				auto Data=MakeShared<FJsonObject>();
				A->Aid.Report(*Data);
				Help->SetObjectField(A->Part.Clip->Alias,Data);
			}
			Report.SetObjectField(TEXT("assistance"),Help);
		}
		if (Trace.Last.Before)
		{
			TArray<TSharedPtr<FJsonValue>> Crossings;
			for (const auto& E:Rates)
			{
				auto O=MakeShared<FJsonObject>();
				const auto& Axis=Trace.Index.Axes[E.Axis];
				O->SetStringField(TEXT("axis"),Axis.Alias+TEXT(".")+Axis.Name);
				O->SetNumberField(TEXT("at_s"),E.Time);
				O->SetNumberField(TEXT("step_ns"),E.Step*1.e9);
				O->SetNumberField(TEXT("before_si"),E.From);
				O->SetNumberField(TEXT("after_si"),E.To);
				O->SetNumberField(TEXT("drive_si"),E.Step*E.Effort);
				O->SetNumberField(TEXT("stop_si"),E.Limit);
				O->SetNumberField(TEXT("contact_si"),E.Contact);
				O->SetNumberField(TEXT("boundary_si"),E.Lock);
				Crossings.Add(MakeShared<FJsonValueObject>(O));
			}
			Report.SetArrayField(TEXT("rate_growth"),Crossings);
		}
		for (const auto& A:Rigs)
		{
			if (A->Joints.LockEntries.Num())
			{
				TArray<TSharedPtr<FJsonValue>> Entries;
				for (int I=0;I<A->Joints.Links.Num();++I)
				{
					const auto* Start=A->Joints.LockEntries.Find(I);
					if (!Start) continue;
					const auto& Lock=A->Joints.Links[I].Input;
					auto Item=MakeShared<FJsonObject>();
					Item->SetStringField(TEXT("field"),FString::Join(Lock.Source,TEXT(".")));
					Item->SetBoolField(TEXT("keep"),Lock.Keep);
					Item->SetNumberField(TEXT("at_s"),Start->Start);
					Item->SetNumberField(TEXT("dt_s"),Start->Step);
					auto Vector=[&](const TCHAR* Key,FVector V)
					{
						TArray<TSharedPtr<FJsonValue>> Values;
						for (int K=0;K<3;++K) Values.Add(MakeShared<FJsonValueNumber>(V[K]));
						Item->SetArrayField(Key,MoveTemp(Values));
					};
					Vector(TEXT("error_m"),Start->Offset);
					Vector(TEXT("relative_m_s"),Start->Relative);
					Vector(TEXT("correction_m_s"),-Start->Offset/Start->Step-Start->Relative);
					if (Lock.Orientation)
					{
						Vector(TEXT("error_rad"),Start->Angle);
						Vector(TEXT("relative_rad_s"),Start->Spin);
						Vector(TEXT("correction_rad_s"),-Start->Angle/Start->Step-Start->Spin);
					}
					Entries.Add(MakeShared<FJsonValueObject>(Item));
				}
				Report.SetArrayField(TEXT("lock_entry_")+A->Part.Clip->Alias,MoveTemp(Entries));
			}
			if (A->TopId>=0)
			{
				const auto& R=A->Part.Program->Rules[A->TopId];
				auto Hot=MakeShared<FJsonObject>();
				Hot->SetStringField(TEXT("field"),FString::Join(R.SharedSource?*R.SharedSource:R.Source,TEXT(".")));
				Hot->SetNumberField(TEXT("trials"),A->TopCount);
				Hot->SetNumberField(TEXT("fields"),A->EndMisses.Num());
				Report.SetObjectField(TEXT("leading_relinearization_")+A->Part.Clip->Alias,Hot);
			}
			if (A->EntryChanges) Report.SetObjectField(TEXT("initial_joint_adjustments_")+A->Part.Clip->Alias,A->EntryChanges.ToSharedRef());
			if (A->FixedResidual==0.) continue;
			auto Item=MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("coordinate"),A->FixedAxis);
			Item->SetNumberField(TEXT("peak_si"),A->FixedResidual);
			Report.SetObjectField(TEXT("entry_fixed_")+A->Part.Clip->Alias,Item);
		}
		Report.SetNumberField(TEXT("support_predictions"),double(Predictors));
		Report.SetNumberField(TEXT("support_prediction_ms"),PredictMS);
		if (MeshCuts.Num())
		{
			TArray<FIntPoint> Keys;
			MeshCuts.GetKeys(Keys);
			Keys.Sort([&](const FIntPoint& A,const FIntPoint& B){return MeshCuts[A].Cuts>MeshCuts[B].Cuts;});
			TArray<TSharedPtr<FJsonValue>> Items;
			for (const auto& Pair:Keys)
			{
				auto Item=MakeShared<FJsonObject>();
				const auto& Record=MeshCuts[Pair];
				auto Label=[&](int ProxyId)
				{
					const auto& Ref=Geometry.Proxies[ProxyId];
					return Sites[Ref.Site].Alias+TEXT(".")+Model.Bodies[Ref.Body].Id+(Ref.Layer>=0?TEXT(".")+Surfaces[Ref.Layer].Id:FString());
				};
				Item->SetStringField(TEXT("a"),Label(Pair.X));
				Item->SetStringField(TEXT("b"),Label(Pair.Y));
				Item->SetNumberField(TEXT("cuts"),Record.Cuts);
				Item->SetNumberField(TEXT("loaded"),Record.Loaded);
				Item->SetNumberField(TEXT("touching"),Record.Touching);
				Item->SetNumberField(TEXT("slow"),Record.Slow);
				Item->SetNumberField(TEXT("retry"),Record.Retry);
				Items.Add(MakeShared<FJsonValueObject>(Item));
				if (Items.Num()==8) break;
			}
			Report.SetArrayField(TEXT("mesh_cuts"),Items);
		}
		auto Summary=[](const FIntervalCost& W)
		{
			auto V=MakeShared<FJsonObject>();
			V->SetNumberField(TEXT("from_s"),W.At);
			V->SetNumberField(TEXT("through_s"),W.End);
			V->SetNumberField(TEXT("ms"),W.Ms);
			V->SetNumberField(TEXT("solve_ms"),W.Solve);
			V->SetNumberField(TEXT("gather_ms"),W.Gather);
			V->SetNumberField(TEXT("sweep_ms"),W.Sweep);
			V->SetNumberField(TEXT("trials"),double(W.Tried));
			W.Accounting.Describe(*V);
			V->SetNumberField(TEXT("splits"),double(W.Cuts));
			V->SetNumberField(TEXT("support_splits"),double(W.Corrections));
			V->SetNumberField(TEXT("refits"),double(W.Refits));
			return MakeShared<FJsonValueObject>(V);
		};
		TArray<TSharedPtr<FJsonValue>> CostList;
		for (const auto& W:Costliest) CostList.Add(Summary(W));
		Report.SetArrayField(TEXT("costliest_intervals"),CostList);
		CostList.Reset();
		for (const auto& W:Phases) if (W.Tried) CostList.Add(Summary(W));
		if (CostList.Num()>1) Report.SetArrayField(TEXT("interval_costs"),CostList);
		SwitchStats.Write(Report);
		if (!CutsByNode.IsEmpty())
		{
			TArray<FIntVector> Order;
			CutsByNode.GenerateKeyArray(Order);
			Order.StableSort([&](FIntVector A,FIntVector B){return CutsByNode.FindChecked(A)>CutsByNode.FindChecked(B);});
			TArray<TSharedPtr<FJsonValue>> Major;
			for (int I=0;I<FMath::Min(Order.Num(),12);++I)
			{
				const auto& Key=Order[I];
				auto Item=MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("kind"),Key.Z==0?TEXT("sweep"):Key.Z==1?TEXT("region"):TEXT("stop"));
				Item->SetNumberField(TEXT("count"),CutsByNode.FindChecked(Key));
				if (Trace.Index.Nodes.IsValidIndex(Key.X)) Item->SetStringField(TEXT("a"),Trace.Index.Nodes[Key.X]);
				if (Trace.Index.Nodes.IsValidIndex(Key.Y)) Item->SetStringField(TEXT("b"),Trace.Index.Nodes[Key.Y]);
				Major.Add(MakeShared<FJsonValueObject>(Item));
			}
			Report.SetArrayField(TEXT("largest_retry_sources"),Major);
		}
		Report.SetNumberField(TEXT("impact_secants"),double(Secants));
		Report.SetNumberField(TEXT("max_impact_trials"),PeakRetries);
		if (PeakRetries>2)
		{
			Report.SetNumberField(TEXT("impact_trial_at_s"),PeakRetryTime);
			TArray<TSharedPtr<FJsonValue>> Trials;
			for (const auto& P:PeakProbes)
			{
				auto O=MakeShared<FJsonObject>();
				O->SetNumberField(TEXT("step_ns"),P.H*1.e9);
				O->SetNumberField(TEXT("alpha"),P.Fraction);
				O->SetNumberField(TEXT("advance_um"),P.Gap*1.e6);
				O->SetNumberField(TEXT("speed_m_s"),P.V);
				O->SetNumberField(TEXT("trial"),P.Trial);
				O->SetStringField(TEXT("pair"),FString::Printf(TEXT("%d.%d/%d.%d"),P.A,P.Face,P.B,P.Other));
				Trials.Add(MakeShared<FJsonValueObject>(O));
			}
			Report.SetArrayField(TEXT("impact_trials"),Trials);
		}
		Report.SetNumberField(TEXT("sub_microsecond"),double(ShortSteps));
		Report.SetNumberField(TEXT("sub_microsecond_unloaded"),double(ShortUnloaded));
		Report.SetNumberField(TEXT("reused_contact_starts"),double(ReusedStart));
		Report.SetNumberField(TEXT("support_cuts"),double(SupportCuts));
		Report.SetNumberField(TEXT("completed_impact_probes"),double(ProbeArrivals));
		Report.SetNumberField(TEXT("next_touch_pair"),double(ProbePatch));
		Report.SetNumberField(TEXT("next_touch_feature"),double(ProbeFace));
		Report.SetNumberField(TEXT("next_touch_pressure"),double(ProbeLoad));
		Report.SetNumberField(TEXT("next_touch_restitution"),double(ProbeImpulse));
		Report.SetNumberField(TEXT("growth_intervals"),double(ShortGrowth));
		Report.SetNumberField(TEXT("uninterrupted_growth"),double(ShortGrowthFree));
		Report.SetNumberField(TEXT("support_cut_near"),double(NearCuts));
		Report.SetNumberField(TEXT("support_cut_loaded"),double(LoadedCuts));
		Report.SetNumberField(TEXT("support_cut_slow"),double(SlowCuts));
		Report.SetNumberField(TEXT("support_cut_resting"),double(RestingCuts));
		Report.SetNumberField(TEXT("nonlinear_passes"),double(Refinements));
		Report.SetNumberField(TEXT("nonlinear_splits"),double(Substeps));
		Report.SetNumberField(TEXT("coupled_projection_retries"),double(Step.Unresolved));
		Report.SetNumberField(TEXT("final_stop_passes"),double(Step.StopIterations));
		Report.SetNumberField(TEXT("final_stop_ms"),Step.EndStopSeconds*1.e3);
		Report.SetNumberField(TEXT("final_stop_correction_ms"),Step.StopCorrectionSeconds*1.e3);
		Report.SetNumberField(TEXT("final_stop_shear_ms"),Step.StopShearSeconds*1.e3);
		Report.SetNumberField(TEXT("normal_sweep_ms"),Step.SweepSeconds*1.e3);
		Report.SetNumberField(TEXT("final_stop_sweep_ms"),Step.StopProjectSeconds*1.e3);
		Report.SetNumberField(TEXT("final_stop_friction_ms"),Step.StopFrictionSeconds*1.e3);
		Report.SetNumberField(TEXT("final_stop_slides"),double(Step.StopSlides));
		Report.SetNumberField(TEXT("normal_block_rows"),double(Step.NormalSize));
		Report.SetNumberField(TEXT("normal_block_rank"),double(Step.NormalRank));
		TArray<TSharedPtr<FJsonValue>> Convergence;
		int Pass=1;
		for (const auto& C:Step.Progress)
		{
			if (!C.Samples) break;
			auto P=MakeShared<FJsonObject>();
			P->SetNumberField(TEXT("pass"),Pass);
			P->SetNumberField(TEXT("visits"),double(C.Samples));
			P->SetNumberField(TEXT("rebound"),double(C.Slower));
			P->SetNumberField(TEXT("stalled"),double(C.Plateau));
			P->SetNumberField(TEXT("near"),double(C.Near));
			P->SetNumberField(TEXT("mean_residual"),C.Velocity/C.Samples);
			P->SetNumberField(TEXT("sweep_ms"),C.Duration*1000.);
			Convergence.Add(MakeShared<FJsonValueObject>(P));
			Pass*=2;
		}
		Report.SetArrayField(TEXT("projection_progress"),MoveTemp(Convergence));
		Report.SetNumberField(TEXT("project_trials"),double(Step.Calls));
		Report.SetNumberField(TEXT("envelope_projections"),double(Step.EnvelopeUpdates));
		Report.SetNumberField(TEXT("envelope_corners"),double(Step.EnvelopeCorners));
		Report.SetNumberField(TEXT("region_projections"),double(Step.RegionUpdates));
		Report.SetNumberField(TEXT("condensed_trials"),double(Step.ReducedTrials));
		Report.SetNumberField(TEXT("condensed_steps"),double(Step.ReducedSteps));
		TArray<TSharedPtr<FJsonValue>> Pressure;
		const TCHAR* const Method[]={TEXT("entry"),TEXT("sweep"),TEXT("normal"),TEXT("condensed"),TEXT("coupled")};
		for (int I=0;I<FStep::NumStages;++I)
		{
			const auto& P=Step.PressureChanges[I];
			if (P.Increase<=0.) continue;
			auto V=MakeShared<FJsonObject>();
			V->SetStringField(TEXT("method"),Method[I]);
			V->SetNumberField(TEXT("at_s"),P.Time);
			V->SetNumberField(TEXT("step_s"),P.Step);
			V->SetNumberField(TEXT("row"),P.Row);
			V->SetNumberField(TEXT("previous_ns"),P.Previous);
			V->SetNumberField(TEXT("next_ns"),P.Next);
			V->SetNumberField(TEXT("mobility_per_kg"),P.Mobility);
			V->SetNumberField(TEXT("required_m_s"),P.Target);
			Pressure.Add(MakeShared<FJsonValueObject>(V));
		}
		if (!Pressure.IsEmpty()) Report.SetArrayField(TEXT("pressure_changes"),MoveTemp(Pressure));
		Report.SetNumberField(TEXT("block_trials"),double(Step.BlockCalls));
		Report.SetNumberField(TEXT("block_peak"),Step.PeakBlock);
		Report.SetNumberField(TEXT("block_drops"),double(Step.BlockDrops));
		Report.SetNumberField(TEXT("block_null_retries"),double(Step.NullTrials));
		Report.SetNumberField(TEXT("block_peak_normal_ns"),Step.PeakAppliedNormal);
		Report.SetNumberField(TEXT("block_peak_normal_delta_ns"),Step.PeakNewContact);
		Report.SetNumberField(TEXT("block_overflow"),double(Step.BlockOverflow));
		Report.SetNumberField(TEXT("material_blocks"),double(Step.PressureBlocks));
		Report.SetNumberField(TEXT("material_block_updates"),double(Step.PressureAccepted));
		Report.SetNumberField(TEXT("material_fronts"),double(Step.PressureFronts));
		Report.SetNumberField(TEXT("material_front_updates"),double(Step.PressureFrontUpdates));
		Report.SetNumberField(TEXT("block_residual_tiny"),double(Step.UnresolvedTiny));
		Report.SetNumberField(TEXT("block_residual_contact"),double(Step.ContactHigh));
		Report.SetNumberField(TEXT("block_residual_limit"),double(Step.LimitHigh));
		Report.SetNumberField(TEXT("block_residual_lock"),double(Step.LockHigh));
		Report.SetNumberField(TEXT("block_residual_shear"),double(Step.FrictionHigh));
		Report.SetNumberField(TEXT("block_before_stops_limit"),Step.MaxLimitAtPass);
		Report.SetNumberField(TEXT("block_before_stops_contact"),Step.MaxSupportAtPass);
		Report.SetNumberField(TEXT("region_linear_fallbacks"),double(Step.RegionFallbacks));
		Report.SetNumberField(TEXT("impact_steps"),ImpactSteps);
		Report.SetNumberField(TEXT("split_ms"),CutMS);
		Report.SetNumberField(TEXT("split_projection_ms"),CutSolveMS);
		Report.SetNumberField(TEXT("split_sweep_ms"),CutSweepMS);
		Report.SetNumberField(TEXT("split_gather_ms"),CutGatherMS);
		Report.SetNumberField(TEXT("split_trials"),double(CutTrials));
		Report.SetNumberField(TEXT("feedback_splits"),StabilityCuts);
		Report.SetNumberField(TEXT("mode_bound"),LargestMode);
		Report.SetNumberField(TEXT("steps_attempted"),double(Attempts));
		Ledger.Describe(Report);
		// Disjoint partitions are reported separately. An arrival replay can
		// contain an accepted step, a discarded step and a contact retry.
		double TrialTotal=0.;
		for (const double Value:Ledger.WallMS) TrialTotal+=Value;
		auto Work=MakeShared<FJsonObject>();
		Work->SetNumberField(TEXT("trial_total_ms"),TrialTotal);
		Work->SetNumberField(TEXT("retained_trials"),double(Integrated));
		Work->SetNumberField(TEXT("retained_ms"),IntegratedMS);
		Work->SetNumberField(TEXT("discarded_integrations"),double(Ledger.Hits[FTrialLedger::Accepted]-Integrated));
		Work->SetNumberField(TEXT("discarded_ms"),FMath::Max(0.,Ledger.WallMS[FTrialLedger::Accepted]-IntegratedMS));
		Work->SetNumberField(TEXT("retry_ms"),FMath::Max(0.,TrialTotal-Ledger.WallMS[FTrialLedger::Accepted]));
		Work->SetNumberField(TEXT("within_window_trials"),double(ProbeCalls));
		Work->SetNumberField(TEXT("within_window_ms"),ProbeMS);
		Work->SetNumberField(TEXT("window_inclusive_ms"),FitMS);
		Work->SetNumberField(TEXT("reference_ms"),ReferenceMS);
		Work->SetNumberField(TEXT("control_in_trials_ms"),AssistMS);
		Work->SetNumberField(TEXT("emit_ms"),EmitMS);
		Report.SetObjectField(TEXT("work"),Work);
		Report.SetNumberField(TEXT("smooth_estimates"),Estimates);
		Report.SetNumberField(TEXT("interrupted_estimates"),InterruptedEstimates);
		Report.SetNumberField(TEXT("max_local_error_ratio"),PeakEta);
		Report.SetNumberField(TEXT("integrated_contact_checks"),double(WrenchChecks));
		Report.SetNumberField(TEXT("max_local_impulse_ratio"),PeakImpulseRatio);
		Report.SetNumberField(TEXT("max_local_work_ratio"),PeakWorkRatio);
		Report.SetNumberField(TEXT("last_local_error_ratio"),LastEta);
		Report.SetNumberField(TEXT("suggested_step_s"),ErrorCap>0.?ErrorCap:MaxStep);
		Report.SetNumberField(TEXT("calibration_rewinds"),Rewinds);
		Report.SetNumberField(TEXT("material_reference_step_s"),LegacyStep);
		Report.SetNumberField(TEXT("integration_ceiling_s"),MaxStep);
		Report.SetNumberField(TEXT("physical_tiles"),FMath::Max(0,Schedule.Steps.Num()-1));
		Report.SetNumberField(TEXT("interior_requests"),Schedule.Interior);
		Report.SetNumberField(TEXT("spatial_factorizations"),double(Step.SpatialFactors));
		Report.SetNumberField(TEXT("response_axis_slots"),Model.Slots);
		Report.SetNumberField(TEXT("model_axes"),Model.Axes.Num());
		TArray<TSharedPtr<FJsonValue>> TrialSample;
		for (const auto& E:PeakChain)
		{
			auto Item=MakeShared<FJsonObject>();
			Item->SetNumberField(TEXT("id"),double(E.Id));
			Item->SetNumberField(TEXT("parent"),double(E.Parent));
			Item->SetNumberField(TEXT("left"),double(E.Left));
			Item->SetNumberField(TEXT("from_s"),E.At);
			Item->SetNumberField(TEXT("to_s"),E.Until);
			Item->SetNumberField(TEXT("ms"),E.Cost);
			Item->SetNumberField(TEXT("iterations"),double(E.Rounds));
			Item->SetNumberField(TEXT("sweeps"),double(E.Sweeps));
			Item->SetNumberField(TEXT("distance"),double(E.Distances));
			Item->SetNumberField(TEXT("exact_surface"),double(E.Surface));
			Item->SetStringField(TEXT("outcome"),FTrialLedger::Name(E.Why));
			if (E.A>=0) Item->SetStringField(TEXT("feature"),FString::Printf(TEXT("%d.%d/%d.%d"),E.A,E.FaceA,E.B,E.FaceB));
			TrialSample.Add(MakeShared<FJsonValueObject>(Item));
		}
		if (!TrialSample.IsEmpty()) Report.SetArrayField(TEXT("longest_trial_chain"),TrialSample);
		Report.SetNumberField(TEXT("projection_passes"),double(Passes));
		Report.SetNumberField(TEXT("inertia_assemblies"),double(Step.Assembled));
		Report.SetNumberField(TEXT("left_inertia_reuses"),double(Step.ReusedInertia));
		Report.SetNumberField(TEXT("factored_blocks"),double(Step.FactorBlocks));
		Report.SetNumberField(TEXT("plateau_switches"),double(Step.StallCorrections));
		Report.SetNumberField(TEXT("contact_product_reuses"),double(Step.ProductReuses));
		Report.SetNumberField(TEXT("contact_panel_reuses"),double(Step.ReusedPanels));
		Report.SetNumberField(TEXT("motor_solves"),double(Servo.Stats.Calls));
		Report.SetNumberField(TEXT("motor_subproblems"),double(Servo.Stats.SubProblems));
		Report.SetNumberField(TEXT("motor_iterations"),double(Servo.Stats.Iterations));
		Report.SetNumberField(TEXT("motor_approximate"),double(Servo.Stats.Approximate));
		Report.SetNumberField(TEXT("motor_response_columns"),double(Servo.ResponseCalls));
		Report.SetNumberField(TEXT("motor_guard_ms"),Servo.GuardSeconds*1.e3);
		Report.SetNumberField(TEXT("motor_guard_reuses"),double(Servo.ReusedGuards));
		Report.SetNumberField(TEXT("motor_qr_reuses"),double(Servo.Stats.FactorReuses));
		Report.SetNumberField(TEXT("motor_projected_factors"),double(Servo.Stats.ReducedBuilds));
		Report.SetNumberField(TEXT("motor_complement_max"),Servo.MaxComplement);
		Report.SetNumberField(TEXT("motor_complement_large"),double(Servo.ComplementWide));
		Report.SetNumberField(TEXT("motor_complement_fallbacks"),double(Servo.ComplementFallbacks));
		Report.SetNumberField(TEXT("motor_projected_solves"),double(Servo.Stats.ReducedSolved));
		Report.SetNumberField(TEXT("motor_reduced_boxes"),double(Servo.Stats.BoxSolutions));
		Report.SetNumberField(TEXT("motor_reduced_steps"),double(Servo.Stats.BoxSteps));
		Report.SetNumberField(TEXT("motor_warm_starts"),double(Servo.Stats.WarmStarts));
		Report.SetNumberField(TEXT("local_impulse_transfers"),double(LinearTransfers));
		Report.SetNumberField(TEXT("local_impulse_invalidations"),double(MissedTransfers));
		if (InterfaceCost.Builds)
		{
			Report.SetNumberField(TEXT("interface_builds"),double(InterfaceCost.Builds));
			Report.SetNumberField(TEXT("interface_rows"),double(InterfaceCost.Rows));
			Report.SetNumberField(TEXT("interface_products"),double(InterfaceCost.Products));
			Report.SetNumberField(TEXT("interface_backsolves"),double(InterfaceCost.BackSolves));
			Report.SetNumberField(TEXT("interface_accepted"),double(InterfaceCost.Used));
			Report.SetNumberField(TEXT("interface_rejected"),double(InterfaceCost.Rejected));
			Report.SetNumberField(TEXT("interface_setup_ms"),1.e3*InterfaceCost.SetupTime);
			Report.SetNumberField(TEXT("interface_solve_ms"),1.e3*InterfaceCost.SolveTime);
			Report.SetNumberField(TEXT("interface_return_ms"),1.e3*InterfaceCost.ReturnTime);
		}
		Report.SetNumberField(TEXT("motor_primary_ms"),Servo.PrimarySeconds*1.e3);
		Report.SetNumberField(TEXT("motor_secondary_ms"),Servo.SecondarySeconds*1.e3);
		Report.SetNumberField(TEXT("motor_primary_size"),Servo.MaxPrimary);
		Report.SetNumberField(TEXT("motor_secondary_size"),Servo.MaxSecondary);
		Report.SetNumberField(TEXT("rank_deficient_motor_sets"),double(Servo.Stats.RankLosses));
		Report.SetNumberField(TEXT("protected_directions"),double(Servo.Protected));
		Report.SetNumberField(TEXT("posture_full_rank"),double(Servo.Stats.FullRank));
		Report.SetNumberField(TEXT("controller_updates"),double(Servo.Corrections));
		Report.SetNumberField(TEXT("coupled_predictions"),double(Servo.JointPredictions));
		Report.SetNumberField(TEXT("coupled_products"),double(Servo.JointColumns));
		Report.SetNumberField(TEXT("controller_change"),Servo.MaxDrift);
		Report.SetNumberField(TEXT("controller_final_residual"),Servo.MaxCorrection);
		Report.SetNumberField(TEXT("response_motion_converged"),double(SettledResponses));

		Report.SetNumberField(TEXT("effort_probes"),double(Step.ResponseProbes));
		Report.SetNumberField(TEXT("effort_probe_passes"),double(Step.ResponsePasses));
		Report.SetNumberField(TEXT("controller_kkt"),Servo.Stats.Kkt);
		Report.SetNumberField(TEXT("posture_leak"),Servo.Stats.Leak);
		Report.SetNumberField(TEXT("drive_power_error_w"),Servo.MaxPowerError);
		Report.SetNumberField(TEXT("unscaled_posture_terms"),double(Servo.MissingScale));
		Report.SetNumberField(TEXT("reused_factor_blocks"),double(Step.KeptBlocks));
		Report.SetNumberField(TEXT("back_substitutions"),double(Step.BackSubstitutions));
		Report.SetNumberField(TEXT("left_mass_bytes"),double(Step.LeftMass.GetAllocatedSize()));
		Report.SetNumberField(TEXT("projection_row_visits"),double(Step.Selected));
		Report.SetNumberField(TEXT("projection_pending_saved"),double(Step.Considered-Step.Selected));
		Report.SetNumberField(TEXT("max_projection_rows"),Step.PeakRows);
		Report.SetNumberField(TEXT("coupled_friction_steps"),double(Step.CoupledSteps));
		Report.SetNumberField(TEXT("normal_correction_ms"),1000.*Step.CorrectionSeconds);
		Report.SetNumberField(TEXT("friction_ms"),1000.*Step.FrictionSeconds);
		Report.SetNumberField(TEXT("indeterminate_sweeps"),double(Indeterminate));
		Report.SetNumberField(TEXT("gather_ms"),GatherMS);
		Report.SetNumberField(TEXT("sweep_ms"),SweepMS);
		Report.SetNumberField(TEXT("projection_ms"),AdvanceMS);
		Report.SetNumberField(TEXT("tangent_trials"),double(Step.Tried));
		Report.SetNumberField(TEXT("tangent_updates"),double(Step.Polished));
		Report.SetNumberField(TEXT("bound_ms"),BoundaryMS);
		Report.SetNumberField(TEXT("longest_attempt_ms"),WorstTrial);
		Report.SetNumberField(TEXT("trial_ms"),TrialMS);
		double SampleMS=0.,Used=0.,Direct=0.;
		for (const auto& A:Rigs)
		{
			SampleMS+=A->Tile.BatchMS;
			Used+=A->Tile.Used;
			Direct+=A->Tile.Direct;
		}
		Report.SetNumberField(TEXT("curve_batch_ms"),SampleMS);
		Report.SetNumberField(TEXT("curve_reads"),Used);
		Report.SetNumberField(TEXT("direct_reads"),Direct);
		Report.SetNumberField(TEXT("prepare_ms"),SetupMS);
		if (Verify)
		{
			Report.SetNumberField(TEXT("replay_max_impulse_difference"),PeakPlaybackImpulse);
			if (FirstReplayAt>=0.)
			{
				Report.SetNumberField(TEXT("first_replay_difference_s"),FirstReplayAt);
				Report.SetNumberField(TEXT("first_replay_difference"),FirstReplayDelta);
				Report.SetNumberField(TEXT("first_replay_axis"),FirstReplayAxis);
				Report.SetNumberField(TEXT("first_replay_row"),FirstReplayRow);
			}
		}
	}
	FCoupledControl Servo;
	TArray<FDrive*> Machines;
	bool Verify=false;
	FState PlaybackState,Checkpoint;
	TArray<FRow> Tangent;
	FStep PlaybackStep;
	TArray<FRow> PlaybackRows;
	TArray<int32> ReplayAwake;
	double FirstReplayAt=-1.,FirstReplayDelta=0.,PeakPlaybackImpulse=0.;
	int32 FirstReplayAxis=INDEX_NONE,FirstReplayRow=INDEX_NONE;

	Diagnostics::FPhysicalTrace Trace;
	using FReading=Diagnostics::FPhysicalReading;
	TSharedPtr<const FReading> Observation,Peak;
	double PeakLoad=0.;
	FRational StepLeft,StepRight;
	double LastStep=0.;
	int TraceStride=1;
	bool ValidRequest=false;
	void InitTrace()
	{
		Trace.DisplayHz=Snap.Clock.Display.AsDecimal();
		auto& Names=Trace.Index;
		auto Layout=MakeShared<TArray<FString>>();
		Names.Axes.SetNum(Model.Axes.Num());
		Names.Nodes.SetNum(Model.Links.Num());
		for (const auto& Site:Sites) Names.Nodes[Site.Base]=Site.Alias;
		for (const auto& Site:Sites)
			for (int J:Model.Links[Site.Base].Axes)
			{
				const auto& Axis=Model.Axes[J];
				Names.Axes[J]={Site.Alias,FString::Printf(TEXT("base.%s_%c"),Axis.Slide?TEXT("slide"):TEXT("rotation"),
					TCHAR('x'+Axis.Dimension)),Axis.Slide,{},{}};
			}
		for (auto& A:Rigs)
		{
			const auto& Alias=A->Part.Clip->Alias;
			const auto& Bones=A->Part.Program->Skeleton.Bones;
			for (int I=0;I<Bones.Num();++I) Names.Nodes[A->Begin+I]=Alias+TEXT(".")+Bones[I].Frame.Name.ToString();
			if (!A->Part.Producer.IsEmpty()) Trace.Producer=A->Part.Producer;
			Trace.Reports.Add(Alias,MakeShared<FJsonObject>());
			if (A->Part.Source) Trace.Intent.Add(Alias,MakeShared<FJsonObject>(*A->Part.Source));
			for (int I=0; I<A->Dofs.Num(); ++I)
			{
				const auto& D=A->Def.Coordinates[I];
				Names.Axes[A->Dofs[I]]={Alias,D.Id,D.IsLinear(),A->Part.Program->Skeleton.Bones[D.Bone].Frame.Name.ToString(),{}};
			}
			for (const auto& M:A->Drive.Motors)
			{
				auto& Motor=Names.Motors.Add_GetRef({Alias,M.Id,M.Profile.Linear,{},{}});
				for (const auto& G:M.Gears) Motor.Transmission.Add(G.Coordinate);
			}
			A->TargetOffset=Names.Goals.Num();
			for (const auto* T:A->Part.Tracks)
			{
				const FString Id=FString::FromInt(Alias.Len())+TEXT(":")+Alias+(*A->ActionNames)[Names.Goals.Num()-A->TargetOffset];
				Names.GoalSlots.Add(Id,Layout->Add(Id));
				auto& G=Names.Goals.AddDefaulted_GetRef();
				const auto& Goal=T->Goal;
				G.Alias=Alias;
				G.Path=Goal.Source;
				G.Angular=Goal.Channel==Solve::EGoalChannel::Orientation;
				G.Axes=Goal.Axes;
				G.Bone=A->Part.Program->Skeleton.Bones[Goal.Bone].Frame.Name.ToString();
				G.Unit=G.Angular?TEXT("quat_xyzw"):Input::Relation::Unitless(Goal.Spec.Mode)?TEXT("unitless"):TEXT("m");
				if (const auto& Spec=Goal.Spec.Physical)
				{
					G.Member=Spec->Member;
					if (G.Path.Num()>3) G.Path[3]=Spec->Name;
					if (Spec->Kind!=EPhysicalKind::Transform && G.Path.Num()>4) G.Path[4]=TEXT("relation");
					if (G.Path.Num()>6 && !G.Member.IsEmpty() && A->Part.Source)
					{
						const FJsonObject* Node=A->Part.Source;
						for (const auto& K:{FString(TEXT("targets")),Spec->Name,FString(TEXT("overrides")),G.Member,FString(TEXT("active"))})
						{
							const TSharedPtr<FJsonObject>* Found=nullptr;
							if (!Node->TryGetObjectField(K,Found)) {Node=nullptr;break;}
							Node=Found->Get();
						}
						if (Node && Node->HasField(G.Path[6]))
						{
							G.Path[4]=TEXT("overrides");
							G.Path.Insert(G.Member,5);
						}
					}
					switch (Spec->Kind)
					{
					case EPhysicalKind::LocalAxis: G.Unit=Spec->Linear?TEXT("m"):TEXT("rad");break;
					case EPhysicalKind::RelativeVelocity: G.Unit=TEXT("m/s");break;
					case EPhysicalKind::RelativeSpin: G.Unit=TEXT("rad/s");break;
					case EPhysicalKind::Aim: G.Aim=true;break;
					case EPhysicalKind::MotorFraction: G.Unit=TEXT("fraction");break;
					case EPhysicalKind::Force: G.Unit=TEXT("N");break;
					case EPhysicalKind::Torque: G.Unit=TEXT("N m");break;
					default: break;
					}
				}
			}
		}
		Names.GoalLayout=Layout;
		for (const auto& P:Geometry.Proxies)
		{
			const auto& Body=Model.Bodies[P.Body];
			Names.Shapes.Add(Sites[P.Site].Alias+TEXT(".")+Body.Id+TEXT(".")+P.SurfaceName(*this));
		}
		const int64 Estimate=sizeof(FReading)+int64(Model.Axes.Num())*(sizeof(Diagnostics::FAxisResponse)+sizeof(double)*2)
			+int64(Names.Motors.Num())*sizeof(Diagnostics::FMotorResponse)+int64(Names.Goals.Num())*sizeof(Diagnostics::FGoalResponse);
		TraceStride=FMath::Max<int64>(1,FMath::DivideAndRoundUp<int64>(Estimate*Clock.Num(),24ll*1024*1024));
	}
	TSharedPtr<FReading> ReadStep(const FState& From,double Time,bool WithResponse,bool WithContacts,bool Previous=false)
	{
		auto R=MakeShared<FReading>();
		R->Time=Time;
		R->GoalLayout=Trace.Index.GoalLayout;
		R->State=From;
		if (!Reference.Nodes.IsEmpty())
		{
			R->Assistance=MakeShared<FJsonObject>();
			for (const auto& A:Rigs) if (A->Aid.Owner>=0)
			{
				auto Data=MakeShared<FJsonObject>();
				A->Aid.Record(*Data,Model,Step,From,Reference,Time,A->Drive,Trace.Index.Nodes);
				R->Assistance->SetObjectField(A->Part.Clip->Alias,Data);
			}
		}
		if (WithResponse)
		{
			R->Step=LastStep;
			R->Residual=Step.Residual;
			R->Axes.SetNum(Model.Axes.Num());
			for (const auto& A:Rigs)
			{
				const auto& D=A->Drive;
				for (int I=0;I<A->Dofs.Num();++I)
				{
					const int J=A->Dofs[I];
					auto& V=R->Axes[J];
					V.Requested=D.Request[J];
					V.Output=D.Output[J];
					if (A->Holds.IsValidIndex(I))
					{
						const auto& Hold=A->Holds[I];
						V.Hold=Hold.Last;
						V.Stiffness=Hold.Response;
						V.HasHold=D.HoldGains(J)!=nullptr;
						if (Hold.AutoHold)
						{
							const auto& Gains=D.Trial.Num()?D.Trial:D.Accepted;
							if (const auto* G=Gains.FindByPredicate([&](const auto& X){return X.Track==-2-J;}))
								V.Hold=Hold.Assist+Hold.Response*(G->P[0].X*Hold.Offset+G->V[0].X*(Hold.TargetSpeed-Checkpoint.V[J]));
						}
					}
				}
				for (int I=0; I<D.Motors.Num(); ++I)
					R->Motors.Add({D.RequestedMotor[I],D.Actual[I],D.Low[I],D.High[I]});
				const int Base=R->Goals.Num();
				R->Goals.Append(A->Observed);
				for (int G=Base;G<R->Goals.Num();++G)
				{
					auto& V=R->Goals[G];
				const auto& Gains=D.Trial.Num()?D.Trial:D.Accepted;
				if (const auto* SampledGain=Gains.FindByPredicate([&](const auto& X){return X.Track+A->TargetOffset==V.Index;}))
					V.Gain.Emplace(Diagnostics::FGoalResponse::FGain{SampledGain->Time,SampledGain->Beta,SampledGain->FreeMass,SampledGain->LoadedMass,
						SampledGain->Capacity,SampledGain->FreeCompliance,SampledGain->Rank,SampledGain->Blocked,SampledGain->Support});
					V.Start+=R->Sensitivity.Num();
					if (WithContacts && Step.World.IsValidIndex(V.Node) && Step.World.IsValidIndex(V.Reference))
					{
						// Same accepted right state as the reported contact positions.
						V.Relative=Step.World[V.Node].InverseTransformPositionNoScale(Step.World[V.Reference].GetTranslation());
						V.HasRelative=true;
					FTouchPoint Hit;
					V.NearestTriangle=Geometry.SkinGap(*this,V.Node,V.Reference,Hit);
					if (V.NearestTriangle>=0)
					{
						V.SurfaceGap=Hit.Gap;
						V.SkinPoint=Hit.B;
						V.RigidPoint=Hit.A;
					}
					}
				}
				R->Sensitivity.Append(A->Sensitivity);
			}
			for (const auto& Row:Rows) for (const auto& Term:Row.J)
			{
				auto& V=R->Axes[Term.Column];
				const double Impulse=Row.Impulse*Term.Value;
				if (Row.Category==FRow::ECategory::Limit) V.Stop+=Impulse;
				else if (Row.Category==FRow::ECategory::Lock || Row.Category==FRow::ECategory::Retained) V.Lock+=Impulse;
				else V.Contact+=Impulse;
			}
			R->Decompose(Step,Model,Checkpoint,Tau);
		}
		if (WithContacts) for (const auto& Load:Contacts.History)
		{
			auto Position=[&](int Side)
			{
				const auto& P=Geometry.Proxies[Side?Load.B:Load.A];
				if (Previous) return P.Skin>=0 ? Load.Skin[Side].Position(Geometry.MaterialStart) :
					Geometry.Start[Side?Load.B:Load.A].TransformPosition(Side?Load.LocalB:Load.LocalA);
				return P.Skin>=0 ? Load.Skin[Side].Position(Step.World) :
					Step.World[P.Node].TransformPosition(Side?Load.LocalB:Load.LocalA);
			};
			auto& V=R->Contacts.Add_GetRef({Load.A,Load.B,Position(0),Position(1),Load.N,Load.Shear,Load.Relative,Load.Impulse,Load.Travel,Load.EntryGap,Load.Separation,Load.MuStatic,Load.Mu,Load.Kinetic});
			V.Patch=Load.Serial;
			V.Incident=Load.IncidentGeneration;
			V.Dt=Load.Dt;
			V.Age=Load.Age;
			V.Impact=Load.Impact;
			V.Area=Load.Area;V.Elastic=Load.Elastic;V.Stop=Load.Stop;V.Depth=Load.Depth;V.Stored=Load.Stored;
			auto Left=[&](int I)
			{
				const int Id=I?Load.B:Load.A;
				return Geometry.Proxies[Id].Skin>=0?Load.Skin[I].Position(Geometry.MaterialStart):
					Geometry.Start[Id].TransformPosition(I?Load.LocalB:Load.LocalA);
			};
			const FVector InterfacePoint=Load.Interface;
			for (int I=0;I<2;++I)
			{
				const auto& Proxy=Geometry.Proxies[I?Load.B:Load.A];
				auto& Material=V.Material[I];
				Material.Face=I?Load.Feature.Y:Load.Feature.X;
				const FVector Offset=InterfacePoint-Left(I);
				// The row is applied at its left material point. A failed trial
				// may show an earlier load: do not invent its point of application.
				auto Record=[&](int Node,double Weight,const FVector& Local)
				{
					const FVector Arm=Previous?FVector::ZeroVector:Geometry.MaterialStart[Node].TransformVector(Local)+Offset;
					Material.Nodes.Add({Node,Weight,Local,Arm});
				};
				if (Proxy.Skin<0) Record(Proxy.Node,1.,I?Load.LocalB:Load.LocalA);
				else
				{
					Material.Triangle=Load.Skin[I].Triangle;
					Material.Bary=Load.Skin[I].Bary;
					for (const auto& B:Load.Skin[I].Bones) Record(B.Node,B.Weight,B.Local);
				}
				for (const auto& Rig:Rigs) if (Rig->Owner==Proxy.Site)
				{
					const auto& Body=Model.Bodies[Proxy.Body];
					for (const auto& Entry:Rig->Def.Regions)
					{
						const auto& Region=Entry.Value;
						if (Region.Body!=Body.Id || Region.Mesh!=(Proxy.Skin>=0)) continue;
						if (Region.Mesh)
						{
							if (!Region.Surface || !Region.Surface->Pieces.ContainsByPredicate([&](const FRegionSurface::FPatch& Patch)
							{
								if (Patch.SurfaceFace!=Material.Triangle) return false;
								const FVector Bary=FMath::ComputeBaryCentric2D(Material.Bary,Patch.Bary[0],Patch.Bary[1],Patch.Bary[2]);
								return !Bary.ContainsNaN() && Bary.GetMin()>=-1.e-8;
							})) continue;
						}
						else
						{
							if (!Body.Shapes.IsValidIndex(Proxy.Id) || Region.Shape!=Body.Shapes[Proxy.Id].Id) continue;
							const FVector P=(I?Load.LocalB:Load.LocalA)*100.;
							if (Region.Planes.ContainsByPredicate([&](const FPlane& Plane){return Plane.PlaneDot(P)>1.e-9;})) continue;
						}
						Material.Regions.Add(Entry.Key);
					}
				}
			}
			const int32 X=Geometry.Proxies[Load.A].Skin,Y=Geometry.Proxies[Load.B].Skin;
			if (X>=0 && Y>=0) V.Fold=Geometry.Skins->Patches[X].InspectFold(
				Geometry.Skins->Patches[Y],Load.Skin[0],Load.Skin[1]);
			if (Previous) { V.IncomingDt=V.Dt;V.Dt=0.; }
		}
		return R;
	}
	void Trial(Diagnostics::FPhysicalTrace::FTrial& T,const TCHAR* Why,double Miss,bool Candidate)
	{
		if (T.Before || T.After) return;
		T.Stage=Why;
		T.Error=Miss;
		T.Before=ReadStep(Checkpoint,StepLeft.AsDouble(),false,true,true);
		if (Candidate) T.After=ReadStep(State,StepRight.AsDouble(),ValidRequest,false);
	}
	void SampleEdge(int Edge)
	{
		Observation.Reset();
		if (Edge%TraceStride==0 || Edge==Clock.Num()-1)
			{
			auto Stored=ReadStep(State,Clock[Edge].AsDouble(),Edge>0,true);
			Stored->Peak=Peak;
			Observation=MoveTemp(Stored);
		}
	}

	FMotionReference Reference;
	bool Setup(TArray<FParticipant>& Parts,const FSceneSources& Sources,bool Guide=false)
	{
		Parts.Sort([](const FParticipant& A,const FParticipant& B){return A.Clip->Alias<B.Clip->Alias;});
		Gravity.Z=Parts[0].Gravity;
		TSet<FRational> Instants;
		for (const auto& P:Parts)
		{
			if (P.Times.IsEmpty()) return Bad(P.Clip->Alias,TEXT("participants"),TEXT("Empty physical clock."));
			for (FRational T:P.Times) Instants.Add(T);
			for (FRational T:P.Edges) if (T>=P.Times[0] && T<=P.Times.Last()) Instants.Add(T);
			auto& Rig=Rigs.Add_GetRef(MakeUnique<FAssembly>(*this,P));
			if (!Rig->Build()) return false;
		}
		Clock=Instants.Array();
		Clock.Sort();
		for (const auto& Rig:Rigs)
			for (const auto& Entry:Rig->Def.Layers)
				if (!Surfaces.AddDefaulted_GetRef().Bind(*this,Rig->Owner,Rig->Begin,Rig->Def,Entry)) return false;
		if (!Finish(Sources) || !External.Bind(*this)) return false;
		for (auto& A:Rigs)
		{
			if (!A->Initialize()) return false;
			A->BindCarrier();
			auto& Clip=*A->Part.Clip;
			Clip.SolvedSamples=A->Part.Times.Num();
			Clip.NativeStart=A->Part.Times[0];
			Clip.MaxVariables=Model.Axes.Num();
			Clip.WindowFrames=Clip.SolvedSamples;
		}
		if (Settings)
		{
			if (Settings->HasField(TEXT("verify_replay")) && !Settings->TryGetBoolField(TEXT("verify_replay"),Verify))
				return Bad({},TEXT("verify_replay"),TEXT("Use true to replay joint efforts without running feedback."));
			double Hz;
			if (Settings->HasField(TEXT("min_step_hz")))
			{
				if (!Settings->HasTypedField<EJson::Number>(TEXT("min_step_hz")) || !Settings->TryGetNumberField(TEXT("min_step_hz"),Hz) ||
					!FMath::IsFinite(Hz) || Hz<=0.) return Bad({},TEXT("min_step_hz"),TEXT("Supply a positive physical sample rate."));
				MaxStep=FMath::Min(MaxStep,1./Hz);
			}
			if (const auto Values=Child(*Settings,TEXT("initial")))
				for (const auto& KV:Values->Values) if (!Index.Contains(UaiJson::Name(KV.Key)))
					return Bad(UaiJson::Name(KV.Key),TEXT("initial"),TEXT("Select a participating binding for this initial state."));
		}
		Locate(Clock[0]);
		if (!Model.Sheets.IsEmpty())
		{
			for (const auto& M:Surfaces) M.Initialize(*this);
			Locate(Clock[0]);
		}
		if (Guide) return MakeReference();
		for (auto& A:Rigs)
			if (A->Def.Bodies.ContainsByPredicate([](auto& B){return B.MeshSurface;}))
				Geometry.Skin(*this,A->Owner,A->Part.Mesh,A->Part.FoldShapes,A->Def.LayerMap.Get());
		for (const auto& Layer:Surfaces)
		{
			if (!Layer.Problem.IsEmpty())
				Uncovered.Add(Sites[Layer.Owner].Alias+TEXT(".")+Layer.Id+TEXT(": ")+Layer.Problem);
			else Layer.Append(*this,Geometry);
		}
		Geometry.Prepare(*this);
		// Freeze the legacy material mapping exactly once. Neither event
		// subdivision nor the adaptive integrator can change it afterwards.
		const bool LegacyFast=Geometry.Enabled && Rigs.ContainsByPredicate([](const auto& A){return !A->Drive.Motors.IsEmpty();}) &&
			Sites.ContainsByPredicate([](const auto& Site){return Site.Mode==EBase::Free;});
		LegacyStep=FMath::Min(MaxStep,LegacyFast?1./480.:1./240.);
		RestitutionSpeed=RestitutionAcceleration*LegacyStep;
		DiscoverySpeed=RestitutionSpeed;
		for (const auto& Body:Model.Bodies) DiscoverySpeed=FMath::Max(DiscoverySpeed,Body.Material.ImpactSpeed);
		ErrorCap=FMath::Min(1./240.,MaxStep);
		for (auto& A:Rigs)
		{
			A->SelectPaths(Geometry);
			if (!A->BindSensors(Rigs,Geometry)) return false;
			if (A->Part.Assistance.Requested()) A->Aid.Bind(*this,A->Owner,A->Part.Tracks.Num());
			A->RememberActions();
			for (auto& B:Rigs)
			{
				for (const auto& L:B->Joints.Links)
				{
					A->IncludeNode(L.From);
					A->IncludeNode(L.To);
				}
				if (A.Get()!=B.Get()) for (auto* T:B->Part.Tracks) if (T->Reference.Binding==A->Part.Clip->Alias)
					A->IncludeNode(Resolve(T->Reference.Binding,T->Reference.Bone));
			}
		}
		Schedule.Bind(*this,Parts,External);
		PrepareErrorMetric();
		for (auto& S:Sites) if (S.Mode==EBase::Free) Step.Measure(Model,Model.Links[S.Base].FreeTree,S.Initial);
		if (Verify) PlaybackState=State;
		InitTrace();
		SampleEdge(0);
		return true;
	}
	FReferenceIncrement NominalStep;
	TArray<FAssembly::FPathTerm> Paths;
	bool GuideInterval(FRational At,FRational End,int Depth)
	{
		const double H=Duration(At,End);
		if (FNativePhase::Cancelled() || !(H>0.)) return false;
		const auto Cancelled=[](){return FNativePhase::Cancelled();};
		FRational Mid;
		const bool CanSplit=Split(At,End,1,2,Mid);
		if (H>1./30.+1.e-10 && CanSplit) return GuideInterval(At,Mid,Depth) && GuideInterval(Mid,End,Depth);
		Locate(At);
		Rows.Reset();
		Step.Connections.Reset(); Step.Reads.Reset();
		Step.AtSeconds=At.AsDouble(); Step.Interval=H;
		double Miss=0.;
		for (auto& A:Rigs)
		{
			if (!A->Bound(At,End,H,false,Rows,Miss)) return false;
			if (!A->GuideBase(At,End,H)) return false;
		}
		// Guide-only boundary rows must never reach a real trajectory.
		if (!Step.Factor(Model,State,H,Loads,Rows)) return false;
		Step.PrepareFeedback(Model);
		Paths.Reset();
		for (auto& A:Rigs)
		{
			if (!A->Request(At,End,nullptr,true)) return false;
			A->GuidePaths(At,H,Paths);
		}
		if (Paths.Num())
		{
			// React to a local path's change of speed in the effective
			// inertia of the whole mechanism, before adding its impedance.
			// Unobserved axes receive no source, even if coupled by mass.
			const int Count=Model.Axes.Num();
			TArray<double> Source,Delta,Weights,Free;
			Free=Step.Net;
			Step.PrescribedVelocity(Model,State,Rows,Free);
			Delta.Init(0.,Count); Weights.Init(0.,Count);
			for (const auto& P:Paths)
			{
				Delta[P.Axis]+=P.Weight*(P.PathRate-Free[P.Axis]);
				Weights[P.Axis]+=P.Weight;
			}
			for (int J=0;J<Count;++J)
				Delta[J]/=.125+FMath::Max(1.,Weights[J]);
			if (Step.ArticulatedActive) Step.AppliedInertia(Model,Delta,Source);
			else
			{
				Source.Init(0.,Count);
				for (int I=0;I<Count;++I)
				{
					const auto& Axis=Model.Axes[I];
					const double* Coeff=Step.LeftMass.GetData()+Axis.Offset;
					for (int J:Model.Links[Axis.Node].Path)
					{
						if (J>I) break;
						const double K=Coeff[Model.Axes[J].Depth];
						Source[I]+=K*Delta[J];
						if (I!=J) Source[J]+=K*Delta[I];
					}
					Source[I]+=H*(Axis.D+H*Axis.K)*Delta[I];
				}
			}
			Step.AddElastic(Model,Delta,Source);
			for (auto& P:Paths) P.Source+=P.Weight*Source[P.Axis]/(H*Weights[P.Axis]);
			// The guide owns a separate scene. Restore the coefficients
			// even when the factorization fails; retries start at the same
			// left state. Repeated observations add their weighted terms.
			for (auto& P:Paths)
			{
				auto& D=Model.Axes[P.Axis].D;
				P.Previous=D;
				D+=P.D;
			}
			const bool OK=Step.Factor(Model,State,H,Loads,Rows);
			for (int J=Paths.Num()-1;J>=0;--J) Model.Axes[Paths[J].Axis].D=Paths[J].Previous;
			if (!OK) return false;
			Step.PrepareFeedback(Model);
		}
		NominalStep.Begin(Model,State,Step,Rows);
		for (auto& A:Rigs) A->GuideTasks(NominalStep,H);
		for (const auto& P:Paths) NominalStep.Force[P.Axis]+=P.Source;
		NominalStep.Solve(Model,Step,H,Reference);
		for (auto& Tree:Step.Free) Tree.Boundary=true;
		if (!Step.Advance(Model,State,H,NominalStep.Force,Rows,Cancelled)) return false;
		for (auto& A:Rigs) A->EndBase();
		const auto& Old=Reference.Nodes.Last();
		bool Refine=false;
		TArray<int32> Suspect;
		for (int I=0;I<State.V.Num();++I)
			if (!Model.Axes[I].Slide && FMath::Abs(State.V[I])*H>UE_DOUBLE_PI/3.)
			{
				Suspect.Add(I);
				Refine=true;
			}
		double Error=0.;
		for (auto& A:Rigs)
		{
			if (!A->EvaluateBounds(At,End)) return false;
			double Ratio=0.;
			A->Lines.Violation(*A->Part.Program,*A->Rules,nullptr,&Ratio);
			if (Ratio>1.)
			{
				const auto Before=State.Q;
				if (!A->SettleAt(End)) return false;
				for (int J:A->Dofs)
					if (Before[J]!=State.Q[J] && !Model.Links[Model.Axes[J].Node].Tangent)
						State.V[J]=(State.Q[J]-Old.State.Q[J])/H;
				A->Lines.Violation(*A->Part.Program,*A->Rules,nullptr,&Ratio,&Suspect,A->Dofs);
			}
			Error=FMath::Max(Error,Ratio);
		}
		Refine|=Error>1.;
		FMotionReference::FNode Proposed{End,State,false,{},{}};
		// Only replace a violating chart tangent. Verify the replacement
		// with the coupled evaluator before accepting the reference.
		if (CanSplit && !Refine) for (int Attempt=0;Attempt<2;++Attempt)
		{
			FMotionReference::Interpolate(Model,Old,Proposed,.5,State);
			TArray<int32> Offending;
			double Defect=0.;
			for (auto& A:Rigs)
			{
				if (!A->EvaluateBounds(At,Mid)) return false;
				double Ratio=0.;
				A->Lines.Violation(*A->Part.Program,*A->Rules,nullptr,&Ratio,&Offending,A->Dofs);
				Defect=FMath::Max(Defect,Ratio);
			}
			State=Proposed.State;
			if (Defect<=1.) break;
			if (!Attempt && Offending.Num())
			{
				Proposed.Secant=MoveTemp(Offending);
				continue;
			}
			Refine=true; Error=FMath::Max(Error,Defect);
			Suspect=MoveTemp(Offending);
			break;
		}
		if (Refine && CanSplit && Depth<3)
		{
			State=Old.State;
			++Reference.Refinements;
			return GuideInterval(At,Mid,Depth+1) && GuideInterval(Mid,End,Depth+1);
		}
		Proposed.Uncertain=Refine;
		Proposed.Unreliable=MoveTemp(Suspect);
		Reference.MaxLimitRatio=FMath::Max(Reference.MaxLimitRatio,Error);
		if (Refine) ++Reference.LowConfidence;
		Reference.Nodes.Add(MoveTemp(Proposed));
		return true;
	}
	bool MakeReference()
	{
		Gravity=FVector::ZeroVector;
		Loads.Init(FLoad{},Model.Bodies.Num());
		for (auto& A:Rigs)
		{
			A->Sensors.SetNum(A->Part.Tracks.Num());
			A->Check=false;
			// The measured endpoint of an as-yet uncaptured lock is unknown.
			A->Joints.Links.RemoveAll([](const FAttachment& F){return F.Input.Keep && !F.Captured;});
			A->Joints.NeedsProof=false;
		}
		Reference.Nodes.Reserve(Clock.Num());
		Reference.Nodes.Add({Clock[0],State,false,{},{}});
		for (int I=1;I<Clock.Num();++I)
			if (!GuideInterval(Clock[I-1],Clock[I],0)) return false;
		for (const auto& A:Rigs) Reference.External+=A->DeferredGoals;
		return true;
	}

	bool ReadReference(Preview::FReferenceView& View)
	{
		const int OwnerId=Index.FindRef(View.Alias,INDEX_NONE);
		if (!Sites.IsValidIndex(OwnerId)) return Bad(View.Alias,TEXT("binding"),TEXT("A participating binding is required."));
		const auto& Site=Sites[OwnerId];
		FTransform Frame;
		FTwist FrameRate;
		Site.Sample(View.At,Frame,FrameRate);
		TArray<int32> Unreliable;
		const bool Trusted=Reference.Sample(Model,View.At.AsDouble(),State,&Unreliable);
		Locate(View.At);
		FJsonObject& Out=View.Report;
		for (auto& Rig:Rigs) if (Rig->Owner==OwnerId && !Rig->Trunk.IsEmpty())
		{
			FAssembly::FCarrierFrame C;
			if (!Rig->CarrierAt(View.At,C)) return false;
			Rig->DescribeCarrier(C,Step.World,&Step.Velocity);
			Out.SetBoolField(TEXT("composed_free_frame"),C.Active);
			Out.SetNumberField(TEXT("composed_frame_limits"),Rig->FrameClips);
		}
		Out.SetStringField(TEXT("basis"),TEXT("unloaded_reference"));
		Out.SetBoolField(TEXT("reference_uncertain"),!Trusted);
		Out.SetNumberField(TEXT("simulated_world_steps"),0.);
		Out.SetNumberField(TEXT("reference_nodes"),Reference.Nodes.Num());
		Out.SetNumberField(TEXT("refinements"),Reference.Refinements);
		Out.SetNumberField(TEXT("solver_iterations"),Reference.Iterations);
		Out.SetNumberField(TEXT("deferred_observations"),Reference.External);
		Out.SetNumberField(TEXT("maximum_limit_ratio"),Reference.MaxLimitRatio);
		Out.SetNumberField(TEXT("relative_residual"),Reference.MaxResidual);
		Out.SetStringField(TEXT("initial_pose"),Site.PoseSource);
		Out.SetStringField(TEXT("initial_speed"),Site.SpeedSource);
		auto Bones=MakeShared<FJsonObject>();
		auto Values=[](const auto& V,int Count)
		{
			TArray<TSharedPtr<FJsonValue>> A;
			if constexpr (std::is_same_v<std::decay_t<decltype(V)>,FQuat>)
			{
				for (const double D:{V.X,V.Y,V.Z,V.W}) A.Add(MakeShared<FJsonValueNumber>(D));
			}
			else for (int I=0;I<Count;++I) A.Add(MakeShared<FJsonValueNumber>(V[I]));
			return A;
		};
		for (const auto& KV:Site.Nodes)
		{
			if (!View.Bone.IsNone() && View.Bone!=KV.Key) continue;
			const int J=KV.Value;
			auto B=MakeShared<FJsonObject>();
			const auto& X=Step.World[J];
			const auto Relative=X.GetRelativeTransform(Frame);
			B->SetArrayField(TEXT("position_cm"),Values(Relative.GetTranslation()*100.,3));
			B->SetArrayField(TEXT("rotation_xyzw"),Values(Relative.GetRotation(),4));
			B->SetArrayField(TEXT("world_cm"),Values(X.GetTranslation()*100.,3));
			B->SetArrayField(TEXT("world_rotation_xyzw"),Values(X.GetRotation(),4));
			const FVector P=X.GetTranslation();
			B->SetArrayField(TEXT("velocity_cm_s"),Values(Frame.InverseTransformVector(Step.Velocity[J].At(P)-FrameRate.At(P))*100.,3));
			B->SetArrayField(TEXT("omega_rad_s"),Values(Frame.InverseTransformVectorNoScale(Step.Velocity[J].Angular-FrameRate.Angular),3));
			if (!Trusted && Model.Links[J].Path.ContainsByPredicate([&](int I){return Unreliable.Contains(I);})) B->SetBoolField(TEXT("uncertain"),true);
			B->SetNumberField(TEXT("independent_axes"),Model.Links[J].Axes.Num());
			Bones->SetObjectField(KV.Key.ToString(),B);
		}
		if (Bones->Values.IsEmpty()) return Bad(View.Alias,TEXT("bones"),TEXT("Unknown reference bone."));
		Out.SetObjectField(TEXT("bones"),Bones);
		return true;
	}
	// The local normal of a curved stop can turn during projection. Keep
	// the actual input normal of a warm start, not its converged value.
	bool ReplayRefit=false;
	TBitArray<> ReplayColumns;
	void SaveReplayInput(bool SameRows)
	{
		ReplayRefit=SameRows;
		ReplayColumns=Step.ValidColumns;
		PlaybackRows.Reset();
		ReplayAwake.Reset();
		for (const auto& R:Rows)
		{
			auto& Copy=PlaybackRows.AddDefaulted_GetRef();
			Copy.J=R.J;
			Copy.Region=R.Region;
			Copy.Envelope=R.Envelope;
			Copy.Piece=R.Piece;
			Copy.Target=R.Target;
			Copy.BoundarySpeed=R.BoundarySpeed;
			Copy.Bilateral=R.Bilateral;
			Copy.Category=R.Category;
			Copy.Footprint=R.Footprint;
			Copy.Mu=R.Mu;
			Copy.MuStatic=R.MuStatic;
			Copy.Seed=R.Seed;
			Copy.Impact=R.Impact;
			Copy.Arrival=R.Arrival;
			Copy.Pad=R.Pad;
			Copy.MovingPrimitive=R.MovingPrimitive;
			Copy.Kinetic=R.Kinetic;
			// Regenerate the mobility under the independently computed mass
			// operator. Preserve the active set, never copy the response.
			if (R.Effective>0.) ReplayAwake.Add(PlaybackRows.Num()-1);
		}
	}
	FState ProbePose;
	FStep ProbeKinematics;
	TArray<int32> SupportLinks;
	bool Project(FStep& Integrator,FState& From,double H,TArray<FRow>& Constraints,TFunctionRef<bool()> Cancelled,bool SameRows,bool Replaying)
	{
		auto Update=[&](int32 Pass,TConstArrayView<int32> Batch)
		{
			const double Begin=FPlatformTime::Seconds();
			ProbePose.Q=From.Q;
			FStep::Drift(Model,ProbePose,Integrator.Predicted,H);
			ProbeKinematics.Kinematics(Model,ProbePose,FStep::EKinematics::Pose,SupportLinks);
			const bool Changed=Contacts.Update(*this,Geometry,H,-1-Pass,ProbeKinematics.World,Integrator.Predicted,Constraints,Batch);
			if (!Replaying) { ++Predictors; PredictMS+=1000.*(FPlatformTime::Seconds()-Begin); }
			return Changed;
		};
		FStep::FSurfaceUpdate Evaluate(Update);
		return Integrator.Advance(Model,From,H,Tau,Constraints,Cancelled,SameRows,
			Contacts.HasFiniteSupport && H>=1.e-8?&Evaluate:nullptr);
	}
	bool Replay(double H)
	{
		const double Start=FPlatformTime::Seconds();
		// A second integrator consumes only this attempt's accepted physical inputs.
		// Stream them before releasing scratch instead of retaining an animation-sized tape.
		PlaybackStep.Connections=Step.Connections;
		PlaybackStep.Reads=Step.Reads;
		PlaybackStep.RateLaw=Step.RateLaw;
		PlaybackStep.Kinematics(Model,PlaybackState);
		PlaybackStep.AtSeconds=Step.AtSeconds;
		PlaybackStep.Interval=H;
		if (!PlaybackStep.Factor(Model,PlaybackState,H,Loads,PlaybackRows)) return false;
		for (TConstSetBitIterator<> It(ReplayColumns);It;++It) PlaybackStep.AxisResponse(Model,It.GetIndex());
		for (int I:ReplayAwake) Projection::Activate(Model,PlaybackStep,PlaybackRows[I]);
		if (!Project(PlaybackStep,PlaybackState,H,PlaybackRows,[](){return FNativePhase::Cancelled();},ReplayRefit,true)) return false;
		double Difference=0.,ReactionError=0.;
		int Axis=INDEX_NONE,Witness=INDEX_NONE;
		if (!Model.Sheets.IsEmpty())
		{
			PlaybackStep.Kinematics(Model,PlaybackState);
			double Residual=0.;
			if (!PlaybackStep.Sheet.Move(Model,PlaybackStep,PlaybackState,Residual)) return false;
			for (int I=0;I<State.Unwrapped.Num();++I)
				Difference=FMath::Max(Difference,FMath::Abs(State.Unwrapped[I]-PlaybackState.Unwrapped[I]));
		}
		for (int I=0;I<State.Q.Num();++I)
		{
			const double D=FMath::Max(FMath::Abs(PlaybackState.Q[I]-State.Q[I]),FMath::Abs(PlaybackState.V[I]-State.V[I]));
			if (D>Difference) {Difference=D;Axis=I;}
		}
		for (int I=0;I<Rows.Num();++I)
		{
			const double D=FMath::Abs(Rows[I].Impulse-PlaybackRows[I].Impulse);
			if (D>ReactionError) {ReactionError=D;Witness=I;}
		}
		PeakPlaybackImpulse=FMath::Max(PeakPlaybackImpulse,ReactionError);
		if (FirstReplayAt<0. && FMath::Max(Difference,ReactionError)>0.)
		{
			FirstReplayAt=Step.AtSeconds;
			FirstReplayDelta=Difference;
			FirstReplayAxis=Axis;
			FirstReplayRow=Witness;
			UE_LOG(LogTemp,Display,TEXT("First physical replay difference t=%.12g H=%.12g delta=%.14g reaction=%.12g axis=%d row=%d repeat=%d iterations=%d/%d"),
				FirstReplayAt,H,Difference,ReactionError,Axis,Witness,int(ReplayRefit),Step.Iterations,PlaybackStep.Iterations);
			double NetDifference=0.,MassDifference=0.,Mobility=0.,Target=0.,SeedError=0.;
			for (int I=0;I<Step.Net.Num();++I) NetDifference=FMath::Max(NetDifference,FMath::Abs(Step.Net[I]-PlaybackStep.Net[I]));
			for (int I=0;I<Step.Mass.Num();++I) MassDifference=FMath::Max(MassDifference,FMath::Abs(Step.Mass[I]-PlaybackStep.Mass[I]));
			for (int I=0;I<Rows.Num();++I)
			{
				const auto& X=Rows[I];
				const auto& Y=PlaybackRows[I];
				if (X.Effective>=0. && Y.Effective>=0.)
					Mobility=FMath::Max(Mobility,FMath::Abs(X.Effective-Y.Effective));
				Target=FMath::Max(Target,FMath::Abs(X.Target-Y.Target));
				SeedError=FMath::Max(SeedError,FMath::Abs(X.Seed-Y.Seed));
			}
			UE_LOG(LogTemp,Display,TEXT("Replay rows: rhs=%.16g mass=%.16g mobility=%.16g target=%.16g seed=%.16g impulses=%.16g/%.16g"),
				NetDifference,MassDifference,Mobility,Target,SeedError,Witness<0?0.:Rows[Witness].Impulse,Witness<0?0.:PlaybackRows[Witness].Impulse);
		}
		for (auto& A:Rigs)
		{
			++A->Stats.Replays;
			A->Stats.PeakReplay=FMath::Max(A->Stats.PeakReplay,Difference);
		}
		ReplayMS+=1000.*(FPlatformTime::Seconds()-Start);
		return true;
	}

	// Estimate the next horizon from the measured gap curve, not a
	// constant velocity extrapolated through a changing contact impulse.
	double ImpactFraction(const FCrossing& Hit,double H,bool& UsedSecant) const
	{
		double F=Hit.Trial(H);
		const double Exit=(Hit.Fraction-1.)*Hit.Advance+Hit.Offset;
		if (Hit.Advance>0. && LastProbe.A==Hit.A && LastProbe.B==Hit.B &&
			LastProbe.FaceA==Hit.FaceA && LastProbe.FaceB==Hit.FaceB && ProbeStep>H)
		{
			const double Before=(LastProbe.Fraction-1.)*LastProbe.Advance+LastProbe.Offset;
			const double Slope=(Before-Exit)/(ProbeStep-H);
			// Only interpolate/extrapolate on the same feature branch.
			if (Slope<0. && Exit<0.)
			{
				const double Secant=1.-Exit/(H*Slope);
				if (Secant>0. && Secant<1. && (1.-Secant)*H>2.e-9)
				{
					F=FMath::Clamp(Secant,.25*F,.75+.25*F);
					UsedSecant=true;
				}
			}
		}
		// A feature change can invalidate the predictor on every retry.
		// Safeguard the time bracket, never the collision or its impulse.
		// A shorter candidate still integrates the same accepted left state
		// and must independently pass the full sweep.
		if (ProbeStep>H && F>.9 && RetryCount>=2) F=.75;
		return F;
	}
	FCrossing LastProbe;
	double ProbeStep=0.;
	int64 Secants=0;
	struct FProbe
	{
		double H, Fraction, Gap, V, Trial;
		int32 A,B,Face,Other;
	};
	int32 RetryCount=0,PeakRetries=0;
	double PeakRetryTime=0.;
	TArray<FProbe,TInlineAllocator<6>> Probes,PeakProbes;
	// A full trial never enters accepted history. Its two children run
	// through the ordinary solver (including surface sweep and effort replay).
	struct FEstimate
	{
		bool Pending=false,Retry=false;
		FRational Begin,End;
		double H=0.,Cheap=0.,PeakLoad=0.;
		int TransitionCount=0;
		TSharedPtr<FAccepted> Prefix;
		FState Left;
		FCrossing LastHit;
		TSharedPtr<const FReading> Peak;
		FWindowMeasure Window;
		FStep Full;
		TArray<FIntVector> Branch;
	} ErrorProbe;
	TArray<FIntVector> TrialBranch;
	TArray<double> InvLength,ResponseTime,NextAcceleration;
	void PrepareErrorMetric()
	{
		InvLength.Init(0.,Model.Links.Num());
		ResponseTime.Init(LegacyStep,Model.Links.Num());
		for (const auto& P:Geometry.Proxies)
		{
			if (P.Plane || P.Node<0 || !Model.Bodies.IsValidIndex(P.Body)) continue;
			double Size=P.Radius;
			const auto& B=Model.Bodies[P.Body];
			if (P.Skin<0 && B.Shapes.IsValidIndex(P.Id))
			{
				const auto& Shape=B.Shapes[P.Id];
				if (Shape.Kind==EShape::Box) Size=Shape.Half.GetMin();
				else if (Shape.Radius>0.) Size=Shape.Radius;
			}
			if (FMath::IsFinite(Size) && Size>0.) InvLength[P.Node]=FMath::Max(InvLength[P.Node],1./Size);
		}
		for (const auto& Rig:Rigs)
		{
			for (const auto& Motor:Rig->Drive.Motors)
			{
				const auto& Profile=Motor.Profile;
				for (const auto& Gear:Motor.Gears)
				{
					const int I=Model.Axes[Gear.Coordinate].Node;
					if (Profile.ResponseRadius>0. && !InvLength[I]) InvLength[I]=1./Profile.ResponseRadius;
					if (Profile.Sized && Rig->Def.Sizing.IsSet())
						ResponseTime[I]=FMath::Max(ResponseTime[I],1./(2.*UE_DOUBLE_PI*Rig->Def.Sizing->Frequency));
				}
			}
		}
		// The material support size is independent of node density.
		for (const auto& S:Model.Sheets)
		{
			double Area=0.;
			for (const auto& T:S.Triangles)
			{
				const FVector X=Step.World[T.X].GetTranslation();
				Area+=.5*((Step.World[T.Y].GetTranslation()-X)^(Step.World[T.Z].GetTranslation()-X)).Size();
			}
			if (Area>0.) for (int I=S.FirstLink;I<S.FirstLink+S.Count;++I) InvLength[I]=1./FMath::Sqrt(Area);
		}
		// A rigid sub-link may have no shape of its own.
		for (int I=Model.Links.Num()-1;I>=0;--I)
		{
			const int Parent=Model.Links[I].Parent;
			if (Parent>=0 && !InvLength[Parent]) InvLength[Parent]=InvLength[I];
		}
		for (int I=0;I<Model.Links.Num();++I)
		{
			const int Parent=Model.Links[I].Parent;
			if (Parent>=0)
			{
				ResponseTime[I]=FMath::Max(ResponseTime[I],ResponseTime[Parent]);
				if (InvLength[I]==0.) InvLength[I]=InvLength[Parent];
			}
			if (InvLength[I]==0.)
			{
				const double Size=Model.Links[I].Rest.GetTranslation().Size();
				InvLength[I]=Size>0.?1./Size:1.;
			}
		}
	}

	// Integrate in a common world frame per interacting surface pair.
	// Quadrature sites, local tangent bases and even triangle IDs may
	// change between the full step and either half step.
	struct FWrenchCheck
	{
		FVector Net=FVector::ZeroVector;
		double Work=0.,Mobility=0.,Speed=0.;
		void Add(const FRow& R,const FVector& Axis,double Sign,
			TConstArrayView<double> Before,TConstArrayView<double> After)
		{
			if (!R.Impulse) return;
			const double Left=R.Dot(Before)-R.BoundarySpeed;
			const double Right=R.Dot(After)-R.BoundarySpeed;
			Speed=FMath::Max3(Speed,FMath::Abs(Left),FMath::Abs(Right));
			Mobility=FMath::Max(Mobility,R.Effective);
			Net+=Sign*R.Impulse*Axis;
			Work+=Sign*R.Impulse*(Left+Right)*.5;
		}
	};
	TMap<FIntPoint,FWrenchCheck> EmbeddedLoads;
	double PeakImpulseRatio=0.,PeakWorkRatio=0.;
	int64 WrenchChecks=0;
	void IntegrateLoads(double Sign)
	{
		const auto Samples=Contacts.MaterialRows();
		for (int I=0;I<Samples.Num();++I)
		{
			const auto& Site=Samples[I];
			const int R=Contacts.WitnessRow(I);
			const auto& N=Rows[R];
			if (!(N.Impulse>0.)) continue;
			auto& Sum=EmbeddedLoads.FindOrAdd(FIntPoint(Site.State.A,Site.State.B));
			Sum.Add(N,Site.State.N,Sign,Checkpoint.V,Step.Predicted);
			if (N.MuStatic>0. && !Site.Endpoint)
			{
				Sum.Add(Rows[R+1],Site.X,Sign,Checkpoint.V,Step.Predicted);
				Sum.Add(Rows[R+2],Site.Y,Sign,Checkpoint.V,Step.Predicted);
			}
		}
	}
	double LoadError()
	{
		double Worst=0.;
		for (const auto& It:EmbeddedLoads)
		{
			const auto& D=It.Value;
			if (!(D.Mobility>0.)) continue; // prescribed rows have no dynamic response
			const int A=Geometry.Proxies[It.Key.X].Node,B=Geometry.Proxies[It.Key.Y].Node;
			const double InverseSpeed=FMath::Max(InvLength[A]*ResponseTime[A],InvLength[B]*ResponseTime[B]);
			const double Scale=InverseSpeed*D.Mobility;
			const double Impulse=D.Net.Size()*Scale;
			const double Work=FMath::Abs(D.Work)*Scale/FMath::Max(1./InverseSpeed,D.Speed);
			PeakImpulseRatio=FMath::Max(PeakImpulseRatio,Impulse*1000.);
			PeakWorkRatio=FMath::Max(PeakWorkRatio,Work*1000.);
			++WrenchChecks;
			Worst=FMath::Max3(Worst,Impulse,Work);
		}
		return Worst;
	}

	double ErrorRatio()
	{
		auto& Fine=ProbeKinematics;
		const auto& Full=ErrorProbe.Full;
		Fine.Kinematics(Model,State);
		double Worst=LoadError();
		for (int I=0;I<Fine.World.Num();++I)
		{
			const auto& A=Full.World[I]; const auto& B=Fine.World[I];
			const auto U=A.GetTranslation(),V=B.GetTranslation();
			const auto& F=Full.Velocity[I]; const auto& G=Fine.Velocity[I];
			const double Scale=InvLength[I],T=ResponseTime[I];
			Worst=FMath::Max(Worst,Scale*FVector::Dist(U,V));
			Worst=FMath::Max(Worst,A.GetRotation().AngularDistance(B.GetRotation()));
			Worst=FMath::Max(Worst,T*Scale*FVector::Dist(F.At(U),G.At(V)));
			Worst=FMath::Max(Worst,T*FVector::Dist(F.Angular,G.Angular));
		}
		// Compare the same material point in the two end states. A nearest
		// point can move on a patch even if there was no relative slip.
		for (int I=0;I<Geometry.Patches.Num();++I)
		{
			const auto& Patch=Geometry.Patches[I];
			if (!(Rows[Contacts.WitnessRow(I)].Impulse>0.)) continue;
			for (int Side=0;Side<2;++Side)
			{
				const auto& Proxy=Geometry.Proxies[Side?Patch.B:Patch.A];
				FVector DP=FVector::ZeroVector,DV=FVector::ZeroVector;
				auto Accumulate=[&](int J,FVector Local,double Weight)
				{
					const FVector U=Full.World[J].TransformPosition(Local);
					const FVector V=Fine.World[J].TransformPosition(Local);
					DP+=Weight*(U-V);
					DV+=Weight*(Full.Velocity[J].At(U)-Fine.Velocity[J].At(V));
				};
				if (Patch.On[Side].Bones.IsEmpty())
				{
					const FVector P=Side?Patch.Point.B:Patch.Point.A;
					Accumulate(Proxy.Node,Geometry.Start[Side?Patch.B:Patch.A].InverseTransformPosition(P),1.);
				}
				else for (const auto& Part:Patch.On[Side].Bones) Accumulate(Part.Node,Part.Local,Part.Weight);
				Worst=FMath::Max(Worst,InvLength[Proxy.Node]*FMath::Max(DP.Size(),DV.Size()*ResponseTime[Proxy.Node]));
			}
		}
		return 1000.*Worst;
	}

	// Embedded first-order monitor. Velocities belong to the same
	// generalized columns. Verification uses transported spatial fields
	// and actual material points (ErrorRatio), not Euclidean Euler deltas.
	double Predictor(double H)
	{
		NextAcceleration.SetNumUninitialized(Model.Axes.Num(),EAllowShrinking::No);
		const bool Previous=Acceleration.Num()==Model.Axes.Num() && PreviousStep>0.;
		double Worst=0.;
		for (int I=0;I<Model.Axes.Num();++I)
		{
			const auto& A=Model.Axes[I];
			const double V=(State.V[I]-Checkpoint.V[I])/H;
			NextAcceleration[I]=V;
			const double J=Previous?2.*(V-Acceleration[I])/(H+PreviousStep):0.;
			const double Factor=A.Slide?InvLength[A.Node]:1.;
			Worst=FMath::Max(Worst,Factor*FMath::Max(FMath::Abs(V),ResponseTime[A.Node]*FMath::Abs(J)));
		}
		return .5e3*H*H*Worst;
	}
	double Grow(double H,double Eta) const
	{
		return FMath::Min(MaxStep,H*FMath::Clamp(.9/FMath::Sqrt(FMath::Max(1.e-12,Eta)),.5,2.));
	}
	void UpdateController(double H,double Eta,double Approximation)
	{
		ErrorCap=Grow(H,Eta);
		MeasuredH=H;
		Calibration[CalibrationIndex++%4]=FMath::Max(1.,2.*Eta/FMath::Max(1.e-12,Approximation));
	}
	void ClearSmooth()
	{
		EstimateAge=0;
		CalibrationIndex=0;
		for (double& K:Calibration) K=1.;
		Acceleration.Reset();
	}
	bool EstimateStep(FRational At,FRational End,double H,FRational& Cut)
	{
		TrialBranch.Reset();
		bool Impact=RetryCount!=0;
		for (int I=0;I<Rows.Num();++I)
		{
			const auto& Row=Rows[I];
			if (Row.J.IsEmpty() || Row.Category==FRow::ECategory::Friction) continue;
			if (!Row.Bilateral && Row.Impulse==0.) continue;
			Impact|=Row.Impact>0.;
			if (Row.Category!=FRow::ECategory::Contact) TrialBranch.Emplace(-I-1,Row.J[0].Column,Row.Piece);
		}
		// Contact modes belong to patches. A pressure quadrature cell is
		// not another independent collision merely because it is new.
		const int First=TrialBranch.Num();
		for (int I=0;I<Geometry.Patches.Num();++I)
		{
			const auto& N=Rows[Contacts.WitnessRow(I)];
			if (N.Impulse<=0.) continue;
			const auto& C=Geometry.Patches[I];
			const int Mask=(N.Kinetic?2:1) | (N.Compliant() && N.SoftSlope==0.?4:0);
			int J=TrialBranch.Num()-1;
			for (;J>=First;--J)
			{
				auto& B=TrialBranch[J];
				if (B.X==C.A && B.Y==C.B) { B.Z|=Mask; break; }
			}
			if (J<First) TrialBranch.Emplace(C.A,C.B,Mask);
		}
		if (TrialBranch.Num()>First+1) Algo::Sort(MakeArrayView(TrialBranch).RightChop(First),[](FIntVector A,FIntVector B)
		{
			return A.X==B.X?A.Y<B.Y:A.X<B.X;
		});
		const bool Switch=Impact || (PreviousStep>0. && ErrorBranch!=TrialBranch);
		if (Switch)
		{
			if (ErrorProbe.Pending) ++InterruptedEstimates;
			ErrorProbe.Pending=false;
			ErrorProbe.Prefix.Reset();
			ClearSmooth();
			ErrorCap=FMath::Min(MaxStep,1./240.);
			ErrorBranch=TrialBranch;
			return false;
		}
		const double Cheap=Predictor(H);
		double Ratio=Cheap;
		for (double Factor:Calibration) Ratio=FMath::Max(Ratio,Cheap*Factor);
		if (ErrorProbe.Pending)
		{
			IntegrateLoads(-1.);
			if (!(End<ErrorProbe.End))
			{
				ErrorProbe.Pending=false;
				if (ErrorProbe.Branch==TrialBranch && !(End>ErrorProbe.End))
				{
					const double Eta=ErrorRatio();
					++Estimates;
					PeakEta=FMath::Max(PeakEta,Eta);
					LastEta=Eta;
					EstimateAge=Eta>1.?0:1;
					UpdateController(ErrorProbe.H,Eta,ErrorProbe.Cheap);
					if (Eta>1. && ErrorProbe.Prefix && ErrorProbe.H>4.e-9)
					{
						ErrorProbe.Retry=true;
						Cut=ErrorProbe.Begin;
						return true;
					}
				}
				else { ClearSmooth(); ++InterruptedEstimates; }
				ErrorProbe.Prefix.Reset();
			}
		}
		else if ((EstimateAge==0 || EstimateAge>=16 || (MeasuredH>0. && H>MeasuredH*1.5) || Ratio>=.7) &&
			H>2.e-9 && RefinementAllowed(At,End,H,Cut))
		{
			ErrorProbe.Pending=true;
			ErrorProbe.Begin=At;
			ErrorProbe.End=End;
			ErrorProbe.H=H;
			ErrorProbe.Cheap=Cheap;
			EmbeddedLoads.Reset();
			IntegrateLoads(1.);
			ErrorProbe.Full.Kinematics(Model,State);
			ErrorProbe.Branch=TrialBranch;
			ErrorProbe.Left=Checkpoint;
			ErrorProbe.Prefix=Save(-1);
			ErrorProbe.TransitionCount=Contacts.Transitions.Num();
			ErrorProbe.LastHit=PendingHit;
			ErrorProbe.Peak=Peak;
			ErrorProbe.PeakLoad=PeakLoad;
			if (Measure) ErrorProbe.Window=*Measure;
			return true;
		}
		else if (EstimateAge>0)
		{
			++EstimateAge;
			if (H>=.45*ErrorCap) ErrorCap=Grow(H,Ratio);
		}
		Swap(NextAcceleration,Acceleration);
		ErrorBranch=TrialBranch;
		return false;
	}
	bool RefinementAllowed(FRational At,FRational End,double H,FRational& Half) const
	{
		if (H<.48*(ErrorCap>0.?ErrorCap:MaxStep)) return false;
		FRational Middle;
		if (!Split(At,End,1,2,Middle) || !(Middle>At && Middle<End)) return false;
		Half=Middle;
		return true;
	}

	bool Integrate(FRational At,FRational End)
	{
		// An accepted impact ends one step. The remainder starts a new
		// physical step, not a deeper numerical retry. This is also bounded
		// in stack space for a long sequence of short-lived contacts.
		TArray<FRational,TInlineAllocator<8>> Ends;
		Ends.Add(End);
		int Refinement=0;
		bool Gathered=false,Tentative=false;
		ParentTrial=0;
		int LocalImpacts=0;

		double Horizon=0.;
		while (Ends.Num())
		{
			auto Right=Ends.Last();
			if (!Gathered) { ProbeStep=0.; RetryCount=0; Probes.Reset(); LastSwitchMask=0; LastSwitchH=0.; }
			// A single impact need not subdivide the rest of the interval.
			// For a rapid succession of impacts adapt only the next trial,
			// keeping all authored boundaries and all swept tests intact.
			if (!Gathered && !ErrorProbe.Pending && ErrorCap>0. && ErrorCap<MaxStep)
				Horizon=Horizon>0.?FMath::Min(Horizon,ErrorCap):ErrorCap;
			if (!Gathered && Horizon>0. && Right.AsDouble()-At.AsDouble()>1.05*Horizon)
			{
				FRational Next;
				if (FRational{FMath::FloorToInt64((At.AsDouble()+Horizon)*1.e9),1}.Scale(1,1000000000,Next) &&
					Next>At && Next<Right) { Ends.Add(Next); Right=Next; Tentative=true; ++ShortGrowth; }
			}
			const auto ImpactsBefore=ImpactSteps;
			FRational Cut=Right;
			if (FNativePhase::Cancelled()) { ReportCancelled(At); return false; }
			if (Clock.Num()>1)
				FNativePhase::Progress(Measure?TEXT("refine"):TEXT("simulate"),At.AsDouble()-Clock[0].AsDouble(),
					Clock.Last().AsDouble()-Clock[0].AsDouble(),Attempts,Ledger.Hits[FTrialLedger::Accepted]);
			if (!ParentTrial) { LeftSerial=Attempts+1; Chain.Reset(); }
			const auto Began=FPlatformTime::Seconds();
			const int64 BeforePasses=Passes;
			const auto BeforeQueries=Queries();
			const double BeforeGather=GatherMS,BeforeSweep=SweepMS,BeforeDrive=DriveMS,BeforeAdvance=AdvanceMS;
			Outcome=FTrialLedger::Interrupted;
			const bool Done=Attempt(At,Right,Refinement,Cut,Gathered);
			if (Done && !(Cut<Right)) { Outcome=FTrialLedger::Accepted; }
			if (!Done && FNativePhase::Cancelled()) ReportCancelled(At);
			if (Attempts>=LeftSerial && Attempts!=ParentTrial) AccountTrial(At.AsDouble(),Right.AsDouble(),Began,BeforePasses,BeforeQueries);
			const double Wall=FPlatformTime::Seconds();
			const double Ms=1000.*(Wall-Began);
			if (Ms>50. && (Wall-LastSlowReport>1. || Ms>2.*WorstTrial))
			{
				UE_LOG(LogTemp,Display,TEXT("Long physics trial t=%.9f end=%.9f cause=%s pair=%d/%d ms=%.3f gather=%.3f sweep=%.3f drive=%.3f advance=%.3f"),
					At.AsDouble(),Right.AsDouble(),FTrialLedger::Name(Outcome),LastProbe.A,LastProbe.B,Ms,GatherMS-BeforeGather,
					SweepMS-BeforeSweep,DriveMS-BeforeDrive,AdvanceMS-BeforeAdvance);
				if (!Geometry.Path.Sag.IsEmpty())
				{
					double Arc=0.,Spin=0.;
					for (const auto X:Geometry.Path.Sag) Arc=FMath::Max(X,Arc);
					for (const auto& X:Geometry.Path.Arcs) Spin=FMath::Max(Spin,X.Spin);
					UE_LOG(LogTemp,Display,TEXT("Trial motion bound: sag=%.9g angular=%.9g"),Arc,Spin);
				}
				LastSlowReport=Wall;
			}
			WorstTrial=FMath::Max(WorstTrial,Ms);
			if (!Done)
			{
				if (!Trace.Last.Before && !FNativePhase::Cancelled()) Trial(Trace.Last,TEXT("physical_step"),Step.Residual,ValidRequest);
				return false;
			}
			// Roll back both trial halves, including physical memory and
			// observer state. No external source, preload or arrival is spent
			// twice. Cost meters intentionally include discarded work.
			if (ErrorProbe.Retry)
			{
				const double Measured=LastEta;
				At=ErrorProbe.Begin;
				Restore(*ErrorProbe.Prefix);
				ErrorProbe.Retry=false;
				ErrorProbe.Prefix.Reset();
				State=ErrorProbe.Left;
				Contacts.Transitions.SetNum(ErrorProbe.TransitionCount,EAllowShrinking::No);
				PendingHit=ErrorProbe.LastHit;
				Peak=ErrorProbe.Peak;
				PeakLoad=ErrorProbe.PeakLoad;
				if (Measure) *Measure=ErrorProbe.Window;
				LastEta=Measured;
				PeakEta=FMath::Max(PeakEta,Measured);
				++Estimates; ++Rewinds;
				EstimateAge=0;
				UpdateController(ErrorProbe.H,Measured,ErrorProbe.Cheap);
				// The existing right endpoint is the old full interval.
				// Its first half is no longer on the stack.
				Horizon=FMath::Min(.5*ErrorProbe.H,ErrorCap);
				Gathered=Tentative=false;

				ParentTrial=0; Refinement=0;
				continue;
			}
			if (Cut<Right)
			{
				// A revised time of impact replaces the earlier estimate.
				// Only accepted events and real accuracy boundaries divide
				// the interval. Do not replay a ladder of rejected horizons.
				const bool Predicted=ImpactSteps!=ImpactsBefore || Outcome==FTrialLedger::Branch;
				if (Tentative && Predicted) Ends.Pop(EAllowShrinking::No);
				Tentative=Predicted;
				// Schedule siblings together, then independently check each
				// interval against its actual state. Avoid retrying an entire
				// remaining interval after every ordinary feedback step.
				for (int K=Subdivision-1;K>1;--K)
				{
					FRational Part;
					if (Split(At,Right,K,Subdivision,Part) && Part>Cut && Part<Ends.Last()) Ends.Add(Part);
				}
				Ends.Add(Cut);
				continue;
			}

			ObserveInside(At,Right);
			if (RetryCount) ++LocalImpacts;
			else if (Tentative) ++ShortGrowthFree;
			// An accepted, impact-free growth interval contains no
			// evidence for a further subdivision. After repeated impacts
			// choose an interior scale between the measured arrival and
			// the remaining clock span. Every proposal is still swept.
			Horizon=0.;
			if (LocalImpacts>=2 && Tentative && RetryCount && Ends.Num()>1)
			{
				const double Remaining=Ends[Ends.Num()-2].AsDouble()-Right.AsDouble();
				const double StepSize=Right.AsDouble()-At.AsDouble();
				if (Remaining>StepSize) Horizon=FMath::Sqrt(StepSize*Remaining);
			}
			At=Right;
			Gathered=Tentative=false;
			ParentTrial=0;
			Ends.Pop(EAllowShrinking::No);
			Refinement=0;
		}
		return true;
	}
	uint32 LastSwitchMask=0;
	double LastSwitchH=0.;
	void ReportCancelled(FRational At)
	{
		UE_LOG(LogTemp,Display,TEXT("Cancelled physics after %.9gs, trials=%lld accepted=%lld cuts=%lld switches=%lld drive=%.3fms gather=%.3fms advance=%.3fms sweep=%.3fms responses=%lld passes=%lld"),
			At.AsDouble()-Clock[0].AsDouble(),Attempts,Ledger.Hits[FTrialLedger::Accepted],Ledger.Hits[FTrialLedger::Impact],
			Ledger.Hits[FTrialLedger::Branch],DriveMS,GatherMS,AdvanceMS,SweepMS,Step.Calls,Passes);
		UE_LOG(LogTemp,Display,TEXT("Slow physical breakdown: blocks=%lld pad=%lld/%lld overflow=%lld correct=%.2fms stop=%.2fms friction=%.2fms, forecast=%lld/%lld settled=%lld corrections=%lld"),
			Step.BlockCalls,Step.PressureAccepted,Step.PressureBlocks,Step.BlockOverflow,1000.*Step.CorrectionSeconds,1000.*Step.EndStopSeconds,1000.*Step.StopShearSeconds,LinearTransfers,MissedTransfers,SettledResponses,Servo.Corrections);
		UE_LOG(LogTemp,Display,TEXT("Projection split: sweep=%.2fms friction=%.2fms stop_normal=%.2fms stop_correct=%.2fms stop_friction=%.2fms slides=%lld balance_cuts=%lld"),
			1.e3*Step.SweepSeconds,1.e3*Step.FrictionSeconds,1.e3*Step.StopProjectSeconds,1.e3*Step.StopCorrectionSeconds,
			1.e3*Step.StopFrictionSeconds,Step.StopSlides,Ledger.Hits[FTrialLedger::Support]);
		// Cancelled work never reaches the native result. Preserve the
		// same exclusive trial costs as a completed window, with bounded
		// output even for a many-layer scene.
		FString Costs;
		for (int K=0;K<FTrialLedger::Count;++K) if (Ledger.Hits[K])
			Costs+=FString::Printf(TEXT(" %s=%lld/%.1f"),FTrialLedger::Name(K),Ledger.Hits[K],Ledger.WallMS[K]);
		UE_LOG(LogTemp,Display,TEXT("Trial costs (count/ms):%s"),*Costs);
		const FIntPoint* Most=nullptr;
		int32 Frequent=0;
		for (const auto& Pair:MeshCuts)
			if (Pair.Value.Cuts>Frequent) { Frequent=Pair.Value.Cuts; Most=&Pair.Key; }
		UE_LOG(LogTemp,Display,TEXT("Fixed support cuts: total=%lld nearby=%lld slow=%lld history=%lld touching=%lld"),SupportCuts,NearCuts,SlowCuts,LoadedCuts,RestingCuts);
		if (Most)
		{
			const auto& Count=MeshCuts.FindChecked(*Most);
			UE_LOG(LogTemp,Display,TEXT("Surface cuts %s and %s: total=%d slow=%d history=%d touching=%d retries=%d"),
				*Model.Bodies[Geometry.Proxies[Most->X].Body].Id,*Model.Bodies[Geometry.Proxies[Most->Y].Body].Id,
				Count.Cuts,Count.Slow,Count.Loaded,Count.Touching,Count.Retry);
		}
		int32 MaxCount=0;
		FIntPoint Busy(INDEX_NONE,INDEX_NONE);
		for (const auto& Pair:LoadedRetries)
			if (Pair.Value.Opening+Pair.Value.Closing>MaxCount)
			{
				MaxCount=Pair.Value.Opening+Pair.Value.Closing;
				Busy=Pair.Key;
			}
		if (MaxCount)
		{
			const auto& U=LoadedRetries.FindChecked(Busy);
			UE_LOG(LogTemp,Display,TEXT("Support retries %s and %s: opening=%d closing=%d from=%.7f to=%.7f min_dt=%.3fus max=%.3fum"),
				*Model.Bodies[Busy.X].Id,*Model.Bodies[Busy.Y].Id,U.Opening,U.Closing,U.First,U.Last,1.e6*U.MinH,1.e6*U.MaxGap);
		}
		if (Model.Sheets.Num())
			UE_LOG(LogTemp,Display,TEXT("Sheet trial t=%.9g, prev=%.9g cap=%.9g eta=%.9g probes=%lld drift=%lld estimate=%lld joints=%d iter=%d pieces=%d handles=%d"),
				At.AsDouble(),PreviousStep,ErrorCap,LastEta,int64(Estimates),Ledger.Hits[FTrialLedger::Drift],Ledger.Hits[FTrialLedger::Estimate],
				Step.Sheet.Interface.Num(),Step.Sheet.Iterations,Geometry.Patches.Num(),Model.Sheets[0].Count);
		if (Geometry.Patches.Num()) ReportActivePairs();
		for (int I=0;I<FSwitchTime::Count;++I)
			if (SwitchStats.Refined[I]) UE_LOG(LogTemp,Display,TEXT("Transition %s observed=%lld cut=%lld peak=%.9g"),
				FSwitchTime::Name(FSwitchTime::EKind(I)),SwitchStats.Observed[I],SwitchStats.Refined[I],SwitchStats.Peak[I]);
	}
	bool Attempt(FRational At,FRational End,int& Refinement,FRational& Cut,bool& Gathered)
	{
		const double H=Duration(At,End);
		const auto Cancelled=[](){return FNativePhase::Cancelled();};
		if (Cancelled()) return false;
		const double Start=FPlatformTime::Seconds();
		const double PreSolve=AdvanceMS,PreSweep=SweepMS,PreGather=GatherMS;
		const int64 PreTrials=Step.Calls;
		++Attempts;
		Step.AtSeconds=At.AsDouble();
		Step.Interval=H;
		Subdivision=1;
		StepLeft=At;
		StepRight=End;
		LastStep=H;
		ValidRequest=false;
		Checkpoint=State;
		Locate(At);
		External.Sample(*this,At,H);
		Step.RateLaw.Reset();
		if (!Reference.Nodes.IsEmpty())
			for (auto& A:Rigs) if (A->Aid.Owner>=0)
			{
				A->Aid.Begin(*this,Contacts,Geometry,A->Part.Assistance,At,H);
				A->Aid.Load(*this,Contacts,Geometry,H,Reference,Nominal);
			}
		Step.Connections.Reset();
		Step.Reads.Reset();
		// Swept bounds are a potential encounter, not a reaction.
		// Keep them for the frontier; only assembled support rows couple
		// velocity projection. A shared static environment has no block.
		for (const auto& Rig:Rigs)
			for (const auto& Motor:Rig->Drive.Motors)
				for (int K=1;K<Motor.Gears.Num();++K)
					Step.Couple(Model,Model.Axes[Motor.Gears[0].Coordinate].Node,Model.Axes[Motor.Gears[K].Coordinate].Node);
		if (Gathered) Contacts.Park(Rows);
		Rows.Reset();
		double Miss=0.;
		const double BoundsStart=FPlatformTime::Seconds();
		for (auto& Rig:Rigs) if (!Rig->Bound(At,End,H,false,Rows,Miss)) return false;
		for (const auto& Old:HeldStops)
		{
			if (!Rows.IsValidIndex(Old.Row)) continue;
			auto& R=Rows[Old.Row];
			if (R.Category!=FRow::ECategory::Limit || R.Bilateral || R.J.IsEmpty() ||
				(R.Region!=nullptr)!=Old.Curved || !R.J.IsValidIndex(Old.Dimension) || R.J[Old.Dimension].Column!=Old.Axis ||
				Old.Sign*R.J[Old.Dimension].Value<=0. || R.Target*H < -FMotionResolution::Distance) continue;
			if (Old.Dimension==0 && !R.Region && R.J.Num()!=1) continue;
			R.Seed=Old.Magnitude*FMath::Min(1.,H/PreviousStep);
		}
		BoundaryMS+=1000.*(FPlatformTime::Seconds()-BoundsStart);
		if (!Step.Factor(Model,State,H,Loads,Rows,ParentTrial!=0))
			return Fail(Issue,FString::Printf(TEXT("No independent mass response at axis %d. Check body coverage and redundant axes."),Step.Singular),
				{TEXT("physics_scene")},TEXT("animation_physical_mass"));
		const double GatherStart=FPlatformTime::Seconds();
		if (!Gathered)
		{
			Geometry.SupportBand=H*DiscoverySpeed;
			Geometry.IncidentSides.Reset();
			Geometry.ResolveSites.Reset();
			for (const auto& A:Rigs) if (A->Aid.Authorized) Geometry.ResolveSites.Add(A->Owner);
			for (const auto& E:Contacts.Episodes)
			{
				if (!E.Closed || E.Face.X<0 || E.Face.Y<0) continue;
				const int A=E.Owner.X,B=E.Owner.Y;
				if (!Geometry.ResolveSites.Contains(Geometry.Proxies[A].Site) && !Model.Bodies[Geometry.Proxies[A].Body].Material.Compression.Active() &&
					!Model.Bodies[Geometry.Proxies[B].Body].Material.Compression.Active()) continue;
				Geometry.IncidentSides.Add(FIntVector4(A,B,E.Face.X,E.Face.Y),E.N);
				Geometry.IncidentSides.Add(FIntVector4(B,A,E.Face.Y,E.Face.X),-E.N);
			}
			Geometry.Gather(*this);
		}
		else ++ReusedStart;
		Contacts.Build(*this,Geometry,H,LegacyStep);
		// Park can only consume rows and witnesses from the same build.
		const bool Fresh=!Gathered;
		Gathered=true;
		if (Fresh && (!Geometry.Adjacent.IsEmpty() || Geometry.Arrival<H) && H>1.e-8)
		{
			// Predict the first closing material feature on an as-yet unloaded patch.
			// This is only an initial horizon. The shortened trial still runs the
			// complete endpoint, constraint and swept-surface checks.
			double Horizon=FMath::Min(H,Geometry.Arrival);
			for (const auto& C:Geometry.Adjacent)
			{
				const auto& A=Geometry.Proxies[C.A];
				const auto& B=Geometry.Proxies[C.B];
				if (A.Skin>=0 || B.Skin<0 || Sites[A.Site].Mode!=EBase::Fixed ||
					Model.Bodies[A.Body].Material.Compression.Active() ||
					Model.Bodies[B.Body].Material.Compression.Active()) continue;
				const auto& W=C.Point;
				double Closing=0.;
				for (const auto& T:C.On[1].Bones)
					Closing-=T.Weight*(Geometry.Incoming[T.Node].At(Geometry.MaterialStart[T.Node].TransformPosition(T.Local))|W.N);
				if (Closing>DiscoverySpeed)
					Horizon=FMath::Min(Horizon,(W.Gap-.4*FContactGeometry::DistanceEpsilon)/Closing);
			}
			FRational Shorter;
			if (Horizon<.75*H && Horizon>2.e-9 && FSwitchTime::Earlier(At,End,Horizon/H,Shorter))
			{
				Cut=Shorter;
				Outcome=FTrialLedger::Approach;
				State=Checkpoint;
				GatherMS+=1000.*(FPlatformTime::Seconds()-GatherStart);
				PhysicsMS+=1000.*(FPlatformTime::Seconds()-Start);
				return true;
			}
		}
		Contacts.PredictionLinks(*this,Geometry,SupportLinks);
		Contacts.Impact(*this,H,Cancelled);
		if (Cancelled()) return false;
		GatherMS+=1000.*(FPlatformTime::Seconds()-GatherStart);
		const double BeginDrive=FPlatformTime::Seconds();
		Step.PrepareFeedback(Model);
		FMeasureStep Quality;
		Machines.Reset();
		for (auto& A:Rigs)
		{
			if (!A->Request(At,End,Measure?&Quality:nullptr)) return false;
			Machines.Add(&A->Drive);
			DescribeCoupling(Step,Model,A->Drive);
			Servo.MissingScale+=A->Drive.Unscaled;A->Drive.Unscaled=0;
		}
		if (!Servo.Prepare(Model,Checkpoint,Step,H,Rows,Machines)) return false;
		FCommandMap Actuation;
		const bool Guiding=Control.LookAhead>0. && At.AsDouble()>=Control.GuideStart;
		if (Measure && (Measure->Tape || (ArrivalProbe &&
			(Guiding || Control.Values.ContainsByPredicate([](double V){return V!=0.;})))))
			Control.Allocate(Servo,At.AsDouble()+.5*H,Actuation);
		// A second impedance may append one channel per original
		// signal. Keep the measured secondary stencils address-stable.
		if (!Reference.Nodes.IsEmpty())
		{
			int Capacity=Servo.Channels.Num();
			for (const auto& A:Rigs) if (A->Aid.Owner>=0) Capacity+=A->Drive.Signals.Num();
			Servo.Channels.Reserve(Capacity);
		}
		if (!Servo.Allocate(Rows,Tau)) return false;
		if (!Reference.Nodes.IsEmpty())
		{
			const double T=FPlatformTime::Seconds();
			for (auto& A:Rigs) if (A->Aid.Pending)
			{
				A->Aid.Analyze(*this,Reference,Nominal,A->Drive,Contacts,Geometry,A->Observed,A->Sensitivity,A->TargetOffset,H);
				A->Aid.Plan(*this,A->Drive,H);
			}
			bool Changed=false;
			for (auto& A:Rigs) if (A->Aid.Owner>=0)
				Changed|=A->Aid.Actuate(*this,A->Drive,Servo,Reference,Nominal,End.AsDouble());
			if (Changed)
			{
				// The new impedance shares velocity, bounds and transmission
				// with the original motor request in every response round.
				Servo.Primary.Clear();
				TArray<int32,TInlineAllocator<16>> ProtectedSurface,SelfSurface;
				const auto Physical=Contacts.MaterialRows();
				for (int I=0;I<Physical.Num();++I)
				{
					const auto& Point=Physical[I];
					if (Point.Endpoint) continue;
					const int A=Geometry.Proxies[Point.State.A].Site,B=Geometry.Proxies[Point.State.B].Site;
					// A compliant floor may redistribute support. An internal
					// seam or an object must not receive extra squeezing effort.
					if (A!=B && (Sites[A].Mode!=EBase::Free || Sites[B].Mode!=EBase::Free)) continue;
					const int Row=Contacts.WitnessRow(I);
					if (Point.Prior>=0 || Point.Persisted || Point.NewImpact || Rows[Row].Seed>0.)
					{
						ProtectedSurface.AddUnique(Row);
						if (A==B) SelfSurface.AddUnique(Row);
					}
				}
				Servo.PrepareSurface(Rows,ProtectedSurface,SelfSurface);
				Servo.RefreshProtection();
				if (!Servo.Allocate(Rows,Tau)) return false;
			}
			AssistMS+=1000.*(FPlatformTime::Seconds()-T);
		}
		TArray<FObservationRow> Goals;
		if (Measure && Measure->Sweep && !Measure->Sweep->Basis && Actuation.Rank)
		{
			TArray<FObservationRow> Axes;
			for (const auto& R:Rigs)
				R->Joints.Approach(R->Part,*this,At,End,H,DBL_MAX,{},Axes);
			if (!Measure->Sweep.IsUnique()) Measure->Sweep=MakeShared<FArrivalSweep>(*Measure->Sweep);
			Measure->Sweep->Start(Servo,Actuation,Control,At.AsDouble(),Axes);
		}
		if (Guiding && Actuation.Rank)
		{
			for (const auto& R:Rigs)
				R->Joints.Approach(R->Part,*this,At,End,H,Control.LookAhead,Control.ArrivalCorrection,Goals);
			if (!Actuation.Approach(Servo,Rows,Goals,Tau)) return false;
			// Correct again from measured reactions near the terminal
			// interval. Farther away the next state's feedback already
			// measures the same interaction, without nesting inverse solves.
			if (!Goals.ContainsByPredicate([H](const auto& R){return R.Weight<=FMath::Max(4.*H,.004);}))
				Goals.Reset();
		}

		const double EndDrive=FPlatformTime::Seconds();
		DriveMS+=1000.*(EndDrive-BeginDrive);
		int Responses=0,GeometryChecks=0,StalledResponses=0;
		bool RetainResponse=false;
		double BestResponse=DBL_MAX;
		TArray<double> BestEffort,BestRequest,LastChange;
		// The large blocked tangent incurs a Krylov solve within each
		// contact direction. Measure the same nonlinear support residual
		// directly in motor coordinates instead of nesting two Krylov spaces.
		// The large motor system uses the projected operator. Preserve
		// the dense response path even on an interface with many points:
		// small changes of effort alter the state of a compressed surface.
		const bool ProjectedMotors=FMath::Max(Servo.Primary.Size,Servo.SecondaryMotion.Size)>32;
		const bool HasPressure=Rows.ContainsByPredicate([](const FRow& R){return R.Compliant();});
		const bool Wide=ProjectedMotors || (Rows.Num()>FMath::Max(96,Model.Axes.Num()*3) && HasPressure);
		// A distributed pressure patch cannot use a frozen stick/slip
		// interface. Iterate effort and the real pressure rows together,
		// keeping the integration checkpoint fixed until a full projection.
		const bool Distributed=HasPressure && Wide && Goals.IsEmpty() && !Servo.All.IsEmpty();
		bool MeasurePressure=false;
		TArray<double> ProbeEffort,ProbeRequest;
		double ProbeBest=DBL_MAX;
		int ProbeStale=0;
		const bool ForecastMotion=ProjectedMotors && !HasPressure;
		FResponseSpace Space;
		bool Forecast=false;
		TOptional<FReactionBranch> Prediction;
		TArray<double> Anchor;
		const bool Blocked=Wide || (Model.Axes.Num()>32 && Rows.Num()>2*Model.Axes.Num());
		double Forcing=0.,ForecastDefect=0.,ForecastStart=0.;
		for (auto& A:Rigs) A->Before(H);
		const bool Nonlinear=Rigs.ContainsByPredicate([](const auto& A){return A->Lines.Curved || A->Joints.HasRows;});
		ValidRequest=true;
		double Best=DBL_MAX;
		bool AtEnd=false,SameRows=false;
		auto RefineTransition=[&](bool ForecastJoint)
		{
			FSwitchTime Switch;
			FReactionBranch Context(Rows,Step.Predicted);
			Switch.Branch=&Context;
			const FDurationResponse Time{Model,Step,Checkpoint,Tau,H};
			if (External.Sources.IsEmpty() && Reference.Nodes.IsEmpty() && !Rows.ContainsByPredicate([](const FRow& Q){return (Q.Arrival && Q.Impulse!=0.) || Q.Impact>0.;}))
				Switch.Time=&Time;
			// A provisional solve has not closed the coupled envelope.
			// Cutting on its residual can advance by microscopic increments
			// despite a valid projected chord. Only the converged drift can
			// determine whether an intervening knot requires subdivision.
			int32 FirstNode=INDEX_NONE,FirstKind=0;
			for (const auto& Row:Rows)
				if (Row.Category==FRow::ECategory::Limit && !Row.J.IsEmpty() && !(ForecastJoint && Row.Envelope))
				{
					const auto& Axis=Model.Axes[Row.J[0].Column];
					const double PreviousU=Switch.U;
					Switch.Boundary(Row,Checkpoint,Step.Predicted,H,Axis.Slide?InvLength[Axis.Node]:1.);
					if (Switch.U<PreviousU) {FirstNode=Axis.Node;FirstKind=Row.Region?1:2;}
				}
			const double JointU=Switch.U;
			if (!ForecastJoint && Geometry.Enabled)
			{
				const auto Materials=Contacts.MaterialRows();
				for (int I=0;I<Materials.Num();++I)
				{
					const auto& P=Materials[I];
					if (P.Endpoint || P.Prior<0) continue;
					auto& N=Rows[Contacts.WitnessRow(I)];
					if (N.Impulse==0. && N.Effective<0.) Projection::Activate(Model,Step,N);
					const int LA=Geometry.Proxies[P.State.A].Node,LB=Geometry.Proxies[P.State.B].Node;
					Switch.Surface(P,Contacts.History[P.Prior],N,Checkpoint.V,Step.Predicted,H,FMath::Max(InvLength[LA],InvLength[LB]));
				}
			}
			if (ForecastJoint && (!Switch.Mask || Switch.U>.90)) return false;

			FRational Next;
			// Near-parallel release and friction branches can repeatedly
			// predict a root just inside the right end. Bisect the remaining
			// trial on stagnation. It must still pass all hard checks, and
			// the suffix is reconsidered from the new accepted state.
			const bool Stall=Switch.U>.875 && LastSwitchMask==Switch.Mask && LastSwitchH>=H && H>.875*LastSwitchH;
			const bool Refine=Switch.Mask && FSwitchTime::Earlier(At,End,Stall?.5:Switch.U,Next);
			SwitchStats.Add(Switch,Refine);
			if (Refine)
			{
				if (FirstNode>=0 && JointU==Switch.U)
					++CutsByNode.FindOrAdd(FIntVector(FirstNode,INDEX_NONE,FirstKind));
				LastSwitchMask=Switch.Mask;
				LastSwitchH=H;
				Cut=Next;
				Outcome=FTrialLedger::Branch;
				State=Checkpoint;
				PhysicsMS+=1000.*((BeginDrive-Start)+(FPlatformTime::Seconds()-EndDrive));
				return true;
			}
			return false;
		};
		for (int Round=0;;++Round)
		{
			const double Iterate=FPlatformTime::Seconds(),PreTrial=PredictMS;
			// Inexact inner products are search directions, never commits.
			// Rebuild the actual signed reactions whenever the forcing error
			// is no longer small relative to the measured controller defect.
			// A first rough support impulse can predict both the next
			// joint event and the reaction on the motors. It cannot commit
			// a pose. The measured projection below is still mandatory.
			const bool Lead=!Round && (ForecastMotion || (Blocked && HasPressure)) && Goals.IsEmpty() &&
				!Servo.All.IsEmpty() && !RetainResponse && (Contacts.HasFiniteSupport || HasPressure);
			if (Lead) Forcing=.05;
			const bool Probe=Distributed ? !MeasurePressure && !RetainResponse :
				Lead || (Forecast && !RetainResponse && !Servo.All.IsEmpty());
			if (Distributed && Probe) Forcing=FMath::Max(Forcing,.025);
			TArray<double> LoadIncrement;
			bool Linear=false;
			if (Probe && Prediction.IsSet())
			{
				// The same impulse map is used for all secant probes until
				// a sign changes. The full solve below is still the only
				// path that can advance state, time and material witnesses.
				TArray<double> Source,Speed;
				Source.SetNumUninitialized(Anchor.Num());
				for (int I=0;I<Anchor.Num();++I) Source[I]=(Servo.Achieved[I]-Anchor[I])*H;
				Servo.Response(Source,Speed);
				Linear=Prediction->Transfer(Speed,LoadIncrement);
				// A load sign change invalidates the linear prediction. Keep
				// the factorized inertia and vary only its active interface.
				if (!Linear && !Nonlinear) Linear=Prediction->Interface.Predict(Rows,Step.Predicted,Speed,Checkpoint,H,LoadIncrement,InterfaceCost);
				if (!Linear) { Prediction.Reset();LoadIncrement.Reset();++MissedTransfers; }
				else ++LinearTransfers;
			}
			if (Verify && !Probe) SaveReplayInput(SameRows);
			if (!Linear && !(Probe?Step.Advance(Model,State,H,Tau,Rows,Cancelled,SameRows,nullptr,Forcing):
				Project(Step,State,H,Rows,Cancelled,SameRows,false)))
				return Cancelled() ? false : Fail(Issue,FString::Printf(TEXT("Nonfinite physical increment at %.12g s, dt %.9g s. Inspect physical_replay for the last accepted state."),At.AsDouble(),H),{TEXT("physics_scene")},TEXT("animation_physics_numerical"));
			AdvanceMS+=1000.*(FPlatformTime::Seconds()-Iterate)-(PredictMS-PreTrial);
			if (!Linear) { Passes+=Step.Iterations;++Ledger.Rounds; }
			// Reject a long proposal when its first physical projection
			// already predicts an interior stop. Only the time is reused:
			// no tentative motor effort or impulse enters the history.
			// The shorter proposal still recomputes every controller,
			// constraint, swept surface and error test at its actual time.
			if (!Round && ForecastMotion && H>1.e-9 && !RetainResponse && !Servo.All.IsEmpty() &&
				RefineTransition(true)) return true;
			// Re-evaluate only the internal commands. No extra sweep,
			// no application to the held object, no integration of a
			// candidate pose while estimating the changed response.
			if (!RetainResponse && !Servo.All.IsEmpty() && Rows.ContainsByPredicate([](const FRow& R)
				{ return !R.Arrival && R.Impact==0. && (R.Category==FRow::ECategory::Contact ||
					R.Category==FRow::ECategory::Friction || R.Category==FRow::ECategory::Limit) &&
					(R.Seed!=0. || R.Impulse!=0.); }))
			{
				const double ResponseStart=FPlatformTime::Seconds();
				const TArray<double> Used=Servo.Achieved;
				TArray<double> Request;
				for (const auto& A:Servo.All) Request.Add(A.Owner->RequestedMotor[A.Index]);
				if (!Servo.Allocate(Rows,Tau,true,LoadIncrement)) return false;
				double Drift=Servo.Drift;
				if (!Goals.IsEmpty())
				{
					// Re-estimate the response of the allowed motors with the
					// actual non-impact reactions, not just their warm starts.
					// Only a further real projection may apply these torques.
					if (!Actuation.Approach(Servo,Rows,Goals,Tau,true,LoadIncrement)) return false;
					Drift=0.;
					for (int J=0;J<Used.Num();++J)
						Drift=FMath::Max(Drift,FMath::Abs(Servo.Achieved[J]-Used[J]));
				}
				// A normalised motor difference is not an error in the motion.
				// Estimate the extra generalized velocity of this effort on the
				// same constrained mass (including the actual transmission).
				// This affects only the request iteration. A physical projection
				// with its own exact effort is always required for publication.
				bool Settled=false;
				if (Goals.IsEmpty() && Drift>1.e-10)
				{
					TArray<double> Increment,Change;
					Increment.SetNumUninitialized(Used.Num());
					for (int I=0;I<Used.Num();++I) Increment[I]=H*(Servo.Achieved[I]-Used[I]);
					Servo.Response(Increment,Change);
					// A free-inertia correction can be cancelled by an already
					// loaded stop. Estimate the change in motion in its feasible
					// tangent space. This cannot update a reaction, motor or pose.
					if (Distributed)
					{
						struct FStopDelta { const FRow* Row; double Delta; };
						TArray<FStopDelta,TInlineAllocator<24>> Stops;
						for (const auto& C:Rows)
							if (C.LoadedLimit() && C.Effective>0. && C.Response.Num()==Change.Num())
								Stops.Add({&C,0.});
						for (int Pass=0;Pass<3;++Pass)
							for (int I=0;I<Stops.Num();++I)
							{
								auto& X=Stops[(Pass&1)?Stops.Num()-1-I:I];
								const auto& C=*X.Row;
								double D=-C.Dot(Change)/C.Effective;
								if (!C.Bilateral) D=FMath::Max(D,-C.Impulse-X.Delta);
								if (D==0.) continue;
								X.Delta+=D;
								if (!C.ActiveAxes.IsEmpty())
									for (int J:C.ActiveAxes) Change[J]+=D*C.Response[J];
								else
									for (int J=0;J<Change.Num();++J) Change[J]+=D*C.Response[J];
							}
					}
					// Use the integrator's local motion scale on a distributed
					// interface. Independent coordinates do not draw down a
					// single budget just because the mesh is highly articulated.
					const double Budget=Distributed?.0005:.00025;
					double Size=0.;
					for (int I=0;I<Change.Num();++I)
					{
						const auto& Axis=Model.Axes[I];
						const double Scale=Axis.Slide?InvLength[Axis.Node]:1.;
						const double Delta=FMath::Square(FMath::Max(ResponseTime[Axis.Node],H)*Scale*Change[I]);
						Size=Distributed?FMath::Max(Size,Delta):Size+Delta;
						if (Size>Budget*Budget) break;
					}
					Settled=Size<=Budget*Budget;
					if (Settled && !Probe) ++SettledResponses;
				}
				// A trial with approximate reactions cannot take the place
				// of a measured solution, including a stalled one.
				if (Lead) ForecastStart=ForecastDefect=Drift;
				bool Promote=Probe && (Settled || Drift<=1.e-8 || (!Lead && Drift>=ForecastDefect*.8) ||
					Drift<ForecastStart*1.e-3 || Responses>=9);
				if (Distributed && Probe)
				{
					if (Drift<.85*ProbeBest) ProbeStale=0; else ++ProbeStale;
					if (ProbeEffort.IsEmpty() || Drift<ProbeBest) {ProbeBest=Drift;ProbeEffort=Used;ProbeRequest=Request;}
					Promote=Settled || Drift<=1.e-8 || ProbeStale>=2 || Responses>=9;
				}
				if (Probe) ForecastDefect=FMath::Min(ForecastDefect,Drift);
				const bool Improved=Drift<BestResponse;
				if (!Probe)
				{
					if (Drift<.75*BestResponse) StalledResponses=0;
					else ++StalledResponses;
					if (Improved) {BestResponse=Drift;BestEffort=Used;BestRequest=MoveTemp(Request);}
				}
				const bool StopResponse=!Probe && (Settled || Drift<=1.e-10 || StalledResponses>=2 || Responses>=10);
				if (Distributed)
				{
					MeasurePressure=Promote || Responses>=9;
					if (!Probe) {ProbeStale=0;ProbeBest=DBL_MAX;}
				}
				else if ((!Probe || Lead) && Goals.IsEmpty() && Blocked && !StopResponse && Responses==0 && Drift>1.e-7)
				{
					ForecastStart=ForecastDefect=Drift;
					Forecast=true;
					Prediction.Emplace(Rows,Step.Predicted);
					Anchor=Used;
				}
				if (Promote) { Forecast=false;Space=FResponseSpace{}; }
				Forcing=FMath::Clamp(.25*FMath::Sqrt(Drift/FMath::Max(1.e-10,ForecastStart)),.02,.25);
				TArray<double> Coupled;
				const bool Predicted=Goals.IsEmpty() && !Promote && !StopResponse && Improved && (Blocked?
					Space.Predict(Used,Servo.Achieved,Coupled):Servo.PredictReaction(Rows,Used,Coupled));
				if (Predicted && Blocked)
				{
					for (int I=0;I<Coupled.Num();++I)
						Coupled[I]=FMath::Clamp(Coupled[I],Servo.All[I].Low,Servo.All[I].High);
					++Servo.JointPredictions;
				}
				if (Cancelled()) return false;
				if (Predicted) Servo.ProtectSurface(Coupled);
				double Dot=0.;
				if (!Predicted && !StopResponse && LastChange.Num())
					for (int K=0;K<Used.Num();++K) Dot+=(Servo.Achieved[K]-Used[K])*LastChange[K];
				double Alpha=Dot<0.? .5 : 1.;
				if (!Improved) Alpha*=.5;
				if (StopResponse) Servo.MaxCorrection=FMath::Max(Servo.MaxCorrection,BestResponse);
				LastChange.SetNumUninitialized(Used.Num());
				Tau.Init(0.,Model.Axes.Num());
				double Next=0.;
				for (int K=0;K<Used.Num();++K)
				{
					const auto& A=Servo.All[K];
					const double X=Promote?(Distributed?ProbeEffort[K]:Used[K]):StopResponse?BestEffort[K]:Predicted?Coupled[K]:Used[K]+Alpha*(Servo.Achieved[K]-Used[K]);
					LastChange[K]=X-Used[K];
					Next=FMath::Max(Next,FMath::Abs(X-Used[K]));
					Servo.Achieved[K]=X;
					A.Owner->Actual[A.Index]=A.Rating*X;
					if (Promote) A.Owner->RequestedMotor[A.Index]=Distributed?ProbeRequest[K]:Request[K];
					else if (StopResponse) A.Owner->RequestedMotor[A.Index]=BestRequest[K];
					for (const auto& G:A.Owner->Motors[A.Index].Gears) Tau[G.Coordinate]+=A.Rating*X*G.Ratio;
				}
				for (const auto& A:Servo.All)
					for (const auto& G:A.Owner->Motors[A.Index].Gears)
						A.Owner->Output[G.Coordinate]=Tau[G.Coordinate];
				DriveMS+=1000.*(FPlatformTime::Seconds()-ResponseStart);
				if (StopResponse) RetainResponse=true; else if (!Promote) ++Responses;
				if (Next>0. || Probe)
				{
					++Servo.Corrections;
					// The next projection has the identical material rows.
					// Carry the integrated reactions, never the old velocity.
					if (Wide && (!Probe || Distributed)) for (auto& R:Rows) R.Seed=R.Impulse;
					State=Checkpoint;
					// No endpoint has been sampled. Advance refreshed only
					// the centroid correction trees. Restore that same set
					// before resetting the per-trial boundary flags.
					Step.Kinematics(Model,State,FStep::EKinematics::Unloaded);
					SameRows=true;
					for (auto& F:Step.Free) F.Boundary=false;
					continue;
				}
			}
			if (Probe)
			{
				Forecast=false;
				MeasurePressure=true;
				SameRows=true;
				for (auto& F:Step.Free) F.Boundary=false;
				continue;
			}
			if (!Nonlinear && Step.WithinResolution && Geometry.Patches.IsEmpty() && Geometry.Adjacent.IsEmpty()) break;
			const double CheckStart=FPlatformTime::Seconds();
			Locate(End);
			Tangent.Reset();
			Miss=0.;
			for (auto& Rig:Rigs) if (!Rig->Bound(At,End,H,true,Tangent,Miss))
			{
				// The very same definition and end-time signals evaluated on
				// the accepted state. Only the integrated trial pose changed.
				// Keep authored input errors on the initial evaluation path.
				if (Issue.Code!=TEXT("invalid_bone_rule")) return false;
				Trial(Trace.First,TEXT("trial_coordinates"),Step.Residual,true);
				FRational Middle;
				if (H>1.e-9 && Split(At,End,1,2,Middle) && Middle>At && Middle<End)
				{
					++Substeps; Outcome=FTrialLedger::Coordinates;
					State=Checkpoint;
					Issue={};
					PhysicsMS+=1000.*((BeginDrive-Start)+(FPlatformTime::Seconds()-EndDrive));
					++Refinement;
					Cut=Middle;
					return true;
				}
				Trial(Trace.Last,TEXT("trial_coordinates"),Step.Residual,true);
				FString Info=FString::Printf(TEXT("Integrated trial outside joint coordinates at %.12g s, dt %.9g s. %s"),At.AsDouble(),H,*Issue.Message);
				TArray<FString> Source{TEXT("physics_scene")};
				for (const auto& Actor:Rigs)
					for (const auto& KV:Actor->Joints.LockEntries)
					{
						const auto& Incoming=KV.Value;
						if (At.AsDouble()!=Incoming.Start || FMotionResolution::EntryRatio(Incoming.Offset.Size(),Incoming.Angle.Size())<=1.) continue;
						const auto& Key=Actor->Joints.Links[KV.Key].Input.Source;
						if (!Key.IsEmpty()) Source=Key;
						Info+=FString::Printf(TEXT(" Incoming %s gap %.9g m, %.9g rad."),*FString::Join(Key,TEXT(".")),Incoming.Offset.Size(),Incoming.Angle.Size());
					}
				return Fail(Issue,Info+TEXT(" No lock conflict proven. Inspect physical_replay for the incoming state and lock entries."),MoveTemp(Source),TEXT("animation_physics_numerical"));
			}
			double Fraction=0.;
			for (const auto& Rig:Rigs) Fraction=FMath::Max(Fraction,Rig->EndFraction);
			if (Fraction>1.)
				for (auto& Rig:Rigs) if (!Rig->Linearize(H,Tangent)) return false;
			// The integration defect in a loaded surface and the curved
			// joint boundary come from the SAME predicted pose. Updating
			// one only after the other had converged frequently left the
			// surface uncorrected on articulated systems.
			// Motor probes never sampled an endpoint. Count only visits to
			// the true endpoint against the surface and joint refit budgets.
			const int Pass=GeometryChecks++;
			const bool Refit=Contacts.Refit(*this,Geometry,H,Pass);
			TrialMS+=1000.*(FPlatformTime::Seconds()-CheckStart);
			if (Fraction<=1.)
			{
				if (Refit)
				{
					SameRows=true;
					// Refit changes a surface RHS only. Preserve even the
					// curved reactions in their most recent local normal.
					for (auto& Row:Rows) Row.Seed=Row.Impulse;
					State=Checkpoint;
					Locate(At);
					for (auto& F:Step.Free) F.Boundary=false;
					continue;
				}
				AtEnd=true;
				break;
			}
			++Refinements;
			Trial(Trace.First,TEXT("constraint_relinearization"),Miss,true);
			if (!Nonlinear || (Pass>1 && Fraction>=Best*.99999) || Pass>=9)
			{
				FRational Middle;
				if (H>1.e-9 && Split(At,End,1,2,Middle) && Middle>At && Middle<End)
				{
					++Substeps; Outcome=FTrialLedger::Limits;
					State=Checkpoint;
					PhysicsMS+=1000.*((BeginDrive-Start)+(FPlatformTime::Seconds()-EndDrive));
					++Refinement;
					Cut=Middle;
					return true;
				}
				Trial(Trace.Last,TEXT("precision_exhausted"),Miss,true);
				if (Nonlinear) State=Checkpoint;
				// No conflict certificate here. A nonfinite or nonconverging
				// numerical method cannot declare the requested pose impossible.
				FString Where;
				for (const auto& A:Rigs)
				{
					if (A->EndFraction<Fraction) continue;
					const auto& Program=*A->Part.Program;
					if (A->Joints.Error/FMotionResolution::Distance>=Fraction) {Where=A->Part.Clip->Alias+TEXT(".attachments.")+A->Joints.ErrorAt();break;}
					int Stencil=INDEX_NONE;
					double PartFraction=0.;
					A->Lines.Violation(Program,*A->Rules,&Stencil,&PartFraction);
					if (Stencil<0) continue;
					const auto& R=Program.Rules[Stencil];
					Where=A->Part.Clip->Alias+TEXT(".")+FString::Join(R.SharedSource?*R.SharedSource:R.Source,TEXT("."));
					break;
				}
				return Fail(Issue,FString::Printf(TEXT("Constraint integration lost precision at %.9g s (gap %.9g, %s). No lock conflict proven."),
					At.AsDouble(),Miss,*Where),{TEXT("physics_scene")},TEXT("animation_physics_numerical"));
			}
			Best=FMath::Min(Fraction,Best);
			State=Checkpoint;
			Locate(At);
			// Restore the same material witnesses at the same left state.
			// Their Jacobians and the inertia factor have not changed. Warm
			// starts are impulses, never edits to the candidate velocity.
			const int Joints=Tangent.Num();
			Contacts.MoveContacts(Rows,Tangent);
			if (Rows.Num()==Tangent.Num())
				for (int I=0;I<Joints;++I)
				{
					const auto& Before=Rows[I];
					auto& After=Tangent[I];
					if (Before.Category!=After.Category || After.J.IsEmpty()) continue;
					if ((After.Region && Before.Region==After.Region) || (After.Envelope && After.Envelope==Before.Envelope))
					{
						After=MoveTemp(Rows[I]);
						After.Seed=After.Impulse;
					}
					else if (!After.Region && After.J.Num()==Before.J.Num() && !After.J.IsEmpty() &&
						After.J[0].Column==Before.J[0].Column && After.Bilateral==Before.Bilateral)
						After.Seed=Before.Impulse;
				}
			SameRows=Step.Anchors.IsEmpty() && !Tangent.ContainsByPredicate([](const FRow& R){return R.Category==FRow::ECategory::Lock;});
			Swap(Rows,Tangent);
			if (!SameRows)
			{
				Step.Constrain(Model,Rows);
				for (auto& Row:Rows) Row.Effective=-1.;
			}
			// Mass and efforts are frozen at the same left state. Only the
			// end-surface tangents changed. Restore per-attempt boundary flags.
			for (auto& F:Step.Free) F.Boundary=false;
		}
		if (!Model.Sheets.IsEmpty())
		{
			Locate(End);
			double R=0.;
			if (!Step.Sheet.Valid || !Step.Sheet.Converged ||
				!Step.Sheet.Move(Model,Step,State,R) || R>1.e-3)
			{
				State=Checkpoint;
				if (FNativePhase::Cancelled()) return false;
				FRational Middle;
				if (H>1.e-9 && Split(At,End,1,2,Middle) && Middle>At && Middle<End)
				{
					Cut=Middle;
					++Substeps;
					++Refinement;
					Outcome=FTrialLedger::Drift;
					return true;
				}
				return Fail(Issue,FString::Printf(TEXT("Unresolved thin-surface tangent at %.12g s (dt %.12g s, metric error %.12g, %s)."),At.AsDouble(),H,R,*Step.Sheet.Explain(Model,Step)),
					{TEXT("physics_scene")},TEXT("animation_physics_numerical"));
			}
		}
		if (Measure)
			for (const auto* D:Machines)
			{
				Quality.Saturated.Add(-1);
				for (int I=0;I<D->Actual.Num();++I)
					if (FMath::Abs(D->Actual[I]-D->RequestedMotor[I])>1.e-10 &&
						(D->Actual[I]>=D->High[I]-1.e-10 || D->Actual[I]<=D->Low[I]+1.e-10))
						Quality.Saturated.Add(2*I+(D->Actual[I]<0.?1:0));
			}
		if (H>1.e-9 && RefineTransition(false)) return true;
		bool ClearSweep=false;
		if (Geometry.Enabled)
		{
			// Stop reactions can invalidate support on mesh pairs and
			// fixed supports. Cut these trials before the mesh sweep.
			// For a moving primitive its next feature may arrive first,
			// so try the event time before bisection. Neither order can
			// accept a step without both the sweep and support checks.
			int PendingBalance=INDEX_NONE;
			double BalanceError=0.;
			auto Bisect=[&](bool Balance)
			{
				FRational Middle;
				if (Split(At,End,1,2,Middle) && Middle>At && Middle<End)
				{
					if (Balance)
					{
						const int I=PendingBalance;
						const double D=BalanceError;
						const FRow& R=Rows[Contacts.WitnessRow(I)];
						const auto& Patch=Contacts.MaterialRows()[I].State;
						auto& Stats=LoadedRetries.FindOrAdd(FIntPoint(Geometry.Proxies[Patch.A].Body,Geometry.Proxies[Patch.B].Body));
						++(D<0.?Stats.Opening:Stats.Closing);
						Stats.MaxGap=FMath::Max(Stats.MaxGap,R.SupportError(D)*H);
						Stats.First=FMath::Min(Stats.First,At.AsDouble());
						Stats.Last=FMath::Max(Stats.Last,At.AsDouble());
						Stats.MinH=FMath::Min(Stats.MinH,H);
					}
					// Retry the same left state with smaller intervals. No transfer
					// of load, restitution, pulse or history on this discarded step.
					State=Checkpoint;
					++Substeps;
					++Refinement;
					Outcome=Balance?FTrialLedger::Support:FTrialLedger::Drift;
					PhysicsMS+=1000.*((BeginDrive-Start)+(FPlatformTime::Seconds()-EndDrive));
					Cut=Middle;
					return true;
				}
				return false;
			};
			if (H>1.e-9)
			for (int I=0;I<Contacts.MaterialRows().Num();++I)
			{
				const FRow& R=Rows[Contacts.WitnessRow(I)];
				if (R.Impulse<=R.Impact || R.Compliant()) continue;
				const double D=R.Error(State,H,Step.Predicted);
				if (R.NeedsSupportClosure(D,H))
				{
					PendingBalance=I;
					BalanceError=D;
					if (!R.MovingPrimitive && Rows.ContainsByPredicate([](const FRow& Q){return Q.LoadedLimit();}) &&
						Bisect(true)) return true;
					break;
				}
			}
			if (!AtEnd) Locate(End);
			const double SweepStart=FPlatformTime::Seconds();
			if (Geometry.Reuse) Geometry.Reuse->Begin(At,End);
			// A verified interior event invalidates this entire proposed
			// trajectory. Let the first batch skip the second only when this
			// very clock will cut. An accepted step always runs both batches.
			double F=1.,Seconds=0.;
			FRational Impact;
			bool Secant=false;
			auto CanCut=[&](const FCrossing& Event)
			{
				if (Event.A<0) return false;
				Secant=false;
				F=ImpactFraction(Event,H,Secant);
				Seconds=At.AsDouble()+F*H;
				const double Over=FMath::Max(0.,(1.-Event.Fraction)*Event.Advance-Event.Offset);
				if ((1.-F)*H<=1.e-9 && Over<=FContactGeometry::DistanceEpsilon && !Event.Uncertain) return false;
				return FSwitchTime::Earlier(At,End,F,Impact);
			};
			const auto Hit=Geometry.Sweep(*this,H,CanCut);
			ClearSweep=Hit.A<0 && !Hit.Uncertain && Hit.AdditionalEntry==0.;
			SweepMS+=1000.*(FPlatformTime::Seconds()-SweepStart);
			Indeterminate+=Hit.Uncertain;
			if (Hit.A>=0)
			{
				const bool Interior=CanCut(Hit);
				Secants+=Secant;
				LastProbe=Hit;
				ProbeStep=H;
				if (Interior)
				{
					Trial(Trace.First,TEXT("impact_split"),H*(1.-F),true);
					State=Checkpoint;
					const double PairSpeed=Model.Bodies[Geometry.Proxies[Hit.A].Body].Material.Threshold(
						Model.Bodies[Geometry.Proxies[Hit.B].Body].Material,RestitutionSpeed);
					Contacts.Classify(*this,Geometry,Hit,H,PairSpeed,RetryCount>0);
					const auto& Rigid=Geometry.Proxies[Hit.A];
					if (Rigid.Skin<0 && Geometry.Proxies[Hit.B].Skin>=0 && Sites[Rigid.Site].Mode==EBase::Fixed)
					{
						++SupportCuts;
						const double Depth=Hit.Fraction*Hit.Advance+Hit.Offset+.55*FContactGeometry::DistanceEpsilon;
						NearCuts+=Depth<=16.*FContactGeometry::DistanceEpsilon;
						SlowCuts+=Hit.Initial<=PairSpeed;
						LoadedCuts+=Contacts.History.ContainsByPredicate([&](const FLoadPatch& P){return P.A==Hit.A && P.B==Hit.B;});
						RestingCuts+=Geometry.Patches.ContainsByPredicate([&](const FTouch& P){return P.A==Hit.A && P.B==Hit.B;});
					}
					if (Rigid.Skin>=0 && Geometry.Proxies[Hit.B].Skin>=0)
					{
						const FIntPoint Pair(Hit.A,Hit.B);
						auto& Counters=MeshCuts.FindOrAdd(Pair);
						++Counters.Cuts;
						Counters.Loaded+=Contacts.History.ContainsByPredicate([&](const FLoadPatch& P){return P.A==Hit.A && P.B==Hit.B;});
						Counters.Touching+=Geometry.Patches.ContainsByPredicate([&](const FTouch& P){return P.A==Hit.A && P.B==Hit.B;});
						Counters.Slow+=FMath::Abs(Hit.Initial)<=PairSpeed;
						Counters.Retry+=RetryCount!=0;
					}
					CutMS+=1000.*(FPlatformTime::Seconds()-Start);
					CutSolveMS+=AdvanceMS-PreSolve;
					CutGatherMS+=GatherMS-PreGather;
					CutSweepMS+=SweepMS-PreSweep;
					CutTrials+=Step.Calls-PreTrials;
					if (Geometry.Proxies.IsValidIndex(Hit.B))
						++CutsByNode.FindOrAdd(FIntVector(Geometry.Proxies[Hit.A].Node,Geometry.Proxies[Hit.B].Node,0));
					++ImpactSteps;
					Outcome=Hit.Uncertain?FTrialLedger::IndeterminateHit:FTrialLedger::Impact;
					++RetryCount;
					const FProbe Info{H,Hit.Fraction,Hit.Advance,Hit.Initial,F,Hit.A,Hit.B,Hit.FaceA,Hit.FaceB};
					if (Probes.Num()<6) Probes.Add(Info); else Probes.Last()=Info;
					if (RetryCount>PeakRetries)
					{
						PeakRetries=RetryCount;
						PeakRetryTime=At.AsDouble();
						PeakProbes=Probes;
					}
					PhysicsMS+=1000.*((BeginDrive-Start)+(FPlatformTime::Seconds()-EndDrive));
					Cut=Impact;
					return true;
				}
				if (H*(1.-F)>1.01e-9 && H>1.01e-9)
				{
					State=Checkpoint;
					return Fail(Issue,FString::Printf(TEXT("Could not resolve physical event at %.12g s on this clock."),Seconds),
						{TEXT("physics_scene")},TEXT("animation_physics_numerical"));
				}
			}
			const bool Excess=Hit.AdditionalEntry>FRow::SupportDrift;
			if (H>1.e-9 && (PendingBalance!=INDEX_NONE || Excess) &&
				Bisect(PendingBalance!=INDEX_NONE && !Excess)) return true;
		}
		if (EstimateStep(At,End,H,Cut))
		{
			Outcome=FTrialLedger::Estimate;
			State=Checkpoint;
			PhysicsMS+=1000.*((BeginDrive-Start)+(FPlatformTime::Seconds()-EndDrive));
			return true;
		}
		if (Frontier && !Frontier->Stage(At,End,Geometry.SweptHull(Sites.Num()-Scenery))) return false;
		if (Geometry.Enabled)
		{
			ObserveArrival();
			PendingHit=RetryCount?LastProbe:FCrossing{};
			Contacts.Commit(*this,Geometry,H,At);
			if (Geometry.Reuse && ClearSweep) Geometry.Reuse->Accept();
			if (H<1.e-6) { ++ShortSteps; ShortUnloaded+=Contacts.History.IsEmpty(); }
			double Load=0.;
			for (const auto& Contact:Contacts.History) Load+=Contact.Impulse;
			if (Load>PeakLoad)
			{
				PeakLoad=Load;
				Peak=ReadStep(State,End.AsDouble(),true,true);
			}
		}
		if (Nonlinear || Geometry.Enabled)
		{
			MaxMiss=FMath::Max(MaxMiss,Miss);
			// The independent replay starts from the left prescription too.
			for (const auto& S:Sites) if (S.Mode==EBase::Prescribed)
			{
				auto& L=Model.Links[S.Base];
				S.Sample(At,L.Rest,L.Velocity);
			}
			for (const auto& L:Surfaces) L.Sample(Model,At);
		}
		ObserveRate(At.AsDouble(),H);
		PreviousStep=H;
		HeldStops.Reset();
		for (int I=0;I<Rows.Num();++I)
		{
			const auto& R=Rows[I];
			if (R.Impulse>0. && R.Category==FRow::ECategory::Limit && !R.Bilateral && (R.Region || R.J.Num()==1) && !R.J.IsEmpty())
			{
				int K=0;
				for (int J=1;J<R.J.Num();++J)
					if (FMath::Abs(R.J[J].Value)>FMath::Abs(R.J[K].Value)) K=J;
				HeldStops.Add({I,R.J[K].Column,R.Impulse,R.J[K].Value,K,R.Region!=nullptr});
			}
			if (R.Category==FRow::ECategory::Lock || R.Category==FRow::ECategory::Retained)
			{
				LockRows++;
				BoundaryWork+=R.BoundarySpeed*R.Impulse;
				if (R.Category==FRow::ECategory::Retained && R.J.Num()==1)
				{
					if (Reactions.IsEmpty()) Reactions.SetNum(Model.Axes.Num());
					auto& Load=Reactions[R.J[0].Column];
					Load.Net+=R.Impulse;
					Load.Absolute+=FMath::Abs(R.Impulse);
					Load.Work+=R.BoundarySpeed*R.Impulse;
				}
			}
			if (R.Effective>=0.) ++Evaluated;
			else ++Dormant;
		}
		if (Measure)
		{
			if (Measure->Tape || ArrivalProbe)
			{
				TArray<FObservationRow> Targets;
				for (const auto& A:Rigs)
				{
					Targets.Append(A->Joints.Incoming);
					Measure->ObserveArrival(A->Joints.Incoming,A->Joints.IncomingKeys,At.AsDouble());
				}
				if (ArrivalProbe && At.AsDouble()<Control.End &&
					Rows.ContainsByPredicate([](const FRow& R){return R.Impact>0.;}))
					Measure->LastImpactLead=Control.End-At.AsDouble();
				if (Measure->Sweep && Measure->Tape)
				{
					// An embedded full-step estimate and a restartable edge
					// may still own this exact incoming tangent state.
					if (!Measure->Sweep.IsUnique()) Measure->Sweep=MakeShared<FArrivalSweep>(*Measure->Sweep);
					auto& A=*Measure->Sweep;
					auto& Tape=*Measure->Tape;
					const double T=FPlatformTime::Seconds();
					A.Observe(Targets);
					FWindowSlice Slice;
					if (Tape.Valid) Tape.Valid=Slice.Build(Servo,Rows,Actuation,At.AsDouble(),false,&A);
					Tape.Elapsed+=FPlatformTime::Seconds()-T;
					++Measure->TapeSteps;
				}
				else if (Measure->Tape) Measure->Tape->Record(Measure->TapeSteps++,Servo,Rows,Actuation,At.AsDouble(),Targets);
			}
			if (Measure->Steps==0 && !Measure->Periodic.IsEmpty())
				for (const auto& Rig:Rigs) Measure->Observe(Rig->Owner,Rig->Drive,true);
			Measure->Accept(*this,Geometry,Contacts,Quality,H,AvoidOwners);
		}
		if (!Reference.Nodes.IsEmpty())
			for (auto& A:Rigs) if (A->Aid.Owner>=0)
				A->Aid.Commit(*this,Contacts,Geometry,Nominal,Checkpoint,A->Drive,End.AsDouble(),H);
		External.Commit();
		for (auto& A:Rigs) A->After();
		PhysicsMS+=1000.*((BeginDrive-Start)+(FPlatformTime::Seconds()-EndDrive));
		return !Verify || Replay(H);
	}

	TSharedPtr<FAccepted> Save(int IndexAt) const
	{
		auto Mark=MakeShared<FAccepted>();
		Mark->Index=IndexAt;
		Mark->CostEpoch=CostEpoch;
		Mark->Integrated=Integrated;
		Mark->IntegratedMS=IntegratedMS;
		Mark->Stats=*this;
		Mark->Contacts=Contacts;
		Mark->Geometry=Geometry;
		Mark->Swept=Geometry.SweptLinks;
		Mark->IslandStats=Step;
		Mark->Islands=Step.Islands;
		Mark->Playback=PlaybackState;
		Mark->FirstTrial=Trace.First;
		for (int32 I=0;I<FStep::NumStages;++I) Mark->Pressure[I]=Step.PressureChanges[I];
		for (const auto& S:External.Sources) Mark->Totals.Add(S.Name,static_cast<const FSourceTotals&>(S));
		for (const auto& Rig:Rigs)
		{
			auto& D=Mark->Drives.AddDefaulted_GetRef();
			D.Stats=Rig->Stats;
			D.Guide=Rig->Joints;
			D.Help=Rig->Aid.Committed;
			D.Actions=Rig->ActionNames;
			D.Predicted=Rig->Predicted;
			D.RateResponses=Rig->RateResponses;
			D.Gains=Rig->Drive.Accepted;
			for (int I=0;I<Rig->Holds.Num();++I)
			{
				const auto& H=Rig->Holds[I];
				if (H.Captured) D.Entries.Add({I,H.Captured->Window.Begin,H.Entry});
			}
			for (int I=0;I<Rig->Joints.Links.Num();++I)
				if (Rig->Joints.Links[I].Captured) D.Latches.Emplace(I,Rig->Joints.Links[I].Rest);
		}
		return Mark;
	}

	void Restore(const FAccepted& Mark)
	{
		static_cast<FPassStats&>(*this)=Mark.Stats;
		if (Mark.CostEpoch==CostEpoch) { Integrated=Mark.Integrated; IntegratedMS=Mark.IntegratedMS; }
		static_cast<FContactMemory&>(Contacts)=Mark.Contacts;
		static_cast<FSurfaceStats&>(Geometry)=Mark.Geometry;
		Geometry.SweptLinks=Mark.Swept;
		static_cast<FIslandStats&>(Step)=Mark.IslandStats;
		Step.Islands=Mark.Islands;
		PlaybackState=Mark.Playback;
		Trace.First=Mark.FirstTrial;
		for (int32 I=0;I<FStep::NumStages;++I) Step.PressureChanges[I]=Mark.Pressure[I];
		for (auto& S:External.Sources)
		{
			// A previously recorded prefix can predate an added, removed
			// or re-ordered source. Never transport impulse totals by slot.
			static_cast<FSourceTotals&>(S)=Mark.Totals.FindRef(S.Name);
			S.Pending=false;
		}
		for (int I=0;I<Rigs.Num();++I)
		{
			auto& Rig=*Rigs[I];
			const auto& D=Mark.Drives[I];
			Rig.Stats=D.Stats;
			Rig.ResumeControls(D);
			static_cast<FGuideStats&>(Rig.Joints)=D.Guide;
			Rig.Predicted=D.Predicted;
			Rig.RateResponses=D.RateResponses;
			for (auto& Hold:Rig.Holds) Hold.Captured=nullptr;
			for (auto& L:Rig.Joints.Links)
			{
				L.Live=false;
				L.Captured=false;
			}
			for (const auto& Entry:D.Entries)
			{
				auto& H=Rig.Holds[Entry.Index];
				for (const auto* R:H.Ranges)
					if (R->Window.Begin==Entry.Start) { H.Captured=R; H.Entry=Entry.Value; break; }
			}
			for (const auto& Pair:D.Latches)
			{
				auto& L=Rig.Joints.Links[Pair.Key];
				L.Captured=true;
				L.Rest=Pair.Value;
			}
		}
	}

	// Keep the most expensive physical intervals, including a partial
	// one if the user cancelled it. Do not expand every sample into JSON.
	struct FIntervalCost
	{
		double At=0.,End=0.,Ms=0.,Solve=0.,Gather=0.,Sweep=0.;
		int64 Tried=0,Cuts=0,Refits=0,Corrections=0;
		FTrialLedger Accounting{};
	};
	TArray<FIntervalCost,TInlineAllocator<4>> Costliest;
	FIntervalCost Phases[8]{};
	// Emit every interior request from the accepted drift. There are no
	// additional solves, controller updates, or transferable prefix states.
	// A rewound pair of half steps rewrites exactly the same destinations.
	FPhysicalSchedule Schedule;
	int PageBegin=0,PageEnd=0;
	TArray<FFrameState> Page;
	FHistory* Recording=nullptr;
	void ObserveInside(FRational At,FRational End)
	{
		const auto Sample=[&](FRational Time,FState& Out)
		{
		const bool Exact=Time==End;
		if (Exact) Out=State;
		else
		{
			const double D=Duration(At,Time);
			const double H=Duration(At,End);
			Out=Checkpoint;
			FStep::Drift(Model,Out,Step.Predicted,D);
			Out.V=Step.Predicted;
			// The free-root centroid correction changes translation.
			// Follow the same chord as the certified geometric sweep.
			for (int K=0;K<Model.Axes.Num();++K) if (Model.Axes[K].Slide)
				Out.Q[K]=FMath::Lerp(Checkpoint.Q[K],State.Q[K],D/H);
		}
		};
		if (Recording) Recording->Collect(At,End,Contacts.History,Sample);
		if (PageBegin>=PageEnd) return;
		int I=PageBegin;
		if (Clock[I]<=At) I=Algo::UpperBound(Clock,At);
		for (;I<PageEnd && Clock[I]<=End;++I)
		{
			auto& Frame=Page[I-PageBegin];
			FState& Out=Frame;
			Sample(Clock[I],Out);
			Frame.Patches=Contacts.History;
			Frame.Response.Reset();
			if (I%TraceStride==0)
			{
				// Evaluate the witness on the observed pose without changing
				// the cached dynamic factors of the accepted step.
				DensePose.Kinematics(Model,Out);
				Swap(Step.World,DensePose.World);
				Frame.Response=ReadStep(Out,Clock[I].AsDouble(),true,true);
				Swap(Step.World,DensePose.World);
			}
		}
	}
	FStep DensePose;
	bool Interval(int I)
	{
		if (I>PageEnd || I<=PageBegin)
		{
			PageBegin=I;
			PageEnd=I;
			while (!Schedule.Restartable(PageEnd)) ++PageEnd;
			if (PageEnd==I) return AdvanceInterval(I,I);
			Page.SetNum(PageEnd-I+1);
			if (!AdvanceInterval(I,PageEnd)) return false;
			auto& Terminal=Page.Last();
			static_cast<FState&>(Terminal)=State;
			Terminal.Patches=MoveTemp(Contacts.History);
			Terminal.Response=MoveTemp(Observation);
			for (auto& Sample:Page) Sample.Events.Reset();
			int Read=I;
			for (auto& Event:Contacts.Transitions)
			{
				while (Read<PageEnd && Clock[Read]<Event.Time) ++Read;
				Page[Read-I].Events.Add(MoveTemp(Event));
			}
		}
		auto& Frame=Page[I-PageBegin];
		State=MoveTemp(static_cast<FState&>(Frame));
		Contacts.History=MoveTemp(Frame.Patches);
		Contacts.Transitions=MoveTemp(Frame.Events);
		Observation=MoveTemp(Frame.Response);
		return true;
	}
	bool AdvanceInterval(int StartEdge,int I)
	{
		const auto Started=FPlatformTime::Seconds();
		FIntervalCost Window{Clock[StartEdge-1].AsDouble(),Clock[I].AsDouble(),0.,AdvanceMS,GatherMS,SweepMS,
			Attempts,int64(ImpactSteps),Contacts.RefitPasses,int64(SupportCuts)};
		const auto Before=Ledger;
		const bool Done=EvaluateInterval(StartEdge,I);
		Window.Accounting=Ledger;
		Window.Accounting.Add(Before,-1);
		Window.Ms=1000.*(FPlatformTime::Seconds()-Started);
		Window.Solve=AdvanceMS-Window.Solve;
		Window.Gather=GatherMS-Window.Gather;
		Window.Sweep=SweepMS-Window.Sweep;
		Window.Tried=Attempts-Window.Tried;
		Window.Cuts=ImpactSteps-Window.Cuts;
		Window.Refits=Contacts.RefitPasses-Window.Refits;
		Window.Corrections=SupportCuts-Window.Corrections;
		if (!Done) Window.End=Step.AtSeconds;
		// Report aggregate cost for the full covered span, not only the
		// slowest frames. Include retries and any window-refinement work.
		auto& Phase=Phases[int64(I-1)*UE_ARRAY_COUNT(Phases)/(Clock.Num()-1)];
		Phase.At=Phase.Tried?FMath::Min(Phase.At,Window.At):Window.At;
		Phase.End=FMath::Max(Phase.End,Window.End);
		Phase.Ms+=Window.Ms;
		Phase.Solve+=Window.Solve;
		Phase.Gather+=Window.Gather;
		Phase.Sweep+=Window.Sweep;
		Phase.Tried+=Window.Tried;
		Phase.Accounting.Add(Window.Accounting);
		Phase.Cuts+=Window.Cuts;
		Phase.Refits+=Window.Refits;
		Phase.Corrections+=Window.Corrections;
		if (Costliest.Num()<4 || Window.Ms>Costliest.Last().Ms)
		{
			if (Costliest.Num()==4) Costliest.Pop(EAllowShrinking::No);
			Costliest.Add(Window);
			Costliest.Sort([](const auto& A,const auto& B){return A.Ms>B.Ms;});
		}
		return Done;
	}

	bool EvaluateInterval(int StartEdge,int I)
	{
		Contacts.Transitions.Reset();
		PeakLoad=0.;
		Peak.Reset();
		for (auto& A:Rigs)
			if (!A->Tile.Prime(A->Part,Schedule.Steps,Schedule.StepFor[I],MaxStep)) return false;
		const auto Right=Clock[I],Left=Clock[StartEdge-1];
		const double Seconds=Right.AsDouble()-Left.AsDouble();
		const double Requested=Seconds/MaxStep;
		if (Requested>=double(MAX_int32) || !(Seconds>0.))
			return Bad({},TEXT("min_step_hz"),TEXT("Physical event time is not representable."));
		const int Count=FMath::Max(1,FMath::CeilToInt(Requested-1.e-10));
		for (int J=0;J<Count;++J)
		{
			FRational At;
			if (!Split(Left,Right,J,Count,At)) return Bad({},TEXT("participants"),TEXT("Physical clock overflow."));
			FRational End;
			if (!Split(Left,Right,J+1,Count,End) || !Integrate(At,End)) return false;
		}
		SampleEdge(I);
		return true;
	}

	TOptional<FWindowFit> Fit;
	FWindowMeasure* Measure=nullptr;
	bool ArrivalProbe=false;
	TArray<int32> AvoidOwners;
	FCommandWindow Control;

	// Keep all mutable integration state at the accepted common left edge.
	// Output is sampled only once, after selecting a replay. No downstream
	// trial can consume the final state or contact cache of another trial.
	bool Refine(TArray<FFrameState>& Chosen)
	{
		TMap<int32,FTransform> Cycles;
		bool Joint=false,Consider=false,Enabled=false;
		if (Settings && Settings->HasField(TEXT("refine")) && !Settings->TryGetBoolField(TEXT("refine"),Enabled))
			return Bad({},TEXT("refine"),TEXT("Use a boolean to enable the optional drive response pass."));
		bool Tune=Enabled;
		bool Approach=false;
		for (const auto& R:Rigs)
		{
			Joint|=!R->Drive.Motors.IsEmpty();
			R->Joints.PrepareApproach=R->Joints.Links.ContainsByPredicate([](const auto& L){return L.Input.ExplicitLock && !L.Input.Keep;});
			Approach|=R->Joints.PrepareApproach;
			if (R->Part.Loop)
			{
				Cycles.Add(R->Owner,Metric(*R->Part.Loop));
				Tune|=R->Part.Periodic;
			}
			if (R->Part.Clip->AutoAvoidance)
			{
				AvoidOwners.Add(R->Owner);
				if (Geometry.Clearances.IsEmpty()) Geometry.Clearances.Init(0.,Sites.Num());
				Geometry.Clearances[R->Owner]=R->Part.Clip->TargetContactGapCm.Get(0.)*.01;
			}
		}
		Consider=!AvoidOwners.IsEmpty();
		if (!Approach && !Tune && Cycles.IsEmpty() && !Consider) return true;
		if (!Cycles.IsEmpty())
			for (int I=0;I<Sites.Num();++I)
				if (!Sites[I].Skeleton && Sites[I].Mode==EBase::Free) Cycles.Add(I,FTransform::Identity);
		auto& Window=Fit.Emplace();
		Window.Avoiding=Consider;
		const FState Initial=State;
		int First=0;
		Control.Begin=Clock[0].AsDouble();
		Control.End=Clock.Last().AsDouble();
		if (Settings && Settings->HasField(TEXT("refine_range")))
		{
			const TArray<TSharedPtr<FJsonValue>>* Range=nullptr;
			FRational A,B;
			if (!Settings->TryGetArrayField(TEXT("refine_range"),Range) || Range->Num()!=2 ||
				!ReadTime((*Range)[0],A) || !ReadTime((*Range)[1],B) || A>=B)
				return Bad({},TEXT("refine_range"),TEXT("Use [start,end] on the Sequence clock."));
			Control.Begin=FMath::Max(Control.Begin,A.AsDouble());
			Control.End=FMath::Min(Control.End,B.AsDouble());
			First=FMath::Clamp(Algo::UpperBound(Clock,A)-1,0,Clock.Num()-1);
			while (First>0 && !Schedule.Restartable(First)) --First;
		}
		TArray<double> Nodes;
		double EarliestLock=DBL_MAX;
		int32 Motors=0;
		for (auto& A:Rigs)
		{
			Motors+=A->Drive.Motors.Num();
			for (const auto& E:A->Part.Edges) Nodes.Add(E.AsDouble());
			for (const auto* T:A->Part.Tracks)
			{
				const auto& Range=T->Path->Use.Range;
				Nodes.Add(Range.Begin.AsDouble());Nodes.Add(Range.End.AsDouble());
			}
			for (const auto& L:A->Joints.Links) if (L.Input.ExplicitLock)
			{
				Nodes.Add(L.Input.Window.Begin.AsDouble());
				Nodes.Add(L.Input.Window.End.AsDouble());
				if (!L.Input.Keep)
				{
					const double Goal=L.Input.Window.Begin.AsDouble();
					EarliestLock=FMath::Min(EarliestLock,Goal);
					// Smooth response and force saturation act on distinct
					// time scales near a new hard boundary. Keep common knots
					// across rows and preserve the zero envelope at the end.
					for (double Lead:{.05,.025,.0125,.00625,.003125})
						if (Goal-Lead>Control.Begin && Goal-Lead<Control.End) Nodes.Add(Goal-Lead);
				}
			}
		}
		// Future locks influence only their incoming trajectories. Do not build
		// a dense derivative tape for the entire prefix, or recompute the
		// unobserved future while restoring the incoming state.
		const bool Stateful=Rigs.ContainsByPredicate([](const auto& R){return R->HasPrediction || R->Part.Unversioned;});
		const bool IncomingOnly=Approach && !Tune && !Consider && Cycles.IsEmpty() && !Stateful;
		int Last=Clock.Num()-1;
		bool ObserveAtEnd=false;
		TArray<int> Starts;
		const int SourceBegin=First;
		if (IncomingOnly)
		{
			int FirstTarget=Last,LastTarget=-1;
			for (const auto& R:Rigs) for (const auto& L:R->Joints.Links)
			{
				const auto& C=L.Input;
				if (!C.ExplicitLock || C.Keep) continue;
				for (int I=Algo::LowerBound(Clock,C.Window.Begin);I<Last && C.Window.Contains(Clock[I]);++I)
				{
					if (L.Group>=0 && !R->Part.Groups[L.Group].Contains(Clock[I])) continue;
					FirstTarget=FMath::Min(FirstTarget,I);
					LastTarget=FMath::Max(LastTarget,I);
					break;
				}
			}
			if (LastTarget>=0)
			{
				Control.End=FMath::Min(Control.End,Clock[LastTarget].AsDouble());
				// Arrival is a left-state observation. An outgoing step cannot
				// change it. Keep that step for the accepted trajectory only.
				ObserveAtEnd=LastTarget>SourceBegin && Schedule.Restartable(LastTarget);
				Last=LastTarget+int(!ObserveAtEnd);
				while (Last+1<Clock.Num() && !Schedule.Restartable(Last)) ++Last;
				First=FMath::Min(FirstTarget,Last-1);
				while (First>0 && !Schedule.Restartable(First)) --First;
				double Span=.2;
				for (;;)
				{
					const auto Earliest=Clock[FirstTarget].AsDouble()-Span;
					while (First>SourceBegin && (Clock[First].AsDouble()>Earliest || !Schedule.Restartable(First))) --First;
					Starts.AddUnique(First);
					if (First<=SourceBegin) break;
					Span*=2.;
				}
				First=Starts[0];
			}
		}
		if (Starts.IsEmpty()) Starts.Add(First);
		TMap<int,TSharedPtr<FAccepted>> Checkpoints;
		TMap<int,FCrossing> InitialHits;
		FWindowMeasure Prefix;
		if (!Cycles.IsEmpty()) Prefix.BeginCycle(Cycles,Contacts);
		if (!IncomingOnly) Measure=&Prefix;
		Chosen.SetNum(Clock.Num());
		Chosen[0].Set(State,Contacts.History,Contacts.Transitions,Observation);
		if (Starts.Contains(0)) Checkpoints.Add(0,Save(0));
		for (int I=1;I<=First;++I)
		{
			if (!Interval(I)) return false;
			Chosen[I].Set(State,Contacts.History,Contacts.Transitions,Observation);
			if (Starts.Contains(I)) { Checkpoints.Add(I,Save(I));InitialHits.Add(I,PendingHit); }
		}
		const double AllowedBegin=Control.Begin;
		auto Left=Checkpoints.FindChecked(First);
		if (IncomingOnly) Control.Begin=FMath::Max(AllowedBegin,Clock[First].AsDouble());
		Control.Partition(Nodes,Motors);
		Window.BestControl=Control;
		Window.StartedAt=First;
		Window.PrefixSamples=First;
		Window.Deferred=Clock.Num()-Last-1;
		// Only a changed hat and its right-hand dependence can affect
		// later states. Check the entire coefficient prefix, not the
		// residual or a hash. Save true restartable integration edges,
		// including transport memory and the corresponding tangent prefix.
		struct FBoundary
		{
			TSharedPtr<FAccepted> Mark;
			FWindowMeasure Metric;
			FCrossing Pending;
		};
		TArray<FBoundary> BestEdges,TrialEdges;
		TArray<int> CheckEdges;
		if (IncomingOnly && !Frontier)
		{
			double Lead=.2;
			while (EarliestLock-Clock[First].AsDouble()>2.*Lead) Lead*=2.;
			for (;Lead>=.00625;Lead*=.5)
			{
				int I=Last-1;
				while (I>First && (!Schedule.Restartable(I) || Clock[I].AsDouble()>FMath::Min(EarliestLock,Control.End)-Lead)) --I;
				if (I>First) CheckEdges.AddUnique(I);
			}
		}
		int Seek=First;
		auto Suffix=[&](FWindowMeasure& Out,TArray<FFrameState>& Path)
		{
			Out=Prefix;
			if (!ArrivalProbe && (Approach || Tune || Consider)) Out.Tape=MakeShared<FWindowTape>();
			if (Out.Tape) Out.Tape->ArrivalOnly=IncomingOnly;
			if (IncomingOnly && Out.Tape &&
				(Model.Axes.Num()>48 || Motors>32 || Control.End-Control.Begin>.5))
				Out.Sweep=MakeShared<FArrivalSweep>();
			if (Seek>First)
			{
				const auto& Edge=TrialEdges.Last();
				Out=Edge.Metric;
				if (!ArrivalProbe)
				{
					const auto Previous=Out.Tape;
					Out.Tape=MakeShared<FWindowTape>();
					Out.Tape->ArrivalOnly=true;
					if (!Out.Sweep) Out.Tape->Samples.Append(Previous->Samples.GetData(),Out.TapeSteps);
					Window.SharedSteps+=Out.TapeSteps;
				}
				else { Out.Tape.Reset();Out.Sweep.Reset(); }
			}
			PageBegin=PageEnd=0;
			Measure=&Out;
			for (int I=Seek+1;I<=Last;++I)
			{
				if (!Interval(I)) return false;
				Path[I].Set(State,Contacts.History,Contacts.Transitions,Observation);
				if (CheckEdges.Contains(I) && (ArrivalProbe || (Out.Tape && Out.Tape->Valid)))
					TrialEdges.Add({Save(I),Out,PendingHit});
			}
			Locate(Clock[Last]);
			if (ObserveAtEnd)
			{
				const auto At=Clock[Last],Next=Clock[Last+1];
				TArray<FRow> Unused;
				for (auto& Rig:Rigs)
				{
					// Do not latch a keep, alter the current contacts, or charge
					// any work at the observed node. Only the real continuation
					// is allowed to capture it and apply the lock's reaction.
					auto Test=Rig->Joints;
					Unused.Reset();
					if (!Test.Rows(Rig->Part,*this,Rig->Dofs,At,Next,Duration(At,Next),false,Unused)) return false;
					for (const auto& E:Test.LockEntries)
						if (!E.Value.Reached) Rig->Joints.LockEntries.Add(E.Key,E.Value);
					Out.ObserveArrival(Test.Incoming,Test.IncomingKeys,At.AsDouble());
					if (Out.Tape) Out.Tape->ArrivalEnd.Append(Test.Incoming);
				}
			}
			if (Out.Sweep && Out.Tape)
			{
				if (!Out.Sweep.IsUnique()) Out.Sweep=MakeShared<FArrivalSweep>(*Out.Sweep);
				Out.Sweep->Observe(Out.Tape->ArrivalEnd);
				Out.Tape->Compact=Out.Sweep;
				Out.Sweep.Reset();
			}
			if (!Cycles.IsEmpty())
				for (const auto& Rig:Rigs) Out.Observe(Rig->Owner,Rig->Drive,false);
			Out.Finish(*this,Initial,Contacts,Cycles);
			Out.Penalty=Control.Penalty(Control.Values,{});
			Out.Total+=Out.Penalty;
			return true;
		};
		{
			// Start with the actual force response of the local flight.
			// An anticipatory servo is a fallback, never a mandatory replay.
			const TGuardValue<bool> BaselineOnly(ArrivalProbe,false);
			if (!Suffix(Window.Before,Chosen)) return false;
			if (IncomingOnly)
				UE_LOG(LogTemp,Display,TEXT("Incoming physics baseline first=%.6f last=%.6f entries=%d peak=%.9g steps=%d rank=%lld valid=%d tape_mib=%.3f build_s=%.3f"),
					Clock[First].AsDouble(),Clock[Last].AsDouble(),Window.Before.Entries,Window.Before.PeakEntry,Window.Before.Steps,
					Window.Before.Tape->MaxRank,int(Window.Before.Tape->Valid),double(Window.Before.Tape->Recorded)/(1024.*1024.),Window.Before.Tape->Elapsed);
		}
		BestEdges=MoveTemp(TrialEdges);
		Measure=nullptr;
		auto Reached=[&]()
		{
			if (Window.Best.Acquired()) return true;
			// A preview of a restoration sweep is never a publishable
			// motion. Supply the same incoming diagnostic as a failed
			// constrained step, without manufacturing a conflict proof.
			for (const auto& A:Rigs) for (const auto& KV:A->Joints.LockEntries)
			{
				const auto& In=KV.Value;
				if (In.Reached) continue;
				if (!Window.RootHistory.IsEmpty())
					UE_LOG(LogTemp,Verbose,TEXT("Physical arrival trials %d measured updates %d, incoming max abs: %s"),
						Window.Probes,Window.SecantUpdates,*FString::JoinBy(Window.RootHistory,TEXT(","),
							[](double R){return FString::Printf(TEXT("%.5g"),R);}));
				return Fail(Issue,FString::Printf(TEXT("Prescribed entry at %.12g s, incoming gap %.12g m and %.12g rad, best of %d drive replays. No hard conflict proven."),
					In.Start,In.Offset.Size(),In.Angle.Size(),Window.Probes),A->Joints.Links[KV.Key].Input.Source,TEXT("animation_physics_numerical"));
			}
			return true;
		};
		if (Consider && !Tune && !Approach)
		{
			Window.BestControl.Restricted=true;
			Window.BestControl.Axes=Window.Before.Axes;
		}
		auto Winner=Save(Last);
		FCrossing BestPending=PendingHit;
		const double Begin=FPlatformTime::Seconds();
		TArray<FFrameState> Candidate;
		Candidate.SetNum(Clock.Num());
		auto ReplayWindow=[&](const FCommandWindow& Adjust,FWindowMeasure& Value)
		{
			TrialEdges.Reset();
			Seek=First;
			// Before both guides are live their torques are identical
			// for a zero command. Reuse the complete mechanical state,
			// including the pending crossing, at an accepted boundary.
			if (ArrivalProbe && Adjust.Nodes==Window.BestControl.Nodes &&
				!Adjust.Values.ContainsByPredicate([](double U){return U!=0.;}) &&
				!Window.BestControl.Values.ContainsByPredicate([](double U){return U!=0.;}))
			{
				const double Horizon=FMath::Max(Adjust.LookAhead,Window.BestControl.LookAhead);
				for (const FBoundary& Edge:BestEdges)
				{
					const int I=Edge.Mark->Index;
					if (I<=First || EarliestLock-Clock[I].AsDouble()<=Horizon) break;
					TrialEdges.Add(Edge);Seek=I;
				}
			}
			else if (!ArrivalProbe && Adjust.LookAhead==Window.BestControl.LookAhead && Adjust.GuideStart==Window.BestControl.GuideStart &&
				Adjust.ArrivalCorrection.OrderIndependentCompareEqual(Window.BestControl.ArrivalCorrection) &&
				Adjust.Nodes==Window.BestControl.Nodes && Adjust.Width>0 && Adjust.Values.Num()==Window.BestControl.Values.Num())
			{
				int Diff=0;
				while (Diff<Adjust.Values.Num() && Adjust.Values[Diff]==Window.BestControl.Values[Diff]) ++Diff;
				const double Until=Adjust.Nodes[FMath::Max(0,Diff/Adjust.Width-1)];
				for (const FBoundary& Edge:BestEdges)
				{
					const int I=Edge.Mark->Index;
					const auto& M=Edge.Metric;
					if (I<=First || Clock[I].AsDouble()>Until || !M.Tape || !M.Tape->Valid ||
						(!M.Sweep && (M.Tape->Samples.Num()<M.TapeSteps || M.Tape->Recorded>32*1024*1024))) break;
					TrialEdges.Add(Edge);Seek=I;
				}
			}
			State=Chosen[Seek];
			if (Seek==First)
			{
				Restore(*Left);
				PendingHit=InitialHits.FindRef(First);
			}
			else
			{
				Restore(*TrialEdges.Last().Mark);
				PendingHit=TrialEdges.Last().Pending;
			}
			Control=Adjust;
			const auto PreviousIssue=Issue;
			const double ReplayStart=FPlatformTime::Seconds();
			const bool OK=Suffix(Value,Candidate);
			if (IncomingOnly)
				UE_LOG(LogTemp,Display,TEXT("Incoming physics t=%.6f..%.6f lead=%.6f probe=%d result=%d entries=%d peak=%.9g steps=%d tape_mib=%.2f elapsed_s=%.3f"),
					Clock[Seek].AsDouble(),Clock[Last].AsDouble(),Control.LookAhead,int(ArrivalProbe),int(OK),int(Value.Entries),
					Value.PeakEntry,int(Value.Steps),Value.Tape?double(Value.Tape->Recorded)/(1024.*1024.):0.,FPlatformTime::Seconds()-ReplayStart);
			Measure=nullptr;
			if (!OK && !FNativePhase::Cancelled()) Issue=PreviousIssue;
			return OK;
		};
		auto Keep=[&]()
		{
			Winner=Save(Last);
			BestPending=PendingHit;
			BestEdges=MoveTemp(TrialEdges);
			for (int I=Seek+1;I<=Last;++I) Swap(Chosen[I],Candidate[I]);
		};
		// If an earlier admissible interval can still affect an unreached
		// anchor, double the lead time. The current best commands are
		// prolonged as the SAME piecewise linear function, with zero
		// correction in the added support, before the next real replay.
		Window.InitialIncoming=Window.Before.PeakEntry;
		TOptional<FWindowMeasure> Unaided;
		if (IncomingOnly)
		{
			Unaided=Window.Before;
			Unaided->Tape.Reset();
		}
		for (int Pass=0;;++Pass)
		{
			const bool Optimize=Joint && !Stateful && (Approach || Tune || !Window.Before.Axes.IsEmpty());
			auto FitCurrent=[&]()
			{
				if (!Window.Before.Tape)
				{
					FWindowMeasure Recorded;
					if (!ReplayWindow(Window.BestControl,Recorded) || Recorded.Entries!=Window.Before.Entries ||
						Recorded.EntryKeys!=Window.Before.EntryKeys || Recorded.FirstMiss<Window.Before.FirstMiss ||
						Recorded.EntryRatio()>Window.Before.EntryRatio()+.1 ||
						Recorded.EntryNorm>Window.Before.EntryNorm+FMath::Square(FMotionResolution::Distance))
						return;
					Window.Before=MoveTemp(Recorded);
					Keep();
				}
				Window.Improve(ReplayWindow,Keep);
				if (!IncomingOnly) return;
				Window.Before=Window.Best;
				UE_LOG(LogTemp,Display,TEXT("Incoming physics fit steps=%d trials=%d kept=%d reason=%s peak=%.9g"),
					Window.Predictions,Window.Probes,Window.Kept,*Window.Reason,Window.Best.PeakEntry);
			};
			Window.Best=Window.Before;
			if (Optimize && (!IncomingOnly || !Window.Before.Acquired())) FitCurrent();
			else Window.Reason=Stateful?TEXT("external_state"):!Joint?TEXT("no_motors"):TEXT("observe_only");

			// Feedback close to an arrival is a useful terminal correction.
			// A distant, saturated miss instead needs more independent
			// commands upstream. Extending a stiff terminal servo over that
			// prefix chases a different event at every adaptive substep.
			if (Optimize && IncomingOnly && !Window.Before.Acquired() &&
				(Window.Before.EntryRatio()<=2. || (Pass+1==Starts.Num() && !Window.Predictions)))
			{
				const double Span=Window.BestControl.End-Window.BestControl.Begin;
				const int32 PreviousKept=Window.Kept;
				{
					const TGuardValue<bool> GuideOnly(ArrivalProbe,true);
					// Try independent terminal supports. A shorter horizon
					// cannot worsen a previous winner. Never grow the servo
					// merely because the search domain grew.
					double Previous=0.;
					for (double SpanLimit:{.1,.05,.025,.0125})
					{
						const double Lead=FMath::Min(SpanLimit,Span);
						if (Window.Before.Acquired() || FNativePhase::Cancelled()) break;
						if (Lead<=0. || Lead==Previous || (Lead==Window.BestControl.LookAhead &&
							Window.BestControl.GuideStart==Window.BestControl.Begin)) continue;
						Previous=Lead;
						Window.Acquire(ReplayWindow,Keep,Lead);
						Window.CorrectArrival(ReplayWindow,Keep);
						if (Window.Before.EntryRatio()>2.) break;
					}
				}
				if (PreviousKept!=Window.Kept)
				{
					Window.Best=Window.Before;
					Window.Reason=TEXT("predictive_acquisition");
					if (!Window.Before.Acquired() && !FNativePhase::Cancelled()) FitCurrent();
				}
			}
			if (FNativePhase::Cancelled()) return false;
			if (!IncomingOnly || Window.Best.Acquired() || Pass+1>=Starts.Num()) break;
			First=Starts[Pass+1];
			++Window.Expansions;
			Left=Checkpoints.FindChecked(First);
			// Expansion changes the search space, not the winning control.
			// Checkpoints to its left already contain the unperturbed
			// flight. Re-use the measured state, never a longer guide.
			// A changed guide is an ordinary candidate on the next pass.
			auto& Seed=Window.BestControl;
			Seed.Extend(FMath::Max(AllowedBegin,Clock[First].AsDouble()),Nodes);
			Window.Before=Window.Best;
			const double Price=Seed.Penalty(Seed.Values,{});
			Window.Before.Total+=Price-Window.Before.Penalty;
			Window.Before.Penalty=Price;
			Window.Before.Tape.Reset();
			Window.Best.Tape.Reset();
			BestEdges.Reset();
			Window.StartedAt=Window.PrefixSamples=First;
			UE_LOG(LogTemp,Display,TEXT("Incoming physics extend start=%.6f preserved_start=%.6f lead=%.6f peak=%.9g"),
				Seed.Begin,Seed.GuideStart,Seed.LookAhead,Window.Before.PeakEntry);
		}
		if (Unaided) Window.Before=MoveTemp(*Unaided);
		Window.Elapsed=1000.*(FPlatformTime::Seconds()-Begin);
		Restore(*Winner);
		PendingHit=BestPending;
		State=Chosen[Last];
		Measure=nullptr;
		PageBegin=PageEnd=0;
		if (!Reached()) return false;
		// Start the real suffix once. All explicit locks have their actual
		// captured state, and release retains the impulses and momentum.
		for (int I=Last+1;I<Clock.Num();++I)
		{
			if (!Interval(I)) return false;
			Chosen[I].Set(State,Contacts.History,Contacts.Transitions,Observation);
		}
		return true;
	}

	FIslandFrontier* Frontier=nullptr;
	double RejoinedAt=-1.;
	struct FRecordingPass
	{
		FHistory Tape;
		TArray<FFrameState> Chosen;
		TSharedPtr<Output::FObjectTracks> Objects=MakeShared<Output::FObjectTracks>();
	};
	bool OpenPass(FRecordingPass& Pass,TArray<FParticipant>& Parts,double Start)
	{
		auto& Objects=Pass.Objects;
		auto& Chosen=Pass.Chosen;
		if (!Objects->Bind(*this)) return false;
		if (!Objects->Items.IsEmpty())
			for (auto& Rig:Rigs) if (!Rig->Part.ReferenceOnly)
			{
				Rig->Part.Clip->Objects=Objects;
				break;
			}
		const double FitStart=FPlatformTime::Seconds();
		const bool FitOK=Refine(Chosen);
		FitMS=1000.*(FPlatformTime::Seconds()-FitStart);
		if (!FitOK) return false;
		for (auto& Rig:Rigs)
			if (!Rig->Part.ReferenceOnly)
			{
				auto Review=MakeShared<Output::FPlayedPhysics>();
				Review->BeginClip(Rig->Part,Rig->Joints,Rig->Begin);
				Review->Objects=Objects;
				Rig->Part.Clip->PlayedPhysics=MoveTemp(Review);
			}
		SetupMS=1000.*(FPlatformTime::Seconds()-Start);
		if (Chosen.IsEmpty()) Pass.Tape.Begin(*this,Parts,Geometry,Frontier,LegacyStep,DiscoverySpeed,Schedule.Steps);
		return !Frontier || Chosen.IsEmpty();
	}
	bool Stage(FRecordingPass& Pass,int I)
	{
		auto& Objects=Pass.Objects;
		auto& Chosen=Pass.Chosen;
		auto& Tape=Pass.Tape;
		const auto Right=Clock[I];
		if (FNativePhase::Cancelled()) return false;
		const FFrameState* Cached=Chosen.IsEmpty()?Tape.Prior(I):&Chosen[I];
		if (const auto* Prior=Cached)
		{
			State=*Prior;
			if (Chosen.IsEmpty()) if (const auto* Memory=Tape.Restore(I)) Restore(*Memory);
		}
		else if (I)
		{
			TGuardValue<FHistory*> Guard(Recording,Chosen.IsEmpty()?&Tape:nullptr);
			if (!Interval(I)) return false;
		}
		if (Frontier && !Tape.Cover(I,Cached)) return false;
		const double OutputStart=FPlatformTime::Seconds();
		Locate(Right);
		if (I==Clock.Num()-1) FNativePhase::Progress(TEXT("encode_motion"));
		if (!Objects->Emit(*this,Right)) return false;
		const auto& Patches=Cached?Cached->Patches:Contacts.History;
		const auto& Edges=Cached?Cached->Events:Contacts.Transitions;
		for (auto& A:Rigs)
		{
			if (auto& Review=A->Part.Clip->PlayedPhysics)
				Review->Transitions(*this,A->Joints,Geometry,Edges);
			if (Algo::BinarySearch(A->Part.Times,Right)!=INDEX_NONE && !A->Emit(Right,Geometry,Patches)) return false;
		}
		const auto& Point=Cached?Cached->Response:Observation;
		const auto PointsBefore=Trace.Points.Num();
		Trace.Add(Point);
		if (Point && Trace.Points.Num()<=PointsBefore) Tape.MatchTrace(Trace);
		if (Tape.Record(I,State,Patches,Edges,Point) && Schedule.Restartable(I)) Tape.Keep(Save(I));
		EmitMS+=1000.*(FPlatformTime::Seconds()-OutputStart);
		return true;
	}
	void Seal(FRecordingPass& Pass,double Start)
	{
		auto& Objects=Pass.Objects;
		auto& Tape=Pass.Tape;
		const double Total=1000.*(FPlatformTime::Seconds()-Start);
		for (auto& A:Rigs)
		{
			A->Finalize(Total,DriveMS,PhysicsMS);
			if (auto& Review=A->Part.Clip->PlayedPhysics) Review->Finish();
			auto& Metrics=*A->Part.Clip->PhysicalReport;
			if (!Objects->Items.IsEmpty()) Metrics.SetObjectField(TEXT("object_tracks"),Objects->Describe());
			if (Fit)
			{
				Metrics.SetObjectField(TEXT("window"),Fit->Describe());
				if (A->Part.Clip->PreviewCoverage) A->Part.Clip->PreviewCoverage->AcceptedImprovements=Fit->Kept;
			}
			else Metrics.SetObjectField(TEXT("history"),Tape.Describe(A->Stats.Steps));
			Metrics.SetObjectField(TEXT("collision_scene"),Geometry.Summary(*this));
			Metrics.SetObjectField(TEXT("contacts"),Contacts.Describe(*this,Geometry));
			Costs(Metrics);
			if (Model.Blocks.Num()>1)
			{
				Metrics.SetNumberField(TEXT("inertia_blocks"),Model.Blocks.Num());
				Metrics.SetNumberField(TEXT("min_islands"),Step.SmallestIslands==MAX_int32?0:Step.SmallestIslands);
				Metrics.SetNumberField(TEXT("max_islands"),Step.PeakIslands);
				Metrics.SetNumberField(TEXT("island_changes"),Step.Changes);
				Metrics.SetNumberField(TEXT("directed_edges_peak"),Step.DirectedPeak);
				Metrics.SetNumberField(TEXT("feedback_cycles_peak"),Step.CyclicPeak);
				Metrics.SetNumberField(TEXT("response_axes"),double(Step.ActivatedAxes));
				Metrics.SetNumberField(TEXT("skipped_axes"),double(Step.UntouchedAxes));
			}
			Metrics.SetNumberField(TEXT("curved_limits"),A->Lines.Curved);
			Metrics.SetNumberField(TEXT("refinements"),Refinements);
			Metrics.SetNumberField(TEXT("subdivisions"),Substeps);
			Metrics.SetNumberField(TEXT("lock_rows"),LockRows);
			Metrics.SetNumberField(TEXT("active_responses"),Evaluated);
			Metrics.SetNumberField(TEXT("skipped_responses"),Dormant);
			Metrics.SetNumberField(TEXT("max_hard_gap"),MaxMiss);
			Metrics.SetNumberField(TEXT("boundary_work_j"),BoundaryWork);
			if (Metrics.HasTypedField<EJson::Object>(TEXT("relation_response")))
			{
				const auto Scope=Metrics.GetObjectField(TEXT("relation_response"));
				const auto BaseMode=Sites[A->Owner].Mode;
				Scope->SetStringField(TEXT("base"),BaseMode==EBase::Prescribed?TEXT("prescribed"):BaseMode==EBase::Free?TEXT("free"):TEXT("fixed"));
				auto Reaction=MakeShared<FJsonObject>();
				for (const auto& Boundary:A->Joints.Prescribed)
				{
					const int Axis=A->Dofs[Boundary.Joint];
					if (!Reactions.IsValidIndex(Axis)) continue;
					const auto& C=A->Def.Coordinates[Boundary.Joint];
					const auto& Load=Reactions[Axis];
					auto One=MakeShared<FJsonObject>();
					One->SetStringField(TEXT("impulse_unit"),C.IsLinear()?TEXT("N s"):TEXT("N m s"));
					One->SetNumberField(TEXT("signed"),Load.Net);
					One->SetNumberField(TEXT("absolute"),Load.Absolute);
					One->SetNumberField(TEXT("work_j"),Load.Work);
					Reaction->SetObjectField(A->Tree.Bones[C.Bone].Frame.Name.ToString()+TEXT(".")+ComponentName(C.Component).ToString(),One);
				}
				Scope->SetObjectField(TEXT("prescribed_reactions"),Reaction);
			}
			if (RejoinedAt>=0.) Metrics.SetNumberField(TEXT("frontier_join_s"),RejoinedAt);
			if (!External.Sources.IsEmpty()) A->Part.Clip->PhysicalReport->SetObjectField(TEXT("fields"),External.Describe());
			A->Part.Clip->PhysicalReport->SetNumberField(TEXT("replay_ms"),ReplayMS);
		}
		Tape.Publish();
	}
	bool Record(TArray<FParticipant>& Parts,double Start)
	{
		FRecordingPass Pass;
		if (!OpenPass(Pass,Parts,Start)) return false;
		for (int I=0;I<Clock.Num();++I) if (!Stage(Pass,I)) return false;
		Seal(Pass,Start);
		return true;
	}
};
// Only speculate where the structural graph proves there is no feedback.
// Shared static world geometry cannot carry an impulse back to another tree.
// Dynamic coupling is still possible, so no clip, trace or history is published
// before validating BOTH continuous sweeps over every common interval.
bool BuildMotionReference(FSimulation& Physical,const FJsonObject& Document,TArray<FParticipant>& Participants,
	const FSceneSources& Sources)
{
	if (!Participants.ContainsByPredicate([](const auto& P){return P.Assistance.Requested();})) return true;
	const double Start=FPlatformTime::Seconds();
	auto Ref=MakeUnique<FSimulation>(Physical.Snap,Physical.Issue,Document);
	const bool Built=Ref->Setup(Participants,Sources,true);
	if (Built)
	{
		Physical.Reference=MoveTemp(Ref->Reference);
		Physical.SampleEdge(0);
	}
	Physical.ReferenceMS+=1000.*(FPlatformTime::Seconds()-Start);
	return Built;
}
static bool TryIslands(FSimulation& Whole,const FJsonObject& Document,TArray<FParticipant>& Parts,
	const FSceneSources& Sources,double Start)
{
	if (Parts.Num()<2 || Parts.Num()>4 || !Sources.Requested.IsEmpty() || !Whole.External.Sources.IsEmpty() ||
		(Whole.Settings && Whole.Settings->HasField(TEXT("refine"))) || Whole.Clock.Num()<2) return false;
	for (const auto& Rig:Whole.Rigs)
	{
		const auto& P=Rig->Part;
		if (P.Assistance.Requested() || P.ReferenceOnly || P.Loop || P.Clip->AutoAvoidance || Rig->Joints.HasRows ||
			P.Gravity!=Parts[0].Gravity || P.Times[0]!=Whole.Clock[0] || P.Times.Last()!=Whole.Clock.Last()) return false;
		for (const auto* T:P.Tracks)
			if (!T->Reference.Binding.IsEmpty() && T->Reference.Binding!=P.Clip->Alias) return false;
	}
	struct FLane
	{
		AssetEdit::FIssue Issue;
		FIslandFrontier Path;
		Preview::FNativeClip Clip;
		TArray<FParticipant> Parts;
		TUniquePtr<FSimulation> Simulation;
		FSimulation::FRecordingPass Pass;
		int Index=0;
		bool Next()
		{
			return ++Index<Simulation->Clock.Num() && Simulation->Stage(Pass,Index);
		}
	};
	TArray<TUniquePtr<FLane>> Lanes;
	for (auto& P:Parts)
	{
		auto& L=*Lanes.Add_GetRef(MakeUnique<FLane>());
		L.Simulation=MakeUnique<FSimulation>(Whole.Snap,L.Issue,Document);
		auto& S=*L.Simulation;
		L.Clip=*P.Clip;
		L.Clip.PhysicalReport.Reset();
		L.Parts.Add(P);
		L.Parts[0].Clip=&L.Clip;
		if (S.Settings)
			if (const auto Init=Child(*S.Settings,TEXT("initial")))
			{
				S.Settings=MakeShared<FJsonObject>(*S.Settings);
				auto Only=MakeShared<FJsonObject>();
				if (const auto* Value=UaiJson::Find(Init->Values, L.Clip.Alias)) Only->SetField(L.Clip.Alias,*Value);
				S.Settings->SetObjectField(TEXT("initial"),Only);
			}
		if (!S.Setup(L.Parts,Sources) || S.Clock[0]!=Whole.Clock[0] || S.Clock.Last()!=Whole.Clock.Last() ||
			S.Geometry.Proxies.IsEmpty()) return false;
		S.LegacyStep=Whole.LegacyStep;
		S.DiscoverySpeed=Whole.DiscoverySpeed;
		S.RestitutionSpeed=Whole.RestitutionSpeed;
		S.PrepareErrorMetric();
		S.Geometry.Enabled=true;
		S.Frontier=&L.Path;
		L.Path.Begin(S.Clock[0]);
		if (!S.OpenPass(L.Pass,L.Parts,Start) || !S.Stage(L.Pass,0)) return false;
	}
	auto Until=Whole.Clock[0];
	while (Until<Whole.Clock.Last())
	{
		auto Next=Whole.Clock.Last();
		for (const auto& L:Lanes)
		{
			while (L->Path.Through<=Until) if (!L->Next()) return false;
			Next=FMath::Min(Next,L->Path.Through);
		}
		FRational Unsafe;
		for (int A=0;A<Lanes.Num();++A)
			for (int B=A+1;B<Lanes.Num();++B)
				if (!Lanes[A]->Path.Separate(Lanes[B]->Path,Next,Unsafe))
				{
					// A retry of the shorter step can change even its prefix.
					// Re-enter the shared chronological solve at a common saved
					// state, never from an interpolated point of a discarded step.
					Whole.RejoinedAt=Unsafe.AsDouble();
					return false;
				}
		for (auto& L:Lanes) L->Path.Confirm(Next);
		Until=Next;
	}
	for (auto& L:Lanes)
		while (L->Index+1<L->Simulation->Clock.Num()) if (!L->Next()) return false;
	if (FNativePhase::Cancelled()) return false;
	for (int I=0;I<Lanes.Num();++I)
	{
		auto& L=*Lanes[I];
		auto& S=*L.Simulation;
		S.Seal(L.Pass,Start);
		auto& M=*L.Clip.PhysicalReport;
		M.SetNumberField(TEXT("independent_clocks"),Lanes.Num());
		M.SetNumberField(TEXT("frontier_spans"),double(L.Path.Intervals));
		M.SetNumberField(TEXT("frontier_checks"),double(L.Path.Visits));
		M.SetNumberField(TEXT("frontier_buffer_peak"),L.Path.HighWater);
		M.SetNumberField(TEXT("frontier_replacements"),double(L.Path.Discarded));
		*Parts[I].Clip=MoveTemp(L.Clip);
		auto& T=S.Trace;
		T.WallMs=1000.*(FPlatformTime::Seconds()-Start);
		T.Status=Parts[I].Preview?TEXT("preview"):TEXT("solved");
		T.Producer=Parts[I].Producer;
		T.Reports.Add(Parts[I].Clip->Alias,Parts[I].Clip->PhysicalReport);
		T.Store(L.Issue);
	}
	return true;
}
}
bool GenerateReference(const FJsonObject& Document,TArray<FParticipant>& Participants,
	const Input::FInputSnapshot& Snap,const FSceneSources& Sources,Preview::FReferenceView& View,AssetEdit::FIssue& Issue)
{
	if (Participants.IsEmpty()) return false;
	const double Start=FPlatformTime::Seconds();
	auto Ref=MakeUnique<Playback::FSimulation>(Snap,Issue,Document);
	if (!Ref->Setup(Participants,Sources,true) || !Ref->ReadReference(View)) return false;
	View.Report.SetNumberField(TEXT("reference_ms"),1000.*(FPlatformTime::Seconds()-Start));
	return true;
}
bool Generate(const FJsonObject& Document,TArray<FParticipant>& Participants,
	const Input::FInputSnapshot& Snap,const FSceneSources& Sources,AssetEdit::FIssue& Issue)
{
	if (Participants.IsEmpty()) return true;
	Playback::FSimulation Simulation(Snap,Issue,Document);
	const auto CpuStart=Timing::SampleThreadCpu();
	const auto MemStart=FPlatformMemory::GetStats().UsedPhysical;
	const double Start=FPlatformTime::Seconds();
	const bool Ready=Simulation.Setup(Participants,Sources) && Playback::BuildMotionReference(Simulation,Document,Participants,Sources);
	if (Ready && Playback::TryIslands(Simulation,Document,Participants,Sources,Start)) return true;
	const bool Ok=Ready && !Input::FNativePhase::Cancelled() && Simulation.Record(Participants,Start);
	auto& Trace=Simulation.Trace;
	Trace.WallMs=1000.*(FPlatformTime::Seconds()-Start);
	const double CpuSeconds=Timing::ThreadCpuSeconds(CpuStart,Timing::SampleThreadCpu());
	const auto Mem=FPlatformMemory::GetStats();
	Trace.Status=Ok?(Participants[0].Preview?TEXT("preview"):TEXT("solved")):Input::FNativePhase::Cancelled()?TEXT("cancelled"):TEXT("stopped");
	for (const auto& P:Participants)
	{
		if (!P.Producer.IsEmpty()) Trace.Producer=P.Producer;
		auto& Report=Trace.Reports.FindOrAdd(P.Clip->Alias);
		if (P.Clip->PhysicalReport) Report=P.Clip->PhysicalReport;
		else if (!Report) Report=MakeShared<FJsonObject>();
		if (CpuSeconds>=0.) Report->SetNumberField(TEXT("solver_thread_cpu_ms"),1.e3*CpuSeconds);
		Report->SetNumberField(TEXT("process_resident_start_bytes"),double(MemStart));
		Report->SetNumberField(TEXT("process_resident_end_bytes"),double(Mem.UsedPhysical));
		Report->SetNumberField(TEXT("process_lifetime_peak_bytes"),double(Mem.PeakUsedPhysical));
		if (!Ok && Simulation.Attempts>0)
		{
			for (const auto& Rig:Simulation.Rigs) if (Rig->Part.Clip==P.Clip)
			{
				Rig->Stats.DescribeDrive(*Report);
				Rig->DescribeModel(*Report);
				break;
			}
			Simulation.Costs(*Report);
			Report->SetNumberField(TEXT("drive_ms"),Simulation.DriveMS);
			Report->SetNumberField(TEXT("step_ms"),Simulation.PhysicsMS);
			Report->SetObjectField(TEXT("collision_scene"),Simulation.Geometry.Summary(Simulation));
			Report->SetObjectField(TEXT("contacts"),Simulation.Contacts.Describe(Simulation,Simulation.Geometry));
			Report->SetNumberField(TEXT("last_accepted_s"),Simulation.StepLeft.AsDouble());
			Report->SetNumberField(TEXT("attempt_end_s"),Simulation.StepRight.AsDouble());
		}
	}
	Trace.Store(Issue);
	return Ok;
}
}
