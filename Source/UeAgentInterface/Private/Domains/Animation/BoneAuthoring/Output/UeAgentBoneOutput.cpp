#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneOutput.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedPhysics.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedRelations.h"
#include "AnimationUtils.h"
#include "Animation/AnimBoneCompressionSettings.h"
#include "Animation/AnimBoneCompressionCodec.h"
#include "Animation/AnimCompressionTypes.h"
#include "UObject/UnrealType.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimSequence.h"
#include "Serialization/ArchiveReplaceObjectRef.h"
#include "UObject/UObjectHash.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Output
{
using namespace Input;
namespace
{
void ConfigureBakeCompression(UAnimSequence& Animation)
{
	if (Animation.BoneCompressionSettings && Animation.BoneCompressionSettings!=FAnimationUtils::GetDefaultAnimationBoneCompressionSettings())
		return;
	// The standard recorder drops small, genuine angular excursions as constant
	// before encoding. Use the engine's full-precision native codec when present.
	auto* Class=FSoftClassPath(TEXT("/Script/ACLPlugin.AnimBoneCompressionCodec_ACLCustom")).TryLoadClass<UAnimBoneCompressionCodec>();
	if (Class)
	{
		auto Format=[&](FName Name,FName Value,FByteProperty*& Field) -> int64 {
			Field=FindFProperty<FByteProperty>(Class,Name);
			return Field && Field->Enum ? Field->Enum->GetValueByName(Value) : INDEX_NONE;
		};
		FByteProperty *Rotation,*Translation,*Scale;
		const auto Q=Format(TEXT("RotationFormat"),TEXT("ACLRF_Quat_128"),Rotation);
		const auto T=Format(TEXT("TranslationFormat"),TEXT("ACLVF_Vector3_96"),Translation);
		const auto S=Format(TEXT("ScaleFormat"),TEXT("ACLVF_Vector3_96"),Scale);
		auto* Error=FindFProperty<FFloatProperty>(Class,TEXT("ErrorThreshold"));
		if (Q!=INDEX_NONE && T!=INDEX_NONE && S!=INDEX_NONE && Error)
		{
			auto* Profile=NewObject<UAnimBoneCompressionSettings>(&Animation,TEXT("RecordedBoneKeys"));
			auto* Codec=NewObject<UAnimBoneCompressionCodec>(Profile,Class,TEXT("NativeFullPrecision"));
			Rotation->SetPropertyValue_InContainer(Codec,uint8(Q));
			Translation->SetPropertyValue_InContainer(Codec,uint8(T));
			Scale->SetPropertyValue_InContainer(Codec,uint8(S));
			Error->SetPropertyValue_InContainer(Codec,0.f);
			Profile->Codecs.Reset();
			Profile->Codecs.Add(Codec);
			Animation.BoneCompressionSettings=Profile;
			return;
		}
	}
	if (auto* Recorder=FAnimationUtils::GetDefaultAnimationRecorderBoneCompressionSettings())
		Animation.BoneCompressionSettings=Recorder;
}
bool Error(const FPrepared &P, AssetEdit::FIssue &I, FString Reason, FString Field = TEXT("anim_sequence"),
           FString Code = TEXT("animation_bone_output_incompatible"))
{
	I = {MoveTemp(Code),
	     MoveTemp(Reason),
	     {TEXT("bone_animation"), P.Selection.Binding, TEXT("output"), MoveTemp(Field)}};
	I.File = TEXT("animation.hjson");
	I.bPreparationIncomplete = I.Code == TEXT("animation_bone_output_representation");
	return false;
}
bool CheckGrid(FPrepared &P, AssetEdit::FIssue &I)
{
	Contract::FDiagnostic D;
	if (UeAgentAnimationAuthoring::ValidateSamplingEndpoint(*P.Selection.Target, P.Grid.Rate, P.Total, true, false, D,
	                                                        &P.NativeGrid,P.Selection.New && P.ExplicitRate &&
	                                                        P.Selection.Target->GetSamplingFrameRate()!=P.Grid.Rate))
		return true;
	Error(P, I, D.PublicMessage, P.Selection.New && P.ExplicitRate ? TEXT("sample_rate") : TEXT("anim_sequence"),
	      D.Code);
	if (P.Selection.New && !P.ExplicitRate)
		I.Key = {TEXT("bone_animation"), P.Selection.Binding, TEXT("range")};
	return false;
}
bool SameRate(FFrameRate A, FFrameRate B)
{
	return int64(A.Numerator) * B.Denominator == int64(B.Numerator) * A.Denominator;
}
bool Same(const FTransform &A, const FTransform &B)
{
	return A.Equals(B, UE_KINDA_SMALL_NUMBER);
}
static bool SameNativeKeys(const FTransform& A,const FTransform& B)
{
	// Accepted physical samples and a previous release can differ by less
	// than a visual tolerance. Do not leave the previous drive in the keys.
	return FVector3f(A.GetTranslation())==FVector3f(B.GetTranslation()) &&
		FVector3f(A.GetScale3D())==FVector3f(B.GetScale3D()) &&
		FQuat4f(A.GetRotation()).Equals(FQuat4f(B.GetRotation()),0.f);
}
void Append(FRawAnimSequenceTrack &Track, const FTransform &Value)
{
	Track.PosKeys.Add(FVector3f(Value.GetTranslation()));
	Track.RotKeys.Add(FQuat4f(Value.GetRotation()));
	Track.ScaleKeys.Add(FVector3f(Value.GetScale3D()));
}
FTransform Key(const FRawAnimSequenceTrack &T, int32 J)
{
	return FTransform(FQuat(T.RotKeys[J]), FVector(T.PosKeys[J]), FVector(T.ScaleKeys[J]));
}
FTransform Raw(const UAnimSequence &A, FName Bone, int32 Id, FFrameTime Time)
{
	const auto *M = A.GetDataModel();
	if (!M->IsValidBoneTrackName(Bone))
		return A.GetSkeleton()->GetReferenceSkeleton().GetRefBonePose()[Id];
	return M->EvaluateBoneTrackTransform(Bone, Time, A.Interpolation);
}
void SettlePlayback(UAnimSequence &A)
{
	// PostLoad can leave this particular sequence on the raw fallback while its platform task is in flight.
	A.WaitOnExistingCompression();
	if (A.IsCompressedDataOutOfDate() && A.CanBeCompressed())
		A.CacheDerivedDataForCurrentPlatform();
}
FTransform DecodedBoneTransform(const UAnimSequence &A, FName Bone, int32 Id, FFrameTime Time)
{
	FTransform Out = A.GetSkeleton()->GetReferenceSkeleton().GetRefBonePose()[Id];
	if (A.GetDataModel()->IsValidBoneTrackName(Bone))
		A.GetBoneTransform(Out, FSkeletonPoseBoneIndex(Id),
		                   FAnimExtractContext(A.GetDataModel()->GetFrameRate().AsSeconds(Time)), false);
	return Out;
}
bool VerifyOutside(const FPrepared &P,UAnimSequence &A,AssetEdit::FIssue &I,
                   FSampleGrid::FPlayedLocals* Candidate=nullptr)
{
	for (const auto &B : P.Outside)
	{
		const int32 Id = A.GetSkeleton()->GetReferenceSkeleton().FindBoneIndex(B.Bone);
		if (Id == INDEX_NONE)
			return Error(P, I, TEXT("Missing native boundary bone ") + B.Bone.ToString());
		const auto Model = Raw(A, B.Bone, Id, B.Frame), Actual = DecodedBoneTransform(A, B.Bone, Id, B.Frame);
		if (!Same(B.Raw, Model) || !Same(B.Played, Actual))
		{
			if (Candidate)
			{
				Candidate->Edges.AddUnique({B.Bone,B.Frame.AsDecimal()<=P.Start ? P.Start : P.Start+P.Grid.Intervals});
				if (!I.Message.IsEmpty()) continue;
			}
			Error(P, I, FString::Printf(
			    TEXT("Outside-window %s frame %.1f changed (model equivalent=%d, playback translation %.8f cm, rotation %.8f deg, scale %.8f)."),
			    *B.Bone.ToString(), B.Frame.AsDecimal(), Same(B.Raw, Model),
			    FVector::Distance(B.Played.GetTranslation(), Actual.GetTranslation()),
			    FMath::RadiansToDegrees(B.Played.GetRotation().AngularDistance(Actual.GetRotation())),
			    (B.Played.GetScale3D()-Actual.GetScale3D()).GetAbsMax()), TEXT("start_frame"));
			if (!Candidate) return false;
		}
	}
	return !Candidate || Candidate->Edges.IsEmpty();
}
} // namespace
bool MergeJointSample(const FJointFrame& Joint,uint16 M,const FTransform& Solved,FTransform& Local,FString& Why)
{
	const auto Has = [M](EJointComponent C) { return (M & (uint16(1) << uint8(C))) != 0; };
	if (!M)
		return true;
	if (Has(EJointComponent::Orientation))
		Local.SetRotation(Solved.GetRotation());
	else if (M & ((1u << uint8(EJointComponent::Orientation)) - 1u))
	{
		// Existing and solved rotations must use the same declared chart. Preserve any unowned off-axis remainder.
		FJointCoordinates Old, New;
		FPoseResidual Original, Accepted;
		FTransform OldRotation = Joint.ZeroLocal, NewRotation = Joint.ZeroLocal;
		OldRotation.SetRotation(Local.GetRotation());
		NewRotation.SetRotation(Solved.GetRotation());
		if (!ReadLocalPose(Joint, OldRotation, Old, Original, Why) ||
		    !ReadLocalPose(Joint, NewRotation, New, Accepted, Why, &Old))
			return false;
		for (int32 C = 0; C < int32(EJointComponent::Orientation); ++C)
			if (Has(EJointComponent(C)))
				RuleCompiler::WriteScalar(Old, EJointComponent(C), RuleCompiler::ReadScalar(New, EJointComponent(C)));
		FTransform Built;
		if (!BuildLocalPose(Joint, Old, Built, Why))
			return false;
		const auto Remainder = Original.Reconstructed.GetRotation().Inverse() * Local.GetRotation();
		Local.SetRotation((Built.GetRotation() * Remainder).GetNormalized());
	}
	const FQuat Axes = Joint.ZeroLocal.GetRotation() * Joint.Basis;
	const auto Delta = Axes.UnrotateVector(Solved.GetTranslation() - Local.GetTranslation());
	FVector OwnedDelta = FVector::ZeroVector, Scale = Local.GetScale3D();
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		if (Has(EJointComponent(uint8(EJointComponent::SlideX) + Axis)))
			OwnedDelta[Axis] = Delta[Axis];
		if (Has(EJointComponent(uint8(EJointComponent::ScaleX) + Axis)))
			Scale[Axis] = Solved.GetScale3D()[Axis];
	}
	Local.AddToTranslation(Axes.RotateVector(OwnedDelta));
	Local.SetScale3D(Scale);
	return true;
}

