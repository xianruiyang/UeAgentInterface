#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"

namespace UE::UAI::BoneAuthoring::Solve
{
void FMaterialPose::Capture(int32 Index,int32 Sample,TConstArrayView<FTransform> Bodies,const FTransform& Reference)
{
	Goal=Index;
	Point=FMath::Max(0,Sample);
	const FQuat Q=Reference.GetRotation().Inverse();
	InTarget.Reset(Bodies.Num());
	for (const FTransform& Body : Bodies)
		InTarget.Emplace(Q*Body.GetRotation(),Q.RotateVector(Body.GetTranslation()-Reference.GetTranslation()),Body.GetScale3D());
}
}

namespace UE::UAI::BoneAuthoring::Solve::Hard
{
FVector FMaterialPair::MaterialStep(const FMaterialPose& A,const FMaterialPose& B,FVector ScaleA,FVector ScaleB,FVector PA,FVector PB) const
{
	// Integrate relative velocity, not the velocity of the argmin.
	// A support switch on a stationary patch must produce zero slip.
	const auto Mean=(ScaleA.GetAbs()+ScaleB.GetAbs())*.5;
	const auto At=[&](const FMaterialPose& Pose,int Sample) {
		FVector P=FVector::ZeroVector;
		for (const auto& T : Footprint->From.Points[Sample].Terms)
			P+=T.Weight*Pose.InTarget[T.Slot].TransformPosition(T.Local);
		return P;
	};
	const auto Travel=[&](FVector U,FVector V) {
		if (ScaleA==ScaleB) return V-U;
		return (V*FTransform::GetSafeScaleReciprocal(ScaleB)-U*FTransform::GetSafeScaleReciprocal(ScaleA))
			*(Mean*ScaleA.GetSignVector());
	};
	if (!Footprint || A.Point==B.Point) return Travel(PA,PB);
	return .5*(Travel(PA,At(B,A.Point))+Travel(At(A,B.Point),PB));
}
bool FContact::ReadSet(Source::FSourceValidator& V, const DomainAdapters::Sequence::Animation::FNode& N,
                       const Source::FInputSelection& Sel, const Input::FTimeWindow& Owner, TArray<FContact>& Out)
{
	FContact Base;
	if (!Read(V, N, Sel, Owner, Base)) return false;
	if (!N.At(TEXT("mode")).Named({TEXT("patch")}))
	{
		Out.Add(MoveTemp(Base));
		return true;
	}
	const auto Pairs = N.At(TEXT("pairs"));
	if (!V.Map(Pairs, true)) return false;
	FMaterialPair Surface;
	Surface.FromFrame=Base.From;
	Surface.TargetFrame=Base.Reference.Anchor;
	if (auto D=N.At(TEXT("clearance_cm")); D.Value) Surface.ClearanceCm=D.Value->AsNumber();
	if (auto L = N.At(TEXT("from_lod")); L.Value) Surface.FromLOD = int32(L.Value->AsNumber());
	if (auto L = N.At(TEXT("target_lod")); L.Value)
	{
		if (Base.Reference.Kind != Input::EReferenceKind::SameTreeBone &&
		    Base.Reference.Kind != Input::EReferenceKind::ExternalBinding)
			return V.Fail(L, TEXT("Select a bone of this mesh or a rigid mesh binding to bind a target surface. Other references take calibrated anchors."));
		Surface.TargetLOD = int32(L.Value->AsNumber());
	}
	if (const auto Guard=N.At(TEXT("guard_cm")); Guard.Value)
	{
		if (Base.Reference.Kind!=Input::EReferenceKind::ExternalBinding)
			return V.Fail(Guard,TEXT("guard_cm needs a rigid mesh binding. For branch-to-branch contact use explicit pairs."));
		Surface.GuardCm=Guard.Value->AsNumber();
		Surface.GuardStrength=Base.Strength;
	}
	TArray<FString> Names;
	UaiJson::GetKeys(Pairs.Object()->Values, Names);
	Names.Sort();
	Surface.GuardStrength/=FMath::Sqrt(double(Names.Num()));
	auto WeightAt = [&](const FString& Name) {
		const auto W = Pairs.At(Name).At(TEXT("weight"));
		return W.Value ? W.Value->AsNumber() : 1.;
	};
	double Maximum = 0., Sum = 0., Explicit = 0.;
	for (const auto& Name : Names) Maximum = FMath::Max(Maximum, WeightAt(Name));
	FVector Centre = FVector::ZeroVector;
	double Moment = 0.;
	for (const auto& Name : Names)
	{
		const double W = WeightAt(Name) / Maximum;
		if (W <= 0.) continue;
		Sum += W;
		if (!Pairs.At(Name).At(TEXT("from_cm")).Value) continue;
		double XYZ[3];
		if (!V.Values(Pairs.At(Name).At(TEXT("from_cm")), 3, XYZ)) return false;
		const FVector X = Base.From.TransformPosition(FVector(XYZ[0],XYZ[1],XYZ[2]));
		Explicit += W;
		const FVector Delta = X-Centre;
		Centre += Delta*(W/Explicit);
		Moment += W*Delta.Dot(X-Centre);
	}
	Surface.RadiusCm = FMath::Sqrt(FMath::Max(0.,Explicit>0. ? Moment/Explicit : 0.));
	if (const auto Review=N.At(TEXT("review_mesh")); Review.Value) Surface.ReviewMesh=Review.Value->AsBool();
	for (const auto& Name : Names)
	{
		const auto Point = Pairs.At(Name);
		const auto A = Point.At(TEXT("from_surface_bone")), B = Point.At(TEXT("target_surface_bone"));
		if (B.Value && Base.Reference.Kind != Input::EReferenceKind::SameTreeBone)
			return V.Fail(B, TEXT("Select a skin region on this binding. A rigid external target has no surface bones."));
		Surface.FromSupport = A.Value ? FName(*A.Value->AsString()) : NAME_None;
		Surface.TargetSupport = B.Value ? FName(*B.Value->AsString()) : NAME_None;
		const auto Radius=Point.At(TEXT("support_cm"));
		Surface.SupportCm=Radius.Value ? Radius.Value->AsNumber() : 0.;
		Surface.HasNormal = Point.At(TEXT("direction")).Value.IsValid();
		auto C = Base;
		C.Source = Point.Key;
		C.Strength *= FMath::Sqrt((WeightAt(Name) / Maximum) / Sum);
		auto ReadXYZ = [&](const TCHAR* Key, FVector& Value) {
			double XYZ[3];
			if (!V.Values(Point.At(Key), 3, XYZ)) return false;
			Value = FVector(XYZ[0], XYZ[1], XYZ[2]);
			return true;
		};
		const auto Response = Point.At(TEXT("response"));
		Surface.Grasp = Response.Named({TEXT("grasp")});
		Surface.Whole = !Point.At(TEXT("from_cm")).Value;
		Surface.Closest = Surface.Grasp || Response.Named({TEXT("fit"),TEXT("outside")});
		Surface.HasNormal |= Surface.Closest;
		if (Surface.Closest && Base.Reference.Kind != Input::EReferenceKind::ExternalBinding)
			return V.Fail(Response, TEXT("Use a rigid mesh binding for grasp/fit/outside. Use paired local points for an articulated target."));
		FVector From = FVector::ZeroVector, Target = FVector::ZeroVector;
		if ((!Surface.Whole && !ReadXYZ(TEXT("from_cm"), From)) || (!Surface.Closest && !ReadXYZ(TEXT("target_cm"), Target))) return false;
		C.From = FTransform(From) * Base.From;
		C.Reference.Anchor = Surface.Closest ? FTransform::Identity : FTransform(Target) * Base.Reference.Anchor;
		Surface.FromLocal=C.From.GetTranslation();
		Surface.TargetLocal=C.Reference.Anchor.GetTranslation();
		if (Surface.Grasp || Response.Named({TEXT("slide"),TEXT("fit")})) C.Mode = EContactMode::Slide;
		// A moving extremum is not a material point. Its tangent jump at
		// a support change has no physical velocity. A coexisting fixed
		// correspondence in the same patch can still transmit grip.
		if (C.Mode == EContactMode::Slide && !Surface.Grasp && (Surface.Whole || Surface.SupportCm>0. || !N.At(TEXT("grip")).Value)) C.Grip = 0.;
		if (Response.Named({TEXT("avoid"),TEXT("outside")})) C.Mode = EContactMode::Avoid;
		if (auto G = Point.At(TEXT("gap")); G.Value) C.GapCm = G.Value->AsNumber();
		if (Point.At(TEXT("direction")).Value && !ReadXYZ(TEXT("direction"), C.Direction)) return false;
		C.Material = MakeShared<FMaterialPair>(Surface);
		Surface.GuardCm = -1.; // Expand once per group after loading the selected LOD.
		Out.Add(MoveTemp(C));
	}
	return true;
}

int32 IMaterialSurface::MinimumSigned(TConstArrayView<FVector> Points, FVector Scale) const
{
	double Minimum=TNumericLimits<double>::Max();
	int32 Winner=0;
	for (int32 J=0; J<Points.Num(); ++J)
	{
		const auto Hit=Nearest(Points[J],Scale);
		if (Hit.Face!=INDEX_NONE && Hit.SignedCm<Minimum) { Minimum=Hit.SignedCm; Winner=J; }
	}
	return Winner;
}

// The support point may change as the pieces rotate. Freeze only
// the reference neighbourhood. At a tie the first point is a deterministic
// subgradient of min(d_i); there is no temporal marker identity to transport.
void FMaterialPair::SelectSupport(TConstArrayView<FTransform> Bodies, const FTransform& Ref, TArray<FMaterialTerm>& Chosen,FVector* FromLocalOut,FVector* TargetLocalOut,FIntPoint* Choice) const
{
	Chosen = Terms;
	auto FindSupport = [&](const FSupportRegion& Region, double Sign) {
		double Min = TNumericLimits<double>::Max();
		int Winner = 0;
		TArray<FVector,TInlineAllocator<64>> Samples;
		if (Surface) Samples.Reserve(Region.Points.Num());
		for (int J = 0; J < Region.Points.Num(); ++J)
		{
			FVector World = FVector::ZeroVector;
			for (const auto& T : Region.Points[J].Terms)
				World += T.Weight*Bodies[T.Slot].TransformPosition(T.Local);
			const FVector P = Ref.GetRotation().UnrotateVector(World - Ref.GetTranslation());
			if (Surface) { Samples.Add(P); continue; }
			const double Value = Sign * Footprint->Normal.Dot(P);
			if (Value < Min) { Min = Value; Winner = J; }
		}
		return Surface ? Surface->MinimumSigned(Samples,Ref.GetScale3D()) : Winner;
	};
	auto Support = [&](const FSupportRegion& Region, double Sign) {
		if (Region.Points.IsEmpty()) return;
		int32* Slot=Choice ? (Sign>0. ? &Choice->X : &Choice->Y) : nullptr;
		const int32 Winner=Slot && Region.Points.IsValidIndex(*Slot) ? *Slot : FindSupport(Region,Sign);
		if (Slot) *Slot=Winner;
		if (auto* Out=Sign>0. ? FromLocalOut : TargetLocalOut) *Out=Region.Points[Winner].BindLocal;
		if (!Winner) return;
		for (int K = Region.First; K < Region.Past; ++K) Chosen[K].Coefficient = 0.;
		for (const auto& T : Region.Points[Winner].Terms)
		{
			Chosen[T.Slot].Local = T.Local;
			Chosen[T.Slot].Coefficient = Sign*T.Weight;
		}
	};
	Support(Footprint->From,1.);
	Support(Footprint->Target,-1.);
}

// Keep graph incidence conservative. Only the winning affine combination
// contributes to this iteration. Reuse the existing position evaluator
// for its analytic and measured derivatives in a moving reference.
bool FPlan::EvaluateFootprints(FGoalPose& Pose, bool D, FGoalEvaluation& Out, TArray<double>& Weights, AssetEdit::FIssue& I,
                               FContactProbe Probe) const
{
	for (int J=0; J<Graph.ActiveRuleGroups.Num(); ++J) Pose.Rules.SetGroup(J, Graph.ActiveRuleGroups[J]);
	if (!Pose.Rules.EvaluateKnown(I)) return false;
	TArray<FGoalQuery> Queries;
	TArray<FMaterialPose> Transport;
	Queries.Reserve(Samples.Num());
	Weights.Reserve(Samples.Num());
	for (int J=0; J<Samples.Num(); ++J)
	{
		Queries.Add({&Graph.Goals[J], &Graph.Layout[J], &Samples[J], J});
		Weights.Add(ContactRows[J].Coefficient);
	}
	int Count=0;
	for (const auto& Pair : Footprints) Count+=Pair.Value->Terms.Num();
	TArray<FGoal> Active;
	Active.Reserve(Count);
	TArray<FTransform,TInlineAllocator<16>> Bodies;
	TArray<FMaterialTerm> Chosen;
	for (int32 Index=0; Index<Footprints.Num(); ++Index)
	{
		const auto& Pair=Footprints[Index];
		const int Start=Pair.Key;
		// A seed with inactive contacts receives an empty guide view for
		// its first read, so the unconstrained approach offsets are known.
		// Thereafter skip all inactive footprints, including curved fits.
		const auto& Meta=ContactRows[Start];
		if (Meta.Soft && Probe.Guides.IsValidIndex(Meta.Contact) && Probe.Guides[Meta.Contact].Strength==0.)
		{
			for (int J=Start; J<Start+Pair.Value->Terms.Num(); ++J)
			{
				Weights[J]=0.;
				Queries[J].bValidateOnly=true;
			}
			continue;
		}
		const auto& First=Graph.Goals[Start];
		FTransform Ref=Samples[Start].FrozenReferenceWorld;
		if (First.ReferenceBone != INDEX_NONE)
		{
			FTransform Body;
			if (!Pose.Rules.ReadComponentTransform(First.ReferenceBone,Body,I)) return false;
			Ref=First.ReferenceAnchor*(Body*ComponentWorld);
		}
		Bodies.Reset();
		for (int K=0; K<Pair.Value->Terms.Num(); ++K)
		{
			FTransform Body;
			if (!Pose.Rules.ReadComponentTransform(Graph.Goals[Start+K].Bone,Body,I)) return false;
			Bodies.Add(Body*ComponentWorld);
		}
		FIntPoint LocalChoice(INDEX_NONE,INDEX_NONE);
		auto& Choice=Probe.Choices.IsValidIndex(Index) ? Probe.Choices[Index] : LocalChoice;
		Pair.Value->SelectSupport(Bodies,Ref,Chosen,nullptr,nullptr,&Choice);
		if (Pair.Value->Grasp) Transport.AddDefaulted_GetRef().Capture(Start,Choice.X,Bodies,Ref);
		for (int K=0; K<Chosen.Num(); ++K)
		{
			const int J=Start+K;
			Weights[J]=Chosen[K].Coefficient;
			if (Weights[J]==0.) { Queries[J].bValidateOnly=true; continue; }
			auto& Goal=Active.Add_GetRef(Graph.Goals[J]);
			Goal.Anchor.SetTranslation(Chosen[K].Local);
			Queries[J].Target=&Goal;
		}
	}
	if (!EvaluateQueries(Graph,Pose,ComponentWorld,Queries,D,Out,I,true)) return false;
	Out.Transport=MoveTemp(Transport);
	return true;
}

// Evaluate the material point, not a collection of springs from every
// influencing joint. Keep the original slot indices for hard constraints.
// The normalization length of each contribution belongs to its own group.
void FPlan::AssembleMaterialPoints(FGoalEvaluation& Values,TConstArrayView<double> Weights) const
{
	for (int32 I = 0; I < Values.Rows.Num(); ++I)
	{
		auto& First = Values.Rows[I];
		const int32 Count = ContactRows[First.Goal].PointTerms;
		if (Count <= 1) continue;
		const double Length = Graph.Groups[First.Group].LengthCm;
		FVector4d Point(0.,0.,0.,0.);
		TArray<FJacobianEntry> Columns;
		TMap<int32, int32> Slots;
		for (int32 K = 0; K < Count; ++K)
		{
			const auto& Row = Values.Rows[I+K];
			const double Weight = Weights.IsEmpty() ? ContactRows[Row.Goal].Coefficient : Weights[Row.Goal];
			if (Weight==0.) continue;
			Point += Row.Actual * Weight;
			const double Scale = Weight * Graph.Groups[Row.Group].LengthCm / Length;
			for (const auto& In : Row.Columns)
			{
				const int32* Old = Slots.Find(In.Variable);
				if (!Old)
				{
					Slots.Add(In.Variable, Columns.Num());
					auto& D = Columns.Add_GetRef(In);
					D.Motion *= Scale;
					D.Residual *= Scale;
				}
				else
				{
					auto& D = Columns[*Old];
					D.Motion += Scale * In.Motion;
					D.Residual += Scale * In.Residual;
				}
			}
		}
		First.Actual = Point;
		First.RelativePoint = FVector(Point);
		First.DisplayError = First.RelativePoint;
		First.Error = First.DisplayError / Length;
		First.Columns = MoveTemp(Columns);
		I += Count - 1;
	}
}
} // namespace UE::UAI::BoneAuthoring::Solve::Hard
