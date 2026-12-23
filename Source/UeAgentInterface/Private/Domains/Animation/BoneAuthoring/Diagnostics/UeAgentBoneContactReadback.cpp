#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneContactReadback.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
using Solve::Hard::EContactMode;
using Readback::FSeries;
using Readback::FValues;
using Input::FRational;

TOptional<double> FContactReadback::GapError(const Solve::Hard::FContact& C,const FVector4d& Point)
{
	if (C.Keep && !C.AcceptedEntryOffset) return {};
	if (C.Material && C.Material->Surface)
	{
		const double Gap=Point.W-C.Gap();
		return C.Mode==EContactMode::Avoid ? FMath::Max(0.,-Gap) : FMath::Abs(Gap);
	}
	const FVector Position(Point);
	const FVector Separation=Position-C.AcceptedEntryOffset.Get(C.Offset).GetTranslation();
	const FVector Normal=C.Normal();
	const double Margin=C.TargetRadiusCm>0. ? Separation.Size()-C.TargetRadiusCm-C.Gap() :
	    Separation.Dot(Normal)-C.Gap()-(C.Mode==EContactMode::Roll ? C.RadiusCm : 0.);
	if (C.Mode==EContactMode::Touch) return (Separation-Normal*C.Gap()).Size();
	if (C.Mode==EContactMode::Avoid) return FMath::Max(0.,-Margin);
	if (C.Mode==EContactMode::Slide || C.Mode==EContactMode::Roll) return FMath::Abs(Margin);
	return {};
}

namespace
{
void PutVector(FJsonObject& Json,const TCHAR* Name,FVector V)
{
	TArray<TSharedPtr<FJsonValue>> Values;
	for (int I=0; I<3; ++I) Values.Add(MakeShared<FJsonValueNumber>(V[I]));
	Json.SetArrayField(Name, MoveTemp(Values));
}
struct FResidual
{
	int32 Count = 0;
	double Peak = -1., Squares = 0.;
	FRational Begin, End;

	void Add(double Value, FRational A, FRational B)
	{
		if (!FMath::IsFinite(Value)) return;
		Squares += Value * Value;
		++Count;
		if (Value <= Peak) return;
		Peak = Value;
		Begin = A;
		End = B;
	}