namespace
{
// Only the uniform ACL decoder is covered by the arc proof. In particular
// one winning codec on the current pose says nothing about a multi-codec
// profile on the next pose. A different decoder, grid or mesh opts out.
void IdentifyRotationArcs(UAnimSequence& Movie,const FPrepared& P,const USkeletalMesh& Mesh,
                          FSampleGrid::FPlayedLocals& Played)
{
	auto Requested=MoveTemp(Played.ArcBones);
	Played.ArcBones.Reset();
	Played.ArcRate=0.;
	const auto* Settings=Movie.BoneCompressionSettings.Get();
	const auto* Skeleton=Movie.GetSkeleton();
	if (!Settings || Settings->Codecs.Num()!=1 || !Skeleton || Skeleton!=Mesh.GetSkeleton() ||
	    Movie.IsValidAdditive() || Movie.Interpolation!=EAnimInterpolationType::Linear ||
	    Movie.GetSamplingFrameRate()!=P.Grid.Rate || P.NativeGrid.Compression!=P.Grid.Rate ||
	    Movie.GetNumberOfSampledKeys()!=P.Total+1 || !(Movie.GetPlayLength()>=.0001)) return;
	const auto* Codec=Settings->Codecs[0].Get();
	if (!Codec || Codec->GetClass()->GetPathName()!=TEXT("/Script/ACLPlugin.AnimBoneCompressionCodec_ACL")) return;
	{
		const auto Guard=Movie.GetCompressedData();
		const auto& Data=Guard.Get();
		if (Data.BoneCompressionCodec.Get()!=Codec || !Data.CompressedDataStructure ||
		    Data.CompressedDataStructure->CompressedNumberOfKeys!=P.Total+1) return;
	}
	// The same sample index is used for rotations at every pose. ACL frame
	// stripping can widen a span but cannot add a knot inside a native cell.
	Played.ArcOriginSeconds=P.Grid.Window.Begin.AsDouble()-P.Start*P.Grid.Rate.AsInterval();
	Played.ArcRate=float(P.Total)/float(Movie.GetPlayLength());
	const auto& Reference=Skeleton->GetReferenceSkeleton();
	for (FName Name : Requested)
	{
		const int Id=Reference.FindBoneIndex(Name);
		const int Bone=Mesh.GetRefSkeleton().FindBoneIndex(Name);
		if (Id<=0 || Id>=Reference.GetRawBoneNum() || Bone<=0 || Bone>=Mesh.GetRefSkeleton().GetRawBoneNum()) continue;
		const auto Mode=Skeleton->GetBoneTranslationRetargetingMode(Id);
		if (Mode==EBoneTranslationRetargetingMode::Animation || Mode==EBoneTranslationRetargetingMode::Skeleton ||
		    Mode==EBoneTranslationRetargetingMode::AnimationScaled) Played.ArcBones.Add(Name);
	}
}
bool ReadDecoded(const FPrepared& P,const Preview::FNativeClip& Clip,TConstArrayView<FRational> Times,
                 FSampleGrid::FPlayedLocals& Locals,AssetEdit::FIssue& I)
{
	TArray<FName> Bones;
	for (const auto& Track : Clip.Tracks) Bones.Add(Track.Name);
	Readback::FReader Reader;
	Reader.Movie=Locals.Decoder->Get();
	Reader.SourceBegin=Locals.SourceBegin;
	Reader.StartFrame=Locals.StartFrame;
	Reader.BindMesh(*Clip.Mesh.Get(),Bones);
	if (!Reader.MeshBones) return Error(P,I,TEXT("Could not bind the target mesh to the compressed candidate."));
	// One compact pose, one write to the output slab. Readers of individual
	// bones keep their sparse cache, but here every track is read together.
	TArray<int32> Compact;
	TArray<FTransform> Decoded;
	Decoded.SetNumUninitialized(Reader.MeshToSkeleton.Num());
	for (FName Name : Bones)
	{
		const int Id=Reader.Skeleton ? Reader.Skeleton->GetReferenceSkeleton().FindBoneIndex(Name) : INDEX_NONE;
		Compact.Add(Id==INDEX_NONE ? INDEX_NONE : Reader.MeshToSkeleton.FindLast(Id));
	}
	for (const auto At : Times)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		if (Locals.Contains(At)) continue;
		TArray<FTransform> Pose;
		Pose.SetNumUninitialized(Bones.Num());
		const TCHAR* Missing=nullptr;
		const bool Ready=Reader.DecodeMesh(At,[&](int32 Index,const FTransform& Value){ Decoded[Index]=Value; },&Missing);
		for (int J=0; J<Bones.Num(); ++J)
		{
			if (Compact[J]==INDEX_NONE) Missing=TEXT("native_bone_unmapped");
			if (Ready && !Missing) Pose[J]=Decoded[Compact[J]];
			if (!Ready || Missing || !Pose[J].IsValid())
				return Error(P,I,FString::Printf(TEXT("Compressed local for %s at %.17g s: %s (source %.17g s maps to model frame %d)."),
				    *Bones[J].ToString(),At.AsDouble(),Missing ? Missing : TEXT("native_pose_invalid"),
				    Reader.SourceBegin.AsDouble(),Reader.StartFrame));
		}
		Locals.Add(At,MoveTemp(Pose));
	}
	return true;
}
bool DecodeCandidate(const FPrepared& P,const Preview::FNativeClip& Clip,TConstArrayView<FRational> Times,
                     FSampleGrid::FPlayedLocals& Locals,AssetEdit::FIssue& I,bool Exterior)
{
	auto& Scratch=*P.Selection.Target;
	SettlePlayback(Scratch);
	if (!Scratch.IsCompressedDataValid() || Scratch.IsCompressedDataOutOfDate())
		return Error(P,I,TEXT("Current-platform compressed playback is unavailable on the native candidate."));
	if (!Locals.ArcBones.IsEmpty()) IdentifyRotationArcs(Scratch,P,*Clip.Mesh.Get(),Locals);
	Locals.SourceBegin=P.Grid.Window.Begin;
	Locals.StartFrame=P.Start;
	if (Exterior)
	{
		AssetEdit::FIssue Outside;
		Locals.OutsideMismatch.Reset();
		Locals.Edges.Reset();
		if (!VerifyOutside(P,Scratch,Outside,&Locals)) Locals.OutsideMismatch=MoveTemp(Outside.Message);
	}
	Locals.Decoder=MakeShared<TStrongObjectPtr<UAnimSequence>>(&Scratch);
	return ReadDecoded(P,Clip,Times,Locals,I);
}
}
// A selected destination has an authored clock. Do not replace an
// existing model rate, change a platform codec or overwrite a neighbour
// to repair a between-key residual. Offer a checked *new* grid instead.
static void DescribeSampling(const FPrepared& Plan,const Preview::FNativeClip& Clip,UAnimSequence& Movie,bool Reopened)
{
	const auto& Review=Clip.PhysicalReport->GetObjectField(Reopened?TEXT("reopened"):TEXT("proposal"));
	auto Grid=MakeShared<FJsonObject>();
	Review->SetObjectField(TEXT("output_grid"),Grid);
	Grid->SetNumberField(TEXT("model_intervals"),Plan.Total);
	Grid->SetNumberField(TEXT("first_key"),Plan.Start);
	Grid->SetNumberField(TEXT("intervals"),Plan.Grid.Intervals);
	Grid->SetNumberField(TEXT("sampled_keys"),Movie.GetNumberOfSampledKeys());
	Grid->SetNumberField(TEXT("asset_hz"),Movie.GetSamplingFrameRate().AsDecimal());
	Grid->SetNumberField(TEXT("platform_hz"),Plan.NativeGrid.Compression.AsDecimal());
	Grid->SetBoolField(TEXT("fixed"),!Plan.Selection.New || Plan.ExplicitRate || Plan.Selection.SelectedModelRate.IsSet());
	Grid->SetStringField(TEXT("settings"),GetPathNameSafe(Movie.BoneCompressionSettings.Get()));
	if (!Review->GetBoolField(TEXT("higher_between_source_keys")) || Plan.Grid.StepInterpolation) return;
	FFrameRate Rate=Plan.Grid.Rate;
	if (Plan.Grid.Intervals<=0 || Plan.Grid.Intervals>MAX_int32/2 || ((Rate.Denominator&1) && Rate.Numerator>MAX_int32/2)) return;
	if ((Rate.Denominator&1)==0) Rate.Denominator/=2;
	else Rate.Numerator*=2;
	const int Intervals=2*Plan.Grid.Intervals;
	Contract::FDiagnostic D;
	UeAgentAnimationAuthoring::FSamplingGrid G;
	if (!UeAgentAnimationAuthoring::ValidateSamplingEndpoint(Movie,Rate,Intervals,true,true,D,&G,true))
	{
		Grid->SetStringField(TEXT("alternate_issue"),D.PublicMessage);
		return;
	}
	auto Offer=MakeShared<FJsonObject>();
	auto R=MakeShared<FJsonObject>();
	R->SetNumberField(TEXT("numerator"),Rate.Numerator);
	R->SetNumberField(TEXT("denominator"),Rate.Denominator);
	Offer->SetObjectField(TEXT("sample_rate"),R);
	Offer->SetNumberField(TEXT("intervals"),Intervals);
	Offer->SetNumberField(TEXT("compression_hz"),G.Compression.AsDecimal());
	Offer->SetStringField(TEXT("scope"),TEXT("new_destination_only"));
	Offer->SetStringField(TEXT("coverage"),TEXT("endpoint_checked_replay_required"));
	Grid->SetObjectField(TEXT("first_refinement"),Offer);
}

