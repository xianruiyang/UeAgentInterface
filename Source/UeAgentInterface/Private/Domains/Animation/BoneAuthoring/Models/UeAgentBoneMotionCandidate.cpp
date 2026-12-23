#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneMotionEnvelope.h"
#include "Algo/BinarySearch.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"

namespace UE::UAI::BoneAuthoring::Models
{
namespace
{
double Elapsed(const FRational &A, const FRational &B)
{
	FRational Delta;
	if (A.Numerator != MIN_int64 && B.Add({-A.Numerator, A.Denominator}, Delta))
		return Delta.AsDouble();
	return B.AsDouble() - A.AsDouble();
}
bool Segment(const FCandidate &C, int32 Right, double X, double Length, FSample &S)
{
	if (Right <= 0 || Right >= C.Points.Num() || !(Length > 0))
		return false;
	const auto &A = C.Points[Right - 1].Value;
	const auto &B = C.Points[Right].Value;
	double U = FMath::Clamp(X / Length, 0., 1.), D = 1., D2 = 0.;
	if (C.Interpolation == TEXT("quintic_ease"))
	{
		D = 30. * U * U * (1. - U) * (1. - U);
		D2 = 60. * U * (1. - U) * (1. - 2. * U);
		U = U * U * U * (10. + U * (-15. + 6. * U));
	}
	const auto Diff = Data::Difference(C.Use, A, B, C.Dimensions, C.Use.Role == TEXT("timing") ? 1 : C.Axes);
	S.Value = Data::Interpolate(C.Use, A, B, C.Dimensions, U);
	S.Velocity = Diff * (D / Length);
	S.Acceleration = Diff * (D2 / (Length * Length));
	return true;
}
} // namespace
bool FCandidate::SamplePath(double Arc, bool Left, FSample &Out) const
{
	if (Geometry)
		return Geometry->Sample(Arc, Left, Out, Use.Channel == TEXT("orientation"));
	if (Use.Role != TEXT("path") || Points.Num() < 2 || !FMath::IsFinite(Arc) || Arc < 0 || Arc > Points.Last().Arc)
		return false;
	if (Points.Last().Arc == 0)
	{
		Out = {};
		Out.Value = Points[0].Value;
		return true;
	}
	int32 Right = Left ? Algo::LowerBoundBy(Points, Arc, &FPoint::Arc) : Algo::UpperBoundBy(Points, Arc, &FPoint::Arc);
	Right = FMath::Clamp(Right, 1, Points.Num() - 1);
	while (Right + 1 < Points.Num() && Points[Right].Arc == Points[Right - 1].Arc)
		++Right;
	while (Right > 1 && Points[Right].Arc == Points[Right - 1].Arc)
		--Right;
	return Segment(*this, Right, Arc - Points[Right - 1].Arc, Points[Right].Arc - Points[Right - 1].Arc, Out);
}
bool FCandidate::SampleTime(const FRational &T, bool Left, FSample &Out) const
{
	if (Timing)
		return Timing->Sample(T, Left, Out);
	if (Use.Role == TEXT("path") || Points.Num() < 2 || T < Points[0].Time || T > Points.Last().Time)
		return false;
	const int32 Index =
	    Left ? Algo::LowerBoundBy(Points, T, &FPoint::Time) : Algo::UpperBoundBy(Points, T, &FPoint::Time);
	const int32 Right = FMath::Clamp(Index, 1, Points.Num() - 1);
	return Segment(*this, Right, Elapsed(Points[Right - 1].Time, T),
	               Elapsed(Points[Right - 1].Time, Points[Right].Time), Out);
}
namespace Data
{
bool Theory(const FOperation &Op, FFrameRate Display, const FObject &Subject, const FObject &Clock, FCandidate &Native,
            FObject &Reply, AssetEdit::FIssue &Issue)
{
	const auto &U = Op.Use;
	const int32 N = Dimensions(U);
	auto R = New();
	TArray<FValue> Rows;
	R->SetObjectField(TEXT("subject"), Subject);
	R->SetObjectField(TEXT("clock"), Clock);
	if (U.Role == TEXT("path"))
	{
		auto G = MakeShared<Motion::FPath>();
		if (!Motion::CompilePath(Op, *G, Issue))
			return false;
		R->SetStringField(TEXT("interpolation"), TEXT("theory_hermite_arc"));
		for (const auto &K : G->Knots)
		{
			auto P = New();
			P->SetStringField(TEXT("key"), K.Key);
			P->SetNumberField(TEXT("arc"), K.Arc);
			P->SetField(TEXT("value"), Value(K.Value, N));
			if (K.Stop)
				P->SetBoolField(TEXT("stop"), true);
			Rows.Add(Obj(P));
		}
		Native.Geometry = MoveTemp(G);
	}
	else if (U.Role == TEXT("timing"))
	{
		auto L = MakeShared<Motion::FTimeLaw>();
		if (!Motion::CompileTiming(Op, Display, *L, Issue))
			return false;
		R->SetStringField(TEXT("interpolation"), L->Beta ? TEXT("theory_beta") : TEXT("theory_quintic"));
		for (const auto &K : Op.Keys)
			if (K.LockedTime)
			{
				FSample S;
				if (!L->Sample(*K.LockedTime, false, S))
					return false;
				auto P = New();
				P->SetObjectField(TEXT("seconds"), Time(*K.LockedTime));
				P->SetNumberField(TEXT("value"), S.Value.X);
				Rows.Add(Obj(P));
			}
		Native.Timing = MoveTemp(L);
	}
	else
	{
		R->SetStringField(TEXT("interpolation"), TEXT("linear"));
		for (const auto &K : Op.Keys)
			if (K.LockedTime)
			{
				auto P = New();
				P->SetObjectField(TEXT("seconds"), Time(*K.LockedTime));
				P->SetField(TEXT("value"), Value(K.Value, N));
				Rows.Add(Obj(P));
			}
	}
	R->SetArrayField(TEXT("samples"), MoveTemp(Rows));
	Reply = MoveTemp(R);
	return true;
}
bool Accept(const FBindingScope &Scope, const FOperation &Op, const FSelection &Selected, const FObject &Subject,
            const FObject &Clock, const FObject &R, FCandidate &Out, AssetEdit::FIssue &Issue, FCandidate &&Native)
{
	const auto &U = Op.Use;
	auto Fail = [&](const FString &Field, const FString &Why) {
		auto At = U.SelectionSource.IsEmpty() ? U.Source : U.SelectionSource;
		Issue = {TEXT("animation_model_output_invalid"),
		         Selected.Id + TEXT(" / ") + U.Role + TEXT(" / ") + Field + TEXT(": ") + Why, At};
		Issue.File = TEXT("animation.hjson");
		return false;
	};
	const TArray<FValue> *Issues = nullptr;
	if (R && R->TryGetArrayField(TEXT("issues"), Issues) && !Issues->IsEmpty())
	{
		const auto &V = (*Issues)[0];
		FString Field = TEXT("issues"), Message = TEXT("The provider declined this input.");
		if (V && V->Type == EJson::Object)
		{
			V->AsObject()->TryGetStringField(TEXT("field"), Field);
			V->AsObject()->TryGetStringField(TEXT("message"), Message);
		}
		Fail(Field, Message);
		Issue.Code = TEXT("animation_model_issue");
		return false;
	}
	const auto RS = Child(R, TEXT("subject")), RC = Child(R, TEXT("clock"));
	if (!RS || !FJsonValue::CompareEqual(*Obj(Subject), *Obj(RS)))
		return Fail(TEXT("subject"), TEXT("Binding, field, role, units or coverage differs."));
	if (!RC || !FJsonValue::CompareEqual(*Obj(Clock), *Obj(RC)))
		return Fail(TEXT("clock"), TEXT("The clock differs from the frozen Sequence clock."));
	FCandidate C = MoveTemp(Native);
	C.Use = U;
	C.Id = Selected.Id;
	C.Version = Selected.Version;
	C.Binding = Scope.Binding;
	C.Unit = Unit(U);
	C.Dimensions = Dimensions(U);
	C.Axes = U.Role == TEXT("follow") && C.Dimensions == 1 ? 1 : Op.Axes;
	if (!R->TryGetStringField(TEXT("interpolation"), C.Interpolation) ||
	    (!C.Geometry && !C.Timing && C.Interpolation != TEXT("linear") &&
	     (C.Interpolation != TEXT("quintic_ease") || U.Role != TEXT("timing"))))
		return Fail(TEXT("interpolation"),
		            TEXT("Declare a supported continuous interpolation and its endpoint derivatives."));
	const TArray<FValue> *Rows = nullptr;
	if (!R->TryGetArrayField(TEXT("samples"), Rows) || Rows->Num() < 2)
		return Fail(TEXT("samples"), TEXT("At least two endpoints are required."));
	const bool Path = U.Role == TEXT("path"), Timing = U.Role == TEXT("timing");
	int32 KeyIndex = 0;
	for (int32 I = 0; I < Rows->Num(); ++I)
	{
		const FString At = FString::Printf(TEXT("samples[%d]"), I);
		const auto &V = (*Rows)[I];
		if (!V || V->Type != EJson::Object)
			return Fail(At, TEXT("Expected a sample object."));
		const auto O = V->AsObject();
		FPoint P;
		if (!ReadValue(O->TryGetField(TEXT("value")), C.Dimensions, P.Value))
			return Fail(At + TEXT(".value"),
			            FString::Printf(TEXT("Expected %d finite numeric components."), C.Dimensions));
		if (!ValidValue(U, P.Value, C.Dimensions))
		{
			const TCHAR *Why = Timing        ? TEXT("Cumulative arc cannot be negative.")
			                   : Rotation(U) ? TEXT("Expected a unit quaternion in xyzw order.")
			                                 : TEXT("Scale multipliers must be positive.");
			return Fail(At + TEXT(".value"), Why);
		}
		if (Path)
		{
			if (!O->TryGetNumberField(TEXT("arc"), P.Arc) || !FMath::IsFinite(P.Arc) || P.Arc < 0 || (!I && P.Arc != 0))
				return Fail(At + TEXT(".arc"), TEXT("Provide finite cumulative arc starting at zero."));
			if (I)
			{
				double Chord = Difference(U, C.Points.Last().Value, P.Value, C.Dimensions, Op.Axes).Size();
				if (Op.Rigid && U.Channel == TEXT("orientation"))
					Chord *= Op.Rigid->RadiusCm * UE_PI / 180.;
				const double Step = P.Arc - C.Points.Last().Arc;
				const double Tol = 1e-5 * FMath::Max(1., Chord);
				if (!FMath::IsFinite(Chord) || Step < 0 ||
				    (C.Geometry ? Step + Tol < Chord || P.Arc != C.Geometry->Knots[I].Arc
				                : FMath::Abs(Step - Chord) > 1e-6 * FMath::Max(1., Chord)))
					return Fail(At + TEXT(".arc"),
					            TEXT("Arc disagrees with the declared linear, geodesic or log-scale segment."));
			}
			if (O->HasField(TEXT("stop")) && !O->TryGetBoolField(TEXT("stop"), P.Stop))
				return Fail(At + TEXT(".stop"), TEXT("Expected a boolean."));
			if (O->HasField(TEXT("key")))
			{
				if (!O->TryGetStringField(TEXT("key"), P.Key) || !Op.Keys.IsValidIndex(KeyIndex) ||
				    Op.Keys[KeyIndex].Id != P.Key ||
				    Difference(U, Op.Keys[KeyIndex].Value, P.Value, C.Dimensions, Op.Axes).Size() > 1e-5)
					return Fail(At + TEXT(".key"),
					            TEXT("Original keys and their authored values must appear once, in order."));
				++KeyIndex;
			}
			if ((I == 0 || I + 1 == Rows->Num()) && P.Key.IsEmpty())
				return Fail(At + TEXT(".key"), TEXT("Keep the original endpoints."));
		}
		else
		{
			if (!ReadTime(Child(O, TEXT("seconds")), P.Time) || P.Time < U.Range.Begin || P.Time > U.Range.End ||
			    (I && P.Time <= C.Points.Last().Time) || (!I && P.Time != U.Range.Begin) ||
			    (I + 1 == Rows->Num() && P.Time != U.Range.End))
				return Fail(At + TEXT(".seconds"), TEXT("Exact times must increase and cover both ends."));
			if (Timing &&
			    (P.Value.X > Op.Path->Points.Last().Arc || (!I && P.Value.X != 0) ||
			     (I && P.Value.X < C.Points.Last().Value.X) ||
			     (I + 1 == Rows->Num() && !FMath::IsNearlyEqual(P.Value.X, Op.Path->Points.Last().Arc, 1e-6))))
				return Fail(At + TEXT(".value"),
				            TEXT("Arc must be monotone inside the validated path and reach its end."));
		}
		C.Points.Add(MoveTemp(P));
	}
	if (Path && KeyIndex != Op.Keys.Num())
		return Fail(TEXT("samples.key"), TEXT("An original key is missing."));
	if (Timing)
	{
		TMap<FString, double> Arcs;
		for (const auto &P : Op.Path->Points)
			if (!P.Key.IsEmpty())
				Arcs.Add(P.Key, P.Arc);
		for (const auto &K : Op.Keys)
			if (K.LockedTime)
			{
				const auto *Arc = Arcs.Find(K.Id);
				FSample S;
				if (!Arc || !C.SampleTime(*K.LockedTime, false, S) || !FMath::IsNearlyEqual(*Arc, S.Value.X, 1e-6))
					return Fail(TEXT("samples.value"),
					            TEXT("Locked key has a different arc at its exact time: ") + K.Id);
			}
	}
	if (Timing && !Motion::VerifyProviderLimits(Op, C, Issue))
		return false;
	Out = MoveTemp(C);
	return true;
}
} // namespace Data
} // namespace UE::UAI::BoneAuthoring::Models