	void Write(FJsonObject& Row, const TCHAR* Label) const
	{
		if (!Count) return;
		auto Metric = MakeShared<FJsonObject>();
		Metric->SetNumberField(TEXT("samples"), Count);
		Metric->SetNumberField(TEXT("rms"), FMath::Sqrt(Squares / Count));
		Metric->SetNumberField(TEXT("peak"), Peak);
		Metric->SetNumberField(TEXT("at_s"), Begin.AsDouble());
		if (End != Begin) Metric->SetNumberField(TEXT("to_s"), End.AsDouble());
		Row.SetObjectField(Label, Metric);
	}
};

TSharedRef<FJsonObject> ContactMetrics(const FSeries& S, const FValues& Points, const FValues& Rotations)
{
	const auto& C = *S.SoftContact;
	const bool OffsetKnown = !C.Keep || C.AcceptedEntryOffset.IsSet();
	const FVector Normal = C.Normal();
	const bool Roll = C.Mode == EContactMode::Roll;
	const bool Slide = C.Mode == EContactMode::Slide || Roll;
	const bool Closest = C.Material && C.Material->Surface;
	const bool ChangingPoint = C.Material && C.Material->Footprint;
	const bool Release = C.Mode == EContactMode::Release;
	const double Radius = Roll ? C.RadiusCm : 0.;
	FResidual Gap, Tangent, Angular, Departure, TouchRate;
	double Travel = 0.;
	FResidual TangentDrift, OutwardGap, Overlap;
	TOptional<FVector> First;
	double TangentPath = 0.;
	FResidual HeldError, HeldDrift, HeldRate, HeldGap, HeldDeficit, HeldInward, HeldOutward;
	FResidual HeldDistance,HeldOffset;
	TOptional<FVector> HeldStart;
	int32 HeldCount = 0, ExpectedHeld = 0;
	auto Engaged = [&](FRational Time) {
		const double T=Time.AsDouble();
		return C.Material && C.Strength>0. && T>=C.Window.Begin.AsDouble()+C.FadeInSeconds &&
		       T<=C.Window.End.AsDouble()-C.FadeOutSeconds;
	};
	auto Row = MakeShared<FJsonObject>();
	int32 Observations = 0;
	for (int32 I = 0; I < S.Points.Num(); ++I)
	{
		const bool Held = Engaged(S.Points[I].Time);
		ExpectedHeld += int32(Held);
		if (!Points[I]) continue;
		++Observations;
		const auto T = S.Points[I].Time;
		const FVector Position(*Points[I]);
		if (const auto Error=FContactReadback::GapError(C,*Points[I])) Gap.Add(*Error,T,T);
		if (C.Material)
		{
			if (!First) First = Position;
			const FVector Drift = Position - *First;
			TangentDrift.Add((Drift - Normal * Drift.Dot(Normal)).Size(), T, T);
			const double SignedGap = (Closest ? Points[I]->W : Normal.Dot(Position)) - C.Gap();
			if (Held)
			{
				if (!HeldStart) HeldStart = Position;
				++HeldCount;
				if (const auto Error=FContactReadback::GapError(C,*Points[I])) HeldError.Add(*Error,T,T);
				// A correct normal gap can still pair two laterally displaced
				// sites. Measure the selected points, not a claim about a whole mesh.
				HeldDistance.Add(Closest ? FMath::Abs(Points[I]->W) : Position.Size(),T,T);
				if (C.Material->HasNormal)
				{
					if (!Closest) HeldOffset.Add((Position-Normal*Normal.Dot(Position)).Size(),T,T);
					HeldGap.Add(FMath::Max(0.,SignedGap),T,T);
					HeldDeficit.Add(FMath::Max(0.,-SignedGap),T,T);
				// A deficient authored clearance is not a negative surface
				// distance. Keep both numbers, including positive gaps.
				const double Distance=SignedGap+C.Gap();
				HeldInward.Add(FMath::Max(0.,-Distance),T,T);
				HeldOutward.Add(FMath::Max(0.,Distance),T,T);
				}
				const FVector Delta=Position-*HeldStart;
				HeldDrift.Add(C.Material->HasNormal && !Closest ? (Delta-Normal*Normal.Dot(Delta)).Size() : Delta.Size(),T,T);
			}
			OutwardGap.Add(FMath::Max(0., SignedGap), T, T);
			Overlap.Add(FMath::Max(0., -SignedGap), T, T);
		}
		if (!I || !Points[I - 1]) continue;
		const auto A = S.Points[I - 1].Time;
		const double Dt = T.AsDouble() - A.AsDouble();
		if (!(Dt > 0.)) continue;
		if (ChangingPoint || C.Mode == EContactMode::Avoid || (Release && A != C.Window.Begin)) continue;
		const FVector Linear = (Position - FVector(*Points[I - 1])) / Dt;
		if (Held && Engaged(A)) HeldRate.Add(Linear.Size(), A, T);
		if (C.Material) TangentPath += (Linear - Normal * Linear.Dot(Normal)).Size() * Dt;
		if (C.Mode == EContactMode::Touch) TouchRate.Add(Linear.Size(), A, T);
		if (Release && A == C.Window.Begin)
		{
			const FVector V = C.HasReleaseVelocity ? Linear - C.ReleaseVelocity : Linear;
			Departure.Add(V.Size(), A, T);
		}
		FVector Omega = FVector::ZeroVector;
		const bool RotationKnown = Rotations.IsValidIndex(I) && Rotations[I - 1] && Rotations[I] &&
		    Readback::Difference(Readback::EChannel::Orientation, 7, *Rotations[I - 1], *Rotations[I], Omega);
		if (RotationKnown)
		{
			Omega /= Dt;
			if (C.HasAngularVelocity) Angular.Add((Omega - C.AngularVelocity).Size(), A, T);
		}
		if (Closest || !Slide || (Radius > 0. && !RotationKnown)) continue;
		if (C.TargetRadiusCm > 0.)
		{
			if (!OffsetKnown) continue;
			const FVector Centre = C.AcceptedEntryOffset.Get(C.Offset).GetTranslation();
			const FVector A0 = FVector(*Points[I - 1]) - Centre, A1 = Position - Centre;
			if (A0.IsNearlyZero() || A1.IsNearlyZero()) continue;
			const FVector N0 = C.TargetNormal(A0), N1 = C.TargetNormal(A1);
			const FVector Step = C.TargetRadiusCm * (N1 - N0);
			const FVector Desired = .5 * (C.SurfaceVelocity(N0) + C.SurfaceVelocity(N1));
			Tangent.Add((Step / Dt - Desired).Size(), A, T);
			Travel += Step.Size();
			continue;
		}
		const FVector Surface = Linear + FVector::CrossProduct(Omega * (UE_DOUBLE_PI / 180.), -Normal * Radius);
		const FVector Relative = Surface - Normal * FVector::DotProduct(Surface, Normal);
		const FVector Slip = Relative - C.SlideVelocity();
		Travel += Relative.Size() * Dt;
		Tangent.Add(Slip.Size(), A, T);
	}
	Row->SetNumberField(TEXT("observed_points"), Observations);
	if (C.Material)
	{
		const auto& M = *C.Material;
		Row->SetStringField(TEXT("pair"), C.Source.Last());
		if (!M.FromSupport.IsNone()) Row->SetStringField(TEXT("from_surface_bone"), M.FromSupport.ToString());
		if (!M.TargetSupport.IsNone()) Row->SetStringField(TEXT("target_surface_bone"), M.TargetSupport.ToString());
		auto EngagedRow = MakeShared<FJsonObject>();
		EngagedRow->SetNumberField(TEXT("observed"), HeldCount);
		EngagedRow->SetNumberField(TEXT("scheduled"), ExpectedHeld);
		HeldError.Write(*EngagedRow, TEXT("residual_cm"));
		HeldDistance.Write(*EngagedRow, TEXT("selected_distance_cm"));
		HeldOffset.Write(*EngagedRow, TEXT("tangent_offset_cm"));
		HeldGap.Write(*EngagedRow, TEXT("separation_cm"));
		HeldDeficit.Write(*EngagedRow, TEXT("normal_deficit_cm"));
		HeldInward.Write(*EngagedRow, TEXT("inward_cm"));
		HeldOutward.Write(*EngagedRow, TEXT("outward_cm"));
		if (M.ClearanceCm>0.) Row->SetNumberField(TEXT("clearance_cm"),M.ClearanceCm);
		if (!ChangingPoint && C.Mode != EContactMode::Avoid)
		{
			HeldDrift.Write(*EngagedRow, M.HasNormal && !Closest ? TEXT("tangent_drift_cm") : TEXT("relative_drift_cm"));
			HeldRate.Write(*EngagedRow, TEXT("relative_speed_cm_s"));
		}
		Row->SetObjectField(TEXT("engaged"), EngagedRow);
		Row->SetStringField(TEXT("response"), M.Grasp ? TEXT("grasp") : Closest ? (Slide ? TEXT("fit") : TEXT("outside")) :
		    Slide ? TEXT("slide") : C.Mode == EContactMode::Avoid ? TEXT("avoid") : TEXT("stick"));
		if (M.Whole) Row->SetStringField(TEXT("region"),TEXT("skin_owner"));
		if (M.GeneratedGuard) Row->SetBoolField(TEXT("branch_guard"),true);
		if (M.Footprint)
		{
			if (!M.Whole) Row->SetNumberField(TEXT("support_cm"),M.SupportCm);
			Row->SetNumberField(TEXT("from_support_samples"),M.Footprint->From.Points.Num());
			if (M.Footprint->Target.Points.Num())
				Row->SetNumberField(TEXT("target_support_samples"),M.Footprint->Target.Points.Num());
		}
		auto WriteRegion=[&](const Solve::Hard::FMaterialRegion& Region,const TCHAR* Fraction,const TCHAR* Fallback) {
			if (Region.Fraction<0.) return;
			Row->SetNumberField(Fraction,Region.Fraction);
			if (Region.Secondary) Row->SetBoolField(Fallback,true);
		};
		WriteRegion(M.FromRegion,TEXT("from_skin_share"),TEXT("from_secondary_only"));
		WriteRegion(M.TargetRegion,TEXT("target_skin_share"),TEXT("target_secondary_only"));
		if (M.FromFace >= 0)
		{
			Row->SetNumberField(TEXT("from_face"), M.FromFace);
			Row->SetNumberField(TEXT("from_snap_cm"), M.FromSnapCm);
			PutVector(*Row,TEXT("bound_from_cm"),M.FromFrame.InverseTransformPosition(M.FromLocal));
		}
		if (M.TargetFace >= 0)
		{
			Row->SetNumberField(TEXT("target_face"), M.TargetFace);
			Row->SetNumberField(TEXT("target_snap_cm"), M.TargetSnapCm);
			PutVector(*Row,TEXT("bound_target_cm"),M.TargetFrame.InverseTransformPosition(M.TargetLocal));
		}
		if (M.HasNormal)
		{
			OutwardGap.Write(*Row, TEXT("separation_cm"));
			Overlap.Write(*Row, TEXT("normal_deficit_cm"));
			if (!ChangingPoint && !Closest)
			{
				TangentDrift.Write(*Row, TEXT("drift_cm"));
				if (Observations > 1) Row->SetNumberField(TEXT("tangent_path_cm"), TangentPath);
			}
		}
	}
	if (Observations != S.Points.Num()) Row->SetNumberField(TEXT("unobserved_points"), S.Points.Num() - Observations);
	if (!OffsetKnown && !Release) Row->SetStringField(TEXT("offset"), TEXT("accepted entry unobserved"));
	if (!Release)
		Gap.Write(*Row, C.Mode == EContactMode::Touch ? TEXT("point_error_cm") :
		                C.Mode == EContactMode::Avoid ? TEXT("clearance_deficit_cm") : TEXT("normal_gap_error_cm"));
	if (Slide && !Closest && !ChangingPoint)
	{
		Tangent.Write(*Row, TEXT("tangent_error_cm_s"));
		if (Tangent.Count) Row->SetNumberField(TEXT("tangent_travel_cm"), Travel);
		if (!Tangent.Count) Row->SetStringField(TEXT("tangent"), TEXT("no complete interval"));
	}
	if (C.Mode == EContactMode::Touch)
	{
		TouchRate.Write(*Row, TEXT("point_speed_cm_s"));
		if (!TouchRate.Count) Row->SetStringField(TEXT("point_speed"), TEXT("no complete interval"));
	}
	if (C.HasAngularVelocity && C.Mode != EContactMode::Avoid)
	{
		Angular.Write(*Row, TEXT("angular_error_deg_s"));
		if (!Angular.Count) Row->SetStringField(TEXT("angular"), TEXT("no complete interval"));
	}
	if (Release)
	{
		Departure.Write(*Row, C.HasReleaseVelocity ? TEXT("release_error_cm_s") : TEXT("free_departure_speed_cm_s"));
		if (!Departure.Count) Row->SetStringField(TEXT("release"), TEXT("first outgoing interval unobserved"));
	}
	return Row;
}
} // namespace