bool CheckPhysics(const FPrepared& Plan,const Preview::FNativeClip& Clip,UAnimSequence& Movie,
	bool Reopened,AssetEdit::FIssue& Issue)
{
	const auto& Review=Clip.PlayedPhysics;
	if (!Review || !Clip.PhysicalReport) return true;
	const auto Start=FPlatformTime::Seconds();
	SettlePlayback(Movie);
	Movie.WaitOnExistingCompression();
	Clip.PhysicalReport->SetNumberField(Reopened?TEXT("reopen_compression_wait_ms"):TEXT("proposal_compression_wait_ms"),
		1000.*(FPlatformTime::Seconds()-Start));
	if (!Movie.IsCompressedDataValid() || Movie.IsCompressedDataOutOfDate())
		return Error(Plan,Issue,TEXT("Native compressed pose unavailable for physical playback verification."),
			TEXT("anim_sequence"),TEXT("animation_playback_unavailable"));
	FSampleGrid::FPlayedLocals Samples;
	Samples.Decoder=MakeShared<TStrongObjectPtr<UAnimSequence>>(&Movie);
	Samples.SourceBegin=Plan.Grid.Window.Begin;
	Samples.StartFrame=Plan.Start;
	if (!ReadDecoded(Plan,Clip,Review->Checks,Samples,Issue)) return false;
	if (!Review->Review(Clip,Samples,Reopened,Plan.Grid.StepInterpolation,Issue,
		[&](TConstArrayView<FRational> More){return ReadDecoded(Plan,Clip,More,Samples,Issue);})) return false;
	DescribeSampling(Plan,Clip,Movie,Reopened);
	Clip.PhysicalReport->SetNumberField(Reopened?TEXT("readback_ms"):TEXT("proposal_ms"),1000.*(FPlatformTime::Seconds()-Start));
	return true;
}

