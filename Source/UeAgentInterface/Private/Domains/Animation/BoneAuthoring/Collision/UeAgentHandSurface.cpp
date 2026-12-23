#include "Domains/Animation/BoneAuthoring/Collision/UeAgentHandSurface.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "HAL/PlatformTime.h"
#include "Hash/xxhash.h"
#include "Async/ParallelFor.h"
#include <limits>
namespace UE::UAI::BoneAuthoring::Collision
{
bool FHandSurface::Prepare(TSharedPtr<const FMeshLOD> LOD, const FConstraintProgram &P, int Index, FString Instance,
                           int PreviewLOD, FString &Why)
{
	if (!LOD || !P.Geometry.IsValidIndex(Index))
	{
		Why = TEXT("No observed native LOD or compiled hand declaration.");
		return false;
	}
	TArray<FRegionRef> Selected;
	if (!LOD->Hand(P.Skeleton, P.Geometry[Index], Instance, PreviewLOD, Selected, Why))
		return false;
	Program = &P;
	RuleId = Index;
	Regions = MoveTemp(Selected);
	Layouts.Reset(Regions.Num());
	for (const auto& Region : Regions) Layouts.Add(MakeShared<FRegionPose::FSkinLayout>(*Region));
	Poses.Reset();
	Poses.SetNum(Regions.Num());
	PreparedRegions.SetNum(Regions.Num());
	VertexUpdates = 0;
	Contributions.Reset();
	for (int L = 0; L < Regions.Num(); ++L)
		for (int R = L + 1; R < Regions.Num(); ++R)
			Contributions.AddDefaulted_GetRef().Sides = {L, R};
	AnswerRevisions.Reset();
	LastAnswer.Reset();
	InfluenceFrames.Reset();
	TSet<FName> Seen;
	for (int R=0;R<Regions.Num();++R)
		for (const auto& Entry:Regions[R]->VerticesByBone)
			if (!Seen.Contains(Entry.Key))
			{
				Seen.Add(Entry.Key);
				const int32* Bone = P.Skeleton.IndexByName.Find(Entry.Key);
				InfluenceFrames.Add({R, Bone ? *Bone : INDEX_NONE, Entry.Key});
			}
	EarlierAnswers.Reset();
	AnswerOrder.Reset();
	FirstAnswer=0;
	RetiredAnswers=0;
	EarlierBytes=0;
	UpgradeTime.Reset();
	return true;
}
bool FHandSurface::Observe(FRuleCandidate &Q, const FTransform &World, FRational At, FName Focus,
                           TArray<FPairSample> &Out, FHandResult &Result, FString &Why)
{
	Out.Reset();
	if (!Program)
	{
		Why = TEXT("Hand predicate has no prepared surface.");
		return false;
	}
	if (!Focus.IsNone() && !Regions.ContainsByPredicate([&](const auto &R) { return R->Id.Region == Focus; }))
	{
		Why = TEXT("Unknown hand region ") + Focus.ToString();
		return false;
	}
	if (!Skin(Q, World, Why)) return false;
	const auto &Rule = Program->Geometry[RuleId];
	for (auto& Part : Contributions)
	{
		const int L = Part.Sides.X, R = Part.Sides.Y;
		if (!Focus.IsNone() && Regions[L]->Id.Region != Focus && Regions[R]->Id.Region != Focus) continue;
		if (!Part.Pair().Sample(Poses[L], Poses[R], At, Rule.AdjacencyCm, false, {}, Out.AddDefaulted_GetRef(), Why))
			return false;
	}
	Result = HandPredicate(Rule, Out);
	return true;
}
bool FHandSurface::Skin(FRuleCandidate& Q, const FTransform& World, FString& Why,bool UseLayout)
{
	AssetEdit::FIssue Issue;
	TMap<FName, FTransform> ObservedBones;
	auto Bone = [&](FName Name, FTransform &OutTransform) {
		if (const auto *Cached = ObservedBones.Find(Name))
		{
			OutTransform = *Cached;
			return true;
		}
		const int *B = Program->Skeleton.IndexByName.Find(Name);
		if (!B || !Q.ReadComponentTransform(*B, OutTransform, Issue))
			return false;
		ObservedBones.Add(Name, OutTransform);
		return true;
	};
	for (int I = 0; I < Regions.Num(); ++I)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		if (!Poses[I].Skin(Regions[I], World, Bone, Why,UseLayout ? Layouts[I].Get() : nullptr))
			return false;
		VertexUpdates += Poses[I].UpdatedVertices;
	}
	return true;
}
int64 FHandSurface::ReaderBytes() const
{
	int64 Bytes=sizeof(FHandSurface);
	for (const auto& R : Regions)
	{
		// Include both copies of a pair's centered positions and the
		// complete refit/tree. History is split across lanes separately.
		Bytes+=int64(Regions.Num())*(int64(R->Vertices.Num())*80+int64(R->Faces.Num())*224);
	}
	return Bytes;
}
TUniquePtr<FHandSurface> FHandSurface::NewReader(int Width)
{
	auto Copy=MakeUnique<FHandSurface>();
	Copy->Program=Program;
	Copy->RuleId=RuleId;
	Copy->Regions=Regions;
	Copy->Layouts=Layouts;
	Copy->InfluenceFrames=InfluenceFrames;
	Copy->Poses.SetNum(Regions.Num());
	Copy->PreparedRegions.SetNum(Regions.Num());
	Readers=Copy->Readers=Width;
	for (auto& Part : Contributions)
	{
		auto& Other=Copy->Contributions.AddDefaulted_GetRef();
		Other.Sides=Part.Sides;
		Part.Lanes=Other.Lanes=Width;
		if (Part.State) Part.State->HandReaders=Width;
	}
	return Copy;
}
FSurfacePair& FHandSurface::FContribution::Pair()
{
	if (!State)
	{
		State = MakeUnique<FSurfacePair>(true);
		State->CacheHandScans = true;
		State->HandReaders=Lanes;
	}
	return *State;
}
FHandReading FHandSurface::Survey(int Index, const FGeometryConstraint &Rule, Solve::FGoalPose &Q,
                                                      const FTransform &Component, FRational At, bool ProbeInputs, bool Upgrade,
                                                      bool ProtectInitial)
{
	FHandReading A;
	if (Index != RuleId || !Program || &Rule != &Program->Geometry[RuleId])
	{
		A.Detail = TEXT("Hand surface does not cover this declaration.");
		return A;
	}
	++Calls;
	const bool Reread=Upgrade && ProbeInputs;
	const bool FirstInRun=Reread && (!UpgradeTime || UpgradeTime.GetValue()!=At);
	if (Reread)
	{
		++UpgradeCalls;
		UpgradeRuns+=int(FirstInRun);
		UpgradeTime=At;
	}
	else UpgradeTime.Reset();
	auto FrameKey = [&](const FTransform &T)
	{
		const auto R = T.GetRotation();
		const auto P = T.GetTranslation(), S = T.GetScale3D();
		CurrentKey.Append({P.X, P.Y, P.Z, R.X, R.Y, R.Z, R.W, S.X, S.Y, S.Z});
	};
	auto BeginKey = [&]() {
		CurrentKey.Reset(10 * (InfluenceFrames.Num() + 1));
		FrameKey(Component);
	};
	auto HashKey = [&]() {
		return FXxHash64::HashBuffer(CurrentKey.GetData(), CurrentKey.Num() * sizeof(double)).Hash;
	};
	auto FindEarlier = [&](uint64 Hash) -> const FHandReading* {
		for (auto It = EarlierAnswers.CreateConstKeyIterator(Hash); It; ++It)
			if (It.Value().Time == At && It.Value().Transforms == CurrentKey)
				return &It.Value().Answer;
		return nullptr;
	};
	// A private boundary trial asks only for the predicate. A complete previous answer at
	// this time needs no vertex updates when every skin input is identical.
	bool ObservedInputs = ProbeInputs && !EarlierAnswers.IsEmpty() && !Component.ContainsNaN();
	uint64 Hash = 0;
	if (ObservedInputs)
	{
		if (Input::FNativePhase::Cancelled()) return A;
		BeginKey();
		AssetEdit::FIssue Issue;
		for (const auto& Frame : InfluenceFrames)
		{
			FTransform T;
			if (!Q.Rules.ReadComponentTransform(Frame.Bone, T, Issue) || T.ContainsNaN())
			{
				ObservedInputs = false;
				break;
			}
			FrameKey(T);
		}
		if (ObservedInputs)
		{
			Hash = HashKey();
			if (const auto* Saved = FindEarlier(Hash))
			{
				if (Input::FNativePhase::Cancelled()) return A;
				++BeforeSkinHits;
				UpgradeHits+=int(Reread);
				UpgradeRunHits+=int(FirstInRun);
				return *Saved;
			}
		}
	}
	const double SkinStart=FPlatformTime::Seconds();
	if (!Skin(Q.Rules, Component, A.Detail,true)) return A;
	SkinSeconds+=FPlatformTime::Seconds()-SkinStart;
	if (LastAnswer)
	{
		bool Same = true;
		for (int I = 0; I < Poses.Num(); ++I) Same &= AnswerRevisions[I] == Poses[I].Revision;
		if (Same)
		{
			++SameHand;
			return *LastAnswer;
		}
	}
	if (!ObservedInputs)
	{
		BeginKey();
		for (const auto& Frame : InfluenceFrames)
			FrameKey(Poses[Frame.Region].Bones.FindChecked(Frame.Name));
		Hash = HashKey();
		if (const auto* Saved = FindEarlier(Hash))
		{
			AnswerRevisions.Reset(Poses.Num());
			for (const auto& Pose : Poses) AnswerRevisions.Add(Pose.Revision);
			LastAnswer = *Saved;
			return *Saved;
		}
	}
	struct FRead
	{
		const FPairSample* Sample = nullptr;
		const FPreparedHandRegion* Left = nullptr;
		const FPreparedHandRegion* Right = nullptr;
		bool Clear=false;
		double ProofSeconds=0.;
		FVector Plane = FVector::ZeroVector;
		FString Failure;
	};
	TArray<FRead, TInlineAllocator<16>> Reads;
	Reads.SetNum(Contributions.Num());
	TArray<int, TInlineAllocator<16>> Pending;
	auto Measure = [&](int Index, TFunctionRef<bool()> Cancelled) {
		auto& Part = Contributions[Index];
		auto& Read = Reads[Index];
		if (Read.Left && Read.Right)
		{
			const double Begin=FPlatformTime::Seconds();
			Read.Clear=Part.Pair().ClearHandPair(Poses[Part.Sides.X],Poses[Part.Sides.Y],
			    Rule.AdjacencyCm,*Read.Left,*Read.Right,Cancelled);
			Read.ProofSeconds=FPlatformTime::Seconds()-Begin;
			if (Read.Clear) return;
		}
		Read.Sample = Part.Pair().Measure(Poses[Part.Sides.X], Poses[Part.Sides.Y], At, Rule.AdjacencyCm,
		                                 false, Read.Failure, Cancelled, Read.Left,
		                                 Read.Plane.IsZero() ? nullptr : &Read.Plane,Read.Right);
	};
	for (int I = 0; I < Contributions.Num(); ++I)
	{
		if (Input::FNativePhase::Cancelled()) return {};
		const auto& Part = Contributions[I];
		const auto& L = Poses[Part.Sides.X];
		const auto& R = Poses[Part.Sides.Y];
		if (Part.Revision[0] == L.Revision && Part.Revision[1] == R.Revision) continue;
		// This box only selects work. The proof and the fallback both
		// use the declared tolerance and the current, oriented region pair.
		if (L.Bounds.ExpandBy(Rule.AdjacencyCm).Intersect(R.Bounds)) Pending.Add(I);
		else Measure(I, Input::FNativePhase::Cancelled);
	}
	// A single prepared region serves either orientation for this pose. All
	// jobs join before a pose or its scratch storage can be replaced.
	const double PrepareStart = FPlatformTime::Seconds();
	TArray<int,TInlineAllocator<8>> Changed;
	for (int I : Pending)
	{
		const FIntPoint Sides=Contributions[I].Sides;
		for (int J : {Sides.X,Sides.Y})
		{
			auto& Region=PreparedRegions[J];
			const bool Reused=Region.Revision && Region.Revision==Poses[J].Revision &&
			                  Region.Source==Poses[J].Region.Get() && Region.Tolerance==Rule.AdjacencyCm;
			if (!Reused) Changed.AddUnique(J);
		}
		Reads[I].Left=&PreparedRegions[Sides.X];
		Reads[I].Right=&PreparedRegions[Sides.Y];
	}
	// Choose a sufficient edge perturbation budget for the likely pair
	// frames. Each pair independently checks its actual displacement
	// against the resulting proof; this estimate cannot clear a pair.
	FBox Range(ForceInit);
	for (const auto& Pose : Poses) Range+=Pose.Bounds;
	const double EdgeChange=Range.IsValid ?
		16.*std::numeric_limits<float>::epsilon()*(1.+Range.GetSize().GetAbsMax())+
		4096.*std::numeric_limits<double>::epsilon()*(1.+Range.Min.GetAbsMax()+Range.Max.GetAbsMax()) : 0.;
	const auto Stop=Readers==1 && (Pending.Num()>=4 || Changed.Num()>=3) ?
	    Input::FNativePhase::StopPredicate() : TFunction<bool()>();
	if (Stop && Changed.Num()>=3)
	{
		Changed.Sort([&](int L,int R) { return Regions[L]->Faces.Num()>Regions[R]->Faces.Num(); });
		ParallelFor(TEXT("UaiHandPoseBounds"),Changed.Num(),1,[&](int Slot) {
			if (Stop()) return;
			const int J=Changed[Slot];
			PreparedRegions[J].Prepare(Poses[J],Rule.AdjacencyCm,Stop,EdgeChange);
		},EParallelForFlags::Unbalanced);
	}
	else
		for (int J : Changed)
			if (!PreparedRegions[J].Prepare(Poses[J],Rule.AdjacencyCm,Input::FNativePhase::Cancelled,EdgeChange)) return {};
	if (Input::FNativePhase::Cancelled()) return {};
	for (int J : Changed)
	{
		const auto& Region=PreparedRegions[J];
		if (!Region.Revision || Region.Revision!=Poses[J].Revision || Region.Tolerance!=Rule.AdjacencyCm) return {};
		PreparedFaces+=Region.Faces.Boxes.Num();
		OpenCoverageFaces+=Region.Faces.OpenFaces.Num();
	}
	PrepareSeconds+=FPlatformTime::Seconds()-PrepareStart;
	// A wrist axis proposes a separator. Only the original pair's rounded, expanded triangle
	// boxes and nondegenerate open-shell coverage can confirm it.
	const double SelectionStart = FPlatformTime::Seconds();
	const auto Uniform = [](const FTransform& Transform) {
		const FVector Scale = Transform.GetScale3D();
		return Scale.X > 0. && Scale.X == Scale.Y && Scale.X == Scale.Z;
	};
	const FTransform* Wrist = Poses[0].Bones.Find(Regions[0]->Id.Region);
	if (!Pending.IsEmpty() && Wrist && Uniform(Component) && !Component.ContainsNaN() &&
	    !InfluenceFrames.ContainsByPredicate([&](const FInfluenceFrame& Frame) {
		    return !Uniform(Poses[Frame.Region].Bones.FindChecked(Frame.Name));
	    }))
	{
		const FQuat Orientation = Component.GetRotation() * Wrist->GetRotation();
		const FVector Origin = Poses[0].Bounds.GetCenter();
		TArray<FBox, TInlineAllocator<8>> Bounds;
		Bounds.Init(FBox(ForceInit), Poses.Num());
		for (int I : Pending)
		{
			if (!Reads[I].Left->Faces.Nodes.IsEmpty() && !Reads[I].Right->Faces.Nodes.IsEmpty()) continue;
			const auto Sides = Contributions[I].Sides;
			for (int Side : {Sides.X, Sides.Y})
			{
				auto& Bound = Bounds[Side];
				if (Bound.IsValid) continue;
				const auto& Points = Poses[Side].Points;
				for (int V = 0; V < Points.Num(); ++V)
				{
					if ((V & 255) == 0 && Input::FNativePhase::Cancelled()) return {};
					Bound += Orientation.UnrotateVector(Points[V] - Origin);
				}
			}
			const auto& Left = Bounds[Sides.X];
			const auto& Right = Bounds[Sides.Y];
			const FVector Forward = Right.Min - Left.Max, Back = Left.Min - Right.Max;
			double Best = Rule.AdjacencyCm;
			int BestAxis = INDEX_NONE;
			for (int Axis = 0; Axis < 3; ++Axis)
			{
				const double Gap = FMath::Max(Forward[Axis], Back[Axis]);
				if (Gap > Best) { Best = Gap; BestAxis = Axis; }
			}
			if (BestAxis != INDEX_NONE)
			{
				FVector Direction = FVector::ZeroVector;
				Direction[BestAxis] = Forward[BestAxis] > Back[BestAxis] ? 1. : -1.;
				Reads[I].Plane = Orientation.RotateVector(Direction);
			}
		}
	}
	PlaneSelectionSeconds += FPlatformTime::Seconds() - SelectionStart;
	if (Stop && Pending.Num()>=4)
	{
		++Batches;
		BatchedPairs += Pending.Num();
		ParallelFor(TEXT("UaiHandRegionPairs"), Pending.Num(), 3, [&](int Job) { Measure(Pending[Job], Stop); });
	}
	else
		for (int I : Pending) Measure(I, Input::FNativePhase::Cancelled);
	if (Input::FNativePhase::Cancelled()) return {};
	FHandResult Total;
	const FString* Incomplete = nullptr;
	for (int I = 0; I < Contributions.Num(); ++I)
	{
		if (Input::FNativePhase::Cancelled()) return {};
		auto& Part = Contributions[I];
		const auto& L = Poses[Part.Sides.X];
		const auto& R = Poses[Part.Sides.Y];
		if (Part.Revision[0] != L.Revision || Part.Revision[1] != R.Revision)
		{
			ClearWorkSeconds+=Reads[I].ProofSeconds;
			if (Reads[I].Clear)
			{
				++CertifiedClears;
				Part.Result={};
				Part.Complete=true;
				Part.Coverage.Reset();
			}
			else
			{
				UncertainPairs+=int(Reads[I].Left!=nullptr);
				const auto* Sample = Reads[I].Sample;
				if (!Sample) { A.Detail = MoveTemp(Reads[I].Failure); return A; }
				Part.Result = HandPredicate(Rule, MakeArrayView(Sample, 1));
				Part.Complete = Sample->Complete;
				Part.Coverage = Sample->Coverage;
			}
			Part.Revision[0] = Part.Complete ? L.Revision : 0;
			Part.Revision[1] = R.Revision;
		}
		else ++SamePair;
		Total.Count += Part.Result.Count;
		Total.LongestCm = FMath::Max(Total.LongestCm, Part.Result.LongestCm);
		if (!Part.Complete && !Incomplete) Incomplete = &Part.Coverage;
	}
	A.LongestCm=Total.LongestCm;
	A.Count=Total.Count;
	A.Exceeded=Total.LongestCm >= Rule.SingleCm || Total.Count >= Rule.Count;
	A.Complete=!Incomplete;
	if (A.Exceeded)
	{
		A.CrossingScore = Total.LongestCm / FMath::Max(double(Rule.SingleCm),UE_DOUBLE_SMALL_NUMBER)
		                  + double(Total.Count) / FMath::Max(1,int(Rule.Count));
	}
	if (Incomplete) A.Detail = *Incomplete;
	if (Input::FNativePhase::Cancelled()) return {};
	AnswerRevisions.Reset(Poses.Num());
	for (const auto& Pose : Poses) AnswerRevisions.Add(Pose.Revision);
	if (Incomplete) LastAnswer.Reset();
	else
	{
		LastAnswer = A;
		const int64 Capacity = (8 * 1024 * 1024)/Readers;
		const int64 Bytes = sizeof(FRememberedHand) + CurrentKey.GetAllocatedSize() + A.Detail.GetAllocatedSize() + 64 + 2*sizeof(FExpiry);
		if (Bytes <= Capacity)
		{
			// A sequential reread of a page larger than this lane's share
			// would evict its entire cached suffix before reaching it. Roll
			// the tail instead: a miss can still serve the other side at this
			// time. A recovery about to recheck its initial page has the
			// same locality. Ordinary pages retain FIFO order. Serials form a
			// contiguous range, disambiguating equal hashes at either end.
			const bool KeepPrefix=Reread || (ProtectInitial && ProbeInputs);
			while (EarlierBytes + Bytes > Capacity)
			{
				const uint64 Expiring=KeepPrefix ? RetiredAnswers+uint64(AnswerOrder.Num()-FirstAnswer-1) : RetiredAnswers;
				const auto Expired=KeepPrefix ? AnswerOrder.Pop(EAllowShrinking::No) : AnswerOrder[FirstAnswer++];
				for (auto It=EarlierAnswers.CreateKeyIterator(Expired.Hash); It; ++It)
					if (It.Value().Serial==Expiring) { It.RemoveCurrent(); break; }
				if (!KeepPrefix) ++RetiredAnswers;
				else if (Reread) ++TailReplacements;
				EarlierBytes-=Expired.Bytes;
			}
			if (FirstAnswer && FirstAnswer*2>=AnswerOrder.Num())
			{
				AnswerOrder.RemoveAt(0,FirstAnswer,EAllowShrinking::No);
				FirstAnswer=0;
			}
			const uint64 Serial=RetiredAnswers+uint64(AnswerOrder.Num()-FirstAnswer);
			EarlierAnswers.Add(Hash, FRememberedHand{Serial, At, CurrentKey, A});
			AnswerOrder.Add({Hash,Bytes});
			EarlierBytes += Bytes;
		}
	}
	return A;
}
FHandSurface::~FHandSurface()
{
	if (!Calls) return;
	const auto C=Costs();
	UE_LOG(LogTemp, Display, TEXT("Hand region refit rule=%d prepared=%lld used_left=%lld prepare_s=%.6f pair_refit_s=%.6f reused_coverage_faces=%lld shared=%lld empty=%lld search_in_refit_s=%.6f open_coverage_faces=%lld certified_clears=%lld uncertain_pairs=%lld skin_s=%.6f proof_work_s=%.6f"),
	       RuleId, PreparedFaces, C.PreparedFacesUsed, PrepareSeconds, C.RefitSeconds, C.PreparedCoverageFaces,C.SharedOpen,C.SharedClears,C.SharedSearchSeconds,
	       OpenCoverageFaces,CertifiedClears,UncertainPairs,SkinSeconds,ClearWorkSeconds);
	UE_LOG(LogTemp, Display, TEXT("Bone hand observation rule=%d calls=%lld hand_hits=%lld pair_hits=%lld rev_hits=%d box_clear=%d two_slots=%d scans=%d earlier=%lld bytes=%lld batches=%lld batched_pairs=%lld before_skin_hits=%lld plane_tests=%d plane_clears=%d plane_select_s=%.6f plane_test_s=%.6f upgrade_calls=%lld upgrade_hits=%lld upgrade_runs=%lld upgrade_run_hits=%lld upgrade_tail_replacements=%lld"),
	       RuleId, Calls, SameHand, SamePair, C.Reuses,C.BoxClears,C.ExactScanReuses,C.Scans,C.Earlier,C.HistoryBytes,Batches,BatchedPairs,BeforeSkinHits,
	       C.HandPlaneTests,C.HandPlaneClears,PlaneSelectionSeconds,C.HandPlaneSeconds,
	       UpgradeCalls,UpgradeHits,UpgradeRuns,UpgradeRunHits,TailReplacements);
}
FPairCosts FHandSurface::Costs() const
{
	FPairCosts Total;
	for (const auto &Part : Contributions)
	{
		if (!Part.State) continue;
		const auto &C = Part.State->Costs;
		Total.Builds += C.Builds;
		Total.Refits += C.Refits;
		Total.Reuses += C.Reuses;
		Total.Scans += C.Scans;
		Total.BoxClears += C.BoxClears;
		Total.HandPlaneTests += C.HandPlaneTests;
		Total.HandPlaneClears += C.HandPlaneClears;
		Total.HandPlaneSeconds += C.HandPlaneSeconds;
		Total.ExactScanReuses += C.ExactScanReuses;
		Total.Earlier += C.Earlier;

		Total.HistoryBytes += C.HistoryBytes;
		Total.PreparedFacesUsed += C.PreparedFacesUsed;
		Total.PreparedCoverageFaces += C.PreparedCoverageFaces;
		Total.SharedOpen+=C.SharedOpen;
		Total.SharedClears+=C.SharedClears;
		Total.SharedSearchSeconds+=C.SharedSearchSeconds;
		Total.RefitSeconds += C.RefitSeconds;
		Total.TestedPairs += C.TestedPairs;
		Total.ClosestPairs += C.ClosestPairs;
	}
	return Total;
}
} // namespace UE::UAI::BoneAuthoring::Collision
