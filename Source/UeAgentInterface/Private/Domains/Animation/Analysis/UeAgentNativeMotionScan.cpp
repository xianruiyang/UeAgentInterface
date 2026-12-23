#include "Domains/Animation/Analysis/UeAgentNativeMotionScan.h"
#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringDocuments.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "BoneContainer.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/IConsoleManager.h"
#include "UObject/Package.h"

namespace UE::UAI::BoneAuthoring::Readback
{
namespace NativeScan
{
using FValuesJson = TArray<TSharedPtr<FJsonValue>>;

FValuesJson Triple(FVector V)
{
	return {MakeShared<FJsonValueNumber>(V.X), MakeShared<FJsonValueNumber>(V.Y), MakeShared<FJsonValueNumber>(V.Z)};
}

template <int N>
bool Numbers(const FJsonObject& Object, const TCHAR* Name, double (&Values)[N])
{
	const FValuesJson* Array = nullptr;
	if (!Object.TryGetArrayField(Name, Array) || Array->Num() != N) return false;
	for (int I = 0; I < N; ++I)
		if (!(*Array)[I]->TryGetNumber(Values[I]) || !FMath::IsFinite(Values[I])) return false;
	return true;
}

bool VectorOption(const FJsonObject& Object, const TCHAR* Name, FVector& Out)
{
	double XYZ[3];
	if (!Object.HasField(Name)) return true;
	if (!Numbers(Object, Name, XYZ)) return false;
	Out = FVector(XYZ[0], XYZ[1], XYZ[2]);
	return true;
}

struct FEvent
{
	FName Bone;
	double At = 0., H = 0., K = 0.;
	FVector In = FVector::ZeroVector, Out = FVector::ZeroVector;
	double PriorChange = 0.;
};

struct FOrder { int Limit; bool Raw; };

struct FPeaks
{
	struct FPeak { double Score = 0.; FEvent Event; int Positive = 0; };
	TArray<FPeak, TInlineAllocator<3>> Ranked;
	FPeak Prev, Now;
	double Earlier = 0.;
	void Rank(const FPeak& Peak, int Limit)
	{
		if (!(Peak.Score > 0.) || (Ranked.Num() == Limit && Ranked.Last().Score >= Peak.Score)) return;
		int I = 0;
		while (I < Ranked.Num() && Ranked[I].Score >= Peak.Score) ++I;
		if (Ranked.Num() == Limit) Ranked.Pop(EAllowShrinking::No);
		Ranked.Insert(Peak, I);
	}
	void Consider(double Score, const FEvent& Event, FOrder Order)
	{
		if (!(Score > 0.)) return;
		if (Order.Raw) { Rank({Score, Event}, Order.Limit); return; }
		++Now.Positive;
		if (Score > Now.Score) { Now.Score = Score; Now.Event = Event; }
	}
	// Envelope across bones, earliest equal peak on a plateau.
	void Advance(FOrder Order)
	{
		if (Order.Raw) return;
		if (Prev.Score > Earlier && Prev.Score >= Now.Score) Rank(Prev, Order.Limit);
		Earlier = Prev.Score;
		Prev = Now;
		Now = {};
	}
	void Write(FJsonObject& Result, const TCHAR* Key, double Rate, bool Detail) const
	{
		FValuesJson Items;
		for (const auto& P : Ranked)
		{
			const auto& E = P.Event;
			auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("bone"), E.Bone.ToString());
			Row->SetNumberField(TEXT("frame"), E.At * Rate);
			Row->SetNumberField(TEXT("s"), E.At);
			Row->SetNumberField(TEXT("score"), P.Score);
			if (E.K > 0. && E.H == 0.) Row->SetNumberField(TEXT("step"), E.Out.Size());
			if (P.Positive) Row->SetNumberField(TEXT("positive_bones"), P.Positive);
			if (E.PriorChange > 0.) Row->SetNumberField(TEXT("prior_speed_vector_change"), E.PriorChange);
			if (E.H > 0.)
			{
				Row->SetNumberField(TEXT("in_step"), E.In.Size());
				Row->SetNumberField(TEXT("out_step"), E.Out.Size());
				Row->SetNumberField(TEXT("in_speed"), E.In.Size() / E.H);
				Row->SetNumberField(TEXT("out_speed"), E.Out.Size() / E.K);
				Row->SetNumberField(TEXT("dot"), E.In | E.Out);
			}
			if (Detail && E.K > 0.)
			{
				if (E.H > 0.) Row->SetArrayField(TEXT("in"), Triple(E.In));
				Row->SetArrayField(TEXT("out"), Triple(E.Out));
			}
			Items.Add(MakeShared<FJsonValueObject>(Row));
		}
		Result.SetArrayField(Key, MoveTemp(Items));
	}
};

struct FSignal
{
	struct FState
	{
		FVector Last = FVector::ZeroVector;
		double PriorChange = 0.;
	};
	FPeaks Speed, Reversal, PairedChange, Slowdown;
	void Step(FState& State, FName Bone, double At, FVector StepValue, double H, double K, FOrder Order)
	{
		const FVector V = StepValue / K;
		const double SpeedOut = V.Size();
		Speed.Consider(SpeedOut, {Bone, At, 0., K, FVector::ZeroVector, StepValue}, Order);
		if (H > 0.)
		{
			const FVector Prior = State.Last / H;
			const double SpeedIn = Prior.Size();
			FEvent Event{Bone, At, H, K, State.Last, StepValue};
			// Rank measured changes without inferring authorship or flagging any particular speed as invalid.
			const double Scale = FMath::Max(SpeedIn, SpeedOut);
			if (Scale > 0.) Reversal.Consider(-(Prior | V) / Scale, Event, Order);
			Slowdown.Consider(SpeedIn - SpeedOut, Event, Order);
			const double Change = (V - Prior).Size();
			Event.PriorChange = State.PriorChange;
			PairedChange.Consider(FMath::Min(State.PriorChange, Change), Event, Order);
			State.PriorChange = Change;
		}
		State.Last = StepValue;
	}
	void Advance(FOrder Order)
	{
		Speed.Advance(Order);
		Reversal.Advance(Order);
		PairedChange.Advance(Order);
		Slowdown.Advance(Order);
	}
	TSharedRef<FJsonObject> Write(double Rate, bool Detail) const
	{
		auto Row = MakeShared<FJsonObject>();
		Speed.Write(*Row, TEXT("peak_speed"), Rate, Detail);
		Reversal.Write(*Row, TEXT("short_reversal"), Rate, Detail);
		PairedChange.Write(*Row, TEXT("consecutive_changes"), Rate, Detail);
		Slowdown.Write(*Row, TEXT("abrupt_slowdown"), Rate, Detail);
		return Row;
	}
};

struct FPose
{
	TArray<FTransform> Local, Component;
	bool Read(UAnimSequence& Sequence, const FBoneContainer& Bones, const FReferenceSkeleton& Rig, double Time)
	{
		Local.SetNum(Rig.GetNum());
		Component.SetNum(Rig.GetNum());
		bool Valid = true;
		ExtractPose(Sequence, Bones, Time, [&](int I, const FTransform& T) {
			const int Parent = Rig.GetParentIndex(I);
			if (!Valid || !T.IsValid() || Parent >= I) { Valid = false; return; }
			Local[I] = T;
			Component[I] = Parent == INDEX_NONE ? T : T * Component[Parent];
			Valid &= Component[I].IsValid();
		});
		return Valid;
	}
};

struct FGrid
{
	struct FState
	{
		FQuat Rotation = FQuat::Identity;
		FVector Position = FVector::ZeroVector;
		FSignal::FState Local, Body;
	};
	TArray<FState> State;
	FSignal Local, Body;
	double First = 0., Last = 0., H = 0.;
	int64 Samples = 0;

