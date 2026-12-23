#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMaterialMotion.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialMotionTest,"UAI.Physics.MaterialMotion",
	EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)

bool FMaterialMotionTest::RunTest(const FString&)
{
	auto A=MakeShared<FRegionSurface>();
	A->Version=TEXT("surface");
	for (int I=0;I<4;++I)
	{
		auto& V=A->Corners.AddDefaulted_GetRef();
		V.ReferenceCM=FVector(10*(I&1),10*(I>>1),0.);
		V.Weights.Add({I,V.ReferenceCM*.01,1.});
	}
	A->Pieces.Add({3,{0,1,2},{FVector::XAxisVector,FVector(0.,.5,.5),FVector::ZAxisVector},1});
	A->Pieces.Add({6,{2,1,3},{FVector::XAxisVector,FVector(.5,.5,0.),FVector::ZAxisVector},1});
	FDefinition Def;
	auto& R=Def.Regions.Add(TEXT("patch"));
	R.Surface=A;R.Mesh=true;
	auto Anchor=MakeShared<FRegionSurface>(*A);
	Anchor->Pieces.SetNum(1);
	auto& S=Def.Regions.Add(TEXT("support"));
	S.Surface=Anchor;S.Mesh=true;
	FSurfaceLayer L;
	L.Surface=TEXT("patch");
	L.Support.Add(TEXT("support"));
	FMaterialMotion Motion;
	Motion.Mesh.Build(Def,L);
	const auto& M=Motion.Mesh;
	if (!TestTrue(TEXT("shared clipped edge"),M.Problem.IsEmpty() && M.Nodes.Num()==4 && M.Faces.Num()==2)) return false;
	TestTrue(TEXT("only the real support"),M.Nodes[0].Supported && M.Nodes[1].Supported &&
		M.Nodes[2].Supported && !M.Nodes[3].Supported && M.Nodes[1].Weights.Num()==2);
	FSurfaceLayers Cut;
	Cut.Withdraw(*A);
	for (int Face:{3,6})
	{
		double Left=0.;
		for (const auto& Part:Cut.Visible.FindChecked(Face)) Left+=Part.Fraction();
		TestTrue(TEXT("no phantom bound skin"),FMath::Abs(Left-.5)<1.e-14);
	}
	FModel Model;
	Motion.First=0;
	Motion.Times={{0,1},{1,2},{1,1}};
	for (int T=0;T<3;++T)
		for (const auto& V:M.Nodes)
		{
			if (!T) Model.AddLink(INDEX_NONE,FTransform::Identity);
			Motion.Samples.Add(V.RestCM*.01+FVector(0.,0.,T==1?.1:0.));
		}
	Motion.Sample(Model,{1,8});
	TestTrue(TEXT("linear path"),Model.Links[0].Rest.GetTranslation().Equals(FVector(0.,0.,.025),1.e-14));
	Motion.Sample(Model,{1,2});
	TestTrue(TEXT("knot starts the new piece"),Model.Links[0].Velocity.Linear.Equals(FVector(0.,0.,-.2),1.e-14));
	Anchor->Version=TEXT("other");
	Motion.Mesh.Build(Def,L);
	TestEqual(TEXT("stale boundary"),M.Problem,FString(TEXT("support_domain_mismatch")));
	return true;
}
}
#endif