UAnimSequence* MakeSequenceProposal(UAnimSequence& Original, UObject* Outer, FName Name, EObjectFlags Flags)
{
	check(IsInGameThread());
	if (!Outer || !Original.GetDataModel()) return nullptr;
	Original.WaitOnExistingCompression();
	UAnimSequence* Copy = NewObject<UAnimSequence>(Outer, Original.GetClass(),
		Name.IsNone() ? Original.GetFName() : Name, Flags);
	Copy->SetSkeleton(Original.GetSkeleton());
	// Reuse read-only playback settings. Never serialize a sequence's platform data or
	// editor user data into the proposal. Only the independent data model is mutated.
	const auto CopySetting = [&](FName Key)
	{
		if (const FProperty* P = FindFProperty<FProperty>(UAnimSequence::StaticClass(), Key))
			P->CopyCompleteValue_InContainer(Copy, &Original);
	};
	static const FName Settings[] = {
		TEXT("Interpolation"), TEXT("RateScale"), TEXT("BoneCompressionSettings"), TEXT("CurveCompressionSettings"),
		TEXT("VariableFrameStrippingSettings"), TEXT("CompressionErrorThresholdScale"), TEXT("bAllowFrameStripping"),
		TEXT("AdditiveAnimType"), TEXT("RefPoseType"), TEXT("RefFrameIndex"), TEXT("RefPoseSeq"), TEXT("RetargetSource"),
		TEXT("RetargetSourceAsset"), TEXT("RetargetSourceAssetReferencePose"), TEXT("bEnableRootMotion"),
		TEXT("RootMotionRootLock"), TEXT("bForceRootLock"), TEXT("bUseNormalizedRootMotionScale")
	};
	for (FName Key : Settings) CopySetting(Key);
	Copy->GetController();
	if (!Copy->CreateAnimation(&Original)) return nullptr;
	// ResetAnimation in CreateAnimation restores the project clock. Preserve the
	// selected output's per-platform clock as well as the model frame rate.
	CopySetting(TEXT("PlatformTargetFrameRate"));
	Copy->AuthoredSyncMarkers = Original.AuthoredSyncMarkers;
	Copy->RefreshSyncMarkerDataFromAuthored();
	return Copy;
}
UAnimSequence* CloneSequence(UAnimSequence& Original,UObject* Outer,FName Name,EObjectFlags Mask)
{
	// Duplication of a sequence serializes its platform-codec stream together
	// with owned editor objects. Build the model through the engine controller
	// and duplicate the owned objects independently, never the codec stream.
	const EObjectFlags Flags=Original.GetFlags() & Mask &
		(RF_Public|RF_Standalone|RF_Transactional|RF_Transient);
	auto* Copy=MakeSequenceProposal(Original,Outer,Name,Flags);
	if (!Copy) return nullptr;
	Copy->WaitOnExistingCompression();
	TMap<UObject*,UObject*> Local;
	Local.Add(&Original,Copy);
	UObject* Model=Original.GetDataModelInterface().GetObject();
	if (Model) Local.Add(Model,Copy->GetDataModelInterface().GetObject());
	for (TFieldIterator<FProperty> It(Original.GetClass());It;++It)
	{
		const FProperty& P=**It;
		if (P.HasAnyPropertyFlags(CPF_Transient|CPF_DuplicateTransient|CPF_NonPIEDuplicateTransient)) continue;
		const FName Key=P.GetFName();
		if (Key==TEXT("Controller") || Key==TEXT("DataModel") || Key==TEXT("DataModelInterface")) continue;
		P.CopyCompleteValue_InContainer(Copy,&Original);
	}
	// Import data, animation modifiers, metadata and instanced notify objects
	// may also point at each other. Seed the mapping in both directions of
	// discovery and fix forward references once all direct outers exist.
	TArray<UObject*> Children;
	GetObjectsWithOuter(&Original,Children,false,RF_Transient);
	for (UObject* Child:Children)
	{
		if (Local.Contains(Child)) continue;
		FObjectDuplicationParameters Duplicate(Child,Copy);
		Duplicate.DestName=Child->GetFName();
		Duplicate.DuplicationSeed=Local;
		TMap<UObject*,UObject*> Created;
		Duplicate.CreatedObjects=&Created;
		UObject* Object=StaticDuplicateObjectEx(Duplicate);
		if (!Object || Object->GetOuter()!=Copy) return nullptr;
		Local.Add(Child,Object);
		Local.Append(Created);
	}
	const auto Options=EArchiveReplaceObjectFlags::IgnoreOuterRef|EArchiveReplaceObjectFlags::IgnoreArchetypeRef;
	FArchiveReplaceObjectRef<UObject> Redirect(Copy,Local,Options);
	for (const auto& Item:Local)
		if (Item.Value && Item.Value!=Copy && Item.Value->IsIn(Copy))
			FArchiveReplaceObjectRef<UObject> ReplaceChild(Item.Value,Local,Options);
	Copy->RefreshSyncMarkerDataFromAuthored();
	Copy->RefreshCacheData();
	return Copy;
}