	void Add(const FPose& Pose, const FReferenceSkeleton& Rig, TConstArrayView<int32> Selected, double Time, FOrder Order)
	{
		const double K = Time - Last;
		if (Samples == 0) { State.SetNum(Selected.Num()); First = Time; }
		for (int J = 0; J < Selected.Num(); ++J)
		{
			auto& Prior = State[J];
			const int I = Selected[J];
			const FQuat Q = Pose.Local[I].GetRotation();
			const FVector P = Pose.Component[I].GetLocation();
			if (Samples && K > 0.)
			{
				const FName Name = Rig.GetBoneName(I);
				Local.Step(Prior.Local, Name, Last, Angular(Q * Prior.Rotation.Inverse()), H, K, Order);
				Body.Step(Prior.Body, Name, Last, P - Prior.Position, H, K, Order);
			}
			Prior.Rotation = Q;
			Prior.Position = P;
		}
		Local.Advance(Order);
		Body.Advance(Order);
		H = Samples ? K : 0.;
		Last = Time;
		++Samples;
	}

	TSharedRef<FJsonObject> Finish(double Rate, bool Detail, FOrder Order)
	{
		Local.Advance(Order);
		Body.Advance(Order);
		auto Row = MakeShared<FJsonObject>();
		Row->SetNumberField(TEXT("poses"), Samples);
		if (Samples)
		{
			Row->SetNumberField(TEXT("first_s"), First);
			Row->SetNumberField(TEXT("last_s"), Last);
		}
		if (Samples < 4)
			Row->SetStringField(TEXT("unmeasured"), Samples < 2 ? TEXT("all rates") :
				Samples < 3 ? TEXT("reversal, slowdown, consecutive changes") : TEXT("consecutive changes"));
		Row->SetObjectField(TEXT("local_deg_s"), Local.Write(Rate, Detail));
		Row->SetObjectField(TEXT("component_cm_s"), Body.Write(Rate, Detail));
		return Row;
	}
};

// Project the entire dominant region on the reference plane. A fixed material
// point can be stationary while another vertex on the rotating region crosses it.
struct FSupportSurface
{
	struct FInfluence { int32 Bone; FVector Local; double Weight; };
	struct FVertex { int32 Id; TArray<FInfluence, TInlineAllocator<4>> Parts; };
	TArray<FVertex> Vertices;
	FVector Plane = FVector::ZeroVector;
	double Min = TNumericLimits<double>::Max(), Max = -TNumericLimits<double>::Max(), MinAt = 0., MaxAt = 0.;
	int32 Lowest = INDEX_NONE;
	FString Issue;

