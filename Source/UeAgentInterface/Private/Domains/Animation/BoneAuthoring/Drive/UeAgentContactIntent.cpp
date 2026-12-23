#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentEffortWindow.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalAttachments.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Soft correspondence is another observation. This file cannot add a
// constraint, write a pose or apply a force to an observed body.
void FAttachments::Suggest(FScene& Scene,Input::FRational At,FDrive& Drive,FMeasureStep* Avoidance)
{
	using namespace Solve::Hard;
	const auto& S=Scene.Step;
	const auto& Model=Scene.Model;
	const double Time=At.AsDouble();
	struct FSample { int Node; FVector P; double Weight; };
	TArray<FSample,TInlineAllocator<8>> Samples;
	TArray<FTransform,TInlineAllocator<16>> Frames;
	TArray<FMaterialTerm> Selected;
	for (const auto& L:Links)
	{
		const auto& C=L.Input;
		if (!L.Live || C.ExplicitLock) continue;
		const bool Release=C.Mode==EContactMode::Release;
		const bool Avoid=C.Mode==EContactMode::Avoid;
		if (Avoid && !Avoidance) continue;
		if (Release && (At!=C.Window.Begin || (!C.HasReleaseVelocity && !C.HasAngularVelocity))) continue;
		const double Gain=C.SoftGain(Time);
		if (!(Gain>0.)) continue;
		++GuideAttempts;
		FTransform Ref;
		FTwist RefTwist;
		L.Target(Scene,At,Ref,RefTwist);
		const FQuat Inverse=Ref.GetRotation().Inverse();
		const auto* M=C.Material.Get();
		Samples.Reset();
		if (M && !M->Terms.IsEmpty())
		{
			if (L.Supports.Contains(INDEX_NONE)) {++GuideMissing; continue;}
			if (M->Footprint)
			{
				Frames.Reset();
				for (int Node:L.Supports)
				{
					FTransform T=S.World[Node];
					T.ScaleTranslation(100.);
					Frames.Add(T);
				}
				FTransform Target=Ref;
				Target.ScaleTranslation(100.);
				M->SelectSupport(Frames,Target,Selected);
			}
			const auto& Terms=M->Footprint?Selected:M->Terms;
			for (int K=0;K<Terms.Num();++K)
			{
				const auto& T=Terms[K];
				if (T.Coefficient!=0.)
					Samples.Add({L.Supports[K],S.World[L.Supports[K]].TransformPosition(T.Local*.01),T.Coefficient});
			}
		}
		else Samples.Add({L.From,(L.OnA*S.World[L.From]).GetTranslation(),1.});
		FVector P=FVector::ZeroVector,Rate=FVector::ZeroVector;
		for (const auto& T:Samples)
		{
			P+=T.Weight*(T.P-Ref.GetTranslation());
			Rate+=T.Weight*(S.Velocity[T.Node].At(T.P)-RefTwist.At(T.P));
		}
		P=Inverse.RotateVector(P)-L.Rest.GetTranslation();
		Rate=Inverse.RotateVector(Rate);
		FVector N=C.TargetNormal(P);
		double Distance=C.TargetRadiusCm>0.?P.Size()-.01*C.TargetRadiusCm:(P|N);
		if (M && M->Surface)
		{
			const auto Nearest=M->Surface->Nearest(P*100.,Ref.GetScale3D());
			if (Nearest.Face==INDEX_NONE) {++GuideMissing;continue;}
			Distance=Nearest.SignedCm*.01;
			N=Nearest.Normal.GetSafeNormal();
		}
		const auto Spin=Inverse.RotateVector(S.Velocity[L.From].Angular-RefTwist.Angular);
		const bool Roll=C.Mode==EContactMode::Roll;
		const FVector Lever=Roll?(-C.RadiusCm*.01*N):FVector::ZeroVector;
		Rate+=Spin^Lever;
		const double Deficit=(C.PathGap(Time)+(Roll?C.RadiusCm:0.))*.01-Distance;
		if (Avoid)
		{
			// Clearance is an objective on the existing drive. It may not
			// power an inactive axis or act as a separate repulsion force.
			if (Deficit>0.)
			{
				Avoidance->Clearance=FMath::Max(Avoidance->Clearance,Deficit);
				for (const auto& T:Samples)
					{
					S.DependentColumns(Model,T.Node,[&](int J,const FTwist&,double){ Avoidance->Axes.AddUnique(J); });
					for (int J:Model.Links[T.Node].Path) Avoidance->Axes.AddUnique(J);
				}
			}
			continue;
		}
		const bool Match=C.Mode==EContactMode::Touch && !(M && M->Closest) && C.TargetRadiusCm<=0.;
		FVector Miss=Match?N*(C.PathGap(Time)*.01)-P:N*Deficit;
		const double NormalSpeed=Rate|N;
		FVector ErrorRate=-NormalSpeed*N+C.Grip*(C.SurfaceVelocity(N)*.01-Rate+N*NormalSpeed);
		if (Release)
		{
			Miss=FVector::ZeroVector;
			ErrorRate=C.HasReleaseVelocity? C.ReleaseVelocity*.01-Rate:FVector::ZeroVector;
		}
		const FVector SpinError=C.HasAngularVelocity?C.AngularVelocity*(UE_DOUBLE_PI/180.)-Spin:FVector::ZeroVector;
		GuideError=FMath::Max(GuideError,Miss.Size());
		// Only the source branch can volunteer effort. Common motion cancels
		// analytically. The object's velocity still contributes to damping.
		TArray<FDrive::FColumn,TInlineAllocator<32>> Motion,SpinColumns;
		auto Include=[&](auto& List,int Axis,FVector J)
		{
			if (J.IsNearlyZero(1.e-13)) return;
			// A skinned point can see the same actuator through several
			// weighted links. Combine derivatives before computing inertia.
			for (auto& C:List) if (C.Axis==Axis) {C.J+=J;return;}
			List.Add(FDrive::FColumn{Axis,J});
		};
		const auto* Other=L.To<0?nullptr:&Model.Links[L.To].Path;
		auto Traverse=[&](int Node,auto Visit)
		{
			const auto& Path=Model.Links[Node].Path;
			int Start=0;
			if (Other) while (Start<Path.Num() && Start<Other->Num() && Path[Start]==(*Other)[Start]) ++Start;
			for (int K=Start;K<Path.Num();++K)
			{
				const int J=Path[K];
				Visit(J,S.Columns[J]);
			}
			S.DependentColumns(Model,Node,[&](int J,const FTwist& E,double Gain)
			{
				FTwist V;
				V.Add(E,Gain);
				Visit(J,V);
			});
		};
		for (const auto& T:Samples)
			if (T.Weight!=0.) Traverse(T.Node,[&](int J,const FTwist& Column)
			{
				Include(Motion,J,T.Weight*Inverse.RotateVector(Column.At(T.P)));
			});
		if (Roll || C.HasAngularVelocity) Traverse(L.From,[&](int J,const FTwist& Column)
		{
			const FVector W=Inverse.RotateVector(Column.Angular);
			if (Roll) Include(Motion,J,W^Lever);
			if (C.HasAngularVelocity) Include(SpinColumns,J,W);
		});
		bool Driven=Drive.Project(0,Model,S,Motion,Gain,false,Miss,ErrorRate,nullptr,Release,false,Rate);
		if (C.HasAngularVelocity)
			Driven|=Drive.Project(0,Model,S,SpinColumns,Gain,true,FVector::ZeroVector,SpinError,nullptr,true);
		GuideDriven+=Driven;
	}
}
}
