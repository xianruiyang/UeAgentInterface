#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedRelations.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Misc/PackageName.h"

namespace UE::UAI::BoneAuthoring::Output
{
FSelectedBatch *FSelectedBatch::Get(bool Create)
{
	auto *Bindings = AssetEdit::FDraftBindings::Current();
	if (!Bindings)
		return nullptr;
	auto &Data = Bindings->Data(TEXT("bone_animation"));
	if (!Data && Create)
		Data = MakeShared<FSelectedBatch>();
	return static_cast<FSelectedBatch *>(Data.Get());
}
namespace
{
FProduct *Product(const FString &Package)
{
	auto *Batch = FSelectedBatch::Get();
	return Batch ? Batch->Products.Find(FPackageName::ObjectPathToPackageName(Package)) : nullptr;
}
bool Problem(const FContribution &C, const FString &Other, FName Bone, int32 Frame, FString Why, AssetEdit::FIssue &I)
{
	// Two prescribed grids really cannot coexist. Differing generated bone keys
	// only disqualify the current proposal, including when an explicit native edit owns that key.
	const bool Candidate = Bone != NAME_None;
	I = {Candidate ? TEXT("animation_bone_output_overlap") : TEXT("animation_output_conflict"),
	     FString::Printf(TEXT("%s, bone %s, native frame %d: %s; related input %s."), *C.Source, *Bone.ToString(),
	                     Frame, *Why, *Other),
	     {TEXT("bone_animation"), C.Clip.Alias, TEXT("output"), TEXT("anim_sequence")}};
	I.File = TEXT("animation.hjson");
	I.bPreparationIncomplete = Candidate;
	return false;
}
FTransform Sample(const Preview::FNativeTrack &T, int32 J)
{
	return FTransform(FQuat(T.Rotations[J]), FVector(T.Positions[J]), FVector(T.Scales[J]));
}
} // namespace
bool CheckLatestContribution(const FProduct &P, AssetEdit::FIssue &I)
{
	const int32 K = P.Contributions.Num() - 1;
	if (K > 0)
	{
		const auto &B = P.Contributions[K];
		for (int32 H = 0; H < K; ++H)
		{
			const auto &A = P.Contributions[H];
			const FString Other = A.Source + TEXT(" / bone_animation.") + A.Clip.Alias + TEXT(".output");
			if (A.Plan.Grid.Rate != B.Plan.Grid.Rate || A.Plan.Total != B.Plan.Total)
				return Problem(B, Other, NAME_None, B.Plan.Start, TEXT("The selected output grids differ"), I);
			const int32 First = FMath::Max(A.Plan.Start, B.Plan.Start),
			            Last = FMath::Min(A.Plan.Start + A.Plan.Grid.Intervals, B.Plan.Start + B.Plan.Grid.Intervals);
			if (First > Last)
				continue;
			TMap<FName, const Preview::FNativeTrack *> ByBone;
			for (const auto &T : A.Clip.Tracks)
				ByBone.Add(T.Name, &T);
			for (const auto &TB : B.Clip.Tracks)
			{
				const auto *Found = ByBone.Find(TB.Name);
				if (!Found)
					continue;
				const auto &TA = **Found;
				for (int F = First; F <= Last; ++F)
				{
					const int JA = F - A.Plan.Start, JB = F - B.Plan.Start;
					const uint16 MA = TA.Owned[JA], MB = TB.Owned[JB];
					if (!MA || !MB)
						continue;
					// Compare the two actual coordinate projections in both orders. This also handles different joint
					// bases.
					const auto VA = Sample(TA, JA), VB = Sample(TB, JB);
					FTransform AB = TA.Joint.ReferenceLocal, BA = AB;
					FString Why;
					if (!MergeJointSample(TA.Joint, MA, VA, AB, Why) || !MergeJointSample(TB.Joint, MB, VB, AB, Why) ||
					    !MergeJointSample(TB.Joint, MB, VB, BA, Why) || !MergeJointSample(TA.Joint, MA, VA, BA, Why) ||
					    !AB.Equals(BA, UE_KINDA_SMALL_NUMBER))
						return Problem(
						    B, Other, TA.Name, F,
						    Why.IsEmpty() ? TEXT("The two producers require incompatible local coordinates") : Why, I);
				}
			}
		}
	}
	return true;
}
namespace
{
bool CheckExplicit(const FProduct &P, const FContribution &C, UAnimSequence &Candidate, AssetEdit::FIssue &I)
{
	const auto *Original = C.Plan.Selection.Target;
	const auto *Before = Original ? Original->GetDataModel() : nullptr;
	const auto *After = Candidate.GetDataModel();
	if (!Before || !After)
		return false;
	const FString Other = C.Plan.Selection.Package + TEXT(" / animation.hjson");
	for (const auto &Edit : P.ExplicitEdits)
	{
		const auto &K = Edit.Key;
		if (K.IsEmpty())
			continue;
		if (K[0] == TEXT("number_of_frames") && After->GetNumberOfFrames() != C.Plan.Total)
			return Problem(C, Other + TEXT(".number_of_frames"), NAME_None, C.Plan.Start,
			               TEXT("Conflicting native interval count"), I);
		if (K[0] == TEXT("frame_rate") && After->GetFrameRate() != C.Plan.Grid.Rate)
			return Problem(C, Other + TEXT(".frame_rate"), NAME_None, C.Plan.Start,
			               TEXT("Conflicting native sample rate"), I);
		if (K[0] != TEXT("bone_tracks"))
			continue;
		for (const auto &T : C.Clip.Tracks)
		{
			if (K.Num() > 1 && FName(*K[1]) != T.Name)
				continue;
			const int Id = Candidate.GetSkeleton()->GetReferenceSkeleton().FindBoneIndex(T.Name);
			if (Id == INDEX_NONE)
				continue;
			const bool Was = Before->IsValidBoneTrackName(T.Name), Now = After->IsValidBoneTrackName(T.Name);
			for (int J = 0; J < C.Clip.SolvedSamples; ++J)
			{
				const uint16 Mask = T.Owned[J];
				if (!Mask)
					continue;
				const int F = C.Plan.Start + J;
				if (Was && !Now)
					return Problem(C, Other, T.Name, F,
					               TEXT("Explicit track removal conflicts with the generated samples"), I);
				if (!Now)
					continue;
				const auto Old = Was && F < Before->GetNumberOfKeys()
				                     ? Before->GetBoneTrackTransform(T.Name, FFrameNumber(F))
				                     : Candidate.GetSkeleton()->GetReferenceSkeleton().GetRefBonePose()[Id];
				const auto User = After->GetBoneTrackTransform(T.Name, FFrameNumber(F)), Desired = Sample(T, J);
				if (Old.Equals(User, UE_KINDA_SMALL_NUMBER))
					continue;
				for (int Bit = 0; Bit < int(EJointComponent::Count); ++Bit)
				{
					const uint16 One = uint16(1) << Bit;
					if (!(Mask & One))
						continue;
					FTransform UserChange = Old, Generated = User;
					FString Why;
					if (!MergeJointSample(T.Joint, One, User, UserChange, Why) ||
					    !MergeJointSample(T.Joint, One, Desired, Generated, Why) ||
					    (!UserChange.Equals(Old, UE_KINDA_SMALL_NUMBER) &&
					     !Generated.Equals(User, UE_KINDA_SMALL_NUMBER)))
						return Problem(C, Other + TEXT(".") + FString::Join(K, TEXT(".")), T.Name, F,
						               TEXT("Selected native and generated coordinates differ"), I);
				}
			}
		}
	}
	return true;
}
void FreezeCombined(FProduct &P, UAnimSequence &A)
{
	// Capture the final composed expectation once. Later legal contributions can touch an earlier proposal's guards.
	auto &F = P.Final;
	F = P.Contributions[0].Plan;
	F.Changes.Reset();
	F.Playback.Reset();
	F.Outside.Reset();
	const auto *Model = A.GetDataModel();
	struct FAcceptedKey
	{
		FVector3f Position, Scale;
		FQuat4f Rotation;
	};
	TMap<FName, TMap<int32, FAcceptedKey>> Accepted;
	for (const auto &C : P.Contributions)
	{
		for (const auto &Edit : C.Plan.Changes)
		{
			auto &Keys = Accepted.FindOrAdd(Edit.Bone);
			for (int32 J = 0; J < Edit.Keys.PosKeys.Num(); ++J)
				Keys.Add(Edit.First + J,
				         FAcceptedKey{Edit.Keys.PosKeys[J], Edit.Keys.ScaleKeys[J], Edit.Keys.RotKeys[J]});
		}
		auto Capture = [&](FBoundary B, TArray<FBoundary> &Dest) {
			const int Id = A.GetSkeleton()->GetReferenceSkeleton().FindBoneIndex(B.Bone);
			B.Raw = Model->EvaluateBoneTrackTransform(B.Bone, B.Frame, A.Interpolation);
			B.Played = A.GetSkeleton()->GetReferenceSkeleton().GetRefBonePose()[Id];
			A.GetBoneTransform(B.Played, FSkeletonPoseBoneIndex(Id),
			                   FAnimExtractContext(Model->GetFrameRate().AsSeconds(B.Frame)), false);
			Dest.Add(MoveTemp(B));
		};
		for (const auto &B : C.Plan.Playback)
			Capture(B, F.Playback);
		for (const auto &B : C.Plan.Outside)
		{
			bool Edited = false;
			for (const auto &Other : P.Contributions)
				if (&C != &Other && B.Frame.AsDecimal() >= Other.Plan.Start &&
				    B.Frame.AsDecimal() <= Other.Plan.Start + Other.Plan.Grid.Intervals)
				{
					Edited =
					    Other.Plan.Changes.ContainsByPredicate([&](const FTrackEdit &E) { return E.Bone == B.Bone; });
					if (Edited)
						break;
				}
			if (!Edited)
				F.Outside.Add(B);
		}
	}
	// Verify from accepted keys in controller order. Each shared model sample has one final expected SRT.
	for (auto &Bone : Accepted)
	{
		TArray<int32> Frames;
		Bone.Value.GetKeys(Frames);
		Frames.Sort();
		FTrackEdit *Span = nullptr;
		for (int32 Frame : Frames)
		{
			if (!Span || Frame != Span->First + Span->Keys.PosKeys.Num())
			{
				Span = &F.Changes.AddDefaulted_GetRef();
				Span->Bone = Bone.Key;
				Span->First = Frame;
			}
			const auto &Key = Bone.Value.FindChecked(Frame);
			Span->Keys.PosKeys.Add(Key.Position);
			Span->Keys.RotKeys.Add(Key.Rotation);
			Span->Keys.ScaleKeys.Add(Key.Scale);
		}
	}
}
} // namespace
bool HasProduct(const FString &Package)
{
	return Product(Package) != nullptr;
}
bool ChangedProduct(const FString &Package)
{
	const auto *P = Product(Package);
	return P && P->Changed;
}
bool ReadIssue(const FString &Package, const FString &Code, AssetEdit::FIssue &I)
{
	const auto *P = Product(Package);
	if (!P || P->Issue.Code.IsEmpty() || P->Issue.Code != Code)
		return false;
	I = P->Issue;
	return true;
}
bool SetNativeEdits(const FString &Package, TConstArrayView<AssetEdit::FDocumentEdit> Edits, AssetEdit::FIssue &I)
{
	auto *P = Product(Package);
	if (!P)
		return true;
	for (const auto &E : Edits)
		if (!E.Key.IsEmpty() &&
		    (E.Key[0] == TEXT("bone_tracks") || E.Key[0] == TEXT("frame_rate") || E.Key[0] == TEXT("number_of_frames")))
			P->ExplicitEdits.Add(E);
	return true;
}
// A physical sample may round-trip through native Euler channels. Only the
// completed proposal determines the edit. Keep every representable change,
// including tiny rotations and the two keys flanking an edited span.
static int32 RemoveUnchangedNativeTracks(FPrepared& Plan, const UAnimSequence& Candidate)
{
	if (Plan.Selection.New || Plan.ChangeGrid || !Candidate.GetDataModel()) return 0;
	const auto* Model=Candidate.GetDataModel();
	TArray<FFrameNumber> Grid;
	TArray<FTransform> Encoded;
	return Plan.Changes.RemoveAll([&](const FTrackEdit& Edit)
	{
		const int32 Count=Edit.Before.PosKeys.Num();
		if (Edit.Add || !Count || Count!=Plan.Grid.Intervals+1 || !Model->IsValidBoneTrackName(Edit.Bone))
			return false;
		if (Grid.IsEmpty())
		{
			Grid.Reserve(Count);
			for (int J=0;J<Count;++J) Grid.Emplace(Plan.Start+J);
		}
		Encoded.Reset(Count);
		Model->GetBoneTrackTransforms(Edit.Bone,Grid,Encoded);
		if (Encoded.Num()!=Count) return false;
		for (int J=0;J<Count;++J)
		{
			const auto& V=Encoded[J];
			if (FVector3f(V.GetTranslation())!=Edit.Before.PosKeys[J] ||
				FVector3f(V.GetScale3D())!=Edit.Before.ScaleKeys[J] ||
				!FQuat4f(V.GetRotation()).Equals(Edit.Before.RotKeys[J],0.f)) return false;
		}
		return true;
	});
}

bool WriteSelected(UAnimSequence &A, const FString &Package, bool Proposal, AssetEdit::FIssue &I)
{
	auto *P = Product(Package);
	if (!P)
		return true;
	const bool Prepare = !P->Prepared;
	if (Prepare && !Proposal)
	{
		I = {TEXT("animation_output_not_prepared"), TEXT("The native proposal is missing.")};
		return false;
	}
	if (Prepare)
		for (const auto &C : P->Contributions)
			if (!CheckExplicit(*P, C, A, I))
			{
				I.Root = C.Source;
				P->Issue = I;
				return false;
			}
	for (int32 J = 0; J < P->Contributions.Num(); ++J)
	{
		auto &C = P->Contributions[J];
		auto &Plan = C.Plan;
		auto *Observed = Prepare && !J && P->ExplicitEdits.IsEmpty() ? Plan.Selection.Target : nullptr;
		const bool SparseBaseline = Prepare && !J && Plan.Merged && P->ExplicitEdits.IsEmpty();
		Plan.Selection.Target = &A;
		if (Prepare)
		{
			if (J && Plan.Selection.New)
			{
				Plan.Selection.New = false;
				Plan.ChangeGrid = false;
				Plan.PreviousRate = A.GetDataModel()->GetFrameRate();
				Plan.PreviousCount = A.GetDataModel()->GetNumberOfFrames();
			}
			if (!SparseBaseline && !Merge(C.Clip, Plan, I, Observed))
			{
				I.Root = C.Source;
				P->Issue = I;
				return false;
			}
		}
		bool ChangedBaseline = false;
		bool Applied = Apply(Plan, I, &ChangedBaseline);
		if (!Applied && SparseBaseline && ChangedBaseline)
			Applied = Merge(C.Clip, Plan, I, Observed) && Apply(Plan, I);
		if (!Applied)
		{
			I.Root = C.Source;
			P->Issue = I;
			return false;
		}
		if (Prepare)
		{
			Plan.ReusedObservedMerge = SparseBaseline && !ChangedBaseline;
			if (C.Clip.PhysicalReport && !J && P->Contributions.Num()==1 && P->ExplicitEdits.IsEmpty())
			{
				const int Skipped=RemoveUnchangedNativeTracks(Plan,A);
				C.Clip.PhysicalReport->SetNumberField(TEXT("equal_encoded_tracks"),Skipped);
			}
			P->Changed |= !Plan.Changes.IsEmpty() || Plan.ChangeGrid;
		}
		if (const auto& Report=C.Clip.PhysicalReport)
		{
			const auto* Stage=Proposal?TEXT("proposal_write"):TEXT("native_write");
			double Count=0.;
			Report->TryGetNumberField(FString(Stage)+TEXT("_calls"),Count);
			Report->SetNumberField(FString(Stage)+TEXT("_calls"),Count+1.);
			Report->SetNumberField(FString(Stage)+TEXT("_ms"),Plan.WriteMs);
			Report->SetNumberField(TEXT("changed_tracks"),Plan.Changes.Num());
			Report->SetNumberField(Proposal?TEXT("proposal_key_samples"):TEXT("key_samples_written"),Plan.WrittenSamples);
		}
		UE_LOG(
		    LogTemp, Display,
		    TEXT("Generated native output proposal=%d merge_ms=%.3f native_ms=%.3f changed_tracks=%d span_samples=%d"),
		    Proposal, Plan.PrepareMs, Plan.WriteMs, Plan.Changes.Num(), Plan.WrittenSamples);
	}
	if (Prepare && P->Contributions.Num() > 1)
		FreezeCombined(*P, A);
	P->Prepared = true;

	if (!Proposal) return true;
	if (!VerifySelected(A, Package, I)) return false;
	for (const auto& C:P->Contributions)
		if (C.Clip.PlayedPhysics && !CheckPhysics(C.Plan,C.Clip,A,false,I))
		{
			I.Root=C.Source;
			P->Issue=I;
			return false;
		}
	for (const auto& C:P->Contributions)
		if (const auto& R=C.Clip.PhysicalReport)
			Diagnostics::UpdatePhysicalReport(C.Source,C.Clip.Alias,*R,P->Changed?TEXT("proposal"):TEXT("unchanged_keys"));
	P->ContactProposal = &A;
	auto* Batch = FSelectedBatch::Get();
	if (!ValidatePublicationContacts(*Batch, Package, I))
	{
		P->Issue = I;
		return false;
	}
	return true;
}
void BindDiskObservation(const FString& Package,UAnimSequence* Asset)
{
	if(auto* P=Product(Package)){P->Reopened=Asset;P->Published.Reset();}
}
void ObservePublished(UAnimSequence& A,const FString& Package)
{
	if(auto* P=Product(Package);P && P->Reopened.Get()==&A)P->Published=&A;
}
bool VerifySelected(UAnimSequence &A, const FString &Package, AssetEdit::FIssue &I)
{
	auto *P = Product(Package);
	if (!P) return true;
	if (P->Prepared && Verify(P->Contributions.Num()==1 ? P->Contributions[0].Plan : P->Final,A,I))
	{
		if (P->Reopened.Get()!=&A) return true;
		bool Valid=true;
		for (const auto& C:P->Contributions)
			if (C.Clip.PlayedPhysics && !C.Clip.PhysicalReport->HasField(TEXT("reopened")) &&
				!CheckPhysics(C.Plan,C.Clip,A,true,I))
			{
				Valid=false;
				break;
			}
		if (Valid)
		{
			for (const auto& C:P->Contributions)
				if (const auto& Review=C.Clip.PlayedRelations) Review->Inspect(C.Plan,C.Clip,A);
			return true;
		}
	}
	if (!P->Contributions.IsEmpty())
		I.Root = P->Contributions[0].Source;
	P->Issue = I;
	return false;
}
} // namespace UE::UAI::BoneAuthoring::Output