bool ReadDraftCandidate(const Preview::FNativeClip& Clip,const UAnimSequence* Existing,TConstArrayView<FRational> Times,
                        FSampleGrid::FPlayedLocals& Locals,AssetEdit::FIssue& I)
{
	check(IsInGameThread());
	FPrepared P;
	P.Selection.Binding=Clip.Alias;
	if (!Clip.Mesh.IsValid()) return Error(P,I,TEXT("Missing preview candidate mesh."));
	if (Locals.Decoder) return ReadDecoded(P,Clip,Times,Locals,I);
	TStrongObjectPtr<UAnimSequence> Movie(NewObject<UAnimSequence>(GetTransientPackage(),NAME_None,RF_Transient));
	Movie->SetSkeleton(Clip.Mesh->GetSkeleton());
	// A fresh transient sequence will populate its asset and platform
	// sampling clocks from these keys just as a newly authored output does.
	if (Existing)
	{
		Movie->Interpolation=Existing->Interpolation;
		Movie->BoneCompressionSettings=Existing->BoneCompressionSettings;
	}
	else ConfigureBakeCompression(*Movie);
	P.Selection.New=true;
	P.ExplicitRate=true;
	P.Selection.Target=Movie.Get();
	P.Grid.Window.Begin=Clip.NativeStart;
	P.Grid.Rate=Clip.Rate;
	P.Total=Clip.SolvedSamples-1;
	if (!CheckGrid(P,I) || !Preview::WriteTracks(*Movie,Clip,I)) return false;
	return DecodeCandidate(P,Clip,Times,Locals,I,false);
}
bool ReadCandidate(const FPrepared& Baseline,const Preview::FNativeClip& Clip,TConstArrayView<FRational> Times,
                   FSampleGrid::FPlayedLocals& Locals,AssetEdit::FIssue& I)
{
	check(IsInGameThread());
	if (!Baseline.Selection.Target || !Clip.Mesh.IsValid()) return Error(Baseline,I,TEXT("Missing native candidate binding."));
	if (Locals.Decoder) return ReadDecoded(Baseline,Clip,Times,Locals,I);
	// Isolate the selected output, including codec, interpolation, retarget settings and
	// every exterior key. Merge and write only to the copy using the publication owners.
	auto* Original=Baseline.Selection.Target;
	const FName Name=MakeUniqueObjectName(GetTransientPackage(),UAnimSequence::StaticClass(),TEXT("UaiTrajectoryCandidate"));
	TStrongObjectPtr<UAnimSequence> Scratch(MakeSequenceProposal(*Original,GetTransientPackage(),Name,RF_Transient));
	if (!Scratch.IsValid()) return Error(Baseline,I,TEXT("Could not isolate the native candidate."));
	Scratch->ClearFlags(RF_Public|RF_Standalone);
	Scratch->SetFlags(RF_Transient);
	FPrepared Prepared=Baseline;
	Prepared.Selection.Target=Scratch.Get();
	if (!Merge(Clip,Prepared,I,Original) || !Apply(Prepared,I)) return false;
	if (Locals.IsEmpty())
		UE_LOG(LogTemp,Display,TEXT("UAI trajectory grid fresh=%d model_hz=%.9g planned_asset_hz=%.9g planned_compression_hz=%.9g output_asset_hz=%.9g sampled_keys=%d codec_settings=%s"),
			Prepared.Selection.New,Prepared.Grid.Rate.AsDecimal(),Prepared.NativeGrid.Asset.AsDecimal(),Prepared.NativeGrid.Compression.AsDecimal(),
			Scratch->GetSamplingFrameRate().AsDecimal(),Scratch->GetNumberOfSampledKeys(),*GetPathNameSafe(Scratch->BoneCompressionSettings.Get()));
	return DecodeCandidate(Prepared,Clip,Times,Locals,I,true);
}
bool Resolve(ULevelSequence &Sequence, const FJsonObject &Document, const FSelection &Selection, FPrepared &P,
             AssetEdit::FIssue &I)
{
	I = {};
	P = {};
	P.Selection = Selection;
	const auto Root = Document.TryGetField(TEXT("bone_animation"));
	Source::FNode Rows{Root, {TEXT("bone_animation")}};
	const auto Row = Rows.At(Selection.Binding), O = Row.At(TEXT("output")), Asset = O.At(TEXT("anim_sequence")),
	           Start = O.At(TEXT("start_frame")), Rate = O.At(TEXT("sample_rate"));
	auto *A = Selection.Target;
	if (!Asset.Text() ||
	    FPackageName::ObjectPathToPackageName(Asset.Value->AsString()) !=
	        FPackageName::ObjectPathToPackageName(Selection.Package) ||
	    !A || !A->GetDataModel() || !A->GetSkeleton())
		return Error(P, I, TEXT("Select the declared native animation target and its actual skeleton/model."));
	Source::FBindings Bindings(Sequence);
	Source::FSourceValidator V(Sequence, I, Bindings);
	const TSharedPtr<FJsonObject> *Events = nullptr;
	if (Document.TryGetObjectField(TEXT("events"), Events))
		V.Events = *Events;
	const auto *Bound = Bindings.Find(Selection.Binding);
	if (!Bound || !Bound->Mesh || Bound->Mesh->GetSkeleton() != A->GetSkeleton())
		return Error(P, I, TEXT("The selected binding and output must resolve to the same skeleton."));
	P.BindingId = Bound->Id;
	if (!V.Range(Row.At(TEXT("range")), nullptr, P.Grid.Window))
		return false;
	const auto *Model = A->GetDataModel();
	P.PreviousRate = Model->GetFrameRate();
	P.PreviousCount = Model->GetNumberOfFrames();
	P.Grid.Rate = Selection.New ? V.Clock.Display : P.PreviousRate;
	P.ExplicitRate = Rate.Value.IsValid();
	if (P.ExplicitRate)
	{
		auto N = Rate.At(TEXT("numerator")), D = Rate.At(TEXT("denominator"));
		auto Positive = [](const auto &F) {
			return F.Number() && F.Value->AsNumber() >= 1 && F.Value->AsNumber() <= MAX_int32 &&
			       F.Value->AsNumber() == FMath::FloorToDouble(F.Value->AsNumber());
		};
		if (!Positive(N) || !Positive(D))
			return V.Fail(Rate, TEXT("Expected two positive integer frame-rate components."));
		const FFrameRate Explicit(int32(N.Value->AsNumber()), int32(D.Value->AsNumber()));
		if (!Selection.New && !SameRate(Explicit, P.Grid.Rate))
			return V.Fail(Rate, TEXT("Requested sample_rate differs from the existing native model."));
		P.Grid.Rate = Selection.New ? Explicit : P.PreviousRate;
	}
	if (!P.Grid.Rate.IsValid() || (Selection.SelectedModelRate && !SameRate(*Selection.SelectedModelRate, P.Grid.Rate)))
		return V.Fail(Rate, TEXT("The selected native frame_rate and the bone output sample_rate disagree."));
	if ((!Selection.New && !Start.Number()) ||
	    (Start.Value && (!Start.Number() || Start.Value->AsNumber() != FMath::FloorToDouble(Start.Value->AsNumber()) ||
	                     Start.Value->AsNumber() < 0 || Start.Value->AsNumber() > MAX_int32)))
		return V.Fail(Start, TEXT("Existing output requires a nonnegative integer start_frame."));
	P.Start = Start.Number() ? int32(Start.Value->AsNumber()) : 0;
	if (Selection.New && P.Start)
		return V.Fail(Start, TEXT("A new output starts at model frame 0."));
	auto Negative = P.Grid.Window.Begin;
	Negative.Numerator = -Negative.Numerator;
	FRational Length, Count;
	if (!P.Grid.Window.End.Add(Negative, Length) || !V.Clock.AtRate(Length, P.Grid.Rate, Count))
		return V.Fail(Row.At(TEXT("range")), TEXT("Source duration exceeds the rational clock."));
	if (Count.Denominator != 1 || Count.Numerator < 1 || Count.Numerator >= MAX_int32)
		return V.Fail(Row.At(TEXT("range")),
		              FString::Printf(TEXT("The source duration gives %lld/%lld intervals at %d/%d fps; nearest "
		                                   "integer counts are %.0f and %.0f (positive counts only)."),
		                              Count.Numerator, Count.Denominator, P.Grid.Rate.Numerator,
		                              P.Grid.Rate.Denominator, FMath::FloorToDouble(Count.AsDouble()),
		                              FMath::CeilToDouble(Count.AsDouble())));
	P.Grid.Intervals = int32(Count.Numerator);
	P.Total = Selection.New ? P.Grid.Intervals : P.PreviousCount;
	P.Grid.Existing=!Selection.New;
	P.Grid.SharedStart = !Selection.New && P.Start > 0;
	P.Grid.SharedEnd = !Selection.New && int64(P.Start) + P.Grid.Intervals < P.Total;
	P.Grid.StepInterpolation = Selection.Target->Interpolation == EAnimInterpolationType::Step;
	if (int64(P.Start) + P.Grid.Intervals > P.Total)
		return V.Fail(Start, FString::Printf(TEXT("Window [%d,+%d] exceeds the existing %d model intervals."), P.Start,
		                                     P.Grid.Intervals, P.Total));
	P.ChangeGrid = Selection.New && (!SameRate(P.Grid.Rate, P.PreviousRate) || P.Total != P.PreviousCount);
	if (P.Grid.SharedStart || P.Grid.SharedEnd)
	{
		const auto& Ref=A->GetSkeleton()->GetReferenceSkeleton();
		auto Keep=[&](int32 Frame) {
			auto& Values=P.Grid.SharedKeys.Add(Frame);
			for (int32 J=0; J<Ref.GetNum(); ++J)
			{
				const FName Bone=Ref.GetBoneName(J);
				auto X=Raw(*A,Bone,J,FFrameNumber(Frame));
				if (const auto* Curve=Model->FindTransformCurve(FAnimationCurveIdentifier(Bone,ERawCurveTrackTypes::RCT_Transform)))
				{
					const auto Y=Curve->Evaluate(P.Grid.Rate.AsSeconds(Frame),1.f);
					X=FTransform((X.GetRotation()*Y.GetRotation()).GetNormalized(),X.TransformPosition(Y.GetTranslation()),
					             X.GetScale3D()*Y.GetScale3D());
				}
				Values.Add(Bone,X);
			}
		};
		if (P.Grid.SharedStart) Keep(P.Start);
		if (P.Grid.SharedEnd) Keep(P.Start+P.Grid.Intervals);
	}
	return !Selection.New || CheckGrid(P, I);
}

