#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollowMargins.h"
#include "Async/ParallelFor.h"
#include "HAL/PlatformTime.h"
namespace UE::UAI::BoneAuthoring::Collision
{
using namespace Solve;
FPreservationProbe::FPreservationProbe(TConstArrayView<FObservedPair> InAccepted) : Accepted(InAccepted)
{
	for (int32 I = 0; I < Accepted.Num(); ++I)
		if (Accepted[I].ScenePair.X != INDEX_NONE) AcceptedOrder.Add(Accepted[I].ScenePair, I);
}
void FCharacterScene::Prepare(const FSceneObservation &Scene, const FConstraintProgram &In, const FString &Alias,
                              bool Automatic, FString &Coverage)
{
	const double Start = FPlatformTime::Seconds();
	Owner = Alias;
	Program = &In;
	PreviewLod = Scene.PreviewLods.FindRef(Alias);
	if (Automatic)
	{
		LOD = Scene.Meshes.FindRef({Alias, 0});
		if (LOD)
		{
            using namespace AnimationSurface;
            FSurface Full(TArray<FFace>(LOD->Faces),LOD->Reference,{},TArray<int>(LOD->Topology));
            ReferenceFolds=FReferenceFolds::Build(Full,LOD->Reference,Scene.FoldShapes.FindRef({Alias,0}),
                FReferenceFolds::ReferenceToleranceCm,[]{return Input::FNativePhase::Cancelled();});
            PreparePatches(In);
		}
		else
			Coverage = TEXT("No observed skeletal render LOD.");
	}
	PrepareMs = (FPlatformTime::Seconds() - Start) * 1000.;
}

void FCharacterScene::PreparePatches(const FConstraintProgram &In)
{
	TMap<int, int> Owners;
	for (int J = 0; J < LOD->Faces.Num(); ++J)
	{
		const auto &F = LOD->Faces[J];
		if (!LOD->Names.IsValidIndex(F.Bone))
			continue;
		int *ID = Owners.Find(F.Bone);
		if (!ID)
		{
			int New = Patches.AddDefaulted();
			ID = &Owners.Add(F.Bone, New);
			Patches[New].Bone = LOD->Names[F.Bone];
		}
		Patches[*ID].Faces.Add(J);
	}
	for (auto &P : Patches)
	{
		TSet<int> Read;
		for (int I : P.Faces)
			for (int K = 0; K < 3; ++K)
			{
				const int V = LOD->Faces[I].Vertices[K];
				if (Read.Contains(V))
					continue;
				Read.Add(V);
				for (const auto &W : LOD->Skin[V].Influences)
				{
					auto &Box = P.LocalBoxes.FindOrAdd(LOD->Names[W.Bone], FBox(ForceInit));
					Box += FVector(LOD->InverseBind[W.Bone].TransformPosition(LOD->Reference[V]));
				}
			}
	}
	for (int I = 0; I < Patches.Num(); ++I)
		for (const auto &Support : Patches[I].LocalBoxes)
			if (const int *Bone = In.Skeleton.IndexByName.Find(Support.Key))
				for (int A = *Bone; A != INDEX_NONE; A = In.Skeleton.Bones[A].Parent)
					MaterialByAncestor.FindOrAdd(A).AddUnique(I);
}

void FCharacterScene::IncludeChanges(FRational At, const Hard::FPlan &H, TConstArrayView<FJointCoordinates> Before,
                                     const FGoalPose &Q)
{
	if (Before.Num() != Q.Rules.GetPose().Num())
		return;
	auto &Active = ActivePatches.FindOrAdd(At);
	for (const auto &V : H.Graph.Variables)
	{
		const int B = V.Field.Bone;
		if (FMath::Abs(Follow::Difference(V, Q.Rules.GetPose()[B], Before[B], 1.)) <= 1.e-8)
			continue;
		if (const auto *P = MaterialByAncestor.Find(B))
			Active.Append(*P);
	}
}
void FCharacterScene::PrepareHand(const FSceneObservation& Scene,int Index)
{
	if (Hands.Contains(Index) || MissingRules.Contains(Index)) return;
	auto Hand=MakeUnique<FHandSurface>();
	FString Why;
	if (Hand->Prepare(Scene.Meshes.FindRef({Owner,Program->Geometry[Index].Lod}),*Program,Index,Owner,PreviewLod,Why))
		Hands.Add(Index,MoveTemp(Hand));
	else MissingRules.Add(Index,MoveTemp(Why));
}
int64 FCharacterScene::HandReaderBytes() const
{
	int64 Bytes=sizeof(FCharacterScene);
	for (const auto& It : Hands) Bytes+=It.Value->ReaderBytes();
	return Bytes;
}
int FCharacterScene::PrepareHandReaders(const FSceneObservation& Scene,TConstArrayView<int> Rules,int Requested,
                                       TArray<TUniquePtr<FCharacterScene>>& Extra,int64 Scratch)
{
	if (Requested<=1 || !Program) return 1;
	for (const int Index : Rules)
	{
		if (!Program->Geometry.IsValidIndex(Index) ||
		    !Scene.Meshes.Contains({Owner,Program->Geometry[Index].Lod})) return 1;
		PrepareHand(Scene,Index);
		if (!Hands.Contains(Index)) return 1;
	}
	// The number of readers is bounded independently of the duration of
	// the window. Do not copy the world, ordinary BVHs or the mesh table.
	const int Width=FMath::Min(Requested,1+int(Scratch/HandReaderBytes()));
	if (Width<=1) return 1;
	Extra.SetNum(Width-1);
	for (auto& R : Extra)
	{
		if (!R)
		{
			R=MakeUnique<FCharacterScene>();
			R->Program=Program;
			R->Owner=Owner;
			R->PreviewLod=PreviewLod;
			R->ProbeHandInputs=true;
		}
		for (const int Index : Rules)
			if (!R->Hands.Contains(Index)) R->Hands.Add(Index,Hands.FindChecked(Index)->NewReader(Width));
	}
	return Width;
}
FHandReading FCharacterScene::ObserveHand(const FSceneObservation& Scene,int I,FGoalPose& Q,
                                                   const FTransform& C,FRational T)
{
	const auto& G=Program->Geometry[I];
	FHandReading Answer;
	const auto *Observed = Scene.Times.Find(T);
	if (!Observed)
		Answer.Detail = TEXT("No surface observed at this time.");
	else if (const auto *Unavailable = Observed->MissingMesh.Find({Owner, G.Lod}))
		Answer.Detail = *Unavailable;
	else
	{
		PrepareHand(Scene,I);
		if (const auto *Hand = Hands.Find(I))
		{
			++HandSurfaceEvaluations;
			if (TraceProbeHandSeconds)
			{
				const double Start = FPlatformTime::Seconds();
				auto Result = (*Hand)->Survey(I, G, Q, C, T, ProbeHandInputs, UpgradingHandPage, ProtectInitialHands);
				*TraceProbeHandSeconds += FPlatformTime::Seconds() - Start;
				return Result;
			}
			return (*Hand)->Survey(I, G, Q, C, T, ProbeHandInputs, UpgradingHandPage, ProtectInitialHands);
		}
		Answer.Detail = MissingRules.FindRef(I);
	}
	return Answer;
}
void FCharacterScene::Seed(const Input::FFrozenBinding &Bind, const Input::FFrozenPose &Base,
                           TConstArrayView<int> Drivers, const FTransform &ComponentWorld, FRational At,
                           FInfluenceInputs &In)
{
	if (!Program || Drivers.IsEmpty())
		return;
	TSet<int> Driven(Drivers);
	auto Ordered = Driven.Array();
	Ordered.Sort();
	auto &Stored = Seeds.FindOrAdd(At);
	if (Stored.Drivers == Ordered)
	{
		In.BoneLinks.Append(Stored.Links);
		return;
	}
	Stored = {};
	Stored.Drivers = MoveTemp(Ordered);
	auto &Relevant = ActivePatches.FindOrAdd(At);
	TArray<FBox> Bounds;
	Bounds.Init(FBox(ForceInit), Patches.Num());
	TSet<int> Active;
	for (int I = 0; I < Patches.Num(); ++I)
	{
		const auto &P = Patches[I];
		for (const auto &B : P.LocalBoxes)
		{
			const int *Native = Bind.Skeleton.IndexByName.Find(B.Key);
			if (!Native || !Base.NativeComponent.IsValidIndex(*Native))
				continue;
			Bounds[I] += B.Value.TransformBy(Base.NativeComponent[*Native]).TransformBy(ComponentWorld);
			const auto *N = Program->Skeleton.IndexByName.Find(B.Key);
			for (int Anc = N ? *N : INDEX_NONE; Anc != INDEX_NONE; Anc = Program->Skeleton.Bones[Anc].Parent)
				if (Driven.Contains(Anc))
				{
					Active.Add(I);
					break;
				}
		}
	}
	for (int I : Active)
	{
		Relevant.Add(I);
		for (int J = 0; J < Patches.Num(); ++J)
		{
			if (J == I || !Bounds[I].Intersect(Bounds[J]))
				continue;
			TArray<int> Link;
			for (int P : {I, J})
				for (const auto &B : Patches[P].LocalBoxes)
					if (const int *N = Program->Skeleton.IndexByName.Find(B.Key))
						Link.AddUnique(*N);
			if (!Link.IsEmpty())
				Stored.Links.Add(MoveTemp(Link));
		}
	}
	In.BoneLinks.Append(Stored.Links);
}
int FCharacterScene::SkinPatch(FName Bone, FBox& LocalBounds) const
{
	const int Index = Patches.IndexOfByPredicate([Bone](const FPatch& P) { return P.Bone == Bone; });
	if (Index != INDEX_NONE)
		if (const auto* Bounds = Patches[Index].LocalBoxes.Find(Bone))
		{
			LocalBounds = *Bounds;
			return Index;
		}
	return INDEX_NONE;
}

static bool LeavesSurveyBox(const FBox& Survey,const FBox& Box)
{
	return !Survey.IsInsideOrOn(Box.Min) || !Survey.IsInsideOrOn(Box.Max);
}
static FString SurveyReason(FName Bone)
{
	return Bone.ToString()+TEXT(": candidate outside surveyed world bounds.");
}
bool FCharacterScene::SurveyMiss(FRuleCandidate& Pose,const FTransform& World,FRational At,
                                 const FSceneObservation& Scene,FString& Reason) const
{
	const auto* Survey=Scene.Surveyed.Find(Owner);
	const auto* Relevant=ActivePatches.Find(At);
	if (!Survey || !Survey->IsValid || !Relevant || !Program || !LOD) return false;
	// The full broad phase takes the union of these exact transformed
	// boxes. A single outside extremum cannot move inside that union.
	// Use the decoded pose and actual owner/time, never a proposed delta.
	AssetEdit::FIssue Probe;
	for (int I:*Relevant)
	{
		const auto& Patch=Patches[I];
		for (const auto& Local:Patch.LocalBoxes)
		{
			const auto* Index=Program->Skeleton.IndexByName.Find(Local.Key);
			FTransform CS;
			if (!Index || !Pose.ReadComponentTransform(*Index,CS,Probe)) return false;
			const FBox Box=Local.Value.TransformBy(CS).TransformBy(World);
			if (Box.IsValid && LeavesSurveyBox(*Survey,Box))
			{
				Reason=SurveyReason(Patch.Bone);
				return true;
			}
		}
	}
	return false;
}

// A comparison sweep may outlive a change of the working pose. The mesh
// and fold tables are immutable. Never share skinning, refits or memo writes.
void FCharacterScene::CopyObservationInputs(FCharacterScene& Out)
{
	Out.Program=Program;
	Out.LOD=LOD;
	Out.ReferenceFolds=ReferenceFolds;
	Out.Owner=Owner;
	Out.PreviewLod=PreviewLod;
	Out.ActivePatches=ActivePatches;
	for (auto& P : Patches)
	{
		auto& Copy=Out.Patches.AddDefaulted_GetRef();
		Copy.Bone=P.Bone;
		Copy.LocalBoxes=P.LocalBoxes;
		Copy.Shape=Shape(P);
	}
}
FRegionRef FCharacterScene::Shape(FPatch& Patch)
{
	if (!Patch.Shape)
	{
		FSurfaceId Id;
		Id.Instance=Owner;
		Id.Shape=TEXT("render");
		Id.Region=Patch.Bone;
		Id.PreviewLod=PreviewLod;
		Patch.Shape=LOD->Select(Id,Patch.Faces,ReferenceFolds);
	}
	return Patch.Shape;
}
// A slice holds only the posed data needed to span a bounded run of
// observations. Each FSurfacePair retains its one mutable refit history.
struct FIntersectionWork
{
	FSurfacePair* Pair;
	FIntPoint Patches;
	double Tolerance;
	FPairCosts Before;
	double PriorSeconds;
};
struct FWindowSlice
{
	struct FPrepared
	{
		FRegionPose Pose;
		FPreparedHandRegion Prefix;
		int Uses=0;
		double Tolerance=0.;
		bool Needed=false, Read=false, Prepared=false;
	};
	TArray<FIntersectionWork> Work;
	TMap<FIntPoint,int32> Slots;
	TArray<TOptional<FPairSample>> Samples;
	TArray<FPrepared> Skin;
	TArray<FBox> Boxes;
	TMap<FName,FTransform> Bones;
	bool Staged=false;
};
void FCharacterScene::CountMeasures(const FPairCosts& After,const FPairCosts& Before)
{
	TriangleScans += After.Scans - Before.Scans;
	PairBuilds+=After.Builds-Before.Builds;
	PairBuildSeconds+=After.BuildSeconds-Before.BuildSeconds;
	RefitSeconds+=After.RefitSeconds-Before.RefitSeconds;
	NarrowSeconds+=After.NarrowSeconds-Before.NarrowSeconds;
	NearestSeconds+=After.NearestSeconds-Before.NearestSeconds;
	ClassifySeconds+=After.ClassifySeconds-Before.ClassifySeconds;
	TestedPairs+=After.TestedPairs-Before.TestedPairs;
	ReusedSelfLists+=After.ReusedSelfLists-Before.ReusedSelfLists;
	ReusedSelfBlocks+=After.ReusedSelfBlocks-Before.ReusedSelfBlocks;
	SharedOpen+=After.SharedOpen-Before.SharedOpen;
	SharedClears+=After.SharedClears-Before.SharedClears;
	SharedSearchSeconds+=After.SharedSearchSeconds-Before.SharedSearchSeconds;
	ReusedMaterialBounds+=After.ReusedMaterialBounds-Before.ReusedMaterialBounds;
	PointChordChecks+=After.PointChordChecks-Before.PointChordChecks;
	NearestTests+=After.ClosestPairs-Before.ClosestPairs;
	SelfTests+=After.SelfTests-Before.SelfTests;
	OpenTests+=After.OpenTests-Before.OpenTests;
	ExteriorQueries+=After.ExteriorQueries-Before.ExteriorQueries;
	ExactScanReuses += After.ExactScanReuses - Before.ExactScanReuses;
	ReusedFaceBounds += After.ReusedFaceBounds - Before.ReusedFaceBounds;
	ReusedTreeNodes += After.ReusedTreeNodes - Before.ReusedTreeNodes;
}
bool FCharacterScene::ObserveWindow(TConstArrayView<FWindowObservation> Samples,const FSceneObservation& Scene,
                                    TConstArrayView<Hard::FContact> Contacts,double GapCm,AssetEdit::FIssue& Issue,
                                    const bool* Dominated)
{
	TArray<FObservedPair> Current;
	auto Read=[&](const FWindowObservation& S,FWindowSlice* Slice) {
		const bool Staging=Slice && !Slice->Staged;
		if (!Observe(*S.Pose,S.World,S.At,Scene,Contacts,S.Consume ? Current : *S.Pairs,Issue,S.Playback,
		             {},nullptr,nullptr,{},false,GapCm,S.Left,nullptr,Slice,S.Earlier)) return false;
		// Only consume complete observations on this owner, after staged
		// workers and all world, coverage and contact reads have joined.
		if (S.Consume && !(Staging && Slice->Staged)) S.Consume(Current);
		return true;
	};
	auto Stopped=[&]() {
		if (!Input::FNativePhase::Cancelled()) return false;
		Issue={TEXT("operation_cancelled"),TEXT("The trajectory surface observations were cancelled.")};
		return true;
	};
	// Warm the registry with the first real observation. Never make a
	// later broad-phase hit visible to an earlier, disjoint sample.
	int32 Start=0;
	if (!Samples.IsEmpty() && !PreparedFoldPairs)
	{
		if (!Read(Samples[0],nullptr)) return false;
		++Start;
	}
	const auto Stop=Input::FNativePhase::StopPredicate();
	constexpr int32 MaxFrames=4;
	int32 Width=1;
	if (BatchIntersections==&WindowBatches && Stop && PreparedFoldPairs && Pairs.Num()>=8 && Samples.Num()-Start>=2)
	{
		// Include temporary region bounds. No per-time pair trees, fold
		// indices, scenes or meshes are retained across the window.
		int64 Bytes=1;
		for (const auto& P : Patches)
		{
			const int64 Faces=P.Shape ? P.Shape->Faces.Num() : P.Faces.Num();
			const int64 Vertices=P.Shape ? P.Shape->Vertices.Num() : 3*Faces;
			Bytes+=Vertices*(sizeof(FVector)+sizeof(FVector3f))+Faces*(sizeof(FBox)+sizeof(FVector));
			constexpr int64 Stride=AnimationSurface::FFaceRefit::LeafSize;
			Bytes+=2*((Faces+Stride-1)/Stride)*sizeof(FBox);
		}
		Bytes+=int64(Pairs.Num())*(sizeof(FIntersectionWork)+sizeof(FPairSample)+64);
		Width+=int32(FMath::Min<int64>(MaxFrames-1,(32ll*1024*1024)/Bytes));
	}
	TArray<FWindowSlice,TInlineAllocator<MaxFrames>> Block;
	Block.SetNum(Width);
	// Additional readers live only for this measured page. They retain
	// their own revisions, refits, material bounds and scan slots. Never
	// clone one tree per frame, or include a mutable shared scan memo.
	struct FReaders { TArray<TUniquePtr<FSurfacePair>,TInlineAllocator<MaxFrames-1>> Extra; };
	TMap<FSurfacePair*,FReaders> Readers;
	int64 LaneBytes=0;
	constexpr int64 LaneBudget=48ll<<20;
	for (; Start<Samples.Num(); Start+=Width)
	{
		if (Stopped()) return false;
		// The consumer only sets this after a completed observation. All
		// workers and all footprint reads of the preceding block have joined.
		if (Dominated && *Dominated) break;
		const int32 Count=FMath::Min(Width,Samples.Num()-Start);
		if (Count==1)
		{
			if (!Read(Samples[Start],nullptr)) return false;
			continue;
		}
		const double Begin=FPlatformTime::Seconds();
		struct FSkinJob { int32 Frame,Patch; };
		TArray<FSkinJob> Skins,Prefixes;
		for (int32 T=0; T<Count; ++T)
		{
			auto& Slice=Block[T];
			Slice.Staged=false;
			Slice.Slots.Reset();
			Slice.Samples.Reset();
			if (!Read(Samples[Start+T],&Slice))
			{
				if (Input::FNativePhase::Cancelled()) Stopped();
				return false;
			}
			if (!Slice.Staged) continue;
			Slice.Skin.SetNum(Patches.Num());
			Slice.Samples.SetNum(Slice.Work.Num());
			for (auto& Patch : Slice.Skin)
			{
				Patch.Uses=0;
				Patch.Needed=Patch.Read=Patch.Prepared=false;
			}
			for (const auto& Job : Slice.Work)
				for (int32 I : {Job.Patches.X,Job.Patches.Y})
				{
					auto& Patch=Slice.Skin[I];
					if (Patch.Needed || !Shape(Patches[I])) continue;
					Patch.Needed=true;
					Skins.Add({T,I});
				}
		}
		if (Stopped()) return false;
		Skins.Sort([&](const FSkinJob& A,const FSkinJob& B) {
			return Patches[A.Patch].Shape->Vertices.Num()>Patches[B.Patch].Shape->Vertices.Num();
		});
		ParallelFor(TEXT("UaiWindowSkins"),Skins.Num(),1,[&](int32 Index) {
			if (Stop()) return;
			Input::FNativePhase Phase(nullptr,nullptr,Stop);
			const auto J=Skins[Index];
			auto& Slice=Block[J.Frame];
			auto& Patch=Slice.Skin[J.Patch];
			FString Why;
			const auto& Inputs=Slice.Bones;
			Patch.Read=Patch.Pose.Skin(Patches[J.Patch].Shape,Samples[Start+J.Frame].World,
				[&](FName Name,FTransform& Transform) {
					if (const auto* V=Inputs.Find(Name)) { Transform=*V; return true; }
					return false;
				},Why);
		},EParallelForFlags::Unbalanced);
		if (Stopped()) return false;
		for (const auto& Job : Skins)
		{
			const auto& Skin=Block[Job.Frame].Skin[Job.Patch];
			if (Skin.Read) VertexUpdates+=Skin.Pose.UpdatedVertices;
		}
		const double Skinned=FPlatformTime::Seconds();
		struct FRun
		{
			FSurfacePair* Pair;
			FPairCosts Before;
			double Prior;
			struct FItem { int32 Frame,Job; const AnimationSurface::FSelfTime* Time=nullptr; };
			TArray<FItem,TInlineAllocator<MaxFrames>> Items;
			double Elapsed=0.;
		};
		TMap<FSurfacePair*,int32> OwnerIndex;
		TArray<FRun> Runs;
		Runs.Reserve(Pairs.Num());
		int32 Measurements=0;
		for (int32 T=0; T<Count; ++T)
		{
			auto& Slice=Block[T];
			if (!Slice.Staged) continue;
			for (int32 J=0; J<Slice.Work.Num(); ++J)
			{
				const auto& Job=Slice.Work[J];
				const auto K=Job.Patches;
				auto& A=Slice.Skin[K.X];
				const auto& B=Slice.Skin[K.Y];
				if (!A.Read || !B.Read || !Job.Pair->CanBatchIntersection(A.Pose,B.Pose,Job.Tolerance)) continue;
				for (int32 Id:{K.X,K.Y})
				{
					auto& Region=Slice.Skin[Id];
					if (++Region.Uses!=1) continue;
					Region.Tolerance=Job.Tolerance;
					Prefixes.Add({T,Id});
				}
				int32& Run=OwnerIndex.FindOrAdd(Job.Pair,INDEX_NONE);
				if (Run==INDEX_NONE)
				{
					Run=Runs.Num();
					Runs.Add({Job.Pair,Job.Before,Job.PriorSeconds,{}});
				}
				Runs[Run].Items.Add({T,J});
				Slice.Slots.Add(K,J);
				++Measurements;
			}
		}
		ParallelFor(TEXT("UaiWindowPrefixes"),Prefixes.Num(),1,[&](int32 Index) {
			if (Stop()) return;
			const auto J=Prefixes[Index];
			auto& P=Block[J.Frame].Skin[J.Patch];
			P.Prepared=P.Prefix.Prepare(P.Pose,P.Tolerance,Stop);
		},EParallelForFlags::Unbalanced);
		if (Stopped()) return false;
		const double Prepared=FPlatformTime::Seconds();
		const auto Heavier=[](const FRun& A,const FRun& B) { return A.Prior*A.Items.Num()>B.Prior*B.Items.Num(); };
		Runs.Sort(Heavier);
		const int32 Original=Runs.Num();
		// One independent traversal per self pair. Readers may be split
		// below but the lists live unchanged until every run has joined.
		struct FTimeTask
		{
			AnimationSurface::FSurface* Surface=nullptr;
			AnimationSurface::FSelfTime Times[4];
			int64 Visits=0;
			double Seconds=0.;
		};
		TArray<FTimeTask> TimeTasks;
		int64 TimeBytes=0;
		if (Count==4) TimeTasks.Reserve(Original);
		for (auto& Run : Runs)
		{
			if (Run.Items.Num()!=4 || Count!=4) continue;
			const auto& Item=Run.Items[0];
			const auto& First=Block[Item.Frame];
			const auto K=First.Work[Item.Job].Patches;
			if (K.X!=K.Y) continue;
			const auto& ShapePose=First.Skin[K.X].Pose;
			auto* Surface=Run.Pair->SharedSelf(ShapePose);
			if (!Surface || Surface->NumFaces()<128) continue;
			// Bounds, four capped lists, sort scratch and allocation slack.
			const int64 Bytes=384ll*Surface->NumFaces()+sizeof(FTimeTask);
			if (TimeBytes+Bytes>(24ll<<20)) continue;
			bool Eligible=true;
			for (const auto& J:Run.Items)
			{
				const auto& Slice=Block[J.Frame];
				const auto& Patch=Slice.Skin[K.X];
				if (Slice.Work[J.Job].Patches!=K || !Patch.Prepared || Patch.Pose.Region!=ShapePose.Region ||
				    Patch.Prefix.Tolerance!=Slice.Work[J.Job].Tolerance || Patch.Prefix.Revision!=Patch.Pose.Revision)
					{ Eligible=false; break; }
			}
			if (!Eligible) continue;
			TimeBytes+=Bytes;
			auto& Task=TimeTasks.AddDefaulted_GetRef();
			Task.Surface=Surface;
			for (int I=0;I<4;++I)
			{
				auto& J=Run.Items[I];
				const auto& Prefix=Block[J.Frame].Skin[K.X].Prefix;
				auto& T=Task.Times[I];
				T.Refit=&Prefix.Faces;
				T.Positions=&Prefix.Positions;
				T.Tolerance=Prefix.Tolerance;
				J.Time=&T;
			}
		}
		if (!TimeTasks.IsEmpty())
		{
			const double TimeStart=FPlatformTime::Seconds();
			ParallelFor(TEXT("UaiSelfTimes"),TimeTasks.Num(),1,[&](int I) {
				auto& Task=TimeTasks[I];
				const double T0=FPlatformTime::Seconds();
				Task.Surface->PrepareSelfTimes(Task.Times,Stop,Task.Visits);
				Task.Seconds=FPlatformTime::Seconds()-T0;
			},EParallelForFlags::Unbalanced);
			if (Stopped()) return false;
			WindowBatches.TimeTreeSeconds+=FPlatformTime::Seconds()-TimeStart;
			WindowBatches.TimeTreeBytes=FMath::Max(WindowBatches.TimeTreeBytes,TimeBytes);
			for (const auto& Task:TimeTasks)
			{
				WindowBatches.TimeTreeWork+=Task.Seconds;
				WindowBatches.TimeTreeNodes+=Task.Visits;
				if (!Task.Times[0].Ready) { ++WindowBatches.TimeTreeFallbacks; continue; }
				++WindowBatches.TimeTrees;
				for (const auto& T:Task.Times) WindowBatches.TimeTreeCandidates+=T.Candidates;
			}
		}
		double Total=0.;
		for (const auto& Run : Runs) Total+=Run.Prior*Run.Items.Num();
		// Split only jobs longer than an even share. The canonical reader
		// keeps the last observation. Timing affects task placement only:
		// all geometric witnesses are consumed below in their original order.
		for (int32 I=0; I<Original; ++I)
		{
			if (Runs[I].Prior*Runs[I].Items.Num()<=Total/16.) break;
			if (Runs[I].Items.Num()<2) continue;
			if (Stopped()) return false;
			auto* const Primary=Runs[I].Pair;
			const int64 Bytes=Primary->WindowLaneBytes();
			if (!Bytes) continue;
			auto& Extra=Readers.FindOrAdd(Primary).Extra;
			const int32 N=Runs[I].Items.Num();
			for (int32 J=0; J+1<N; ++J)
			{
				if (!Extra.IsValidIndex(J))
				{
					if (Bytes>LaneBudget-LaneBytes) break;
					Extra.Add(MakeUnique<FSurfacePair>(*Primary));
					LaneBytes+=Bytes;
				}
				auto* const Reader=Extra[J].Get();
				const auto Item=Runs[I].Items[0];
				Runs[I].Items.RemoveAt(0,1,EAllowShrinking::No);
				FRun Part{Reader,Reader->Costs,Runs[I].Prior,{}};
				Part.Items.Add(Item);
				Runs.Add(MoveTemp(Part));
			}
		}
		if (Runs.Num()>Original) Runs.Sort(Heavier);
		WindowBatches.Forked+=Runs.Num()-Original;
		WindowBatches.MaxLanes=FMath::Max(WindowBatches.MaxLanes,Runs.Num()-Original);
		WindowBatches.PeakLaneBytes=FMath::Max(WindowBatches.PeakLaneBytes,LaneBytes);
		ParallelFor(TEXT("UaiWindowPairRuns"),Runs.Num(),1,[&](int32 Index) {
			auto& Run=Runs[Index];
			const double Began=FPlatformTime::Seconds();
			for (const auto& Item : Run.Items)
			{
				if (Stop()) return;
				auto& Slice=Block[Item.Frame];
				const auto& Job=Slice.Work[Item.Job];
				const auto& A=Slice.Skin[Job.Patches.X];
				const auto& B=Slice.Skin[Job.Patches.Y];
				FString Why;
				if (const auto* Raw=Run.Pair->Measure(A.Pose,B.Pose,Samples[Start+Item.Frame].At,
					Job.Tolerance,false,Why,Stop,A.Prepared ? &A.Prefix : nullptr,nullptr,B.Prepared ? &B.Prefix : nullptr,Item.Time))
					Slice.Samples[Item.Job]=*Raw;
			}
			Run.Elapsed=FPlatformTime::Seconds()-Began;
		},EParallelForFlags::Unbalanced);
		if (Stopped()) return false;
		const double Scanned=FPlatformTime::Seconds();
		const int32 BuildsBefore=PairBuilds;
		double Tail=0.;
		for (const auto& Run : Runs)
		{
			const auto& Cost=Run.Pair->Costs;
			CountMeasures(Cost,Run.Before);
			WindowBatches.RunSeconds+=Run.Elapsed;
			const int64 RefinedPairs=Cost.NearestPatches-Run.Before.NearestPatches;
			const int64 Paths=Cost.ReusedPaths-Run.Before.ReusedPaths;
			const int64 Incomplete=Cost.IncompleteNearest-Run.Before.IncompleteNearest;
			WindowBatches.NearestPatches+=RefinedPairs;
			WindowBatches.ReusedPaths+=Paths;
			WindowBatches.IncompleteNearest+=Incomplete;
			Tail=FMath::Max(Tail,Run.Elapsed);
			if (Run.Elapsed>WindowBatches.Slowest)
			{
				WindowBatches.Slowest=Run.Elapsed;
				WindowBatches.SlowestPair=Run.Pair->MemoPair;
				WindowBatches.SlowestRefit=Cost.RefitSeconds-Run.Before.RefitSeconds;
				WindowBatches.SlowestNarrow=Cost.NarrowSeconds-Run.Before.NarrowSeconds;
				WindowBatches.SlowestNearest=Cost.NearestSeconds-Run.Before.NearestSeconds;
				WindowBatches.SlowPatches=RefinedPairs;
				WindowBatches.SlowPaths=Paths;
				WindowBatches.SlowIncomplete=Incomplete;
			}
		}
		WindowBatches.TailSeconds+=Tail;
		if (PairBuilds>BuildsBefore)
		{
			WindowBatches.ColdBuilds+=PairBuilds-BuildsBefore;
			WindowBatches.ColdBatchSeconds+=Scanned-Begin;
		}
		// Survey coverage, footprints, unbatched pairs, missing inputs and
		// moving world bodies are all resolved on the original owner.
		for (int32 T=0; T<Count; ++T)
			if (Block[T].Staged && !Read(Samples[Start+T],&Block[T])) return false;
		++WindowBatches.TimeBlocks;
		WindowBatches.TimeSamples+=Count;
		WindowBatches.MaxSamples=FMath::Max(WindowBatches.MaxSamples,Count);
		WindowBatches.Count+=Count;
		WindowBatches.Pairs+=Measurements;
		WindowBatches.SkinSeconds+=Skinned-Begin;
		WindowBatches.PrefixSeconds+=Prepared-Skinned;
		WindowBatches.ScanSeconds+=Scanned-Prepared;
		WindowBatches.CollectSeconds+=FPlatformTime::Seconds()-Scanned;
	}
	return true;
}
bool FCharacterScene::Observe(FRuleCandidate &Pose, const FTransform &World, FRational At,
                              const FSceneObservation &Scene, TConstArrayView<Hard::FContact> Contacts,
                              TArray<FObservedPair> &Out, AssetEdit::FIssue &Issue, TArray<FGeometryReadback> *Playback,
                              TConstArrayView<FIntPoint> Selected, FPreservationProbe *Preservation, FRejectMeasured* RejectSelected,
                              TConstArrayView<int> NearestDrivers, bool SelectedNearest, double RequestedGapCm,bool LeftLimit,
                              FEntryProbe* Entries,FWindowSlice* Slice,FWindowSelection* Selection)
{
	Out.Reset();
	const auto* PriorOverlaps=Entries ? &Entries->Prior : nullptr;
	const bool Focused=Entries && Entries->Focused;
	if(Input::FNativePhase::Cancelled())
	{Issue={TEXT("operation_cancelled"),TEXT("The selected geometry preparation was cancelled.")};return false;}
	auto Unknown = [&](FString Reason, bool OutsideSurvey = false) {
		if (Out.ContainsByPredicate([&](const auto &R) { return !R.Sample.Complete && R.Sample.Coverage == Reason; }))
			return;
		auto &R = Out.AddDefaulted_GetRef();
		R.Sample.Complete = false;
		R.OutsideSurvey = OutsideSurvey;
		R.Sample.Coverage = MoveTemp(Reason);
		R.Sample.At = At;
	};
	if (!LOD)
	{
		Unknown(TEXT("No observed skeletal surface."));
		return true;
	}
	const auto *Relevant = ActivePatches.Find(At);
	const bool Selecting=Selection && !Selected.IsEmpty();
	if ((!Relevant || Relevant->IsEmpty()) && (Selected.IsEmpty() || Selecting))
		return true;
	const auto *Frame = Scene.Times.Find(At);
	if (!Frame)
	{
		Unknown(TEXT("No scene geometry observation at this exact Sequence time."));
		return true;
	}
	if (const auto *Missing = Frame->MissingMesh.Find({Owner, 0}))
	{
		Unknown(Owner + TEXT(": ") + *Missing);
		return true;
	}
	if (!Frame->Missing.IsEmpty())
		Unknown(Frame->Missing[0]);
	for (const auto &S : Scene.Missing)
		Unknown(S);
	const bool Collect=Slice && Slice->Staged;
	TMap<FName, FTransform> Bones;
	if (Collect) Bones=MoveTemp(Slice->Bones);
	auto Bone = [&](FName N, FTransform &OutT) {
		if (const auto *T = Bones.Find(N))
		{
			OutT = *T;
			return true;
		}
		const auto *I = Program->Skeleton.IndexByName.Find(N);
		if (!I || !Pose.ReadComponentTransform(*I, OutT, Issue))
			return false;
		Bones.Add(N, OutT);
		return true;
	};
	TArray<FBox> BBoxes;
	if (Collect) BBoxes=MoveTemp(Slice->Boxes);
	else BBoxes.Init(FBox(ForceInit), Patches.Num());
	TBitArray<> Read(false, Patches.Num());
	TBitArray<> Bound(false,Patches.Num());
	auto Bounds=[&](int J)
	{
		if(Bound[J])return true;
		Bound[J]=true;
		auto &Patch = Patches[J];
		bool Changed = !Patch.Bounds.IsValid || !Patch.BoundComponent.Equals(World, 0.);
		for (const auto &B : Patch.LocalBoxes)
		{
			FTransform CS;
			if (!Bone(B.Key, CS))
			{
				Unknown(B.Key.ToString() + TEXT(": missing skin influence."));
				return false;
			}
			const auto *Old = Patch.BoundBones.Find(B.Key);
			if (!Old || !Old->Equals(CS, 0.))
			{
				Patch.BoundBones.Add(B.Key, CS);
				Changed = true;
			}
		}
		if (Changed)
		{
			Patch.Bounds.Init();
			Patch.BoundComponent = World;
			for (const auto &B : Patch.LocalBoxes)
				Patch.Bounds += B.Value.TransformBy(Patch.BoundBones.FindChecked(B.Key)).TransformBy(World);
		}
		BBoxes[J] = Patch.Bounds;
		return true;
	};
	if (Collect)
	{
		for (int32 I=0; I<Slice->Skin.Num(); ++I)
			if (Slice->Skin[I].Read) Read[I]=true;
	}
	else if(Selected.IsEmpty() || Selecting)
	{
		if (Selecting) ++FocusedReads;
		else ++FullReads;
		for(int J=0;J<Patches.Num();++J)if(!Bounds(J))return true;
	}
	else ++FocusedReads;
	auto Skin = [&](int I, bool ReportFailure = true) -> FRegionPose * {
		if (Collect && Slice->Skin[I].Read) return &Slice->Skin[I].Pose;
		auto &P = Patches[I];
		Shape(P);
		if (!Read[I])
		{
			FString Why;
			if (!P.Pose.Skin(P.Shape, World, Bone, Why))
			{
				if (ReportFailure) Unknown(Why);
				return nullptr;
			}
			VertexUpdates += P.Pose.UpdatedVertices;
			Read[I] = true;
		}
		return &P.Pose;
	};
	auto PairTolerance = [](const FBox& A, const FBox& B) {
		const double Scale = FMath::Max(A.GetExtent().GetMax(), B.GetExtent().GetMax());
		return FMath::Max(UE_DOUBLE_KINDA_SMALL_NUMBER, Scale * std::numeric_limits<float>::epsilon());
	};
	auto AcquirePair = [&](FIntPoint Key, bool Internal) -> TUniquePtr<FSurfacePair>& {
		auto& Pair = Pairs.FindOrAdd(Key);
		if (!Pair)
		{
			Pair = MakeUnique<FSurfacePair>(Internal,false,Internal);
			Pair->Memo=Memo;
			Pair->MemoPair=Key;
		}
		return Pair;
	};
	auto Earlier=[&](FIntPoint K,double Tolerance)->FObservedPair* {
		if (!Selection || Selecting || !Patches.IsValidIndex(K.Y)) return nullptr;
		return Selection->Pairs.FindByPredicate([&](const FObservedPair& P) {
			return P.ScenePair==K && P.GeometryTolerance==Tolerance && P.Sample.At==At &&
			       P.Shapes[0]==Patches[K.X].Shape && P.Shapes[1]==Patches[K.Y].Shape;
		});
	};
	if (!Collect && BatchIntersections && !Focused && Selected.IsEmpty() && !Preservation && !RejectSelected && NearestDrivers.IsEmpty())
	{
		const double BatchStart=FPlatformTime::Seconds();
		// The first full observation has no bound pairs to dispatch. Populate
		// only the same internal candidates that Compare visits below. Keep
		// selection, world bodies, footprints and evidence in caller order.
		if (!PreparedFoldPairs && ReferenceFolds && !PriorOverlaps)
		{
			for (int I : *Relevant)
			{
				if (Input::FNativePhase::Cancelled()) break;
				for (int J=0; J<Patches.Num(); ++J)
				{
					if (J==I && Patches[I].LocalBoxes.Num()<=1) continue;
					const FIntPoint K(FMath::Min(I,J),FMath::Max(I,J));
					if (!BBoxes[K.X].ExpandBy(PairTolerance(BBoxes[K.X],BBoxes[K.Y])).Intersect(BBoxes[K.Y])) continue;
					if (!Pairs.Contains(K) && Skin(K.X,false) && Skin(K.Y,false)) AcquirePair(K,true);
				}
			}
			PreparedFoldPairs=true;
		}
		using FWork=FIntersectionWork;
		TArray<FWork> Work;
		TBitArray<> SkinNeeded(false,Patches.Num());
		TArray<TUniquePtr<FPreparedHandRegion>> Left;
		TArray<int32> Uses;
		Left.SetNum(Patches.Num());
		Uses.Init(0,Patches.Num());
		for (const auto& Known : Pairs)
		{
			if (Input::FNativePhase::Cancelled()) break;
			const FIntPoint K = Known.Key;
			if (PriorOverlaps && (K.X==K.Y || PriorOverlaps->Contains(K))) continue;
			if (!Patches.IsValidIndex(K.Y) || (!Relevant->Contains(K.X) && !Relevant->Contains(K.Y))) continue;
			if (K.X == K.Y && Patches[K.X].LocalBoxes.Num() <= 1) continue;
			const double Tolerance = PairTolerance(BBoxes[K.X], BBoxes[K.Y]);
			if (!BBoxes[K.X].ExpandBy(Tolerance).Intersect(BBoxes[K.Y])) continue;
			if (Earlier(K,Tolerance)) continue;
			SkinNeeded[K.X]=true;
			SkinNeeded[K.Y]=true;
			const auto& C=Known.Value->Costs;
			const double Prior=(C.RefitSeconds+C.NarrowSeconds+C.NearestSeconds)/FMath::Max(1,C.Scans);
			Work.Add({Known.Value.Get(),K,Tolerance,C,Prior});
		}
		if (Slice)
		{
			Slice->Boxes=MoveTemp(BBoxes);
			Slice->Bones=MoveTemp(Bones);
			Slice->Work=MoveTemp(Work);
			Slice->Staged=true;
			return !Input::FNativePhase::Cancelled();
		}
		const auto Stop = Work.Num() >= 8 ? Input::FNativePhase::StopPredicate() : TFunction<bool()>();
		if (Stop)
		{
			// Bounds() has already read the component transforms on the
			// owning thread. One writer per patch, no Pose graph access and
			// no parallel bit writes. Failed reads use the ordered path below.
			TArray<int32,TInlineAllocator<64>> Skins;
			for (TConstSetBitIterator<> It(SkinNeeded); It; ++It)
				if (!Read[It.GetIndex()] && Shape(Patches[It.GetIndex()])) Skins.Add(It.GetIndex());
			Skins.Sort([&](int32 A,int32 B) { return Patches[A].Shape->Vertices.Num()>Patches[B].Shape->Vertices.Num(); });
			TArray<uint8,TInlineAllocator<64>> Skinned;
			Skinned.SetNumZeroed(Skins.Num());
			ParallelFor(TEXT("UaiIntersectionSkin"),Skins.Num(),1,[&](int32 Index) {
				Input::FNativePhase Phase(nullptr,nullptr,Stop);
				auto& Patch=Patches[Skins[Index]];
				FString Why;
				Skinned[Index]=Patch.Pose.Skin(Patch.Shape,World,[&](FName Name,FTransform& T) {
					const auto* Transform=Patch.BoundBones.Find(Name);
					if (!Transform) return false;
					T=*Transform;
					return true;
				},Why);
			},EParallelForFlags::Unbalanced);
			for (int32 J=0; J<Skins.Num(); ++J)
				if (Skinned[J])
				{
					Read[Skins[J]]=true;
					VertexUpdates+=Patches[Skins[J]].Pose.UpdatedVertices;
				}
			Work.RemoveAll([&](const FWork& Job) {
				const auto K=Job.Patches;
				if (!Read[K.X] || !Read[K.Y] ||
				    !Job.Pair->CanBatchIntersection(Patches[K.X].Pose,Patches[K.Y].Pose,Job.Tolerance)) return true;
				++Uses[K.X];
				++Uses[K.Y];
				return false;
			});
			// Both sides have a single writer. Keep the original pair
			// coordinates and only use the other frame to cull candidates.
			TArray<FIntPoint,TInlineAllocator<64>> Prepare;
			for (int32 I=0; I<Work.Num(); ++I)
			{
				const auto K=Work[I].Patches;
				for (int32 Id:{K.X,K.Y})
					if (Uses[Id])
					{
						Prepare.Add({I,Id});
						Uses[Id]=0;
					}
			}
			ParallelFor(TEXT("UaiIntersectionPrefixes"),Prepare.Num(),1,[&](int32 Index) {
				const auto& Job=Work[Prepare[Index].X];
				const int32 I=Prepare[Index].Y;
				auto Prefix=MakeUnique<FPreparedHandRegion>();
				if (Prefix->Prepare(Patches[I].Pose,Job.Tolerance,Stop)) Left[I]=MoveTemp(Prefix);
			},EParallelForFlags::Unbalanced);
			// Each job owns one distinct raw pair result. Ordered witnesses, contact
			// footprints and rejection stay on the caller after both joins.
			// Start the longest prior scans first to reduce the per-pose tail.
			// Scheduling cannot change the order in which Compare consumes them.
			Work.Sort([](const FWork& A,const FWork& B) { return A.PriorSeconds>B.PriorSeconds; });
			ParallelFor(TEXT("UaiRecoveryIntersections"), Work.Num(), 1, [&](int32 I) {
				const auto& Job = Work[I];
				FString Why;
				Job.Pair->Measure(Patches[Job.Patches.X].Pose, Patches[Job.Patches.Y].Pose, At, Job.Tolerance, false, Why, Stop,
				                  Left[Job.Patches.X].Get(),nullptr,Left[Job.Patches.Y].Get());
			},EParallelForFlags::Unbalanced);
			++BatchIntersections->Count;
			BatchIntersections->Pairs += Work.Num();
			const int32 BuildsBefore=PairBuilds;
			for (const FWork& Job : Work)
				CountMeasures(Job.Pair->Costs, Job.Before);
			if (PairBuilds>BuildsBefore)
			{
				BatchIntersections->ColdBuilds+=PairBuilds-BuildsBefore;
				BatchIntersections->ColdBatchSeconds+=FPlatformTime::Seconds()-BatchStart;
			}
		}
		if (Input::FNativePhase::Cancelled())
		{
			Issue={TEXT("operation_cancelled"),TEXT("The selected geometry preparation was cancelled.")};
			return false;
		}
	}
	TSet<FIntPoint> Visited;
	struct FStagedPair
	{
		FIntPoint Key;
		FSurfacePair* Original;
		double Tolerance;
		TUniquePtr<FSurfacePair> Measured;
	};
	TArray<FStagedPair, TInlineAllocator<12>> Staged;
	int32 NextRow = 0;
	auto StagePreservation = [&](FIntPoint Key, TUniquePtr<FSurfacePair>& Current, double Tolerance) {
		if (Key == Preservation->First || !Current->CanStageIntersection()) return;
		auto Consume = [&]() {
			for (auto& Item : Staged)
				if (Item.Key == Key && Item.Original == Current.Get() && Item.Tolerance == Tolerance && Item.Measured)
				{
					Current = MoveTemp(Item.Measured);
					++Preservation->Consumed;
					return true;
				}
			return false;
		};
		if (Consume()) return;
		const auto* Start = Preservation->AcceptedOrder.Find(Key);
		if (!Start || *Start < NextRow) return;
		Staged.Reset();
		// The accepted ordering predicts work only. The original traversal below still owns the first rejection.
		const int32 End = FMath::Min(*Start + 48, Preservation->Accepted.Num());
		for (NextRow = *Start; NextRow < End && Staged.Num() < 12; ++NextRow)
		{
			const FIntPoint K = Preservation->Accepted[NextRow].ScenePair;
			if (!Patches.IsValidIndex(K.X) || !Patches.IsValidIndex(K.Y) || !Read[K.X] || !Read[K.Y] ||
			    K == Preservation->First || (K != Key && Visited.Contains(K))) continue;
			auto* Pair = Pairs.Find(K);
			if (!Pair || !(*Pair)->CanStageIntersection()) continue;
			const double Tol = PairTolerance(BBoxes[K.X], BBoxes[K.Y]);
			if (!(*Pair)->CanBatchIntersection(Patches[K.X].Pose, Patches[K.Y].Pose, Tol)) continue;
			Staged.Add({K, Pair->Get(), Tol, nullptr});
		}
		const auto Stop = Staged.Num() >= 4 ? Input::FNativePhase::StopPredicate() : TFunction<bool()>();
		if (!Stop) return;
		++Preservation->Batches;
		Preservation->Staged += Staged.Num();
		ParallelFor(TEXT("UaiPreserveRegionPairs"), Staged.Num(), 2, [&](int32 I) {
			auto& Item = Staged[I];
			if (Stop()) return;
			auto Candidate = MakeUnique<FSurfacePair>(*Item.Original);
			FString Why;
			if (Candidate->Measure(Patches[Item.Key.X].Pose, Patches[Item.Key.Y].Pose, At, Item.Tolerance, false, Why, Stop))
				Item.Measured = MoveTemp(Candidate);
		});
		Consume();
	};
	TSet<int> NearPatches;
	for (int Driver : NearestDrivers)
		if (const auto* Influenced = MaterialByAncestor.Find(Driver))
			for (int K : *Influenced) NearPatches.Add(K);
	auto Compare = [&](int I, int J, const FBodySample *Body) {
		if (!NearestDrivers.IsEmpty() && !NearPatches.Contains(I) && !NearPatches.Contains(J)) return;
		const FIntPoint Key(I, J);
		if (PriorOverlaps && (I==J || PriorOverlaps->Contains(Key))) return;
		if (Visited.Contains(Key))
			return;
		Visited.Add(Key);
		FBox Other(ForceInit);
		FRegionPose *B = nullptr;
		if (Body)
		{
			B = &Obstacles.FindOrAdd(Body->Region);
			FString Why;
			if (!B->Rigid(Body->Region, Body->World, Why))
			{
				Unknown(Why);
				return;
			}
			Other = B->Bounds;
		}
		else
			Other = BBoxes[J];
		const double Tolerance = PairTolerance(BBoxes[I], Other);
		// The ordinary intersection pass keeps its original boxes. A cold, already loaded
		// soft target may start with a small positive clearance between disjoint patch boxes.
		const bool LocalSpacing = SelectedNearest && !Selected.IsEmpty() && !Body;
		const double Extent = FMath::Min(BBoxes[I].GetExtent().Size(),Other.GetExtent().Size());
		const double Margin = LocalSpacing ? FMath::Max(Tolerance,Extent) :
			(NearestDrivers.IsEmpty() ? Tolerance : FMath::Max(Tolerance,.1*Extent + RequestedGapCm));
		const bool Possible = BBoxes[I].ExpandBy(Margin).Intersect(Other);
		if (!Possible)
		{
			if (!PriorOverlaps && Pairs.Contains(Key))
			{
				auto &Clear = Out.AddDefaulted_GetRef();
				Clear.ScenePair = Key;
				Clear.Sample.At = At;
				Clear.Sample.Id[0] = Patches[I].Shape->Id;
				Clear.Sample.Id[1] = Body ? Body->Region->Id : Patches[J].Shape->Id;
				Clear.Sample.Bounds[0] = BBoxes[I];
				Clear.Sample.Bounds[1] = Other;
				Clear.Sample.ErrorCm = Tolerance;
			}
			return;
		}
		auto *A = Skin(I);
		if (!B)
			B = Skin(J);
		if (!A || !B)
			return;
		if (PriorOverlaps && !A->Bounds.ExpandBy(Tolerance).Intersect(B->Bounds)) return;
		auto& Pair = AcquirePair(Key,!Body);
		FString Why;
		if (!Body && RejectSelected && Pair->HasCrossingHint())
		{
			if (const auto Limit = RejectSelected->CompleteBaseline(Key))
			{
				const double Start = FPlatformTime::Seconds();
				bool Same = false;
				const bool Proven = Pair->ProvesCrossing(*A, *B, Tolerance, *Limit, Same);
				++RejectSelected->Checks;
				RejectSelected->SameSix += Same;
				RejectSelected->Seconds += FPlatformTime::Seconds()-Start;
				if (Proven)
				{
					bool Reject=true;
					if (RejectSelected->Audit && !RejectSelected->Checked)
					{
						RejectSelected->CheckedSeconds = FPlatformTime::Seconds()-Start;
						FPairSample Full;
						FString Detail;
						const double FullStart=FPlatformTime::Seconds();
						Reject = Pair->Sample(*A,*B,At,Tolerance,false,{},Full,Detail) &&
							(!Full.Complete || Penetration(Full)>*Limit+Full.ErrorCm);
						RejectSelected->FullSeconds=FPlatformTime::Seconds()-FullStart;
						RejectSelected->Checked=true;
						RejectSelected->Agrees=Reject;
					}
					if(Reject) { RejectSelected->Proven=Key; return; }
				}
			}
		}
		FObservedPair Result;
		Result.GeometryTolerance = Tolerance;
		Result.ScenePair = Key;
		Result.Shapes[0] = A->Region;
		Result.Shapes[1] = B->Region;
		Result.Candidate[0] = true;
		Result.Candidate[1] = !Body;
		const auto Before = Pair->Costs;
		if (Preservation && !Body && !LocalSpacing && NearestDrivers.IsEmpty()) StagePreservation(Key, Pair, Tolerance);
		const int32* Slot=Collect && !Body ? Slice->Slots.Find(Key) : nullptr;
		if (auto* Prior=Earlier(Key,Tolerance))
		{
			Result.Sample=MoveTemp(Prior->Sample);
			++Selection->Reused;
		}
		else if (Slot && Slice->Samples[*Slot] && Slice->Work[*Slot].Pair==Pair.Get() &&
		    Slice->Work[*Slot].Tolerance==Tolerance)
		{
			Result.Sample=MoveTemp(Slice->Samples[*Slot].GetValue());
			++WindowBatches.OrderedReads;
		}
		else if (!Pair->Sample(*A,*B,At,Tolerance,LocalSpacing || !NearestDrivers.IsEmpty(),{},Result.Sample,Why))
		{
			Unknown(Why);
			return;
		}
		++PairQueries;
		CountMeasures(Pair->Costs, Before);
		TArray<FContactFootprint> Allowed;
		for (const auto &Contact : Contacts)
		{
			if (!(LeftLimit ? Contact.Window.ContainsLeftLimit(At) : Contact.Window.Contains(At)) || !Contact.Axes)
				continue;
			const bool Same = !Body && Contact.Reference.Kind == Input::EReferenceKind::SameTreeBone;
			const bool Opposite = Same && Patches[J].Bone == Contact.Bone && Patches[I].Bone == Contact.Reference.Bone;
			if (!Opposite &&
			    !(Patches[I].Bone == Contact.Bone &&
			      ((Same && Patches[J].Bone == Contact.Reference.Bone) ||
			       (Body && !Body->Alias.IsEmpty() && Body->Alias == Contact.Reference.Binding &&
			        (Contact.Reference.Bone.IsNone() || Contact.Reference.Bone == Body->Region->Id.BodyBone)))))
				continue;
			FTransform CS;
			if (!Bone(Contact.Bone, CS))
				continue;
			// Only the observed native tangent and its two actual features can form a permissible footprint.
			const FVector Anchor = World.TransformPosition(CS.TransformPosition(Contact.From.GetLocation()));
			// This contact supplies an anchor but no authored footprint width. Only the observed tangent
			// within the measured surface precision can be attributed to this contact.
			const double Radius = Result.Sample.ErrorCm;
			for (auto &W : Result.Sample.Witnesses)
			{
				if (W.Kind != EFeature::Touch)
					continue;
				FContactFootprint Foot;
				Foot.Id[0] = Result.Sample.Id[0];
				Foot.Id[1] = Result.Sample.Id[1];
				Foot.Anchor = Anchor;
				Foot.Radius = Radius;
				for (int Side = 0; Side < 2; ++Side)
					Foot.Triangles[Side].Add(W.Point[Side].Triangle);
				if (Foot.Allows(W, Foot.Id[0], Foot.Id[1]))
				{
					W.Allowed = true;
					Allowed.Add(MoveTemp(Foot));
				}
			}
		}
		if (Body && Entries && Result.Sample.Complete)
		{
			// Match the representative contour used by the proposal. Use the
			// observed posed triangle, including native primitive scaling.
			const FWitness* Longest=nullptr;
			for (const auto& W : Result.Sample.Witnesses)
				if (!W.Allowed && W.Kind==EFeature::Crossing && (!Longest || W.Measure>Longest->Measure)) Longest=&W;
			if (Longest && B->Region->Faces.IsValidIndex(Longest->Point[1].LocalFace))
			{
				const auto& V=B->Region->Faces[Longest->Point[1].LocalFace].Vertices;
				const auto N=(B->Points[V.Y]-B->Points[V.X]).Cross(B->Points[V.Z]-B->Points[V.X]).GetSafeNormal();
				if (N.IsNormalized()) Entries->PlaneNormals.Add(Key,N);
			}
		}
		if (Playback && BatchIntersections==&WindowBatches && Result.Sample.Complete)
			MeasureContour(Result,*A,*B);
		if (Playback && (Possible || Result.Sample.Hit()))
		{
			auto &R = Playback->AddDefaulted_GetRef();
			R.At = At;
			R.Side[0] = A->Region;
			R.Side[1] = B->Region;
			R.Skinned[0] = true;
			R.Skinned[1] = !Body;
			R.World[0] = World;
			R.World[1] = B->Component;
			R.Contacts = MoveTemp(Allowed);
			R.Candidate = Penetration(Result.Sample);
			R.CandidateMeasured=Result.Sample.Complete;
			for (const auto& W : Result.Sample.Witnesses)
			{
				if (W.Allowed || !Result.Sample.Complete) continue;
				if (W.Kind==EFeature::Coplanar)
					R.MaxCoplanarCm2=FMath::Max(R.MaxCoplanarCm2,W.Measure);
				else if (W.Kind==EFeature::Crossing)
					R.MaxSegmentCm=FMath::Max(R.MaxSegmentCm,FVector::Distance(W.Line[0],W.Line[1]));
				else if (W.Kind==EFeature::Containment) R.Contained=true;
				if (W.SignedGap && *W.SignedGap < -Result.Sample.ErrorCm)
					R.MaxNegativeGapCm=FMath::Max(R.MaxNegativeGapCm,-*W.SignedGap);
			}
		}
		if (Preservation && !PreservesPair(Preservation->Accepted, Result))
		{
			Preservation->Rejected = Key;
			++RejectedTrials;
		}
		Out.Add(MoveTemp(Result));
	};
	auto CompareKnown = [&](FIntPoint K) {
		if (K.Y < Patches.Num())
			Compare(K.X, K.Y, nullptr);
		else
		{
			const auto Matches = [&](const FBodySample &B) {
				const auto *Key = ObstacleKeys.Find(B.Region);
				return Key && *Key == K.Y;
			};
			const auto *Body = Frame->Dynamic.FindByPredicate(Matches);
			if (!Body)
				Body = Scene.Static.FindByPredicate(Matches);
			if (Body)
				Compare(K.X, K.Y, Body);
		}
	};
	if (!Selected.IsEmpty())
	{
		for (const auto K : Selected)
		{
			// A coverage probe can only count pairs the ordinary full read
			// reaches. It may neither grow the registry nor force a new pair.
			if (Selecting && (!Patches.IsValidIndex(K.X) || !Patches.IsValidIndex(K.Y) || K.X>K.Y ||
			    !Pairs.Contains(K) || (!Relevant->Contains(K.X) && !Relevant->Contains(K.Y)) ||
			    (K.X==K.Y && Patches[K.X].LocalBoxes.Num()<=1))) continue;
			if(!Bounds(K.X) || (K.Y<Patches.Num() && !Bounds(K.Y)))return true;
			const int32 Count=Out.Num();
			CompareKnown(K);
			if(RejectSelected && (RejectSelected->Proven.X!=INDEX_NONE || (Out.Num()>Count && RejectSelected->Worse(Out.Last()))))
			{
				if (RejectSelected->Proven.X==INDEX_NONE && K.Y<Patches.Num())
					if (const auto Limit=RejectSelected->CompleteBaseline(K))
						if (auto* Pair=Pairs.Find(K); Pair && *Pair)
							(*Pair)->RememberCrossing(*Limit+Out.Last().Sample.ErrorCm);
				++FocusedEarly;
				if(K==Selected[0])++FocusedFirst;
				break;
			}
		}
		if (!Focused || !Relevant) return true;
	}
	if (Preservation && Preservation->First.X != INDEX_NONE &&
	    (Relevant->Contains(Preservation->First.X) || Relevant->Contains(Preservation->First.Y)))
	{
		CompareKnown(Preservation->First);
		if (Preservation->Rejected.X != INDEX_NONE)
		{
			++RejectedOnFirst;
			return true;
		}
	}
	for (int I : *Relevant)
	{
		if (Focused && !Bounds(I)) return true;
		if (const auto *Survey = Scene.Surveyed.Find(Owner); Survey && LeavesSurveyBox(*Survey,BBoxes[I]))
			Unknown(SurveyReason(Patches[I].Bone),true);
		for (const auto &Other : Frame->RoleBounds)
			if (Other.Key != Owner && Other.Value.Intersect(BBoxes[I]))
				Unknown(
				    Other.Key +
				    TEXT(": simultaneous separately edited surface has no confirmed joint surface pair at this time."));
		for (int J = 0; !Focused && J < Patches.Num(); ++J)
			if (J != I || Patches[I].LocalBoxes.Num() > 1)
			{
				Compare(FMath::Min(I, J), FMath::Max(I, J), nullptr);
				if (Preservation && Preservation->Rejected.X != INDEX_NONE)
					return true;
			}
		auto External = [&](const FBodySample &B) {
			int *Id = ObstacleKeys.Find(B.Region);
			if (!Id)
			{
				const int New = Patches.Num() + ObstacleKeys.Num();
				Id = &ObstacleKeys.Add(B.Region, New);
			}
			Compare(I, *Id, &B);
		};
		for (const auto &B : Scene.Static)
		{
			External(B);
			if (Preservation && Preservation->Rejected.X != INDEX_NONE)
				return true;
		}
		for (const auto &B : Frame->Dynamic)
		{
			External(B);
			if (Preservation && Preservation->Rejected.X != INDEX_NONE)
				return true;
		}
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Collision
