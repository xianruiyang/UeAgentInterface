#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Dom/JsonObject.h"
#include "UeAgentAssetEdit.h"
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSurfaceLayersTest,"UAI.Physics.SurfaceLayers",
	EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)

bool FSurfaceLayersTest::RunTest(const FString&)
{
	auto Make=[](int Face)
	{
		FRegionSurface A;
		const FVector Point[]={FVector::ZeroVector,FVector(10.,0.,0.),FVector(0.,10.,0.)};
		for (int I=0;I<3;++I)
		{
			auto& C=A.Corners.AddDefaulted_GetRef();
			C.ReferenceCM=Point[I];
			C.Weights.Add({0,Point[I]*.01,.25});
			C.Weights.Add({1,Point[I]*.01,.75});
		}
		A.Pieces.Add({Face,{0,1,2},{FVector::XAxisVector,FVector::YAxisVector,FVector::ZAxisVector},1});
		return A;
	};
	auto Inner=Make(14),Outer=Make(8);
	FSurfaceLayers Layers;
	Layers.Merge(Outer,Inner,1);
	TestTrue(TEXT("one domain, no duplicate reaction"),Layers.MergedCM2==50. &&
		Layers.Visible.Contains(14) && Layers.Visible.FindChecked(14).Num()==0);
	Layers.Merge(Outer,Inner,1);
	TestEqual(TEXT("repeated proof cannot count material twice"),Layers.MergedCM2,50.);
	Layers={};
	Outer.Pieces[0].Bary[1]=FVector(.5,.5,0.);
	Outer.Pieces[0].Bary[2]=FVector(.5,0.,.5);
	Layers.Merge(Outer,Inner,1);
	if (!TestTrue(TEXT("partial"),Layers.Visible.Contains(14))) return false;
	double Area=0.;
	for (const auto& T:Layers.Visible.FindChecked(14))
	{
		Area+=T.Fraction();
		for (FVector B:T.Bary) TestTrue(TEXT("point remains on exposed side"),B.X<=.5+1.e-14);
	}
	TestTrue(TEXT("bare edges retained"),FMath::Abs(Area-.75)<1.e-13 && Layers.MergedCM2==12.5);
	auto Base=MakeShared<Collision::FRegion>();
	for (int I=0;I<3;++I)
	{
		auto& P=Base->Vertices.AddDefaulted_GetRef();
		P.Reference=Inner.Corners[I].ReferenceCM;
		P.Id=I;P.Weld=I;
		P.Anchors.Add({FName(TEXT("a")),P.Reference,.25});
		P.Anchors.Add({FName(TEXT("b")),P.Reference,.75});
	}
	Base->Faces.Add({FIntVector(0,1,2),0,14,0});
	FSkinPatch Patch;
	Patch.Region=Base;
	Patch.Outward.Add(1);
	Patch.ApplyCover(Layers);
	TestTrue(TEXT("no mutation of original vertices"),Base->Vertices.Num()==3 && Patch.Region->Vertices.Num()>3);
	for (const auto& P:Patch.Region->Vertices)
	{
		auto& Terms=Patch.Skin.AddDefaulted_GetRef();
		for (const auto& A:P.Anchors) Terms.Add({A.Bone==TEXT("a")?0:1,A.Local*.01,A.Weight});
	}
	TArray<FTransform> Pose{FTransform(FQuat(FVector::YAxisVector,.5),FVector(1.,2.,3.)),
		FTransform(FQuat(FVector::XAxisVector,-.34),FVector(.03,.14,.02))};
	for (int I=0;I<Patch.Source.Num();++I)
	{
		FMaterialSample Sample;Patch.Material(I,FVector(.2,.3,.5),Sample);
		const FVector Rest(0.1*Sample.Bary.Y,0.1*Sample.Bary.Z,0.);
		const FVector Expected=.25*Pose[0].TransformPosition(Rest)+.75*Pose[1].TransformPosition(Rest);
		TestTrue(TEXT("work and point use same actual support"),Sample.Triangle==14 &&
			(Sample.Position(Pose)-Expected).Size()<1.e-13 && Sample.Bones.Num()==2);
	}
	Layers={};
	Outer.Corners[1].Weights[1].Bone=2;
	Layers.Merge(Outer,Inner,1);
	TestTrue(TEXT("same appearance, different support"),!Layers.Visible.Num() && Layers.Separate>0);
	Outer=Make(8);Outer.Corners[0].ReferenceCM.Z=.0001;
	Layers.Merge(Outer,Inner,1);
	TestTrue(TEXT("near is not covered"),Layers.Visible.IsEmpty());
	Outer=Make(8);
	Outer.Pieces[0].Outside=-1;
	Layers.Merge(Outer,Inner,1);
	TestTrue(TEXT("no matching side"),Layers.Visible.IsEmpty());
	Layers.Merge(Inner,Inner,0);
	TestTrue(TEXT("same render surface counted once"),Layers.SharedCM2==50. && Layers.Visible.IsEmpty());
	AddInfo(FString::Printf(TEXT("remaining area fraction %.12g, pieces %d, original %d"),Area,Patch.Source.Num(),Base->Faces.Num()));
	return true;
}
}
#endif