void FPatchReadback::Observe(const FSeries& S,int32 Index,const FPatchSample* Sample)
{
	const auto& C=*S.SoftContact;
	if (C.Source.Num()<3 || !(C.Strength>0.)) return;
	auto& Group=Groups.FindOrAdd(C.Source.Last(2));
	if (!Index) ++Group.Pairs;
	const auto T=S.Points[Index].Time;
	if (T.AsDouble()<C.Window.Begin.AsDouble()+C.FadeInSeconds ||
		T.AsDouble()>C.Window.End.AsDouble()-C.FadeOutSeconds) return;
	auto& Tick=Group.Ticks.FindOrAdd(T);
	++Tick.Expected;
	if (Sample) Tick.Points.Add(*Sample);
}

void FPatchReadback::Publish(FJsonObject& Result,FRational Origin,FFrameRate Rate) const
{
	if (Groups.IsEmpty()) return;
	auto Summary=MakeShared<FJsonObject>();
	for (const auto& Item : Groups)
	{
		const auto& Group=Item.Value;
		FResidual Worst,NormalError;
		int32 Flips=0;
		double MinAreaRatio=1.;
		// Bracket on the actual publication clock. Compare both trajectories
		// in the same world frame, including any moving reference. A curved
		// trajectory shared by both sides is not relative slippage.
		FResidual Keys,Interior,FromBend,TargetBend,Mismatch;
		FRational NegOrigin=Origin;
		NegOrigin.Numerator=-NegOrigin.Numerator;
		auto Complete=[&](const FTick& Tick) {
			return Tick.Expected==Group.Pairs && Tick.Points.Num()==Group.Pairs;
		};
		auto Index=[&](FRational T,FRational& Frame) {
			FRational Delta;
			return T.Add(NegOrigin,Delta) && Delta.Scale(Rate.Numerator,Rate.Denominator,Frame);
		};
		TMap<int64,const FTick*> Brackets;
		for (const auto& Entry : Group.Ticks)
		{
			FRational F;
			if (Complete(Entry.Value) && Index(Entry.Key,F) && !(F.Numerator%F.Denominator))
				Brackets.Add(F.Numerator/F.Denominator,&Entry.Value);
		}
		for (const auto& Entry : Group.Ticks)
		{
			const auto& Points=Entry.Value.Points;
			if (!Complete(Entry.Value)) continue;
			const auto T=Entry.Key;
			FVector MeanA=FVector::ZeroVector,MeanB=FVector::ZeroVector;
			double Error2=0.;
			for (const auto& P : Points)
			{
				Error2=FMath::Max(Error2,(P.From-P.Target).SizeSquared());
				MeanA+=P.From;
				MeanB+=P.Target;
			}
			const double Distance=FMath::Sqrt(Error2);
			Worst.Add(Distance,T,T);
			FRational F;
			if (Index(T,F))
			{
				const int64 Remainder=F.Numerator%F.Denominator;
				if (!Remainder) Keys.Add(Distance,T,T);
				else
				{
					Interior.Add(Distance,T,T);
					const int64 Lo=F.Numerator/F.Denominator-int64(Remainder<0);
					const auto* A0=Brackets.FindRef(Lo);
					const auto* B0=Brackets.FindRef(Lo+1);
					if (A0 && B0)
					{
						const double Alpha=double(Remainder)/F.Denominator+double(Remainder<0);
						double From2=0.,Target2=0.,Delta2=0.;
						for (int32 K=0; K<Points.Num(); ++K)
						{
							const auto& Start=A0->Points[K];
							const auto& End=B0->Points[K];
							const FVector X=Points[K].From-FMath::Lerp(Start.From,End.From,Alpha);
							const FVector Y=Points[K].Target-FMath::Lerp(Start.Target,End.Target,Alpha);
							From2=FMath::Max(From2,X.SizeSquared());
							Target2=FMath::Max(Target2,Y.SizeSquared());
							Delta2=FMath::Max(Delta2,(X-Y).SizeSquared());
						}
						FromBend.Add(FMath::Sqrt(From2),T,T);
						TargetBend.Add(FMath::Sqrt(Target2),T,T);
						Mismatch.Add(FMath::Sqrt(Delta2),T,T);
					}
				}
			}
			if (Points.Num()<3) continue;
			MeanA/=double(Points.Num());
			MeanB/=double(Points.Num());
			// Match the same two centred arms on both sides. Pick a long
			// target arm and maximise the area about it in a second pass.
			// No normal can be inferred from a point or a collapsed line.
			int32 I=0,J=0;
			double Span=0.,FromSpan=0.,Area=0.;
			for (int32 K=0; K<Points.Num(); ++K)
			{
				FromSpan=FMath::Max(FromSpan,(Points[K].From-MeanA).SizeSquared());
				const double L=(Points[K].Target-MeanB).SizeSquared();
				if (L>Span) { Span=L; I=K; }
			}
			const FVector U=Points[I].Target-MeanB;
			for (int32 K=0; K<Points.Num(); ++K)
			{
				const double A=U.Cross(Points[K].Target-MeanB).SizeSquared();
				if (A>Area) { Area=A; J=K; }
			}
			const FVector A=(Points[I].From-MeanA).Cross(Points[J].From-MeanA);
			const FVector B=U.Cross(Points[J].Target-MeanB);
			const double Ratio=Span>0. && FromSpan>0. ?
				FMath::Min(A.Size()/FromSpan,FMath::Sqrt(Area)/Span) : 0.;
			MinAreaRatio=FMath::Min(MinAreaRatio,Ratio);
			if (Ratio<=1.e-6) continue;
			const double Dot=A.Dot(B);
			NormalError.Add(FMath::RadiansToDegrees(FMath::Atan2(A.Cross(B).Size(),Dot)),T,T);
			Flips+=int32(Dot<0.);
		}
		auto Row=MakeShared<FJsonObject>();
		Row->SetNumberField(TEXT("stick_pairs"),Group.Pairs);
		Row->SetNumberField(TEXT("scheduled"),Group.Ticks.Num());
		Row->SetNumberField(TEXT("complete"),Worst.Count);
		Worst.Write(*Row,TEXT("worst_point_cm"));
		Keys.Write(*Row,TEXT("key_error_cm"));
		Interior.Write(*Row,TEXT("between_keys_error_cm"));
		FromBend.Write(*Row,TEXT("from_chord_cm"));
		TargetBend.Write(*Row,TEXT("target_chord_cm"));
		Mismatch.Write(*Row,TEXT("relative_chord_cm"));
		NormalError.Write(*Row,TEXT("correspondence_normal_deg"));
		Row->SetNumberField(TEXT("orientation_samples"),NormalError.Count);
		if (Group.Pairs<3) Row->SetStringField(TEXT("orientation"),TEXT("insufficient_pairs"));
		else if (Worst.Count)
		{
			Row->SetNumberField(TEXT("min_relative_area"),MinAreaRatio);
			Row->SetNumberField(TEXT("degenerate_samples"),Worst.Count-NormalError.Count);
			if (NormalError.Count<Worst.Count)
				Row->SetStringField(TEXT("orientation"),TEXT("coincident_or_collinear"));
		}
		if (Worst.Count<Group.Ticks.Num()) Row->SetNumberField(TEXT("missing_samples"),Group.Ticks.Num()-Worst.Count);
		if (NormalError.Count) Row->SetNumberField(TEXT("reversed_samples"),Flips);
		Summary->SetObjectField(Item.Key,Row);
	}
	Result.SetObjectField(TEXT("native_engaged_patches"),Summary);
}