	void Prepare(const FJsonObject& Options, USkeletalMesh* Mesh, int32 Bone, FVector Normal)
	{
		if (!Options.HasField(TEXT("surface_plane_cm"))) return;
		if (!Mesh || Normal.IsZero() || !VectorOption(Options, TEXT("surface_plane_cm"), Plane))
		{
			Issue = TEXT("Supply skeletal_mesh, normal and a point on the support plane in surface_plane_cm.");
			return;
		}
		const auto Skin = Collision::FMeshLOD::ReadDefault(*Mesh, 0, Issue);
		if (!Skin) return;
		// Both playback and the bind matrices use the selected mesh's bone indices.
		for (int32 I = 0; I < Skin->Skin.Num(); ++I)
		{
			const auto& Weights = Skin->Skin[I];
			uint32 Peak = 0, Own = 0;
			for (const auto& W : Weights.Influences)
			{
				Peak = FMath::Max(Peak, W.Weight);
				if (W.Bone == Bone) Own = FMath::Max(Own, W.Weight);
			}
			if (!Own || Own < Peak || !Weights.Sum) continue;
			auto& V = Vertices.AddDefaulted_GetRef();
			V.Id = I;
			for (const auto& W : Weights.Influences)
			{
				const auto A = Skin->Anchor(I, W);
				V.Parts.Add(FInfluence{W.Bone, A.Local, A.Weight});
			}
		}
		if (Vertices.IsEmpty()) Issue = TEXT("No LOD0 vertices dominated by this bone.");
	}
	void Observe(const FPose& Pose, double Now, int32 Ref, FVector Normal)
	{
		if (Vertices.IsEmpty()) return;
		const FVector N = Ref == INDEX_NONE ? Normal : Pose.Component[Ref].TransformVectorNoScale(Normal);
		const FVector P = Ref == INDEX_NONE ? Plane : Pose.Component[Ref].TransformPositionNoScale(Plane);
		double Gap = TNumericLimits<double>::Max();
		for (const auto& V : Vertices)
		{
			FVector Point = FVector::ZeroVector;
			for (const auto& W : V.Parts)
				Point += Pose.Component[W.Bone].TransformPosition(W.Local) * W.Weight;
			Gap = FMath::Min(Gap, (Point - P) | N);
			if (Gap < Min) { Min = Gap; MinAt = Now; Lowest = V.Id; }
		}
		if (Gap > Max) { Max = Gap; MaxAt = Now; }
	}
	void Write(FJsonObject& Result) const
	{
		if (!Issue.IsEmpty()) Result.SetStringField(TEXT("surface_unmeasured"), Issue);
		if (Lowest == INDEX_NONE) return;
		auto S = MakeShared<FJsonObject>();
		S->SetArrayField(TEXT("plane_cm"), Triple(Plane));
		S->SetNumberField(TEXT("vertices"), Vertices.Num());
		S->SetNumberField(TEXT("min_vertex"), Lowest);
		S->SetNumberField(TEXT("min_gap_cm"), Min);
		S->SetNumberField(TEXT("min_gap_s"), MinAt);
		S->SetNumberField(TEXT("max_gap_cm"), Max);
		S->SetNumberField(TEXT("max_gap_s"), MaxAt);
		Result.SetObjectField(TEXT("surface"), S);
	}
};

struct FSupport
{
	FSupportSurface Surface;
	int Bone = INDEX_NONE, Ref = INDEX_NONE;
	double ReferenceTime = 0., Peak = 0., PeakAt = 0., Tangent = 0., TangentAt = 0.;
	double Min = TNumericLimits<double>::Max(), Max = -TNumericLimits<double>::Max(), MinAt = 0., MaxAt = 0.;
	FVector Offset = FVector::ZeroVector, Origin = FVector::ZeroVector, Normal = FVector::ZeroVector;
	bool GivenOrigin = false;
	bool Parse(const FJsonObject& Options, const FReferenceSkeleton& Rig, double First, double Length)
	{
		FString Name;
		if (!Options.TryGetStringField(TEXT("bone"), Name)) return false;
		Bone = Rig.FindBoneIndex(FName(*Name, FNAME_Find));
		if (Options.HasField(TEXT("reference_bone")))
		{
			if (!Options.TryGetStringField(TEXT("reference_bone"), Name)) return false;
			Ref = Rig.FindBoneIndex(FName(*Name, FNAME_Find));
			if (Ref == INDEX_NONE) return false;
		}
		ReferenceTime = First;
		if (Options.HasField(TEXT("reference_s")) && !Options.TryGetNumberField(TEXT("reference_s"), ReferenceTime)) return false;
		GivenOrigin = Options.HasField(TEXT("origin_cm"));
		if (Bone == INDEX_NONE || !(ReferenceTime >= 0. && ReferenceTime <= Length) ||
			!VectorOption(Options, TEXT("offset_cm"), Offset) || !VectorOption(Options, TEXT("origin_cm"), Origin) ||
			!VectorOption(Options, TEXT("normal"), Normal)) return false;
		PeakAt = TangentAt = First;
		return !Options.HasField(TEXT("normal")) || Normal.Normalize();
	}
	FVector Point(const FPose& Pose) const
	{
		const FVector P = Pose.Component[Bone].TransformPosition(Offset);
		return Ref == INDEX_NONE ? P : Pose.Component[Ref].InverseTransformPositionNoScale(P);
	}
	void Observe(const FPose& Pose, double Now)
	{
		Surface.Observe(Pose, Now, Ref, Normal);
		const FVector D = Point(Pose) - Origin;
		if (D.Size() > Peak) { Peak = D.Size(); PeakAt = Now; }
		if (Normal.IsZero()) return;
		const double Gap = D | Normal;
		if (Gap < Min) { Min = Gap; MinAt = Now; }
		if (Gap > Max) { Max = Gap; MaxAt = Now; }
		const double Slide = (D - Normal * Gap).Size();
		if (Slide > Tangent) { Tangent = Slide; TangentAt = Now; }
	}
	TSharedRef<FJsonObject> Write(const FReferenceSkeleton& Rig) const
	{
		auto Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("bone"), Rig.GetBoneName(Bone).ToString());
		if (Ref != INDEX_NONE) Row->SetStringField(TEXT("reference_bone"), Rig.GetBoneName(Ref).ToString());
		Row->SetArrayField(TEXT("offset_cm"), Triple(Offset));
		if (!GivenOrigin) Row->SetNumberField(TEXT("reference_s"), ReferenceTime);
		Row->SetArrayField(TEXT("origin_cm"), Triple(Origin));
		Row->SetNumberField(TEXT("peak_distance_cm"), Peak);
		Row->SetNumberField(TEXT("peak_distance_s"), PeakAt);
		if (!Normal.IsZero())
		{
			Row->SetArrayField(TEXT("normal"), Triple(Normal));
			Row->SetNumberField(TEXT("peak_slide_cm"), Tangent);
			Row->SetNumberField(TEXT("peak_slide_s"), TangentAt);
			Row->SetNumberField(TEXT("min_gap_cm"), Min);
			Row->SetNumberField(TEXT("min_gap_s"), MinAt);
			Row->SetNumberField(TEXT("max_gap_cm"), Max);
			Row->SetNumberField(TEXT("max_gap_s"), MaxAt);
		}
		else Row->SetStringField(TEXT("gap_unmeasured"), TEXT("Supply a reference-plane normal."));
		Surface.Write(*Row);
		return Row;
	}
};