bool Merge(const Preview::FNativeClip &Clip, FPrepared &P, AssetEdit::FIssue &I, UAnimSequence *Observed)
{
	const double Began = FPlatformTime::Seconds();
	ON_SCOPE_EXIT
	{
		P.PrepareMs = (FPlatformTime::Seconds() - Began) * 1000.;
	};
	P.Changes.Reset();
	P.Outside.Reset();
	P.ExaminedTracks = P.ComparedSamples = P.Writes = 0;
	P.Merged = false;
	P.Playback.Reset();
	P.WrittenSamples = 0;
	P.MaxSampleTranslationCm = P.MaxSampleRotationDegrees = P.MaxSampleScaleDifference = 0.;
	auto *A = P.Selection.Target;
	if (!A || !A->GetDataModel() || !Clip.Mesh.IsValid() || Clip.Mesh->GetSkeleton() != A->GetSkeleton() ||
	    Clip.Binding != P.BindingId || Clip.Alias != P.Selection.Binding || !SameRate(Clip.Rate, P.Grid.Rate) ||
	    Clip.Window.Begin != P.Grid.Window.Begin || Clip.Window.End != P.Grid.Window.End ||
	    Clip.SolvedSamples != P.Grid.Intervals + 1)
		return Error(
		    P, I, TEXT("Accepted binding, skeleton, source window or native grid differs from the prepared output."));
	I = {};
	auto *M = A->GetDataModel();
	auto &Ref = A->GetSkeleton()->GetReferenceSkeleton();
	const int32 End = P.Start + P.Grid.Intervals;
	auto *Guard = Observed ? Observed : A;
	TBitArray<> MeasuredFrames;
	if (Clip.MotionReadback && !Clip.MotionReadback->Full)
	{
		MeasuredFrames.Init(false, Clip.SolvedSamples);
		P.ChangedOutsideMeasurement.Init(false, Clip.SolvedSamples);
		for (const auto &Window : Clip.MotionReadback->Selected)
		{
			const double Begin = P.Grid.Window.Begin.AsDouble(), Rate = P.Grid.Rate.AsDecimal();
			const int Lo = FMath::Clamp(FMath::CeilToInt((Window.Begin.AsDouble() - Begin) * Rate - 1.e-8), 0,
			                            Clip.SolvedSamples - 1);
			const int Hi = FMath::Clamp(FMath::FloorToInt((Window.End.AsDouble() - Begin) * Rate + 1.e-8), Lo,
			                            Clip.SolvedSamples - 1);
			MeasuredFrames.SetRange(Lo, Hi - Lo + 1, true);
		}
	}
	if (!P.Selection.New && (P.Start > 0 || End < P.Total))
		SettlePlayback(*Guard);
	const auto* Review=Clip.PlayedRelations.Get();
	// A release edit may keep a prefix only on the exact previously
	// published native model. Re-encoding even an unchanged guard key can
	// round-trip through the editor's Euler channels and change its bits.
	const int32 Kept=Review && Review->Preserved && Review->PreviousModel.IsValid() &&
		!P.Selection.New && M->GenerateGuid()==Review->PreviousModel?Review->Preserved:0;
	for (const auto &T : Clip.Tracks)
	{
		if (T.Owned.Num() != Clip.SolvedSamples || T.Positions.Num() != Clip.SolvedSamples ||
		    T.Rotations.Num() != Clip.SolvedSamples || T.Scales.Num() != Clip.SolvedSamples)
			return Error(P, I, TEXT("Missing accepted SRT or joint-coordinate ownership for ") + T.Name.ToString(),
			             TEXT("anim_sequence"),TEXT("animation_bone_output_representation"));
		if (!P.Selection.New && !T.Owned.ContainsByPredicate([](uint16 Mask) { return Mask != 0; }))
			continue;
		++P.ExaminedTracks;
		const int32 Id = Ref.FindBoneIndex(T.Name);
		if (Id == INDEX_NONE)
			return Error(P, I, TEXT("Missing native output bone ") + T.Name.ToString());
		const bool Present = M->IsValidBoneTrackName(T.Name);
		FTrackEdit Edit;
		Edit.Bone = T.Name;
		Edit.Add = !Present;
		Edit.First = P.Start;
		int32 FirstChange = Clip.SolvedSamples, LastChange = INDEX_NONE;
		const FTransformCurve *NativeCurve =
		    M->FindTransformCurve(FAnimationCurveIdentifier(T.Name, ERawCurveTrackTypes::RCT_Transform));
		bool Changed = P.Selection.New;
		const auto Equal = (Clip.PhysicalReport || Review) ? SameNativeKeys : Same;
		const int32 Untouched=Present && !NativeCurve?Kept:0;
		for (int32 J = 0; J < Clip.SolvedSamples; ++J)
		{
			const int32 Frame = P.Start + J;
			const FTransform Old =
			    P.Selection.New ? Ref.GetRefBonePose()[Id] : Raw(*A, T.Name, Id, FFrameNumber(Frame));
			if (J<Untouched)
			{
				Append(Edit.Keys,Old);
				Append(Edit.Before,Old);
				continue;
			}
			FTransform Desired = Old;
			FTransform CurveValue;
			if (NativeCurve)
			{
				CurveValue = NativeCurve->Evaluate(P.Grid.Rate.AsSeconds(Frame), 1.f);
				Desired.SetRotation((Old.GetRotation() * CurveValue.GetRotation()).GetNormalized());
				Desired.SetTranslation(Old.TransformPosition(CurveValue.GetTranslation()));
				Desired.SetScale3D(Old.GetScale3D() * CurveValue.GetScale3D());
			}
			FString Why;
			const FTransform Accepted(FQuat(T.Rotations[J]), FVector(T.Positions[J]), FVector(T.Scales[J]));
			if (P.Selection.New)
				Desired = Accepted;
			else if (!Equal(Desired, Accepted) && !MergeJointSample(T.Joint,T.Owned[J],Accepted,Desired,Why))
				return Error(P, I, FString::Printf(TEXT("%s native frame %d: %s"), *T.Name.ToString(), Frame, *Why),
				             TEXT("anim_sequence"),TEXT("animation_bone_output_representation"));
			if (NativeCurve)
			{
				if (CurveValue.GetScale3D().GetAbsMin() <= UE_SMALL_NUMBER)
					return Error(P, I,
					             FString::Printf(TEXT("%s native transform curve is singular at frame %d."),
					                             *T.Name.ToString(), Frame));
				const FQuat R = (Desired.GetRotation() * CurveValue.GetRotation().Inverse()).GetNormalized();
				const FVector S = Desired.GetScale3D() / CurveValue.GetScale3D();
				Desired = FTransform(R, Desired.GetTranslation() - R.RotateVector(S * CurveValue.GetTranslation()), S);
			}
			++P.ComparedSamples;
			const bool Different = !Equal(Old, Desired);
			if (Different && ((J == 0 && P.Grid.SharedStart) || (J == P.Grid.Intervals && P.Grid.SharedEnd)))
			{
				const int32 Adjacent = J == 0 ? Frame - 1 : Frame + 1;
				return Error(P, I,
				             FString::Printf(TEXT("Bone %s requires changing shared frame %d. Include the adjacent "
				                                  "native interval [%d,%d] in the transition."),
				                             *T.Name.ToString(), Frame, FMath::Min(Frame, Adjacent),
				                             FMath::Max(Frame, Adjacent)),
				             TEXT("start_frame"), TEXT("animation_bone_output_representation"));
			}
			if (Different)
			{
				if(MeasuredFrames.Num() && !MeasuredFrames[J])P.ChangedOutsideMeasurement[J]=true;
				FirstChange = FMath::Min(FirstChange, J);
				LastChange = J;
				Changed = true;
			}
			Append(Edit.Keys, Desired);
			if (!P.Selection.New)
				Append(Edit.Before, Old);
		}
		if (!Changed)
			continue;
		if (A->IsValidAdditive())
			return Error(P, I,
			             FString::Printf(TEXT("Bone %s frame %d has an additive playback base. The accepted absolute "
			                                  "pose needs that native base/weight context before conversion."),
			                             *T.Name.ToString(), P.Start));
		if (!P.Selection.New)
		{
			auto Boundary = [&](FFrameTime At) {
				P.Outside.Add({T.Name, At, Raw(*Guard, T.Name, Id, At), DecodedBoneTransform(*Guard, T.Name, Id, At)});
			};
			if (P.Start > 0)
			{
				Boundary(FFrameNumber(P.Start));
				Boundary(FFrameTime(FFrameNumber(P.Start - 1), .5f));
			}
			if (End < P.Total)
			{
				Boundary(FFrameNumber(End));
				Boundary(FFrameTime(FFrameNumber(End), .5f));
			}
			if (Present)
			{
				// UpdateOrAddKeys clears constant defaults. An unchanged guard on each side
				// keeps preexisting constant or sparse channels from spreading the correction.
				const int32 First = FMath::Max(Untouched, FirstChange - 1), Last = FMath::Min(P.Grid.Intervals, LastChange + 1);
				if (First > 0 || Last < P.Grid.Intervals)
				{
					FRawAnimSequenceTrack Span;
					for (int32 J = First; J <= Last; ++J)
						Append(Span, Key(Edit.Keys, J));
					Edit.Keys = MoveTemp(Span);
					Edit.First = P.Start + First;
				}
			}
			// The first real track needs effective native defaults on every outside frame.
			if (!Present && (P.Start || End < P.Total))
			{
				FRawAnimSequenceTrack Full;
				for (int32 F = 0; F <= P.Total; ++F)
					Append(Full, F >= P.Start && F <= End ? Key(Edit.Keys, F - P.Start) : Ref.GetRefBonePose()[Id]);
				Edit.First = 0;
				Edit.Keys = MoveTemp(Full);
			}
		}
		P.Changes.Add(MoveTemp(Edit));
	}
	if (!P.Changes.IsEmpty() && !P.Selection.New && !CheckGrid(P, I))
		return false;
	P.Merged = true;
	return true;
}