bool FContactReadback::NeedsRotation(const FSeries& S) const
{
	return S.SoftContact && (S.SoftContact->Mode == EContactMode::Roll || S.SoftContact->HasAngularVelocity);
}

bool FContactReadback::SoftOnly(const FSeries& S) const
{
	return S.SoftContact && S.SoftContact->Axes == 0;
}

bool FContactReadback::Representative(const Solve::Hard::FContact& C,double Time) const
{
	const double Begin=C.Window.Begin.AsDouble()+C.FadeInSeconds;
	const double End=C.Window.End.AsDouble()-C.FadeOutSeconds;
	const double Mid=(Begin+End)*.5;
	return Time>=Begin && Time<=End && C.Strength>0. &&
		(!Capture || FMath::Abs(Time-Mid)+1.e-12<FMath::Abs(Capture->Time-Mid));
}

void FContactReadback::ObservePair(const Solve::Hard::FContact& C,double Time,FVector From,FVector Target,FVector Point)
{
	if (!Representative(C,Time)) return;
	const auto& M=*C.Material;
	// The two support winners can be separated tangentially. Report
	// that distance so a plane constraint cannot masquerade as a grip.
	const FVector N=C.Normal();
	const double Signed=N.Dot(Point);
	Capture=FCapture{Time,Signed,INDEX_NONE,M.FromFrame.InverseTransformPosition(From),
		M.TargetFrame.InverseTransformPosition(Target),N,(Point-Signed*N).Size()};
}

