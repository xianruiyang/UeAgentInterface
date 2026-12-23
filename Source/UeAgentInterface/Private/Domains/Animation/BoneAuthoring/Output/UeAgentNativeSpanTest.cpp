#include "Domains/Animation/BoneAuthoring/Output/UeAgentNativeSpan.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Output::NativeSpan
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNativeSpanTest,"UAI.Physics.NativeSpan",
	EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)

bool FNativeSpanTest::RunTest(const FString&)
{
	using E=EJointRotation;
	FJointFrame Frame;
	Frame.Basis=FQuat(FVector(3.,1.,2.).GetSafeNormal(),.8);
	Frame.ZeroLocal.SetRotation(FQuat(FVector::UpVector,-.18));
	FString Why;
	FPoseResidual Residual;
	int Covered=0;
	for (E Kind:{E::Ball,E::RotationVector,E::Hinge})
	{
		Frame.Rotation=Kind;
		FJointCoordinates U,V,M,X;
		U.Rotation=Kind==E::Hinge?FVector(174.,0.,0.):FVector(11.,-19.,24.);
		V.Rotation=Kind==E::Hinge?FVector(193.,0.,0.):FVector(-18.,9.,17.);
		FTransform A,B,P;
		if (!BuildLocalPose(Frame,U,A,Why) || !BuildLocalPose(Frame,V,B,Why)) {AddError(Why);return false;}
		B.SetRotation(B.GetRotation()*-1.);
		P.Blend(A,B,.5);
		if (!ReadLocalPose(Frame,P,M,Residual,Why,&U)) {AddError(Why);return false;}
		FArc Range;
		Range.Build(Frame,A,B,M,.50001);
		for (int K=0;K<=200;++K)
		{
			P.Blend(A,B,K/200.);
			if (!ReadLocalPose(Frame,P,X,Residual,Why,&U)) {AddError(Why);return false;}
			for (int J=0;J<(Kind==E::Hinge?1:3);++J)
			{
				if (!(FMath::Abs(X.Rotation[J]-M.Rotation[J])<=Range.Angular[J]+1.e-10))
				{AddError(TEXT("Raw blend outside chart enclosure"));return false;}
				++Covered;
			}
		}
	}
	TestEqual(TEXT("calibrated independent, joint and unwrapped channels"),Covered,1407);
	TArray<FBand> Input={{-3.,2.},{0.,0.},{5.,8.},{2.,4.}};
	FNumericConstraint Region;
	Region.Axes={0};Region.Center={1};Region.Negative={2};Region.Positive={3};
	const auto R=Radius(Region,Input);
	TestTrue(TEXT("crossing centre covers both radii"),R.Known() && R.Low==0. && R.High==1.);
	Input[2].Low=0.;
	TestFalse(TEXT("radius touching zero cannot certify"),Radius(Region,Input).Known());
	return true;
}
}
#endif