// Both UE sequence data models expose the same indexed evaluation in
// bulk. Resolve the control and its curves once for a contiguous range.
static int32 FirstDifferentSample(const IAnimationDataModel& Model,FName Bone,int32 First,
                                  const FRawAnimSequenceTrack& Keys)
{
	const int32 Count=Keys.PosKeys.Num();
	if (!Count) return INDEX_NONE;
	TArray<FFrameNumber> Times;
	TArray<FTransform> Samples;
	Times.Reserve(Count);
	Samples.Reserve(Count);
	for (int32 J=0; J<Count; ++J) Times.Emplace(First+J);
	Model.GetBoneTrackTransforms(Bone,Times,Samples);
	for (int32 J=0; J<Count; ++J)
	{
		const auto Actual=Samples.Num()==Count ? Samples[J] : Model.GetBoneTrackTransform(Bone,Times[J]);
		if (!Same(Actual,Key(Keys,J))) return J;
	}
	return INDEX_NONE;
}

bool Apply(FPrepared &P, AssetEdit::FIssue &I, bool *BaselineChanged)
{
	if (BaselineChanged)
		*BaselineChanged = false;
	auto BaselineError = [&](FString Reason) {
		if (BaselineChanged)
			*BaselineChanged = true;
		return Error(P, I, MoveTemp(Reason));
	};
	const double Began = FPlatformTime::Seconds();
	P.Writes = P.WrittenSamples = 0;
	P.MaxSampleRotationDegrees = P.MaxSampleTranslationCm = P.MaxSampleScaleDifference = 0.;
	ON_SCOPE_EXIT
	{
		P.WriteMs = (FPlatformTime::Seconds() - Began) * 1000.;
	};
	auto *A = P.Selection.Target;
	if (!P.Merged || !A || !A->GetDataModel())
		return Error(P, I, TEXT("Missing prepared native output."));
	auto *M = A->GetDataModel();
	if (M->GetNumberOfFrames() != P.PreviousCount || !SameRate(M->GetFrameRate(), P.PreviousRate))
		return BaselineError(TEXT("Native model grid changed after preparation."));
	for (const auto &E : P.Changes)
	{
		if (M->IsValidBoneTrackName(E.Bone) == E.Add)
			return BaselineError(TEXT("Native track membership changed: ") + E.Bone.ToString());
		if (!P.Selection.New && !E.Add)
			if (const int32 J=FirstDifferentSample(*M,E.Bone,P.Start,E.Before); J!=INDEX_NONE)
				return BaselineError(FString::Printf(TEXT("Native %s frame %d changed after preparation."),
				                                     *E.Bone.ToString(), P.Start + J));
	}
	if (P.Changes.IsEmpty() && !P.ChangeGrid)
		return true;
	if (!CheckGrid(P, I))
		return false;
	// Preserve sampled coordinates on fresh constrained outputs through native playback.
	if (P.Selection.New) ConfigureBakeCompression(*A);
	{
		ON_SCOPE_EXIT
		{
			SettlePlayback(*A);
		};
		auto &C = A->GetController();
		C.OpenBracket(NSLOCTEXT("UAI", "BoneOutputRange", "Write authored native animation samples"), false);
		ON_SCOPE_EXIT
		{
			C.CloseBracket(false);
		};
		if (P.ChangeGrid)
		{
			if (!SameRate(M->GetFrameRate(), P.Grid.Rate))
				C.SetFrameRate(P.Grid.Rate, false);
			if (M->GetNumberOfFrames() != P.Total)
				C.SetNumberOfFrames(FFrameNumber(P.Total), false);
		}
		if (M->GetNumberOfFrames() != P.Total || !SameRate(M->GetFrameRate(), P.Grid.Rate))
			return Error(P, I, TEXT("The native controller did not retain the requested sample grid."));
		for (const auto &E : P.Changes)
		{
			Contract::FDiagnostic D;
			if (!UeAgentAnimationAuthoring::WriteBoneTrack(*A, E.Bone, E.Keys.PosKeys, E.Keys.RotKeys, E.Keys.ScaleKeys,
			                                               E.First, E.Add || P.Selection.New, D))
				return Error(P, I, D.PublicMessage, TEXT("anim_sequence"), D.Code);
			++P.Writes;
			P.WrittenSamples += E.Keys.PosKeys.Num();
		}
		// A factory initially populates a one-frame sequence. Its default rate
		// must not decimate an explicitly authored grid in a fresh bake.
		if (P.Selection.New && P.ExplicitRate && !SameRate(A->GetSamplingFrameRate(),P.Grid.Rate))
			C.NotifyPopulated();
	}
	// Freeze the actual platform result after settlement. A reopened package must
	// reproduce it, and the separate measured errors retain the codec's effect.
	P.Playback.Reset();
	P.ObservedPlatformRate = A->GetSamplingFrameRate();
	P.ObservedCompressed = A->IsCompressedDataValid();
	UE_LOG(LogAnimation,Verbose,TEXT("UAI native trajectory output %s fresh=%d model_hz=%.12g asset_hz=%.12g sampled_keys=%d compression=%s"),
		*A->GetName(),P.Selection.New,M->GetFrameRate().AsDecimal(),P.ObservedPlatformRate.AsDecimal(),A->GetNumberOfSampledKeys(),
		*GetPathNameSafe(A->BoneCompressionSettings.Get()));
	for (const auto &E : P.Changes)
	{
		const int32 Id = A->GetSkeleton()->GetReferenceSkeleton().FindBoneIndex(E.Bone);
		TArray<int32, TInlineAllocator<3>> Witnesses;
		Witnesses.Add(0);
		Witnesses.AddUnique(E.Keys.PosKeys.Num() / 2);
		Witnesses.AddUnique(E.Keys.PosKeys.Num() - 1);
		for (int32 J : Witnesses)
		{
			const FFrameTime At = FFrameNumber(E.First + J);
			const auto Expected = Key(E.Keys, J), Actual = DecodedBoneTransform(*A, E.Bone, Id, At);
			P.Playback.Add({E.Bone, At, Expected, Actual});
			P.MaxSampleTranslationCm =
			    FMath::Max(P.MaxSampleTranslationCm, FVector::Distance(Expected.GetLocation(), Actual.GetLocation()));
			P.MaxSampleRotationDegrees =
			    FMath::Max(P.MaxSampleRotationDegrees,
			               FMath::RadiansToDegrees(Expected.GetRotation().AngularDistance(Actual.GetRotation())));
			P.MaxSampleScaleDifference =
			    FMath::Max(P.MaxSampleScaleDifference, (Expected.GetScale3D() - Actual.GetScale3D()).GetAbsMax());
		}
	}
	return true;
}