void FContactReadback::ObserveSurface(const Solve::Hard::FContact& C,double Time,FVector Local,FVector P,
	const FTransform& Ref,const Solve::Hard::FSurfaceHit& Hit,int Choice,TConstArrayView<FTransform> Bodies)
{
	const FVector Scale=Ref.GetScale3D();
	const auto& M=*C.Material;
	if (M.Grasp && Time>=C.Window.Begin.AsDouble()+C.FadeInSeconds &&
	    Time<=C.Window.End.AsDouble()-C.FadeOutSeconds && C.Strength>0. && Scale.GetAbsMin()>UE_DOUBLE_SMALL_NUMBER)
	{
		FSlip Now;
		Now.At=Time;
		Now.P=P;
		Now.Scale=Scale;
		Now.Normal=Hit.Normal;
		if (M.Footprint) Now.Pose.Capture(0,Choice,Bodies,Ref);
		if (Previous && Time>Previous->At)
		{
			const auto& A=*Previous;
			const auto Step=M.MaterialStep(A.Pose,Now.Pose,A.Scale,Now.Scale,A.P,Now.P);
			const auto Delta=Step-A.Normal*Step.Dot(A.Normal);
			Integrated+=Delta;
			SlipPath+=Delta.Size();
			PeakDrift=FMath::Max(PeakDrift,Integrated.Size());
			PeakStep=FMath::Max(PeakStep,Delta.Size());
			++Intervals;
			if (A.Pose.Point!=Now.Pose.Point) ++Switches;
		}
		Previous=MoveTemp(Now);
	}
	if (!Representative(C,Time) || Scale.GetAbsMin()<=UE_DOUBLE_SMALL_NUMBER) return;
	// P and the signed normal live in the rotating, physical target frame.
	// The reusable hint is in the unscaled asset frame, then the optional
	// authored frame. Solve in centimetres even under nonuniform scaling.
	const FVector Q=(P-Hit.SignedCm*Hit.Normal)/Scale;
	Capture=FCapture{Time,Hit.SignedCm,Hit.Face,M.FromFrame.InverseTransformPosition(Local),
		M.TargetFrame.InverseTransformPosition(Q),M.TargetFrame.GetRotation().UnrotateVector(Hit.Normal)};
}