struct FSeam
{
	FTransform Delta = FTransform::Identity;
	TArray<FTransform> Poses[4];
	double Times[4] = {};
	int64 Count = 0;
	bool Parse(const FJsonObject& Options)
	{
		FVector T = FVector::ZeroVector, Scale = FVector::OneVector;
		if (!VectorOption(Options, TEXT("translation_cm"), T) || !VectorOption(Options, TEXT("scale"), Scale) ||
		    !(Scale.GetMin() > 0.)) return false;
		Delta.SetTranslation(T);
		Delta.SetScale3D(Scale);
		if (Options.HasField(TEXT("rotation_xyzw")))
		{
			double V[4];
			if (!Numbers(Options, TEXT("rotation_xyzw"), V)) return false;
			FQuat Q(V[0], V[1], V[2], V[3]);
			if (!Q.IsNormalized()) return false;
			Q.Normalize();
			Delta.SetRotation(Q);
		}
		return Delta.IsValid();
	}
	void Add(const FPose& Pose, double Time, TConstArrayView<int32> Selected)
	{
		if (Count < 2)
		{
			Times[Count] = Time;
			for (int I : Selected) Poses[Count].Add(Pose.Component[I]);
		}
		Swap(Poses[2], Poses[3]);
		Times[2] = Times[3];
		Times[3] = Time;
		Poses[3].Reset(Selected.Num());
		for (int I : Selected) Poses[3].Add(Pose.Component[I]);
		++Count;
	}
	TSharedRef<FJsonObject> Write(const FReferenceSkeleton& Rig, TConstArrayView<int32> Selected, double Rate, int Limit) const
	{
		auto Row = MakeShared<FJsonObject>();
		if (Count < 2)
		{
			Row->SetStringField(TEXT("unmeasured"), TEXT("Need at least two distinct poses."));
			return Row;
		}
		FPeaks Peaks[5];
		const TCHAR* Fields[] = {TEXT("root_translation_cm"), TEXT("root_rotation_deg"), TEXT("linear_seam_cm_s"), TEXT("angular_seam_deg_s"), TEXT("root_scale_difference")};
		const TCHAR* Labels[] = {TEXT("position_cm"), TEXT("orientation_deg"), TEXT("linear_cm_s"), TEXT("angular_deg_s"), TEXT("scale_difference")};
		for (int J = 0; J < Selected.Num(); ++J)
		{
			const FTransform P[] = {Poses[0][J], Poses[1][J], Poses[2][J], Poses[3][J]};
			const auto Errors = Loop(Delta, P, Times);
			for (int M = 0; M < 5; ++M)
				Peaks[M].Rank({Errors->GetNumberField(Fields[M]), {Rig.GetBoneName(Selected[J]), Times[3]}}, Limit);
		}
		for (int M = 0; M < 5; ++M) Peaks[M].Write(*Row, Labels[M], Rate, false);
		Row->SetNumberField(TEXT("measured_bones"), Selected.Num());
		Row->SetStringField(TEXT("basis"), TEXT("Component endpoints after loop_delta and adjacent half-grid chord velocities. Empty rank means zero mismatch."));
		Row->SetNumberField(TEXT("first_chord_s"), Times[1] - Times[0]);
		Row->SetNumberField(TEXT("last_chord_s"), Times[3] - Times[2]);
		return Row;
	}
};
} // namespace NativeScan