bool Verify(const FPrepared &P, UAnimSequence &A, AssetEdit::FIssue &I)
{
	const auto *M = A.GetDataModel();
	if (!P.Merged || !M || !A.GetSkeleton() || !SameRate(M->GetFrameRate(), P.Grid.Rate) ||
	    M->GetNumberOfFrames() != P.Total)
		return Error(P, I, TEXT("The reopened native data model has a different output grid."));
	for (const auto &E : P.Changes)
	{
		if (!M->IsValidBoneTrackName(E.Bone))
			return Error(P, I, TEXT("Missing native output track ") + E.Bone.ToString());
		if (const int32 J=FirstDifferentSample(*M,E.Bone,E.First,E.Keys); J!=INDEX_NONE)
			return Error(P, I,
			             FString::Printf(TEXT("Reopened native %s sample %d differs from the accepted SRT."),
			                             *E.Bone.ToString(), E.First + J));
	}
	if (!P.Playback.IsEmpty() || !P.Outside.IsEmpty())
		SettlePlayback(A);
	for (const auto &B : P.Playback)
	{
		const int32 Id = A.GetSkeleton()->GetReferenceSkeleton().FindBoneIndex(B.Bone);
		if (Id == INDEX_NONE)
			return Error(P, I, TEXT("Missing native playback bone ") + B.Bone.ToString());
		const auto Actual = DecodedBoneTransform(A, B.Bone, Id, B.Frame);
		if (!Same(B.Played, Actual))
			return Error(P, I, FString::Printf(
				TEXT("Reopened platform playback for %s differs at frame %.1f (translation %.8f cm, rotation %.8f deg, scale %.8f, compressed=%d). "
				     "Platform rate %.9g -> %.9g Hz, prepared compressed=%d, translation distance to native model %.8f -> %.8f cm."),
				*B.Bone.ToString(), B.Frame.AsDecimal(), FVector::Distance(B.Played.GetTranslation(), Actual.GetTranslation()),
				FMath::RadiansToDegrees(B.Played.GetRotation().AngularDistance(Actual.GetRotation())),
				(B.Played.GetScale3D() - Actual.GetScale3D()).GetAbsMax(), A.IsCompressedDataValid(),
				P.ObservedPlatformRate.AsDecimal(), A.GetSamplingFrameRate().AsDecimal(), P.ObservedCompressed,
				FVector::Distance(B.Raw.GetTranslation(), B.Played.GetTranslation()), FVector::Distance(B.Raw.GetTranslation(), Actual.GetTranslation())));
	}
	return VerifyOutside(P,A,I);
}
} // namespace UE::UAI::BoneAuthoring::Output
