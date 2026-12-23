#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedRelations.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionAnalysis.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneContactReadback.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMarkerReadback.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollow.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneWindowEvidence.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimBoneCompressionSettings.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"

namespace UE::UAI::BoneAuthoring::Output
{
using namespace Readback;
namespace
{
using FJson = TSharedPtr<FJsonValue>;
using FObject = TSharedRef<FJsonObject>;
FJson Json(FObject Row)
{
	return MakeShared<FJsonValueObject>(Row);
}
struct FPair
{
	const FContribution &Source;
	FReader Candidate, Saved;
	TMap<FName, int> Tracks;
	explicit FPair(const FContribution &C, UAnimSequence *Product) : Source(C)
	{
		auto &Clip = C.Clip;
		Saved.Movie = Product;
		Saved.SourceBegin = C.Plan.Grid.Window.Begin;
		Saved.StartFrame = C.Plan.Start;
		Candidate.Skeleton = Clip.Mesh.IsValid() ? Clip.Mesh->GetSkeleton() : nullptr;
		if (!Candidate.Skeleton && Product)
			Candidate.Skeleton = Product->GetSkeleton();
		for (int I = 0; I < Clip.Tracks.Num(); ++I)
			Tracks.Add(Clip.Tracks[I].Name, I);
		Candidate.SampleLocal = [this](FName Bone, FRational T, FTransform &Out) {
			const int *J = Tracks.Find(Bone);
			if (!J)
				return false;
			const auto &CL = Source.Clip;
			const auto &Track = CL.Tracks[*J];
			const double X = (T.AsDouble() - CL.NativeStart.AsDouble()) * CL.Rate.AsDecimal();
			int Last = Track.Positions.Num() - 1;
			if (Last < 0 || X < -1.e-7 || X > Last + 1.e-7)
				return false;
			int Lo = FMath::Clamp(FMath::FloorToInt(X), 0, Last), Hi = FMath::Min(Lo + 1, Last);
			if (Source.Plan.Grid.StepInterpolation)
			{
				// A held curve changes at the key itself. Use the rational
				// clock so subtraction at a nonzero origin cannot select
				// the previous key at an exact boundary.
				FRational Minus=CL.NativeStart, Span, Index;
				Minus.Numerator=-Minus.Numerator;
				if (!T.Add(Minus,Span) || !Span.Scale(CL.Rate.Numerator,CL.Rate.Denominator,Index)) return false;
				Lo=Hi=FMath::Clamp(int32(Index.Numerator/Index.Denominator),0,Last);
			}
			auto Key = [&](int K) {
				return FTransform(FQuat(Track.Rotations[K]), FVector(Track.Positions[K]), FVector(Track.Scales[K]));
			};
			if (Lo==Hi) Out=Key(Lo);
			else Out.Blend(Key(Lo), Key(Hi), FMath::Clamp(X - Lo, 0., 1.));
			return true;
		};
	}
};
struct FSession
{
	FSelectedBatch &Batch;
	TMap<const FContribution *, TUniquePtr<FPair>> Pairs;
	FProduct* Checking = nullptr;
	bool AwaitingReference = false;
	FPair &Pair(const FContribution &C, UAnimSequence *Movie)
	{
		auto &P = Pairs.FindOrAdd(&C);
		if (!P)
		{
			if (Checking && Movie) Movie->WaitOnExistingCompression();
			P = MakeUnique<FPair>(C, Movie);
			if (Movie && C.Clip.Mesh.IsValid() && C.Clip.MotionReadback)
			{
				TArray<FName> Used;
				for (const auto &S : C.Clip.MotionReadback->Series)
				{
					if (Checking && !S.Contact) continue;
					Used.AddUnique(S.Bone);
					if (S.SoftContact && S.SoftContact->Material)
						for (const auto& Term : S.SoftContact->Material->Terms) Used.AddUnique(Term.Bone);
					if (S.Ref.Kind == Input::EReferenceKind::SameTreeBone)
						Used.AddUnique(S.Ref.Bone);
				}
				if (!Checking) for (const auto &W : C.Clip.ResponseWindows) Used.AddUnique(W.Bone);
				if (!Checking && C.Clip.MotionReadback->LoopDelta)
					Used.AddUnique(Movie->GetSkeleton()->GetReferenceSkeleton().GetBoneName(0));
				for (const auto &Product : Batch.Products)
					for (const auto &Other : Product.Value.Contributions)
						if (Other.Source == C.Source && Other.Clip.MotionReadback)
							for (const auto &S : Other.Clip.MotionReadback->Series)
								if ((!Checking || S.Contact) && S.ExternalProduct && S.Ref.Binding == C.Clip.Alias)
									Used.AddUnique(S.Ref.Bone);
				P->Saved.BindMesh(*C.Clip.Mesh.Get(), Used);
			}
		}
		return *P;
	}
	FPair *Reference(const FContribution &Source, const FString &Alias, FRational At, bool& Outside)
	{
		for (const auto &Product : Batch.Products)
			for (const auto &C : Product.Value.Contributions)
				if (C.Source == Source.Source && C.Clip.Alias == Alias)
				{
					if (At<C.Clip.Window.Begin || C.Clip.Window.End<At) { Outside=true; continue; }
					Outside=false;
					auto* Movie = Checking ? Product.Value.ContactProposal.Get() : Product.Value.Published.Get();
					if (Checking && !Movie)
					{
						Checking->PendingContactProducts.Add(Product.Key);
						AwaitingReference = true;
						return nullptr;
					}
					return &Pair(C, Movie);
				}
		return nullptr;
	}
	TOptional<FVector4d> Observe(const FSeries &S, FRational At, FPair &Owner, bool Native,
	                            TOptional<FVector4d>* MarkerRotation = nullptr,const TCHAR** Missing=nullptr,
	                          TOptional<double>* CameraDepth=nullptr,Diagnostics::FPatchSample* Patch=nullptr,
	                          Diagnostics::FContactReadback* Contact=nullptr)
	{
		const auto *Frame = Owner.Source.Clip.MotionReadback->Frames.Find(At);
		if (!Frame)
			return {};
		FTransform CS, Ref;
		auto &Reader = Native ? Owner.Saved : Owner.Candidate;
		if (Checking && (!Reader.MeshBones || !Reader.Movie || !Reader.Movie->IsCompressedDataValid())) return {};
		if (!Reader.Body(S.Bone, At, CS, Missing))
			return {};
		if (S.Ref.Kind == Input::EReferenceKind::SameTreeBone)
		{
			if (!Reader.Body(S.Ref.Bone, At, Ref, Missing))
				return {};
			Ref = S.Ref.Anchor * (Ref * Frame->Component);
		}
		else
		{
			const auto *X = Frame->External.Find(S.Source);
			if (!X)
				return {};
			if (S.ExternalProduct)
			{
				bool Outside=false;
				auto *Other = Reference(Owner.Source, S.Ref.Binding, At, Outside);
				if (Outside) Ref=*X;
				else
				{
					if (!Other)
						return {};
					auto &OtherReader = Native ? Other->Saved : Other->Candidate;
					if (Checking && (!OtherReader.MeshBones || !OtherReader.Movie || !OtherReader.Movie->IsCompressedDataValid())) return {};
					if (!OtherReader.Body(S.Ref.Bone, At, Ref, Missing))
						return {};
					Ref = S.Ref.Anchor * (Ref * (*X));
				}
			}
			else
				Ref = *X;
		}
		if (S.SoftContact && S.SoftContact->Material && !S.SoftContact->Material->Terms.IsEmpty())
		{
			FVector4d Point(0.,0.,0.,0.);
			bool Paired=false;
			const auto& M=*S.SoftContact->Material;
			FVector Local=M.FromLocal,Other=M.TargetLocal;
			TArray<FTransform,TInlineAllocator<16>> Bodies;
			TArray<Solve::Hard::FMaterialTerm> Chosen;
			FIntPoint Choice(INDEX_NONE,INDEX_NONE);
			if (M.Footprint)
			{
				for (const auto& Term : M.Terms)
				{
					FTransform Bone;
					if (!Reader.Body(Term.Bone,At,Bone,Missing)) return {};
					Bodies.Add(Bone*Frame->Component);
				}
				M.SelectSupport(Bodies,Ref,Chosen,Contact ? &Local : nullptr,Contact ? &Other : nullptr,&Choice);
			}
			const auto& Terms=M.Footprint ? Chosen : M.Terms;
			for (int K=0; K<Terms.Num(); ++K)
			{
				const auto& Term=Terms[K];
				if (Term.Coefficient==0.) continue;
				FTransform Body;
				if (M.Footprint) Body=Bodies[K];
				else
				{
					if (!Reader.Body(Term.Bone, At, Body, Missing)) return {};
					Body=Body*Frame->Component;
				}
				const auto Site = FTransform(Term.Local) * Body;
				Point += Value(EChannel::Position, Site, Ref) * Term.Coefficient;
				if (Patch)
				{
					if (Term.Coefficient>0.) Patch->From+=Term.Coefficient*Site.GetTranslation();
					else { Patch->Target-=Term.Coefficient*Site.GetTranslation(); Paired=true; }
				}
			}
			if (Patch)
			{
				if (!Paired) Patch->Target=Ref.GetTranslation();
				Patch->Target+=Ref.TransformVectorNoScale(S.SoftContact->Normal()*S.SoftContact->Gap());
			}
			if (const auto& Surface=S.SoftContact->Material->Surface)
			{
				const auto Hit=Surface->Nearest(FVector(Point),Ref.GetScale3D());
				if (Hit.Face==INDEX_NONE) return {};
				// XYZ remain the moving point for rate measurements. W carries
				// this pose's signed distance without requerying the mesh.
				Point.W=Hit.SignedCm;
				if (Contact) Contact->ObserveSurface(*S.SoftContact,At.AsDouble(),Local,FVector(Point),Ref,Hit,Choice.X,Bodies);
			}
			else if (Contact && (M.Footprint || S.SoftContact->Mode==Solve::Hard::EContactMode::Slide))
				Contact->ObservePair(*S.SoftContact,At.AsDouble(),Local,Other,FVector(Point));
			return Point;
		}
		const auto Anchor = S.Anchor * (CS * Frame->Component);
		if (MarkerRotation) *MarkerRotation = Value(EChannel::Orientation, Anchor, Ref);
		if (S.Channel==EChannel::Position && (S.Goal.Mode!=Input::EGoalMode::Exact || Input::Relation::Missing(S.Goal)))
		{
			FVector4d V;
			FVector Point;
			if (const auto* Reason=Input::Relation::Observe(S.Goal,Anchor,Ref,V,CameraDepth ? &Point : nullptr))
			{
				if (Missing) *Missing=Reason;
				return {};
			}
			if (CameraDepth && S.Goal.Mode==Input::EGoalMode::CameraProjection) *CameraDepth=Point.X;
			return V;
		}
		return Value(S.Channel, Anchor, Ref);
	}
};
TArray<FRational> Grid(const FContribution &C, Input::FTimeWindow W)
{
	TArray<FRational> Times{W.Begin, W.End};
	const auto Rate = C.Clip.Rate;
	const double Origin = C.Clip.Window.Begin.AsDouble();
	const int First = FMath::Max(0, FMath::CeilToInt((W.Begin.AsDouble() - Origin) * Rate.AsDecimal() - 1.e-8));
	const int Last =
	    FMath::Min(C.Plan.Grid.Intervals, FMath::FloorToInt((W.End.AsDouble() - Origin) * Rate.AsDecimal() + 1.e-8));
	for (int I = First; I <= Last; ++I)
	{
		FRational D, T;
		if (FRational{I, 1}.Scale(Rate.Denominator, Rate.Numerator, D) && C.Clip.Window.Begin.Add(D, T) &&
		    W.Begin < T && T < W.End)
			Times.Add(T);
	}
	Times.Sort();
	return Times;
}
FObject Response(const Preview::FResponseWindow &W, FPair &P, FTimeWindow Scope, double &PoseMs)
{
	auto R = Range(Scope.Begin, Scope.End);
	R->SetStringField(TEXT("bone"), W.Bone.ToString());
	R->SetStringField(TEXT("parent"), W.Parent.ToString());
	R->SetStringField(TEXT("field"), ComponentName(W.Component).ToString());
	R->SetNumberField(TEXT("axis"), W.Axis);
	R->SetStringField(TEXT("segment"), W.Segment.ToString());
	R->SetNumberField(TEXT("stiffness"), W.Stiffness);
	R->SetStringField(TEXT("error_unit"), W.Component >= EJointComponent::ScaleX   ? TEXT("log multiplier")
	                                      : W.Component >= EJointComponent::SlideX ? TEXT("cm")
	                                                                               : TEXT("rad"));
	R->SetBoolField(TEXT("tracked"), W.Tracked);
	R->SetBoolField(TEXT("contact"), W.Contact);
	R->SetNumberField(TEXT("step_min_s"), W.MinH);
	R->SetNumberField(TEXT("step_max_s"), W.MaxH);
	R->SetNumberField(W.Spec.PeakRatio ? TEXT("requested_period_s") : TEXT("requested_settle_s"), W.Spec.Seconds);
	if (W.Spec.PeakRatio)
		R->SetNumberField(TEXT("requested_peak_ratio"), W.Spec.PeakRatio);
	auto Pending = [&](const TCHAR *Why) {
		R->SetStringField(TEXT("unconfirmed"), Why);
		return R;
	};
	if (W.Status != Solve::Follow::EResponseStatus::Calibrated || !W.ParentKnown || !W.RestKnown)
		return Pending(TEXT("axis or base damping was not calibrated for this accepted window"));
	if (W.MovingRest)
		return Pending(TEXT("the equilibrium moves inside this window"));
	const int *Id = P.Tracks.Find(W.Bone);
	if (!Id)
		return Pending(TEXT("native response track is unavailable"));
	const auto &Joint = P.Source.Clip.Tracks[*Id].Joint;
	auto Times = Grid(P.Source, Scope);
	if (Times.Num() < 3)
		return Pending(TEXT("fewer than three distinct native times"));
	TArray<double> E;
	FJointCoordinates Previous;
	bool HasPrevious = false;
	for (auto T : Times)
	{
		FTransform Local;
		FJointCoordinates State;
		FPoseResidual Residual;
		FString Why;
		const double Read = FPlatformTime::Seconds();
		const bool Have = P.Saved.Local(W.Bone, T, Local);
		PoseMs += (FPlatformTime::Seconds() - Read) * 1000.;
		if (!Have || !ReadLocalPose(Joint, Local, State, Residual, Why, HasPrevious ? &Previous : nullptr))
			return Pending(TEXT("independent local joint sample unavailable"));
		E.Add(Solve::Follow::Difference({{*Id, W.Component}, W.Axis}, State, W.RestBegin, 1.));
		Previous = State;
		HasPrevious = true;
	}
	R->SetNumberField(TEXT("samples"), E.Num());
	R->SetBoolField(TEXT("moving_parent"), W.MovingParent);
	if (Scope.Begin != W.Measured.Begin)
		return Pending(TEXT("the local edit excludes response onset"));
	if (FMath::Abs(E[0]) < 1.e-8)
		return Pending(TEXT("initial error is too small to establish a response"));
	R->SetNumberField(TEXT("initial_error"), E[0]);
	R->SetNumberField(TEXT("final_error"), E.Last());
	if (W.Tracked || W.Contact)
		return Pending(TEXT("active goal or contact drives this measured response"));
	if (!W.Spec.PeakRatio)
	{
		int LastOutside = 0;
		for (int I = 1; I < E.Num(); ++I)
			if (FMath::Abs(E[I]) > .02 * FMath::Abs(E[0]))
				LastOutside = I;
		if (LastOutside + 1 >= E.Num())
			return Pending(TEXT("the observed window ends before sustained settling"));
		if (LastOutside + 2 >= E.Num())
			return Pending(TEXT("the last sample first enters the band; persistence is unresolved"));
		R->SetNumberField(TEXT("settle_s"), Times[LastOutside + 1].AsDouble() - Times[0].AsDouble());
		R->SetObjectField(TEXT("crossing_bracket"), Range(Times[LastOutside], Times[LastOutside + 1]));
		R->SetNumberField(TEXT("held_until_s"), Times.Last().AsDouble());
		return R;
	}
	int PriorPeak[2] = {INDEX_NONE, INDEX_NONE};
	for (int I = 1; I + 1 < E.Num(); ++I)
	{
		const double Sign = FMath::Sign(E[I]);
		if (E[I] == 0. || Sign * (E[I] - E[I - 1]) <= 0. || Sign * (E[I] - E[I + 1]) < 0.)
			continue;
		int &Prior = PriorPeak[Sign > 0. ? 1 : 0];
		if (Prior != INDEX_NONE)
		{
			R->SetNumberField(TEXT("period_s"), Times[I].AsDouble() - Times[Prior].AsDouble());
			R->SetNumberField(TEXT("peak_ratio"), FMath::Abs(E[I] / E[Prior]));
			R->SetNumberField(TEXT("first_peak_error"), E[Prior]);
			R->SetNumberField(TEXT("second_peak_error"), E[I]);
			R->SetObjectField(TEXT("peak_times"), Range(Times[Prior], Times[I]));
			return R;
		}
		Prior = I;
	}
	return Pending(TEXT("two same-direction peaks are not resolved in this window"));
}
void Deviation(FJsonObject &Row, const FSeries &S, const FValues &A, const FValues &B, const TCHAR *Name)
{
	double Max = -1.;
	int Witness = 0;
	for (int I = 0; I < A.Num(); ++I)
		if (A[I] && B[I])
		{
			FVector D;
			if (Difference(S.Channel, S.Axes, *A[I], *B[I], D) && D.Size() > Max)
			{
				Max = D.Size();
				Witness = I;
			}
		}
	if (Max >= 0.)
	{
		auto J = MakeShared<FJsonObject>();
		J->SetNumberField(TEXT("value"), Max);
		J->SetNumberField(TEXT("at_s"), S.Points[Witness].Time.AsDouble());
		Row.SetObjectField(Name, J);
	}
}
// Publish the retained native observations in the selected output range.
// A triangle intersection segment, a coplanar area and a negative signed
// gap are distinct measurements. None is the sum of a clip's soft costs.
void DescribeAvoidance(const FContribution& C,FObject& Motion)
{
	using namespace Collision;
	struct FPeak
	{
		const FGeometryReadback* First=nullptr;
		const FGeometryReadback* Peak=nullptr;
		FRational Last;
		double Value=0.;
		int Observations=0;
	};
	struct FPairPeaks { FPeak Values[4]; };
	TMap<TPair<FRegionRef,FRegionRef>,FPairPeaks> Pairs;
	const auto& Selected=C.Clip.MotionReadback->Selected;
	auto Earlier=[](const FGeometryReadback& A,const FGeometryReadback& B) {
		return A.At<B.At || (A.At==B.At && A.Left && !B.Left);
	};
	const FGeometryReadback* First=nullptr;
	for (const auto& Hit : C.Clip.CollisionPlayback)
	{
		if (!Hit.MaxSegmentCm && !Hit.MaxCoplanarCm2 && !Hit.MaxNegativeGapCm && !Hit.Contained) continue;
		if (!Selected.ContainsByPredicate([&](const auto& S){return S.Begin<=Hit.At && Hit.At<=S.End;})) continue;
		auto& Group=Pairs.FindOrAdd({Hit.Side[0],Hit.Side[1]});
		const double Values[]={Hit.MaxSegmentCm,Hit.MaxCoplanarCm2,Hit.MaxNegativeGapCm,Hit.Contained ? 1. : 0.};
		for (int J=0; J<4; ++J)
		{
			if (!(Values[J]>0.)) continue;
			auto& Peak=Group.Values[J];
			if (!Peak.First || Hit.At>Peak.Last) Peak.Last=Hit.At;
			if (!Peak.First || Earlier(Hit,*Peak.First)) Peak.First=&Hit;
			if (!Peak.Peak || Values[J]>Peak.Value || (Values[J]==Peak.Value && Earlier(Hit,*Peak.Peak)))
			{
				Peak.Peak=&Hit;
				Peak.Value=Values[J];
			}
			++Peak.Observations;
		}
		if (!First || Earlier(Hit,*First) ||
		    (Hit.At==First->At && Hit.Left==First->Left && Hit.Candidate>First->Candidate)) First=&Hit;
	}
	if (!First) return;
	auto Label=[](const FRegionRef& Region) {
		return Region->Id.Instance+TEXT(".")+Region->Id.Region.ToString()+TEXT(".")+Region->Id.Shape;
	};
	auto Side=[](bool Left) {return Left ? TEXT("incoming") : TEXT("outgoing");};
	TArray<FJson> Events;
	for (const auto& Pair : Pairs)
		for (int J=0; J<4; ++J)
		{
			const auto& Peak=Pair.Value.Values[J];
			if (!Peak.First) continue;
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("surface_a"),Label(Pair.Key.Key));
			Row->SetStringField(TEXT("surface_b"),Label(Pair.Key.Value));
			Row->SetNumberField(TEXT("first_observed_s"),Peak.First->At.AsDouble());
			Row->SetNumberField(TEXT("last_observed_s"),Peak.Last.AsDouble());
			Row->SetNumberField(TEXT("observations"),Peak.Observations);
			Row->SetNumberField(TEXT("peak_s"),Peak.Peak->At.AsDouble());
			Row->SetStringField(TEXT("peak_side"),Side(Peak.Peak->Left));
			if (J==3) Row->SetBoolField(TEXT("containment"),true);
			else Row->SetNumberField(J==0 ? TEXT("max_triangle_segment_cm") :
			                         J==1 ? TEXT("max_coplanar_area_cm2") : TEXT("max_negative_gap_cm"),Peak.Value);
			Events.Add(Json(Row));
		}
	Motion->SetArrayField(TEXT("ordinary_avoidance_residuals"),MoveTemp(Events));
	auto Finding=First->MaxSegmentCm>0. ? FString::Printf(TEXT("crossing segment %.9g cm"),First->MaxSegmentCm) :
	             First->MaxCoplanarCm2>0. ? FString::Printf(TEXT("coplanar area %.9g cm^2"),First->MaxCoplanarCm2) :
	             First->MaxNegativeGapCm>0. ? FString::Printf(TEXT("negative gap %.9g cm"),First->MaxNegativeGapCm) :
	             FString(TEXT("containment"));
	const TSharedPtr<FJsonObject>* Current=nullptr;
	const bool HasIssue=Motion->TryGetObjectField(TEXT("first_unconfirmed_soft_refinement"),Current);
	auto Note=HasIssue ? Current->ToSharedRef() : Range(C.Clip.Window.Begin,C.Clip.Window.End);
	const FString Prior=HasIssue ? Note->GetStringField(TEXT("diagnostic"))+TEXT(" ") : FString();
	Note->SetStringField(TEXT("diagnostic"),Prior+FString::Printf(
	    TEXT("Ordinary avoidance retained a measured %s at %.12g s (%s) between %s and %s."),
	    *Finding,First->At.AsDouble(),Side(First->Left),*Label(First->Side[0]),*Label(First->Side[1])));
	Motion->SetObjectField(TEXT("first_unconfirmed_soft_refinement"),Note);
}
FObject Analyze(FSession &Session, const FContribution &C, UAnimSequence *Product)
{
	const double Start = FPlatformTime::Seconds();
	auto &Pair = Session.Pair(C, Product);
	const auto &Context = *C.Clip.MotionReadback;
	auto R = MakeShared<FJsonObject>();
	R->SetStringField(TEXT("binding"), C.Clip.Alias);
	R->SetStringField(TEXT("source"), C.Source);
	R->SetStringField(TEXT("motion_solver"), C.Clip.Solver);
	R->SetNumberField(TEXT("solve_ms"), C.Clip.SolveMs);
	R->SetNumberField(TEXT("iterations"), C.Clip.Iterations);
	if (C.Clip.CurveReach) R->SetObjectField(TEXT("formula_reach_before_compression"), C.Clip.CurveReach);
	if (!C.Clip.TransformPassages.IsEmpty()) R->SetArrayField(TEXT("transform_passages"), C.Clip.TransformPassages);
	R->SetBoolField(TEXT("auto_avoidance"), C.Clip.AutoAvoidance);
	if (!C.Clip.HandObservations.IsEmpty())
	{
		TArray<FJson> Reports;
		for (const auto& Hand : C.Clip.HandObservations)
		{
			auto Report=MakeShared<FJsonObject>();
			Report->SetStringField(TEXT("hand"),Hand.Hand.ToString());
			Report->SetNumberField(TEXT("lod"),Hand.Lod);
			Report->SetNumberField(TEXT("single_cm"),Hand.SingleCm);
			Report->SetNumberField(TEXT("each_cm"),Hand.EachCm);
			Report->SetNumberField(TEXT("threshold_count"),Hand.ThresholdCount);
			Report->SetNumberField(TEXT("measured_sides"),Hand.Measured);
			Report->SetNumberField(TEXT("unmeasured_sides"),Hand.Missing);
			Report->SetNumberField(TEXT("threshold_sides"),Hand.Exceeded);
			Report->SetNumberField(TEXT("max_segment_count"),Hand.PeakCount);
			Report->SetNumberField(TEXT("longest_cm"),Hand.LongestCm);
			if (Hand.LongestCm>0.) Report->SetNumberField(TEXT("longest_s"),Hand.PeakTime.AsDouble());
			Reports.Add(Json(Report));
		}
		R->SetArrayField(TEXT("hand_avoidance_observations"),MoveTemp(Reports));
	}
	R->SetStringField(TEXT("coverage"),
	                  Context.Full ? TEXT("full binding window") : TEXT("edited intervals and shared neighbors"));
	R->SetStringField(TEXT("native"), Product ? TEXT("reopened compressed AnimSequence")
	                                          : TEXT("independent package replacement unconfirmed"));
	R->SetNumberField(TEXT("rate_numerator"), C.Clip.Rate.Numerator);
	R->SetNumberField(TEXT("rate_denominator"), C.Clip.Rate.Denominator);
	R->SetNumberField(TEXT("start_frame"), C.Plan.Start);
	R->SetObjectField(TEXT("inter_sample_rates"), Solve::Window::DescribeRates(C.Clip.Windows, Context.Selected));
	if (!C.Clip.Windows.IsEmpty())
	{
		int Sides = 0;
		for (const auto& Window : C.Clip.Windows) Sides += Window.Witnesses.Num();
		auto Coverage = Range(C.Clip.Window.Begin,C.Clip.Window.End);
		Coverage->SetNumberField(TEXT("measured_sides"),Sides);
		Coverage->SetStringField(TEXT("between_witnesses"),TEXT("Nonlinear constraints and native interpolation between measured witnesses have no general continuous certificate."));
		R->SetObjectField(TEXT("hard_interval_coverage"),Coverage);
	}
	if (C.Clip.FirstUnavailableFollowCost)
		R->SetNumberField(TEXT("first_unmeasured_follow_cost_s"), C.Clip.FirstUnavailableFollowCost->AsDouble());
	if (const auto *W = C.Clip.Windows.FindByPredicate([&](const auto &Window) {
		    return !Window.SoftIssue.IsEmpty() && Context.Selected.ContainsByPredicate([&](const auto &Selected) {
			    return Window.Begin < Selected.End && Selected.Begin < Window.End;
		    });
	    }))
	{
		auto Note = Range(W->Begin, W->End);
		Note->SetStringField(TEXT("diagnostic"), W->SoftIssue);
		R->SetObjectField(TEXT("first_unconfirmed_soft_refinement"), Note);
	}
	DescribeAvoidance(C,R);
	Diagnostics::FPublication Analysis(C.Clip,C.Plan.Grid.StepInterpolation);
	TOptional<Diagnostics::FMarkerReadback> MarkerReadback;
	if (!Context.Markers.Groups.IsEmpty()) MarkerReadback.Emplace(Context,Product && Product->IsCompressedDataValid());
	TArray<FJson> Rows, Ranges, Responses, Handoffs, SoftContacts;
	struct FSideRate
	{
		const FSeries *Series;
		bool Left;
		FVector Rate;
	};
	TMap<FRational, TArray<FSideRate>> Endpoints;
	for (const auto &W : Context.Selected)
		Ranges.Add(Json(Range(W.Begin, W.End)));
	R->SetArrayField(TEXT("ranges"), MoveTemp(Ranges));
	if (!Context.Additional.IsEmpty())
	{
		TArray<FJson> Extra;
		for (const auto &W : Context.Additional)
			Extra.Add(Json(Range(W.Begin, W.End)));
		R->SetArrayField(TEXT("propagated_changes"), MoveTemp(Extra));
	}
	TArray<FJson> Outside;
	const auto &Changed = C.Plan.ChangedOutsideMeasurement;
	for (int I = 0; I < Changed.Num(); ++I)
		if (Changed[I])
		{
			const int Lo = I;
			while (I + 1 < Changed.Num() && Changed[I + 1])
				++I;
			auto Hit = MakeShared<FJsonObject>();
			Hit->SetNumberField(TEXT("first_frame"), C.Plan.Start + Lo);
			Hit->SetNumberField(TEXT("last_frame"), C.Plan.Start + I);
			Outside.Add(Json(Hit));
		}
	if (!Outside.IsEmpty())
		R->SetArrayField(TEXT("changed_frames_outside_motion_coverage"), MoveTemp(Outside));
	double PoseMs = 0., MetricMs = 0.;
	Diagnostics::FPatchReadback Patches;
	for (const auto &S : Context.Series)
	{
		if (S.Points.IsEmpty())
			continue;
		double Now = FPlatformTime::Seconds();
		FValues Plan, Candidate, Saved;
		const TCHAR* Reason=nullptr;
		Diagnostics::FContactReadback Contact;
		const bool Rotation = Contact.NeedsRotation(S);
		for (const auto &P : S.Points)
		{
			Plan.Add(P.PlanKnown ? TOptional<FVector4d>(P.Plan) : TOptional<FVector4d>());
			Candidate.Add(Session.Observe(S, P.Time, Pair, false, Rotation ? &Contact.CandidateRotation.AddDefaulted_GetRef() : nullptr));
			const TCHAR* Missing=nullptr;
			TOptional<double> Depth;
			Diagnostics::FPatchSample Patch;
			const bool Paired=S.SoftContact && S.SoftContact->Material &&
				S.SoftContact->Mode==Solve::Hard::EContactMode::Touch;
			Saved.Add(Session.Observe(S,P.Time,Pair,true,Rotation ? &Contact.NativeRotation.AddDefaulted_GetRef() : nullptr,
			                          &Missing,S.MarkerSlot!=INDEX_NONE ? &Depth : nullptr,Paired ? &Patch : nullptr, &Contact));
			if (Paired) Patches.Observe(S,Saved.Num()-1,Saved.Last() ? &Patch : nullptr);
			if (Missing) Reason=Missing;
			if (MarkerReadback && S.MarkerSlot!=INDEX_NONE)
				MarkerReadback->Observe(S,Saved.Num()-1,Saved.Last(),Depth,Missing);
		}
		if (!S.Contact && S.Points.Num() >= 2)
			for (bool Left : {false, true})
			{
				const int J = Left ? S.Points.Num() - 2 : 0;
				const double H = S.Points[J + 1].Time.AsDouble() - S.Points[J].Time.AsDouble();
				FVector D;
				if (H > 0. && Saved[J] && Saved[J + 1] && Difference(S.Channel, S.Axes, *Saved[J], *Saved[J + 1], D))
					Endpoints.FindOrAdd(S.Points[J + int(Left)].Time).Add({&S, Left, D / H});
			}
		PoseMs += (FPlatformTime::Seconds() - Now) * 1000.;
		Now = FPlatformTime::Seconds();
		if (S.SoftContact)
		{
			Analysis.ObserveContact(S,Saved);
			auto Measured = Contact.Describe(S, Candidate, Saved);
			if (Reason) Measured->SetStringField(TEXT("unobserved_reason"), Reason);
			SoftContacts.Add(Json(Measured));
			if (Contact.SoftOnly(S))
			{
				MetricMs += (FPlatformTime::Seconds() - Now) * 1000.;
				continue;
			}
		}
		auto Row = Range(S.Points[0].Time, S.Points.Last().Time);
		if (S.Contact) Row->SetStringField(TEXT("constraint"), TEXT("contact_lock"));
		Row->SetStringField(TEXT("source"), S.AuthoredSource());
		Row->SetStringField(TEXT("reference"), S.RefLabel);
		Row->SetStringField(TEXT("bone"), S.Bone.ToString());
		Row->SetNumberField(TEXT("axis_mask"), S.Axes);
		Row->SetStringField(TEXT("distance_unit"), S.Channel == EChannel::Position ? Input::Relation::Unit(S.Goal.Mode)
		                                           : S.Channel == EChannel::Orientation ? TEXT("deg")
		                                                                                : TEXT("log multiplier"));
		const bool Band=Input::Relation::Band(S.Goal);
		if (S.Goal.Mode!=Input::EGoalMode::Exact)
		{
			Row->SetStringField(TEXT("mode"),Input::Relation::Name(S.Goal.Mode));
			Row->SetNumberField(TEXT("confidence"),S.Goal.Confidence);
			int32 Valid=0;
			for (const auto& V : Saved) Valid+=V.IsSet();
			Row->SetNumberField(TEXT("measured_samples"),Valid);
			if (Valid!=Saved.Num())
			{
				Row->SetNumberField(TEXT("missing_samples"),Saved.Num()-Valid);
				Row->SetStringField(TEXT("unavailable"),Reason ? Reason : TEXT("pose_or_reference"));
			}
		}
		if (S.PeakKnown && !Band && !Input::Relation::Unitless(S.Goal.Mode))
			Row->SetNumberField(S.RigidSource.IsEmpty() ? TEXT("plan_peak_speed") : TEXT("sampled_plan_peak_speed"), S.PlanPeak);
		if (!Band) Row->SetObjectField(TEXT("plan_grid_chords"),Measure(S,Plan));
		Row->SetObjectField(TEXT("candidate"), Measure(S, Candidate));
		Row->SetObjectField(TEXT("native"), Measure(S, Saved));
		if (Band)
		{
			if (S.Goal.bHasMin) Row->SetNumberField(TEXT("min_cm"),S.Goal.Min);
			if (S.Goal.bHasMax) Row->SetNumberField(TEXT("max_cm"),S.Goal.Max);
			auto Check=[&](const FValues& Values,const TCHAR* Name) {
				FValues Nearest=Values;
				for (auto& V : Nearest) if (V) V->X=Input::Relation::Clamp(S.Goal,V->X);
				Deviation(*Row,S,Nearest,Values,Name);
			};
			Check(Candidate,TEXT("candidate_outside_range"));
			Check(Saved,TEXT("native_outside_range"));
		}
		else
		{
			Deviation(*Row,S,Plan,Candidate,TEXT("plan_to_candidate"));
			if (S.Goal.Mode!=Input::EGoalMode::Exact || !S.RigidSource.IsEmpty())
				Deviation(*Row,S,Plan,Saved,TEXT("plan_to_native"));
		}
		Deviation(*Row, S, Candidate, Saved, TEXT("candidate_to_native"));
		Analysis.Observe(S, Plan, Candidate, Saved);
		Rows.Add(Json(Row));
		MetricMs += (FPlatformTime::Seconds() - Now) * 1000.;
	}
	if (!SoftContacts.IsEmpty())
	{
		R->SetStringField(TEXT("soft_contact_basis"),
		                  TEXT("Target-relative points, including fixed material correspondences for patches. Distances use cm. Speeds are sampled interval averages. A normal deficit is a point measurement, not a volume test."));
		R->SetArrayField(TEXT("soft_contact_readback"), MoveTemp(SoftContacts));
		Patches.Publish(*R,C.Plan.Grid.Window.Begin,C.Clip.Rate);
		Diagnostics::PublishMeshReviews(Context,Pair.Saved,C.Clip.Mesh.Get(),*R);
	}
	Analysis.Publish(*R);
	if (MarkerReadback) MarkerReadback->Publish(*R);
	for (const auto &Time : Endpoints)
		for (const auto &L : Time.Value)
			if (L.Left)
				for (const auto &H : Time.Value)
					if (!H.Left && H.Series != L.Series && L.Series->Bone == H.Series->Bone &&
					    L.Series->Channel == H.Series->Channel && L.Series->Goal.Mode==H.Series->Goal.Mode &&
					    L.Series->Anchor.Equals(H.Series->Anchor) &&
					    (L.Series->Axes & H.Series->Axes))
					{
						auto J = MakeShared<FJsonObject>();
						J->SetNumberField(TEXT("at_s"), Time.Key.AsDouble());
						auto Side = [&](const TCHAR *Name, const FSideRate &S) {
							auto V = MakeShared<FJsonObject>();
						V->SetStringField(TEXT("source"), S.Series->AuthoredSource());
							V->SetStringField(TEXT("reference"), S.Series->RefLabel);
							TArray<FJson> X;
							for (int I = 0; I < 3; ++I)
								X.Add(MakeShared<FJsonValueNumber>(S.Rate[I]));
							V->SetArrayField(TEXT("rate"), MoveTemp(X));
							J->SetObjectField(Name, V);
						};
						Side(TEXT("left"), L);
						Side(TEXT("right"), H);
						Handoffs.Add(Json(J));
					}
	if (!Handoffs.IsEmpty())
		R->SetArrayField(TEXT("handoffs"), MoveTemp(Handoffs));
	for (const auto &W : C.Clip.ResponseWindows)
		for (auto Part : Context.Selected)
		{
			Part = {FMath::Max(Part.Begin, W.Measured.Begin), FMath::Min(Part.End, W.Measured.End)};
			if (Part.Begin < Part.End)
			{
				const double StartResponse = FPlatformTime::Seconds(), BeforePose = PoseMs;
				Responses.Add(Json(Response(W, Pair, Part, PoseMs)));
				MetricMs += (FPlatformTime::Seconds() - StartResponse) * 1000. - (PoseMs - BeforePose);
			}
		}
	if (Context.LoopDelta)
	{
		const auto Window = C.Clip.Window;
		FRational Step, Second, Penultimate;
		const bool Edges =
		    C.Plan.Grid.Intervals >= 2 && FRational{1, 1}.Scale(C.Clip.Rate.Denominator, C.Clip.Rate.Numerator, Step) &&
		    Window.Begin.Add(Step, Second) && Window.End.Add({-Step.Numerator, Step.Denominator}, Penultimate);
		const FRational Times[] = {Window.Begin, Second, Penultimate, Window.End};
		auto L = Range(Window.Begin, Window.End);
		if (Edges && Pair.Saved.Movie && Pair.Saved.Movie->GetSkeleton())
		{
			const FName Root = Pair.Saved.Movie->GetSkeleton()->GetReferenceSkeleton().GetBoneName(0);

			FTransform Poses[4];
			double T[4];
			bool Covered = true;
			for (int I = 0; I < 4; ++I)
			{
				const auto At = Times[I];
				T[I] = At.AsDouble();
				const auto *F = Context.Frames.Find(At);
				if (!F || !Pair.Saved.Body(Root, At, Poses[I]))
				{
					Covered = false;
					break;
				}
				Poses[I] = Poses[I] * F->Component;
			}
			if (Covered)
				L = Loop(*Context.LoopDelta, Poses, T);
			else
				L->SetStringField(TEXT("unconfirmed"), TEXT("root or Sequence component missing at seam"));
		}
		else
			L->SetStringField(TEXT("unconfirmed"), TEXT("independent root velocity samples unavailable"));
		R->SetObjectField(TEXT("loop"), L);
	}
	if (!Responses.IsEmpty())
		R->SetArrayField(TEXT("response"), MoveTemp(Responses));
	if (!Rows.IsEmpty())
		R->SetArrayField(TEXT("segments"), MoveTemp(Rows));
	R->SetNumberField(TEXT("native_times"), Pair.Saved.Locals.Num());
	R->SetNumberField(TEXT("native_local_reads"), Pair.Saved.NativeReads);
	if (Pair.Saved.MeshBones)
	{
		R->SetStringField(TEXT("native_pose"), TEXT("target mesh GetAnimationPose"));
		R->SetNumberField(TEXT("native_mesh_evaluations"), Pair.Saved.MeshEvaluations);
	}
	R->SetNumberField(TEXT("candidate_local_reads"), Pair.Candidate.NativeReads);
	R->SetNumberField(TEXT("frozen_times"), Context.Frames.Num());
	R->SetNumberField(TEXT("prepare_ms"), Context.PrepareMs);
	R->SetNumberField(TEXT("native_merge_ms"), C.Plan.PrepareMs);
	R->SetBoolField(TEXT("reused_observed_merge"), C.Plan.ReusedObservedMerge);
	R->SetNumberField(TEXT("pose_ms"), PoseMs);
	R->SetNumberField(TEXT("metric_ms"), MetricMs);
	R->SetNumberField(TEXT("published_readback_ms"), (FPlatformTime::Seconds() - Start) * 1000.);
	return R;
}
bool CheckContacts(FSession& Session, FProduct& Product, AssetEdit::FIssue& Issue)
{
	auto* Native = Product.ContactProposal.Get();
	if (!Native) return true;
	Session.Checking = &Product;
	for (const auto& C : Product.Contributions)
	{
		if (C.Clip.PublicationContacts.IsEmpty() || !C.Clip.MotionReadback || !C.Clip.Mesh.IsValid()) continue;
		auto& Pair = Session.Pair(C, Native);
		TMultiMap<FRational,const Trajectory::FWindowMeasurement::FContactProof*> Accepted;
		for (const auto& Window : C.Clip.Windows)
			for (const auto& Witness : Window.Witnesses)
				for (const auto& Proof : Witness.Actual.CompressedContacts)
					Accepted.Add(Witness.At,&Proof);
		for (const auto& Check : C.Clip.PublicationContacts)
		{
			const auto& S = C.Clip.MotionReadback->Series[Check.Series];
			for (int32 K = 0; K < S.Points.Num(); ++K)
			{
				const auto& P = S.Points[K];
				const double Tol = Check.PointTolerances[K];
				if (Tol <= 0.) continue;
				Session.AwaitingReference = false;
				const TCHAR* Missing = nullptr;
				const auto Actual = Session.Observe(S, P.Time, Pair, true, nullptr, &Missing);
				if (Session.AwaitingReference) continue; // Revisited when the other proposal is ready.
				if (Actual && P.PlanKnown)
				{
					// Same physical quantity on actual target-mesh playback, same contact,
					// clock, reference-relative target, active components and certified tolerance.
					// A different representation or resolved reference is measured below.
					bool Certified=false;
					for (auto It=Accepted.CreateConstKeyIterator(P.Time); It; ++It)
					{
						const auto& Proof=*It.Value();
						if (Proof.Source==Check.Source && Proof.Axes==S.Axes &&
						    Proof.Orientation==(S.Channel==EChannel::Orientation) && Proof.Tolerance<=Tol &&
						    Proof.Target==P.Plan && Proof.Measured==*Actual)
						{ Certified=true; break; }
					}
					if (Certified) continue;
				}
				const bool Angular = S.Channel == EChannel::Orientation;
				const FVector Error = Actual && P.PlanKnown ?
					Solve::Hard::ContactError(Angular, S.Axes, P.Plan, *Actual) : FVector::ZeroVector;
				if (!P.PlanKnown || !Actual || Error.ContainsNaN())
				{
					Issue = {TEXT("animation_bone_output_contact_unmeasured"), FString::Printf(
					    TEXT("Required contact %s on the compressed target mesh remains unexamined at %.12g seconds (%s)."),
					    *S.Source, P.Time.AsDouble(), !P.PlanKnown ? TEXT("anchor unavailable") :
					    (Missing ? Missing : TEXT("pose unavailable"))), Check.Source};
					Issue.File = TEXT("animation.hjson");
					Issue.Root = C.Source;
					Issue.bPreparationIncomplete = true;
					Product.Issue = Issue;
					return false;
				}
				const double Distance = Error.Size();
				if (Distance > Tol)
				{
					UE_LOG(LogTemp, Display, TEXT("Published contact t=%.9f axes=%u error=%s profile=%s"),
						P.Time.AsDouble(), uint32(S.Axes), *Error.ToString(), *GetPathNameSafe(Native->BoneCompressionSettings.Get()));
					FString Field = Angular ? TEXT("orientation") : TEXT("position");
					Input::FRational Tick;
					const bool HasTick = P.Time.Scale(C.Clip.ContactTickRate.Numerator, C.Clip.ContactTickRate.Denominator, Tick);
					FString Time = HasTick ? FString::Printf(TEXT("tick %lld/%lld, "), Tick.Numerator, Tick.Denominator) : FString();
					Issue = {TEXT("animation_bone_output_contact_mismatch"), FString::Printf(
						TEXT("Native target-mesh contact %s.%s at %s%.12g seconds has distance %.9g %s; tolerance %.9g."),
						*S.Source, *Field, *Time, P.Time.AsDouble(), Distance, Angular ? TEXT("deg") : TEXT("cm"), Tol), Check.Source};
					Issue.Key.Add(MoveTemp(Field));
					Issue.File = TEXT("animation.hjson");
					Issue.Root = C.Source;
					Issue.bPreparationIncomplete = true;
					Product.Issue = Issue;
					return false;
				}
			}
		}
	}
	return true;
}
} // namespace
bool ValidatePublicationContacts(FSelectedBatch& Batch, const FString& ReadyPackage, AssetEdit::FIssue& Issue)
{
	FSession Session{Batch};
	for (auto& Item : Batch.Products)
	{
		const bool Awaited = Item.Value.PendingContactProducts.Remove(ReadyPackage) != 0;
		if ((Item.Key == ReadyPackage || Awaited) && !CheckContacts(Session, Item.Value, Issue)) return false;
	}
	return true;
}
TSharedPtr<FJsonObject> MotionReport(const FString &Package)
{
	auto *Batch = FSelectedBatch::Get();
	auto *Product = Batch ? Batch->Products.Find(Package) : nullptr;
	if (!Product)
		return nullptr;
	FSession Session{*Batch};
	TArray<FJson> Rows;
	for (const auto &C : Product->Contributions)
	{
		if (const auto& Review=C.Clip.PlayedRelations; Review && Review->Report)
		{
			auto Report=MakeShared<FJsonObject>();
			Report->SetStringField(TEXT("source"),C.Source);
			Report->SetStringField(TEXT("binding"),C.Clip.Alias);
			Report->SetObjectField(TEXT("relation_review"),Review->Report);
			Rows.Add(Json(Report));
		}
		if (const auto& Full=C.Clip.PhysicalReport)
		{
			const bool Unchanged=!Product->Changed && !Product->Published.IsValid();
			Full->SetNumberField(TEXT("native_write_ms"),Unchanged?0.:C.Plan.WriteMs);
			Full->SetNumberField(TEXT("merge_ms"),C.Plan.PrepareMs);
			Diagnostics::UpdatePhysicalReport(C.Source,C.Clip.Alias,*Full,
				Product->Published.IsValid()?TEXT("reopened"):Unchanged?TEXT("unchanged_keys"):TEXT("committed"));
			auto Report=MakeShared<FJsonObject>();
			Report->SetStringField(TEXT("source"),C.Source);
			Report->SetStringField(TEXT("binding"),C.Clip.Alias);
			Report->SetNumberField(TEXT("begin_s"),C.Clip.Window.Begin.AsDouble());
			Report->SetNumberField(TEXT("end_s"),C.Clip.Window.End.AsDouble());
			Report->SetObjectField(TEXT("physical"),Diagnostics::PhysicalSummary(*Full));
			Rows.Add(Json(Report));
		}
		else if (C.Clip.MotionReadback) Rows.Add(Json(Analyze(Session,C,Product->Published.Get())));
	}
	if (Rows.IsEmpty())
		return nullptr;
	auto Out = MakeShared<FJsonObject>();
	Out->SetArrayField(TEXT("motion"), MoveTemp(Rows));
	return Out;
}
} // namespace UE::UAI::BoneAuthoring::Output
