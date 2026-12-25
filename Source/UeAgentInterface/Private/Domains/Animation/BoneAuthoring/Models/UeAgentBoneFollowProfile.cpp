#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
namespace UE::UAI::BoneAuthoring::Models
{
namespace
{
bool ReadRest(EJointComponent C, const FValue &Value, FJointCoordinates &Out)
{
	FVector4d V(0, 0, 0, 0);
	const bool Q = C == EJointComponent::Orientation;
	if (!Data::ReadValue(Value, Q ? 4 : 1, V))
		return false;
	if (Q)
	{
		const FQuat R(V.X, V.Y, V.Z, V.W);
		if (FMath::Abs(R.SizeSquared() - 1.) > .00021)
			return false;
		Out.Orientation = R.GetNormalized();
	}
	else
	{
		if (C >= EJointComponent::ScaleX && V.X <= 0.)
			return false;
		RuleCompiler::WriteScalar(Out, C, V.X);
	}
	return true;
}
FObject Choice(const FObject &Model)
{
	return Data::Child(Model, TEXT("follow"));
}
TOptional<double> GravityValue(const FObject &Model)
{
	const auto P = Data::Child(Choice(Model), TEXT("params"));
	double Value;
	return P && P->TryGetNumberField(TEXT("gravity_scale"), Value) ? TOptional<double>(Value) : TOptional<double>();
}
bool IsExternal(const FObject &Model)
{
	FString Id;
	const auto Pick = Choice(Model);
	return Pick && Pick->TryGetStringField(TEXT("id"), Id) && Id != TEXT("theory");
}
FVector4d Value(EJointComponent C, const FJointCoordinates &Q)
{
	if (C == EJointComponent::Orientation)
		return FVector4d(Q.Orientation.X, Q.Orientation.Y, Q.Orientation.Z, Q.Orientation.W);
	return FVector4d(RuleCompiler::ReadScalar(Q, C), 0., 0., 0.);
}
bool ApplyDrive(const FFollowSpan& Span, const Solve::Follow::FAccepted& Entry, FRational End,
                Solve::Follow::FParameters& Params, AssetEdit::FIssue& Issue)
{
	const auto Field = Span.Field;
	const auto Component = Field.Component;
	const FVector Rate = *Span.DriveRate;
	const FVector Step = Rate * (FMath::Min(End, Span.Window.End).AsDouble() - Entry.Time.AsDouble());
	FJointCoordinates Target = Entry.Local[Field.Bone];
	if (Component == EJointComponent::Orientation)
		Target.Orientation = (FQuat::MakeFromRotationVector(Step * (UE_DOUBLE_PI / 180.)) * Target.Orientation).GetNormalized();
	else
	{
		const double Previous = RuleCompiler::ReadScalar(Target, Component);
		const double Value = Component >= EJointComponent::ScaleX ? Previous * FMath::Exp(Step.X) : Previous + Step.X;
		if (!FMath::IsFinite(Value) || (Component >= EJointComponent::ScaleX && Value <= 0.))
		{
			Issue = {TEXT("animation_drive_unrepresentable"), TEXT("The drive and sample duration produce an unrepresentable coordinate."),
			         Span.Operation.Use.Source};
			return false;
		}
		RuleCompiler::WriteScalar(Target, Component, Value);
	}
	if (Target.Orientation.ContainsNaN())
	{
		Issue = {TEXT("animation_drive_unrepresentable"), TEXT("The drive and sample duration produce an unrepresentable orientation."),
		         Span.Operation.Use.Source};
		return false;
	}
	Params.DriveTargets.Add(Field, Target);
	if (!Span.Rest && !Span.CaptureEntry)
	{
		Params.Rest.Add(Field, Target);
		FVector Tangent = FVector::ZeroVector;
		const double Factor = Component < EJointComponent::SlideX ? UE_DOUBLE_PI / 180. : 1.;
		if (Component == EJointComponent::Orientation) Tangent = Rate * Factor;
		else Tangent[Solve::AxisOf(Component)] = Rate.X * Factor;
		Params.ContinuousRestRates.Add(Field, Tangent);
	}
	return true;
}
} // namespace
bool FFollowProfile::HasDrive(FRational At) const
{
	return Spans.ContainsByPredicate([&](const FFollowSpan& Span) { return Span.Drives(At); });
}
bool FFollowProfile::SampleDrives(const Solve::Follow::FAccepted& Entry, FRational End,
                                 Solve::Follow::FParameters& Params, AssetEdit::FIssue& Issue) const
{
	for (const auto& Span : Spans)
		if (Span.Drives(Entry.Time) && Entry.Time < End && Entry.Local.IsValidIndex(Span.Field.Bone) &&
		    !ApplyDrive(Span, Entry, End, Params, Issue))
			return false;
	return true;
}
bool FFollowProfile::Compile(Source::FSourceValidator &V, const Source::FNode &Role, const FJsonObject &Fields,
                             const FConstraintProgram &P)
{
	*this = {};
	const FObject *Defaults = nullptr;
	if (Fields.TryGetObjectField(TEXT("defaults"), Defaults))
		(*Defaults)->TryGetNumberField(TEXT("stiffness"), DefaultStiffness);
	Source::FWindow Whole;
	if (!V.Range(Role.At(TEXT("range")), nullptr, Whole))
		return false;
	const auto Binding = Role.At(TEXT("model")).Object();
	const bool ExternalDefault = IsExternal(Binding);
	if (const auto X = GravityValue(Binding))
		Gravity = *X;
	const FObject *Bones = nullptr;
	Fields.TryGetObjectField(TEXT("bones"), Bones);
	TSet<FRuleScalar> Derived;
	for (const auto &D : P.Derived)
		Derived.Add(D.Target);
	for (int B = 0; B < P.Skeleton.Bones.Num(); ++B)
	{
		const auto &Bone = P.Skeleton.Bones[B];
		if (Bone.MeshIndex == INDEX_NONE)
			continue;
		const FString Name = Bone.Frame.Name.ToString();
		const FObject *Def = nullptr;
		const FObject *Shape = nullptr;
		double BoneS = DefaultStiffness;
		if (Bones && (*Bones)->TryGetObjectField(Name, Def))
		{
			(*Def)->TryGetNumberField(TEXT("stiffness"), BoneS);
			(*Def)->TryGetObjectField(TEXT("rest"), Shape);
		}
		for (int K = 0; K < int(EJointComponent::Count); ++K)
		{
			const auto C = EJointComponent(K);
			FRuleScalar Field{B, C};
			if (!Bone.Frame.IsOpen(C) || Derived.Contains(Field))
				continue;
			const FString F = ComponentName(C).ToString();
			if (BoneS != DefaultStiffness)
				Stiffness.Add(Field, BoneS);
			if (Shape)
				if (auto X = (*Shape)->TryGetField(F))
				{
					auto &R = Rest.Add(Field);
					if (!ReadRest(C, X, R))
					{
						V.Issue = {TEXT("animation_follow_rest_invalid"),
						           TEXT("Expected a finite independent joint rest value."),
						           {TEXT("bones"), Name, TEXT("rest"), F}};
						V.Issue.File = TEXT("skeleton-definition.hjson");
						return false;
					}
				}
			const auto SpanMap = Role.At(TEXT("bones")).At(Name).At(F).At(TEXT("follow"));
			auto DefaultSpan = [&](FTimeWindow Window) {
				if (!ExternalDefault || !(Window.Begin < Window.End))
					return;
				auto &S = Spans.AddDefaulted_GetRef();
				S.Field = Field;
				S.Window = Window;
				S.Binding = Binding;
				S.External = true;
				S.Operation.Use = {TEXT("follow"), Bone.Frame.Name, ComponentName(C),
				                   Window,         Role.Key,        Role.At(TEXT("model")).At(TEXT("follow")).Key};
			};
			if (!SpanMap.Object())
			{
				DefaultSpan(Whole);
				continue;
			}
			TArray<FTimeWindow> Authored;
			for (const auto &Pair : SpanMap.Object()->Values)
			{
				const auto N = SpanMap.At(UaiJson::Name(Pair.Key));
				auto &S = Spans.AddDefaulted_GetRef();
				S.Field = Field;
				S.Authored = true;
				const auto Key = N.At(TEXT("model")).At(TEXT("follow")).Key;
				if (!PrepareOperation(V, Role, Key, S.Operation, S.Local, S.Binding))
					return false;
				S.Window = S.Operation.Use.Range;
				if (ExternalDefault)
					Authored.Add(S.Window);

				const auto Selected = Choice(S.Local) ? S.Local : Binding;
				S.External = IsExternal(Selected);
				S.Gravity =
				    Choice(S.Local) ? TOptional<double>(GravityValue(Selected).Get(0.)) : GravityValue(Selected);
				if (auto ValueNode = N.At(TEXT("rest")); ValueNode.Value)
				{
					if (ValueNode.Text() && ValueNode.Value->AsString() == TEXT("entry"))
						S.CaptureEntry = true;
					else
					{
						FJointCoordinates Q;
						if (!ReadRest(C, ValueNode.Value, Q))
							return V.Fail(ValueNode, TEXT("Invalid joint rest value."));
						S.Rest = Q;
					}
				}
				if (const auto Drive = N.At(TEXT("drive")); Drive.Value)
				{
					FVector4d Rate(0, 0, 0, 0);
					if (!Data::ReadValue(Drive.Value, C == EJointComponent::Orientation ? 3 : 1, Rate))
						return V.Fail(Drive, TEXT("Invalid joint drive rate."));
					S.DriveRate = FVector(Rate.X, Rate.Y, Rate.Z);
				}
				const auto Response = N.At(TEXT("response"));
				if (Response.Object())
				{
					Source::FResponse Spec;
					FString Member, Why;
					if (!Source::FResponse::Read(*Response.Object(), Spec, Member, Why))
						return V.Fail(Response.At(Member), Why);
					S.Response = Spec;
					S.Segment = FName(*Pair.Key);
				}
				const auto Strength = N.At(TEXT("stiffness"));
				if (auto X = Strength.At(TEXT("value")); X.Number())
					S.Stiffness = X.Value->AsNumber();
				if (auto Seg = Strength.At(TEXT("segments")); Seg.Value)
					for (int J = 0; J < Seg.Value->AsArray().Num(); ++J)
					{
						const auto Element = Seg.At(J);
						Source::FWindow Time;
						if (!V.Range(Element.At(TEXT("range")), &S.Window, Time))
							return false;
						S.Segments.Emplace(Time, Element.At(TEXT("value")).Value->AsNumber());
					}
			}
			if (ExternalDefault)
			{
				Authored.Sort([](const auto &A, const auto &B) { return A.Begin < B.Begin; });
				auto Begin = Whole.Begin;
				for (const auto &Used : Authored)
				{
					DefaultSpan({Begin, Used.Begin});
					Begin = Used.End;
				}
				DefaultSpan({Begin, Whole.End});
			}
		}
	}

	return true;
}
bool FFollowProfile::Sample(FBatch &Batch, FRational Begin, FRational End, const Solve::Follow::FHistory &H,
                            Solve::Tracking::FSettings &S, Solve::Follow::FParameters &Params, TArray<int32> &Moving,
                            AssetEdit::FIssue &I)
{
	S.DefaultStiffness = DefaultStiffness;
	S.Stiffness = Stiffness;
	Params.Rest = Rest;
	Params.DefaultGravityScale = Gravity;
	TMap<FRuleScalar, int32> Active;
	for (int J = 0; J < Spans.Num(); ++J)
		if (Spans[J].Window.Contains(Begin))
			Active.Add(Spans[J].Field, J);
	for (const auto &Item : Active)
	{
		auto &Span = Spans[Item.Value];
		const auto F = Span.Field;
		Moving.AddUnique(F.Bone);
		if (Span.Authored)
			Params.Authored.Add(F);
		if (Span.Stiffness)
			S.Stiffness.Add(F, *Span.Stiffness);
		for (const auto &Pair : Span.Segments)
			if (Pair.Key.Contains(Begin))
			{
				S.Stiffness.Add(F, Pair.Value);
				break;
			}
		if (Span.Response)
		{
			if (!S.Responses)
			{
				S.Responses = MakeShared<TMap<FRuleScalar, Solve::Follow::FResponseSetting>>();
				S.ResponseHistory = H.Previous ? &H.Previous.GetValue() : nullptr;
				S.ResponseParentDrag = Params.ParentDrag;
				FRational Delta;
				if (Begin < End && Begin.Numerator != MIN_int64 &&
				    End.Add({-Begin.Numerator, Begin.Denominator}, Delta))
					S.Seconds = Delta.AsDouble();
			}
			auto &Choice = S.Responses->Add(F);
			const auto *Strength = S.Stiffness.Find(F);
			Choice.Key = {*Span.Response, Strength ? *Strength : S.DefaultStiffness, S.Seconds};
			Choice.Segment = Span.Segment;
			Choice.Window = Span.Window;
			if (Choice.Key.Stiffness > 0.)
				Choice.Rates = ResponseCache.Resolve(Choice.Key);
			else
				Choice.Rates.Status = Solve::Follow::EResponseStatus::Inactive;
		}
		if (Span.Rest)
			Params.Rest.Add(F, *Span.Rest);
	else if (Span.CaptureEntry && !Span.CapturedRest && Begin == Span.Window.Begin &&
	         H.Previous && H.Previous->Time == Begin && H.Previous->Local.IsValidIndex(F.Bone))
		{
		Span.CapturedRest = H.Previous->Local[F.Bone];
			Params.Rest.Add(F, *Span.CapturedRest);
		}
		else if (Span.CapturedRest)
			Params.Rest.Add(F, *Span.CapturedRest);
		if (Span.Drives(Begin) && H.Previous && H.Previous->Time == Begin && H.Previous->Local.IsValidIndex(F.Bone) &&
		    Begin < End && !ApplyDrive(Span, *H.Previous, End, Params, I))
			return false;
		if (Span.Gravity)
			Params.GravityScale.Add(F, *Span.Gravity);
		if (!Span.External || !(Begin < End))
			continue;
		if (!Span.Custom)
		{
			if (H.Previous && H.Previous->Time == Begin)
			{
				const auto &Q = H.Previous->Local[F.Bone];
				const bool R = F.Component == EJointComponent::Orientation;
				Span.Operation.Boundary = Data::New();
				Span.Operation.Boundary->SetField(TEXT("start_value"), Data::Value(Value(F.Component, Q), R ? 4 : 1));
				if (H.Before)
				{
					const auto &EndState = H.MeasuredEntry ? H.MeasuredEntry.GetValue() : H.Previous.GetValue();
					const double Dt = EndState.Time.AsDouble() - H.Before->Time.AsDouble();
					const auto &Previous = H.Before->Local[F.Bone];
					const FVector4d A = Value(F.Component, EndState.Local[F.Bone]), B = Value(F.Component, Previous);
					const auto Rate = Data::Difference(Span.Operation.Use, B, A, R ? 4 : 1, 7) / Dt;
					Span.Operation.Boundary->SetField(TEXT("start_velocity"),
					                                  Data::Value(FVector4d(Rate, 0.), R ? 3 : 1));
				}
			}
			FCandidate C;
			if (!Batch.Run(Span.Operation, Span.Local, Span.Binding, C, I))
				return false;
			Span.Custom = MoveTemp(C);
		}
		FSample X;
		if (!Span.Custom->SampleTime(End, true, X))
		{
			I = {TEXT("animation_follow_prediction_missing"),
			     TEXT("Follow candidate does not cover the accepted step."), Span.Operation.Use.Source};
			return false;
		}
		FJointCoordinates Q;
		if (!ReadRest(F.Component, Data::Value(X.Value, F.Component == EJointComponent::Orientation ? 4 : 1), Q))
			return false;
		Params.ModelPrediction.Add(F, Q);
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Models