TSharedRef<FJsonObject> FContactReadback::Describe(const FSeries& S, const FValues& Candidate, const FValues& Saved) const
{
	const auto& Contact = *S.SoftContact;
	auto Row = Readback::Range(S.Points[0].Time, S.Points.Last().Time);
	Row->SetStringField(TEXT("source"), S.Source);
	Row->SetStringField(TEXT("bone"), S.Bone.ToString());
	Row->SetStringField(TEXT("mode"), Contact.Material ? TEXT("patch") : ContactMode(Contact.Mode));
	Row->SetStringField(TEXT("reference"), S.RefLabel);
	Row->SetBoolField(TEXT("also_locked"), Contact.ExplicitLock);
	Row->SetNumberField(TEXT("grid_points"), S.Points.Num());
	if (Contact.Mode != EContactMode::Release) Row->SetNumberField(TEXT("gap_cm"), Contact.Gap());
	if (Contact.Mode == EContactMode::Roll) Row->SetNumberField(TEXT("radius_cm"), Contact.RadiusCm);
	if (Contact.TargetRadiusCm > 0.) Row->SetNumberField(TEXT("target_radius_cm"), Contact.TargetRadiusCm);
	Row->SetObjectField(TEXT("candidate"), ContactMetrics(S, Candidate, CandidateRotation));
	auto Native=ContactMetrics(S, Saved, NativeRotation);
	if (Contact.Material && Contact.Material->Grasp)
	{
		auto Report=MakeShared<FJsonObject>();
		Report->SetNumberField(TEXT("intervals"),Intervals);
		if (Intervals>0)
		{
			Report->SetNumberField(TEXT("support_changes"),Switches);
			Report->SetNumberField(TEXT("peak_step_cm"),PeakStep);
			Report->SetNumberField(TEXT("peak_drift_cm"),PeakDrift);
			Report->SetNumberField(TEXT("path_cm"),SlipPath);
		}
		Native->SetObjectField(TEXT("engaged_slip"),Report);
	}
	if (Capture)
	{
		const auto& Hit=*Capture;
		auto Sample=MakeShared<FJsonObject>();
		Sample->SetNumberField(TEXT("at_s"),Hit.Time);
		if (Hit.Face!=INDEX_NONE) Sample->SetNumberField(TEXT("target_face"),Hit.Face);
		else Sample->SetNumberField(TEXT("tangent_cm"),Hit.TangentCm);
		Sample->SetNumberField(TEXT("signed_cm"),Hit.SignedCm);
		auto Pair=MakeShared<FJsonObject>();
		Pair->SetStringField(TEXT("response"),TEXT("stick"));
		if (!Contact.Material->FromSupport.IsNone())
			Pair->SetStringField(TEXT("from_surface_bone"),Contact.Material->FromSupport.ToString());
		if (!Contact.Material->TargetSupport.IsNone())
			Pair->SetStringField(TEXT("target_surface_bone"),Contact.Material->TargetSupport.ToString());
		PutVector(*Pair,TEXT("from_cm"),Hit.From);
		PutVector(*Pair,TEXT("target_cm"),Hit.Target);
		PutVector(*Pair,TEXT("direction"),Hit.Direction);
		Pair->SetNumberField(TEXT("gap"),Contact.Gap());
		Sample->SetObjectField(TEXT("pair"),Pair);
		Native->SetObjectField(TEXT("capture"),Sample);
	}
	Row->SetObjectField(TEXT("native"),Native);
	return Row;
}
} // namespace UE::UAI::BoneAuthoring::Diagnostics