TSharedRef<FJsonObject> Scan(UAnimSequence& Sequence, const FJsonObject* Options)
{
	using namespace NativeScan;
	using namespace UeAgentAnimationAuthoring;
	auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("sequence"), Sequence.GetPathName());
	Result->SetBoolField(TEXT("package_dirty"), Sequence.GetOutermost()->IsDirty());
	auto Missing = [&](const TCHAR* Why) {
		Result->SetStringField(TEXT("unmeasured"), Why);
		return Result;
	};
	auto* Skeleton = Sequence.GetSkeleton();
	if (!Skeleton) return Missing(TEXT("No skeleton for playback."));
	Result->SetStringField(TEXT("skeleton"), Skeleton->GetPathName());
	USkeletalMesh* Mesh = nullptr;
	if (Options && Options->HasField(TEXT("skeletal_mesh")))
	{
		FString Path;
		if (Options->TryGetStringField(TEXT("skeletal_mesh"), Path))
			Mesh = Cast<USkeletalMesh>(LoadAsset(EAssetKind::SkeletalMesh, Path));
		if (!Mesh || !Mesh->GetSkeleton() || !Mesh->GetSkeleton()->IsCompatibleForEditor(Skeleton))
			return Missing(TEXT("Requested playback mesh is unavailable or incompatible."));
		Result->SetStringField(TEXT("skeletal_mesh"), Mesh->GetPathName());
	}
	const FReferenceSkeleton& Rig = Mesh ? Mesh->GetRefSkeleton() : Skeleton->GetReferenceSkeleton();
	if (Mesh)
	{
		int MissingInMesh = 0, MeshOnly = 0;
		const auto& SourceRig = Skeleton->GetReferenceSkeleton();
		for (int I = 0; I < SourceRig.GetNum(); ++I)
			MissingInMesh += Rig.FindBoneIndex(SourceRig.GetBoneName(I)) == INDEX_NONE;
		for (int I = 0; I < Rig.GetNum(); ++I)
			MeshOnly += SourceRig.FindBoneIndex(Rig.GetBoneName(I)) == INDEX_NONE;
		Result->SetNumberField(TEXT("skeleton_bones_absent_in_mesh"), MissingInMesh);
		Result->SetNumberField(TEXT("mesh_bones_absent_in_skeleton"), MeshOnly);
	}
	Result->SetNumberField(TEXT("playback_bones"), Rig.GetNum());
	Result->SetNumberField(TEXT("skeleton_bones"), Skeleton->GetReferenceSkeleton().GetNum());
	if (!Rig.GetNum()) return Missing(TEXT("No playback bones."));
	TArray<int32> Selected;
	const FValuesJson* Names = nullptr;
	if (Options && Options->HasField(TEXT("bones")))
	{
		if (!Options->TryGetArrayField(TEXT("bones"), Names)) return Missing(TEXT("Use bones as an array of names."));
		TBitArray<> Included(false, Rig.GetNum());
		FValuesJson Unknown;
		int Misses = 0;
		for (const auto& Value : *Names)
		{
			FString Name;
			const int I = Value->TryGetString(Name) ? Rig.FindBoneIndex(FName(*Name, FNAME_Find)) : INDEX_NONE;
			if (I != INDEX_NONE) Included[I] = true;
			else if (++Misses <= 16 && Value->Type == EJson::String) Unknown.Add(Value);
		}
		for (TConstSetBitIterator<> It(Included); It; ++It) Selected.Add(It.GetIndex());
		if (Misses)
		{
			Result->SetNumberField(TEXT("missing_bone_count"), Misses);
			Result->SetArrayField(TEXT("missing_bones"), MoveTemp(Unknown));
		}
	}
	else for (int I = 0; I < Rig.GetNum(); ++I) Selected.Add(I);
	Result->SetNumberField(TEXT("selected_bones"), Selected.Num());
	if (Selected.IsEmpty()) return Missing(TEXT("No selected bone in the playback skeleton."));
	Sequence.WaitOnExistingCompression();
	const auto Rate = Sequence.GetSamplingFrameRate();
	const int64 Keys = Sequence.GetNumberOfSampledKeys();
	const double Length = Sequence.GetPlayLength();
	if (Rate.Numerator <= 0 || Rate.Denominator <= 0 || Keys < 1 || !(Length >= 0.))
		return Missing(TEXT("No native playback grid."));
	const double Hz = Rate.AsDecimal();
	double RangeSeconds[] = {0., Length};
	if (Options && Options->HasField(TEXT("range_s")) && !Numbers(*Options, TEXT("range_s"), RangeSeconds))
		return Missing(TEXT("Use sequence seconds [begin, end] for range_s."));
	const double First = FMath::Max(0., RangeSeconds[0]), Last = FMath::Min(Length, RangeSeconds[1]);
	if (Last < First) return Missing(TEXT("No overlap with the selected window."));
	double Top = 3.;
	if (Options) Options->TryGetNumberField(TEXT("top"), Top);
	const int Limit = FMath::TruncToInt(FMath::Clamp(Top, 1., 32.));
	NativeScan::FOrder Order{Limit, false};
	if (Options) Options->TryGetBoolField(TEXT("raw"), Order.Raw);
	Result->SetStringField(TEXT("ranking"), Order.Raw ? TEXT("all_bone_times") : TEXT("local_peaks_across_bones"));
	Result->SetNumberField(TEXT("top_per_metric"), Limit);
	Result->SetNumberField(TEXT("native_hz"), Hz);
	Result->SetNumberField(TEXT("keys"), Keys);
	Result->SetNumberField(TEXT("length_s"), Length);
	Result->SetNumberField(TEXT("begin_s"), First);
	Result->SetNumberField(TEXT("end_s"), Last);
	Result->SetNumberField(TEXT("half_step_s"), .5 / Hz);
	Result->SetStringField(TEXT("interpolation"), Sequence.Interpolation == EAnimInterpolationType::Step ? TEXT("step") : TEXT("linear"));
	const auto* ForcedRaw = IConsoleManager::Get().FindConsoleVariable(TEXT("a.ForceEvalRawData"));
	if ((ForcedRaw && ForcedRaw->GetInt() == 1) || Sequence.IsCompressedDataOutOfDate())
		return Missing(TEXT("Native compressed playback unavailable or raw sampling forced."));
	FBoneContainer Bones;
	TArray<FBoneIndexType> Required;
	Required.Reserve(Rig.GetNum());
	for (int I = 0; I < Rig.GetNum(); ++I) Required.Add(I);
	const UObject& Owner = Mesh ? static_cast<const UObject&>(*Mesh) : static_cast<const UObject&>(*Skeleton);
	Bones.InitializeTo(Required, UE::Anim::FCurveFilterSettings(UE::Anim::ECurveFilterMode::DisallowAll), Owner);
	if (Bones.GetCompactPoseNumBones() != Rig.GetNum()) return Missing(TEXT("Incomplete compact pose."));
	Result->SetStringField(TEXT("playback"), Sequence.IsValidAdditive() ? TEXT("compressed_plus_additive_base") : TEXT("compressed"));
	NativeScan::FSupport Support;
	NativeScan::FSeam Seam;
	const TSharedPtr<FJsonObject>* Object = nullptr;
	bool WithSupport = false, WithSeam = false;
	if (Options && Options->HasField(TEXT("support")))
	{
		WithSupport = Options->TryGetObjectField(TEXT("support"), Object) && Support.Parse(**Object, Rig, First, Length);
		if (!WithSupport) Result->SetStringField(TEXT("support_unmeasured"), TEXT("Check playback bones, offset_cm, reference_s and plane normal."));
		else Support.Surface.Prepare(**Object, Mesh, Support.Bone, Support.Normal);
	}
	if (Options && Options->HasField(TEXT("loop_delta")))
	{
		WithSeam = Options->TryGetObjectField(TEXT("loop_delta"), Object) && Seam.Parse(**Object);
		if (!WithSeam) Result->SetStringField(TEXT("loop_unmeasured"), TEXT("Invalid loop_delta transform."));
	}

	NativeScan::FPose Reference, Current;
	int64 Evaluations = 0;
	const bool ReadOrigin = WithSupport && !Support.GivenOrigin;
	if (ReadOrigin)
	{
		if (!Reference.Read(Sequence, Bones, Rig, Support.ReferenceTime)) return Missing(TEXT("Invalid reference pose."));
		++Evaluations;
		Support.Origin = Support.Point(Reference);
	}
	NativeScan::FGrid Whole, Half;
	FValuesJson Detail;
	const bool Focus = Names && Selected.Num() == 1;
	auto Observe = [&](double Time, bool Native) {
		const bool Reuse = ReadOrigin && Time == Support.ReferenceTime;
		if (!Reuse)
		{
			if (!Current.Read(Sequence, Bones, Rig, Time)) return false;
			++Evaluations;
		}
		const auto& Pose = Reuse ? Reference : Current;
		if (Native) Whole.Add(Pose, Rig, Selected, Time, Order);
		Half.Add(Pose, Rig, Selected, Time, Order);
		if (WithSupport) Support.Observe(Pose, Time);
		if (WithSeam) Seam.Add(Pose, Time, Selected);
		if (Focus && Detail.Num() < 32)
		{
			auto Row = MakeShared<FJsonObject>();
			Row->SetNumberField(TEXT("frame"), Time * Hz);
			Row->SetNumberField(TEXT("s"), Time);
			if (Half.Samples > 1)
			{
				Row->SetArrayField(TEXT("parent_step_deg"), Triple(Half.State[0].Local.Last));
				Row->SetArrayField(TEXT("component_step_cm"), Triple(Half.State[0].Body.Last));
			}
			Detail.Add(MakeShared<FJsonValueObject>(Row));
		}
		return true;
	};
	// Whole keys and half keys share each evaluation. Only the half-grid report includes
	// off-grid window endpoints. Never difference across a missing evaluation.
	const int64 EndTick = 2 * (Keys - 1);
	const int64 BeginTick = FMath::Max<int64>(0, FMath::FloorToInt64(First * (2. * Hz)) - 1);
	bool Started = false;
	for (int64 Tick = BeginTick; Tick <= EndTick; ++Tick)
	{
		const double Time = Tick == EndTick && EndTick > 0 ? Length : Tick * .5 / Hz;
		if (Time < First - 1.e-10) continue;
		if (Time > Last + 1.e-10) break;
		if (!Started && Time > First + 1.e-10 && !Observe(First, false)) return Missing(TEXT("Invalid window start pose."));
		if (!Observe(Time, Tick % 2 == 0)) return Missing(TEXT("Invalid native pose."));
		Started = true;
	}
	if (!Started && !Observe(First, false)) return Missing(TEXT("Invalid requested pose."));
	if (Last > Half.Last + 1.e-10 && !Observe(Last, false)) return Missing(TEXT("Invalid window end pose."));
	Result->SetNumberField(TEXT("pose_evaluations"), Evaluations);
	Result->SetObjectField(TEXT("whole"), Whole.Finish(Hz, Focus, Order));
	Result->SetObjectField(TEXT("half"), Half.Finish(Hz, Focus, Order));
	Result->SetStringField(TEXT("basis"), TEXT("Observed only. Parent rotation vectors in degrees, component origin steps in cm. Peak time starts the chord. Other times join adjacent chords. Scores in units/s: speed, reversed projection, smaller successive velocity change, speed drop. Positive scores ranked. Need 2/3/4 poses for speed/turn or braking/paired changes. Half grid includes window edges."));
	if (WithSupport) Result->SetObjectField(TEXT("support"), Support.Write(Rig));
	if (WithSeam) Result->SetObjectField(TEXT("loop"), Seam.Write(Rig, Selected, Hz, Limit));
	if (Focus)
	{
		Result->SetStringField(TEXT("bone"), Rig.GetBoneName(Selected[0]).ToString());
		Result->SetNumberField(TEXT("remaining_detail_poses"), Half.Samples - Detail.Num());
		Result->SetArrayField(TEXT("detail"), MoveTemp(Detail));
	}
	return Result;
}
} // namespace UE::UAI::BoneAuthoring::Readback
