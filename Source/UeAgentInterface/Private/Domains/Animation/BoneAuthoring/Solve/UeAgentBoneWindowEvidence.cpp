#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneWindowEvidence.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Solve::Window
{
namespace
{
using FJson = TSharedPtr<FJsonObject>;
FJson RateWarning(const Trajectory::FWindowWitness &W)
{
	const auto &Rate = W.Actual.RateWarning.GetValue();
	auto O = MakeShared<FJsonObject>();
	O->SetNumberField(TEXT("seconds"), W.At.AsDouble());
	O->SetStringField(TEXT("side"), W.Left ? TEXT("incoming") : TEXT("outgoing"));
	O->SetStringField(TEXT("source"), FString::Join(Rate.Source, TEXT(".")));
	O->SetStringField(TEXT("method"), Rate.NativeDrive ? TEXT("analytic_curve") : TEXT("packed_neighbor_difference"));
	O->SetStringField(TEXT("unit"), Rate.Unit + TEXT("/s"));
	O->SetNumberField(TEXT("signed_rate"), Rate.Speed);
	O->SetNumberField(TEXT("reference_rate"), Rate.ReferenceSpeed);
	O->SetNumberField(TEXT("ratio"), W.Actual.RateRatio);
	if (Rate.NativeDrive)
	{
		O->SetNumberField(TEXT("native_reference_drive"), *Rate.NativeDrive);
		O->SetNumberField(TEXT("joint_tangent"), Rate.Speed - *Rate.NativeDrive);
	}
	return O;
}
}

TSharedRef<FJsonObject> DescribeRates(TConstArrayView<Trajectory::FWindowResult> Windows,
                                     TConstArrayView<Input::FTimeWindow> Scope)
{
	const Trajectory::FWindowWitness *Peak = nullptr;
	int32 Witnesses = 0, Unobserved = 0;
	int64 Measured = 0, Missing = 0;
	for (const auto &Window : Windows)
		for (const auto &W : Window.Witnesses)
		{
			if (!Scope.IsEmpty() && !Scope.ContainsByPredicate([&](const auto &Range) {
				    return W.Left ? Range.Begin < W.At && W.At <= Range.End
				                  : Range.Begin <= W.At && W.At < Range.End;
			    }))
				continue;
			++Witnesses;
			Unobserved += !W.Actual.RatesEvaluated;
			Measured += W.Actual.MeasuredRates;
			Missing += W.Actual.UnmeasuredRates;
			if (W.Actual.RateWarning && (!Peak || Peak->Actual.RateRatio < W.Actual.RateRatio))
				Peak = &W;
		}
	auto O = MakeShared<FJsonObject>();
	O->SetNumberField(TEXT("sampled_window_sides"), Witnesses);
	O->SetNumberField(TEXT("unobserved_window_sides"), Unobserved);
	O->SetNumberField(TEXT("observed_rate_rows"), Measured);
	O->SetNumberField(TEXT("unmeasured_rate_rows"), Missing);
	if (Peak)
		O->SetObjectField(TEXT("peak_warning"), RateWarning(*Peak));
	return O;
}

}
