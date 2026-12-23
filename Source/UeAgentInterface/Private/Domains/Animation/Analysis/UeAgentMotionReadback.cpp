#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/Skeleton.h"
#include "Animation/AnimationPoseData.h"
#include "Animation/AttributesRuntime.h"
#include "AnimationRuntime.h"
#include "BoneContainer.h"
#include "BonePose.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/FrameRate.h"
#include "Misc/MemStack.h"

namespace UE::UAI::BoneAuthoring::Readback
{
namespace
{
TArray<TSharedPtr<FJsonValue>> Numbers(FVector V)
{
	return {MakeShared<FJsonValueNumber>(V.X), MakeShared<FJsonValueNumber>(V.Y), MakeShared<FJsonValueNumber>(V.Z)};
}
bool Unavailable(const TCHAR **Missing, const TCHAR *Reason)
{
	if (Missing)
		*Missing = Reason;
	return false;
}

bool PlaybackTime(const IAnimationDataModel &Model, FRational SourceBegin, int32 StartFrame, FRational At,
                  double &Seconds, const TCHAR **Missing)
{
	const FFrameRate Rate = Model.GetFrameRate();
	const int32 Frames = Model.GetNumberOfFrames();
	if (SourceBegin.Denominator <= 0 || At.Denominator <= 0 ||
	    SourceBegin.Numerator == MIN_int64 || At.Numerator == MIN_int64)
		return Unavailable(Missing, TEXT("native_clock_unavailable"));
	FRational Elapsed, Start, Duration, MovieTime;
	SourceBegin.Numerator = -SourceBegin.Numerator;
	if (Frames < 0 || !At.Add(SourceBegin, Elapsed) ||
	    !FRational{StartFrame, 1}.Scale(Rate.Denominator, Rate.Numerator, Start) ||
	    !FRational{Frames, 1}.Scale(Rate.Denominator, Rate.Numerator, Duration) || !Elapsed.Add(Start, MovieTime))
		return Unavailable(Missing, TEXT("native_clock_unavailable"));
	// An AnimSequence includes its final model key. GetPlayLength() stores
	// a rounded float, and clamping to it can select the previous Step key.
	if (MovieTime.Numerator < 0 || Duration < MovieTime)
		return Unavailable(Missing, TEXT("native_time_out_of_range"));
	Seconds = MovieTime.AsDouble();
	return true;
}
} // namespace
FVector Angular(FQuat Q)
{
	Q.Normalize();
	if (Q.W < 0.)
		Q = Q * -1.;
	return Q.ToRotationVector() * (180. / UE_DOUBLE_PI);
}
void ExtractPose(UAnimSequence& Sequence, const FBoneContainer& Bones, double Seconds,
                 TFunctionRef<void(int32, const FTransform&)> Visit)
{
	FMemMark Mark(FMemStack::Get());
	FCompactPose Pose;
	Pose.SetBoneContainer(&Bones);
	FBlendedCurve Curves;
	Curves.InitFrom(Bones);
	UE::Anim::FStackAttributeContainer Attributes;
	FAnimationPoseData Data(Pose, Curves, Attributes);
	const FAnimExtractContext Context(Seconds, false);
	auto StorePose = [&](const FCompactPose &P) {
		for (int32 I = 0; I < Bones.GetCompactPoseNumBones(); ++I)
			Visit(I, P[FCompactPoseBoneIndex(I)]);
	};
	if (Sequence.IsValidAdditive())
	{
		Pose.ResetToAdditiveIdentity();
		Sequence.GetAnimationPose(Data, Context);
		FCompactPose Base;
		Base.SetBoneContainer(&Bones);
		FBlendedCurve BaseCurves;
		BaseCurves.InitFrom(Bones);
		UE::Anim::FStackAttributeContainer BaseAttributes;
		FAnimationPoseData BaseData(Base, BaseCurves, BaseAttributes);
		Sequence.GetAdditiveBasePose(BaseData, Context);
		FAnimationRuntime::AccumulateAdditivePose(BaseData, Data, 1.f, Sequence.GetAdditiveAnimType());
		Base.NormalizeRotations();
		StorePose(Base);
	}
	else
	{
		Pose.ResetToRefPose();
		Sequence.GetAnimationPose(Data, Context);
		StorePose(Pose);
	}
}
TSharedRef<FJsonObject> Range(FRational Begin, FRational End)
{
	auto R = MakeShared<FJsonObject>();
	R->SetNumberField(TEXT("begin_s"), Begin.AsDouble());
	R->SetNumberField(TEXT("end_s"), End.AsDouble());
	return R;
}
void FReader::BindMesh(USkeletalMesh &Mesh, TConstArrayView<FName> Observed)
{
	Skeleton = Mesh.GetSkeleton();
	const auto &Ref = Mesh.GetRefSkeleton();
	TSet<FBoneIndexType> Required;
	for (FName Name : Observed)
		for (int32 I = Ref.FindBoneIndex(Name); I != INDEX_NONE && !Required.Contains(I); I = Ref.GetParentIndex(I))
			Required.Add(I);
	TArray<FBoneIndexType> Indices = Required.Array();
	Indices.Sort();
	MeshBones = MakeShared<FBoneContainer>();
	if (!Skeleton || Indices.IsEmpty())
		return;
	MeshBones->InitializeTo(Indices, UE::Anim::FCurveFilterSettings(UE::Anim::ECurveFilterMode::DisallowAll), Mesh);
	for (const auto MeshId : Indices)
		MeshToSkeleton.Add(Skeleton->GetReferenceSkeleton().FindBoneIndex(Ref.GetBoneName(MeshId)));
}
bool FReader::DecodeMesh(FRational At, TFunctionRef<void(int32, const FTransform&)> Visit, const TCHAR** Missing)
{
	const auto* Model = Movie ? Movie->GetDataModel() : nullptr;
	if (!Model || !MeshBones) return Unavailable(Missing, TEXT("native_clock_unavailable"));
	if (MeshToSkeleton.Num()!=MeshBones->GetCompactPoseNumBones())
		return Unavailable(Missing, TEXT("native_pose_unavailable"));
	double Time;
	if (!PlaybackTime(*Model, SourceBegin, StartFrame, At, Time, Missing)) return false;
	ExtractPose(*Movie, *MeshBones, Time, Visit);
	++MeshEvaluations;
	return true;
}
bool FReader::Local(FName Bone, FRational At, FTransform &Out, const TCHAR **Missing)
{
	if (!Skeleton && Movie)
		Skeleton = Movie->GetSkeleton();
	if (!Skeleton)
		return Unavailable(Missing, TEXT("native_bone_unmapped"));
	const auto &Skel = Skeleton->GetReferenceSkeleton();
	const int Id = Skel.FindBoneIndex(Bone);
	if (Id == INDEX_NONE)
		return Unavailable(Missing, TEXT("native_bone_unmapped"));
	auto &Cache = Locals.FindOrAdd(At);
	if (const auto *Old = Cache.Find(Id))
	{
		Out = *Old;
		return true;
	}
	if (SampleLocal)
	{
		if (!SampleLocal(Bone, At, Out))
			return Unavailable(Missing, TEXT("candidate_pose_unavailable"));
		++NativeReads;
	}
	else
	{
		const auto *Model = Movie ? Movie->GetDataModel() : nullptr;
		if (!Model)
			return Unavailable(Missing, TEXT("native_clock_unavailable"));
		double Time;
		if (!PlaybackTime(*Model, SourceBegin, StartFrame, At, Time, Missing))
			return false;
		if (MeshBones)
		{
			if (!MeshToSkeleton.Contains(Id))
				return Unavailable(Missing, TEXT("native_bone_unmapped"));
			if (!Cache.IsEmpty())
				return Unavailable(Missing, TEXT("native_pose_unavailable"));
			ExtractPose(*Movie, *MeshBones, Time, [&](int32 I, const FTransform& Local) {
				if (MeshToSkeleton[I] != INDEX_NONE)
					Cache.Add(MeshToSkeleton[I], Local);
			});
			++MeshEvaluations;
			NativeReads += Cache.Num();
			const auto *Decoded = Cache.Find(Id);
			if (!Decoded)
				return Unavailable(Missing, TEXT("native_pose_unavailable"));
			Out = *Decoded;
			return true;
		}
		Out = Skel.GetRefBonePose()[Id];
		if (Model->IsValidBoneTrackName(Bone))
		{
			Movie->GetBoneTransform(Out, FSkeletonPoseBoneIndex(Id), FAnimExtractContext(Time), false);
			++NativeReads;
		}
	}
	Cache.Add(Id, Out);
	return true;
}
bool FReader::Body(FName Bone, FRational At, FTransform &Out, const TCHAR **Missing)
{
	if (!Skeleton && Movie)
		Skeleton = Movie->GetSkeleton();
	if (!Skeleton)
		return Unavailable(Missing, TEXT("native_bone_unmapped"));
	const auto &Skel = Skeleton->GetReferenceSkeleton();
	const int Id = Skel.FindBoneIndex(Bone);
	if (Id == INDEX_NONE)
		return Unavailable(Missing, TEXT("native_bone_unmapped"));
	auto &Cache = Frames.FindOrAdd(At);
	if (const auto *Old = Cache.Find(Id))
	{
		Out = *Old;
		return true;
	}
	if (!Local(Bone, At, Out, Missing))
		return false;
	const int Parent = Skel.GetParentIndex(Id);
	if (Parent != INDEX_NONE)
	{
		FTransform P;
		if (!Body(Skel.GetBoneName(Parent), At, P, Missing))
			return false;
		Out = Out * P;
	}
	Cache.Add(Id, Out);
	return true;
}
FVector4d Value(EChannel C, const FTransform &A, const FTransform &Ref)
{
	if (C == EChannel::Position)
		return FVector4d(Ref.GetRotation().UnrotateVector(A.GetTranslation() - Ref.GetTranslation()), 0.);
	if (C == EChannel::Scale)
		return FVector4d(A.GetScale3D() * FTransform::GetSafeScaleReciprocal(Ref.GetScale3D()), 0.);
	auto Q = Ref.GetRotation().Inverse() * A.GetRotation();
	return FVector4d(Q.X, Q.Y, Q.Z, Q.W);
}
bool Difference(EChannel C, uint8 Axes, const FVector4d &A, const FVector4d &B, FVector &Out)
{
	if (C == EChannel::Orientation)
	{
		FQuat D = FQuat(B.X, B.Y, B.Z, B.W) * FQuat(A.X, A.Y, A.Z, A.W).Inverse();
		if (FMath::Abs(D.W) < 1.e-8)
			return false; // Exact half turn needs another time/side to choose the lift.
		Out = Angular(D);
	}
	else if (C == EChannel::Scale)
	{
		Out = FVector::ZeroVector;
		for (int I = 0; I < 3; ++I)
			if (Axes & (1 << I))
			{
				if (A[I] <= 0. || B[I] <= 0.)
					return false;
				Out[I] = FMath::Loge(B[I] / A[I]);
			}
	}
	else
		Out = FVector(B.X - A.X, B.Y - A.Y, B.Z - A.Z);
	for (int I = 0; I < 3; ++I)
		if (!(Axes & (1 << I)))
			Out[I] = 0.;
	return !Out.ContainsNaN();
}
TSharedRef<FJsonObject> Measure(const FSeries &S, const FValues &V)
{
	auto R = MakeShared<FJsonObject>();
	TArray<TSharedPtr<FJsonValue>> Gaps, Sides;
	double Peak = -1., Travel = 0., Reverse = 0., Brake = -1., BrakeAt = 0., Run = 0., Best = 0., Accel = 0.,
	       Normal = 0., Drift = 0.;
	int Count = 0, PeakAt = 0, BestLo = 0, BestHi = 0, RunLo = 0;
	TOptional<FVector> Previous;
	double PriorMid = 0., Arc = 0., Elapsed = 0., BrakeBegin = 0., BrakeEnd = 0., MaxGap = 0., MaxArcSpeed = 0.;
	int BrakeIndex = INDEX_NONE;
	for (int J = 0; J < S.Intervals.Num(); ++J)
	{
		const auto &A = S.Points[J];
		const auto &B = S.Points[J + 1];
		const auto &I = S.Intervals[J];
		double T = A.Time.AsDouble(), U = B.Time.AsDouble(), H = U - T, Mid = .5 * (T + U);
		FVector Rate;
		if (!(H > 0.) || !V.IsValidIndex(J + 1) || !V[J] || !V[J + 1] ||
		    !Difference(S.Channel, S.Axes, *V[J], *V[J + 1], Rate))
		{
			auto G = Range(A.Time, B.Time);
			G->SetStringField(TEXT("reason"), TEXT("pose, reference, log scale or rotation branch unavailable"));
			Gaps.Add(MakeShared<FJsonValueObject>(G));
			Previous.Reset();
			Run = 0.;
			continue;
		}
		Rate /= H;
		double W = Rate.Size(), Along = Rate.Dot(I.Tangent);
		if (W > Peak)
		{
			Peak = W;
			PeakAt = J;
		}
		Travel += W * H;
		Elapsed += H;
		MaxGap = FMath::Max(MaxGap, H);
		MaxArcSpeed = FMath::Max(MaxArcSpeed, (B.Arc - A.Arc) / H);
		Arc += B.Arc - A.Arc;
		++Count;
		if (V[0])
		{
			FVector FromStart;
			if (Difference(S.Channel, S.Axes, *V[0], *V[J + 1], FromStart))
				Drift = FMath::Max(Drift, FromStart.Size());
		}
		const bool Split = !A.Boundary.IsEmpty();
		if (Split)
		{
			auto SplitRow = MakeShared<FJsonObject>();
			SplitRow->SetNumberField(TEXT("at_s"), T);
			SplitRow->SetStringField(TEXT("source"), A.Boundary);
			if (Previous)
				SplitRow->SetArrayField(TEXT("left"), Numbers(*Previous));
			SplitRow->SetArrayField(TEXT("right"), Numbers(Rate));
			Sides.Add(MakeShared<FJsonValueObject>(SplitRow));
			Run = 0.;
		}
		if (!I.Tangent.IsNearlyZero())
			Reverse += FMath::Max(0., -Along) * H;
		if (S.PeakKnown && S.PlanPeak > 0. && Along + 1.e-9 >= .9 * S.PlanPeak)
		{
			if (Run == 0.)
				RunLo = J;
			Run += H;
			if (Run > Best)
			{
				Best = Run;
				BestLo = RunLo;
				BestHi = J + 1;
			}
		}
		else
			Run = 0.;
		if (Previous && !Split)
		{
			const double D = Mid - PriorMid, W0 = Previous->Size();
			const double BValue = FMath::Max(0., (W0 - W) / D);
			if (I.Braking && S.Intervals[J - 1].Braking && BValue > Brake)
			{
				Brake = BValue;
				BrakeAt = .5 * (Mid + PriorMid);
				BrakeIndex = J;
			}
			Accel = FMath::Max(Accel, (W - W0) / D);
			FVector DV = (Rate - *Previous) / D;
			if (!I.Tangent.IsNearlyZero())
				Normal = FMath::Max(Normal, (DV - I.Tangent * DV.Dot(I.Tangent)).Size());
		}
		Previous = Rate;
		PriorMid = Mid;
	}
	R->SetNumberField(TEXT("intervals"), Count);
	if (Count)
	{
		R->SetNumberField(TEXT("travel"), Travel);
		R->SetNumberField(TEXT("plan_arc"), Arc);
		R->SetNumberField(TEXT("plan_arc_mean_speed"), Arc / Elapsed);
		R->SetNumberField(TEXT("plan_arc_interval_peak"), MaxArcSpeed);
		R->SetNumberField(TEXT("mean_speed"), Travel / Elapsed);
		R->SetNumberField(TEXT("sample_spacing_max_s"), MaxGap);
		R->SetNumberField(TEXT("peak_speed"), Peak);
		R->SetObjectField(TEXT("peak_range"), Range(S.Points[PeakAt].Time, S.Points[PeakAt + 1].Time));
		R->SetNumberField(TEXT("reverse_distance"), Reverse);
		if (S.PeakKnown && S.PlanPeak > 0.)
		{
			R->SetNumberField(TEXT("near_peak_seconds"), Best);
			if (Best > 0.)
				R->SetObjectField(TEXT("near_peak_range"), Range(S.Points[BestLo].Time, S.Points[BestHi].Time));
		}
		if (S.Contact || (S.PeakKnown && S.PlanPeak == 0.))
			R->SetNumberField(TEXT("max_drift"), Drift);
		if (BrakeIndex != INDEX_NONE)
		{
			int L = BrakeIndex - 1, H = BrakeIndex;
			while (L > 0 && S.Points[L].Boundary.IsEmpty() && S.Intervals[L - 1].Braking)
				--L;
			while (H + 1 < S.Intervals.Num() && S.Points[H + 1].Boundary.IsEmpty() && S.Intervals[H + 1].Braking)
				++H;
			BrakeBegin = S.Points[L].Time.AsDouble();
			BrakeEnd = S.Points[H + 1].Time.AsDouble();
			R->SetNumberField(TEXT("brake_peak"), Brake);
			R->SetNumberField(TEXT("brake_time_s"), BrakeAt);
			R->SetNumberField(TEXT("brake_window_progress"), (BrakeAt - BrakeBegin) / (BrakeEnd - BrakeBegin));
		}
		else if (S.Intervals.ContainsByPredicate([](const auto &I) { return I.Braking; }))
			R->SetStringField(TEXT("brake_coverage"), TEXT("fewer than two consecutive free braking intervals"));
		if (S.Limits)
		{
			auto Caps = MakeShared<FJsonObject>();
			double Actual[] = {Peak, Accel, Brake, Normal};
			for (int I = 0; I < int(Motion::ELimit::Count); ++I)
				if ((*S.Limits)[Motion::ELimit(I)] > 0. && Actual[I] >= 0.)
				{
					auto X = MakeShared<FJsonObject>();
					X->SetNumberField(TEXT("measured"), Actual[I]);
					X->SetNumberField(TEXT("cap"), (*S.Limits)[Motion::ELimit(I)]);
					Caps->SetObjectField(Motion::LimitName(Motion::ELimit(I)), X);
				}
			R->SetObjectField(TEXT("limits"), Caps);
		}
	}
	if (!Gaps.IsEmpty())
		R->SetArrayField(TEXT("unconfirmed"), MoveTemp(Gaps));
	if (!Sides.IsEmpty())
		R->SetArrayField(TEXT("boundaries"), MoveTemp(Sides));
	return R;
}
TSharedRef<FJsonObject> Loop(const FTransform &Delta, const FTransform (&P)[4], const double (&T)[4])
{
	auto R = MakeShared<FJsonObject>();
	const FTransform Expected = P[0] * Delta;
	R->SetNumberField(TEXT("root_translation_cm"), FVector::Distance(Expected.GetLocation(), P[3].GetLocation()));
	R->SetNumberField(TEXT("root_rotation_deg"),
	                  FMath::RadiansToDegrees(Expected.GetRotation().AngularDistance(P[3].GetRotation())));
	R->SetNumberField(TEXT("root_scale_difference"), (Expected.GetScale3D() - P[3].GetScale3D()).GetAbsMax());
	const double H = T[1] - T[0], K = T[3] - T[2];
	if (H > 0. && K > 0.)
	{
		const FVector V = Delta.TransformVector((P[1].GetLocation() - P[0].GetLocation()) / H);
		const FVector W =
		    Delta.GetRotation().RotateVector(Angular(P[1].GetRotation() * P[0].GetRotation().Inverse()) / H);
		R->SetNumberField(TEXT("linear_seam_cm_s"), (V - (P[3].GetLocation() - P[2].GetLocation()) / K).Size());
		R->SetNumberField(TEXT("angular_seam_deg_s"),
		                  (W - Angular(P[3].GetRotation() * P[2].GetRotation().Inverse()) / K).Size());
	}
	return R;
}
} // namespace UE::UAI::BoneAuthoring::Readback
