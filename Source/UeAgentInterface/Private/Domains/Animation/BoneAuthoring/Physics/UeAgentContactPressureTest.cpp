#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPressureLayerTest,"UAI.Physics.MaterialPressure",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPressureLayerTest::RunTest(const FString&)
{
	const FCompression Empty{},A{.002,100000.,1.,2.,.0001},B{.003,200000.,1.8,.25};
	FPressureColumn P;
	P.Law.Bind(A,Empty);
	P.Area=P.Law.AreaLimit();
	P.Gap=-.0008;
	const auto W=P.Evaluate(-.1,.002);
	TestTrue(TEXT("5 N static, 6 N closing"),FMath::Abs(W.Impulse-.012)<1.e-14 && W.Dissipated>0.);
	double Slope=0.;
	const auto Q=P.Project(-.136,3.,.002,Slope);
	TestTrue(TEXT("normal mobility with damping"),FMath::Abs(Q-.012)<1.e-13 && Slope>0.);
	{
		// Two pads share mobility. A rigid restitution row would prescribe
		// a different speed; verify the pressure equation itself instead.
		FStep S;
		FState Start;
		S.Predicted={-.108,-.108};
		TArray<FRow> Cells;
		Cells.SetNum(2);
		for (int I=0;I<2;++I)
		{
			auto& R=Cells[I];
			R.Category=FRow::ECategory::Contact;
			R.Impulse=.01;R.Effective=3.;R.Pad=P;
			R.J.Add({I,1.});R.Response={1.,1.};R.Response[I]=3.;
		}
		const int Set[]={0,1};
		for (int Iter=0;Iter<6;++Iter) if (!Projection::Coupled(S,Start,.002,Cells,Set)) break;
		for (int I:Set)
		{
			TestTrue(TEXT("coupled material pressure"),FMath::Abs(Cells[I].Impulse-.012)<1.e-11 &&
				FMath::Abs(S.Predicted[I]+.1)<1.e-11 && FMath::Abs(Cells[I].Error(Start,.002,S.Predicted))<1.e-11);
		}
	}
	{
		// A hundred pressure samples, one physical direction. Doubling
		// the tessellation must not double the area or the reaction.
		for (int Count:{96,192})
		{
			FStep S;
			FState Start;
			S.Predicted={-.108,.2};
			TArray<FRow> Cells;
			TArray<int32> Set;
			Cells.SetNum(3*Count);
			for (int I=0;I<3*Count;I+=3)
			{
				Set.Add(I);
				auto& R=Cells[I];
				R.Category=FRow::ECategory::Contact;
				R.Impulse=.01/Count;R.Effective=4.;R.Pad=P;R.Pad.Area/=Count;
				R.MuStatic=.5;R.Mu=.4;
				R.J.Add({0,1.});R.Response={4.,0.};
				auto& X=Cells[I+1];auto& Y=Cells[I+2];
				X.Category=Y.Category=FRow::ECategory::Friction;
				X.Effective=1.;X.J.Add({1,1.});X.Response={0.,1.};
				Y.Effective=0.;Y.Response={0.,0.};
			}
			for (int Iter=0;Iter<6;++Iter) if (!Projection::PressureResponse(S,Start,.002,Cells,Set)) break;
			TestTrue(TEXT("same pressure and Coulomb shear after refinement"),S.PressureFrontUpdates &&
				FMath::Abs(S.Predicted[0]+.1)<1.e-10 && FMath::Abs(S.Predicted[1]-.1952)<1.e-10);
			for (int I:Set) if (FMath::Abs(Count*Cells[I].Impulse-.012)>1.e-9 ||
				FMath::Abs(Count*Cells[I+1].Impulse+.0048)>1.e-9) {AddError(TEXT("lost cell load"));break;}
		}
	}
	const auto Clamp=P.Project(-2.,.5,.002,Slope);
	TestTrue(TEXT("finite stop"),FMath::Abs(Clamp-2.8)<1.e-12 && Slope==0.);
	TestTrue(TEXT("separation, no tensile force"),P.Evaluate(.55,.002).Impulse==0. && P.Project(.55,1.,.002,Slope)==0.);
	TestTrue(TEXT("damping cutoff"),P.Evaluate(.51,.0001).Impulse==0.);
	TestTrue(TEXT("prescribed zero mobility"),FMath::Abs(P.Project(-.1,0.,.002,Slope)-.012)<1.e-13);
	FMaterial X,Y;
	TestTrue(TEXT("legacy speed"),X.Threshold(Y,.2)==.2);
	X.ImpactSpeed=.02;
	TestTrue(TEXT("one explicit speed"),X.Threshold(Y,.2)==.02 && X.Threshold(Y,.0001)==.02);
	Y.ImpactSpeed=.1;
	TestTrue(TEXT("pair speed"),X.Threshold(Y,.4)==.1);
	P.Law.Bind(A,B);
	double Error=0.,Tangent=0.;
	for (int I=1;I<=100;++I)
	{
		const double D=P.Law.Stroke*I/100.;
		const auto R=P.Law.Sample(D);
		Error=FMath::Max(Error,FMath::Abs(R.Recession[0]+R.Recession[1]-D));
		if (I==100) continue;
		const auto Lo=P.Law.Sample(D-1.e-9),Hi=P.Law.Sample(D+1.e-9);
		Tangent=FMath::Max(Tangent,FMath::Abs((Hi.Pressure-Lo.Pressure)/(2.e-9*R.Slope)-1.));
		Tangent=FMath::Max(Tangent,FMath::Abs((Hi.Potential-Lo.Potential)/(2.e-9*R.Pressure)-1.));
	}
	TestTrue(TEXT("two-sided compression and potential"),Error<1.e-13 && Tangent<1.e-6);
	P.Law.Bind(A,Empty);
	FVector Triangle[3]={{0.,0.,0.},{.02,0.,0.},{0.,.01,0.}};
	FTouch T;
	T.Point={{0.,0.,.001},{0.,0.,0.},FVector::UpVector,-.001};
	TestTrue(TEXT("planar footprint"),IntegrateFace(P.Law,Triangle,0.,T) &&
		FMath::Abs(T.CoveredArea-.0001)<1.e-12 &&
		FMath::Abs((T.Area+T.AreaSlope*.001)*50000.-5.)<1.e-10 &&
		T.Point.B.Equals((Triangle[1]+Triangle[2])/3.,1.e-10));
	// Two unequal subfaces share an interior edge. The analytic answer
	// for the integral and the force line cannot depend on that edge.
	const auto Whole=T;
	const FVector Split=FMath::Lerp(Triangle[1],Triangle[2],.17);
	const FVector Pieces[2][3]={{Triangle[0],Triangle[1],Split},{Triangle[0],Split,Triangle[2]}};
	double Force=0.,Footprint=0.,Energy=0.;
	FVector FirstMoment=FVector::ZeroVector;
	for (const auto& Piece:Pieces)
	{
		FTouch U;
		U.Point={{0.,0.,.001},{0.,0.,0.},FVector::UpVector,-.001};
		if (!IntegrateFace(P.Law,Piece,0.,U)) return false;
		const double Load=50000.*(U.Area+.001*U.AreaSlope);
		Footprint+=U.CoveredArea;
		Energy+=U.Stored;
		Force+=Load;
		FirstMoment+=U.Point.B*Load;
	}
	TestTrue(TEXT("uneven triangulation preserves load, area, moment and potential"),
		FMath::Abs(Force-5.)<1.e-10 && FMath::Abs(Footprint-Whole.CoveredArea)<1.e-12 &&
		FMath::Abs(Energy-Whole.Stored)<1.e-11 && (FirstMoment-Whole.Point.B*5.).Size()<1.e-10);
	const FVector Degenerate[3]={Triangle[0],Triangle[0],Triangle[1]};
	TestFalse(TEXT("a line is not a pressure area"),IntegrateFace(P.Law,Degenerate,0.,T));
	FTouch Outside;
	Outside.Point={{.02,.01,.001},{.02,.01,0.},FVector::UpVector,-.001};
	TestFalse(TEXT("no phantom area at stale witness"),IntegrateFace(P.Law,Triangle,0.,Outside));
	// A spherical cap inside one large face. None of its corners touches.
	FVector Face[3]={{-.1,-.1,0.},{.1,-.1,0.},{0.,.1,0.}};
	T.Point={{0.,0.,.001},{0.,0.,0.},FVector::UpVector,-.001};
	if (!IntegrateFace(P.Law,Face,.05,T)) return false;
	const double Exact=UE_DOUBLE_PI*.001*(.1-.001);
	AddInfo(FString::Printf(TEXT("pressure depth=%g derivative=%g cap area=%g exact=%g"),Error,Tangent,T.CoveredArea,Exact));
	TestTrue(TEXT("interior cap with no touching corners"),FMath::Abs(T.CoveredArea/Exact-1.)<.005);
	FVector Roof[3];
	for (int I=0;I<3;++I) Roof[I]=Triangle[I]+.001*FVector::UpVector;
	const FVector In=FVector::UpVector,Back=-In;
	FTouch Cell;
	Cell.Point.Gap=.001;
	TestFalse(TEXT("no side invented across a detached sheet"),IntegrateFaces(P.Law,Roof,Triangle,1,-1,nullptr,Cell));
	TestFalse(TEXT("open or unorientable triangle has no pressure side"),IntegrateFaces(P.Law,Roof,Triangle,0,-1,&In,Cell));
	TestFalse(TEXT("back face is not pressure"),IntegrateFaces(P.Law,Roof,Triangle,1,1,&In,Cell));
	TestFalse(TEXT("inverted branch invalidates incident history"),IntegrateFaces(P.Law,Roof,Triangle,1,-1,&Back,Cell));
	TestTrue(TEXT("two facing material charts share one footprint"),
		IntegrateFaces(P.Law,Roof,Triangle,1,-1,&In,Cell) && FMath::Abs(Cell.CoveredArea-.0001)<1.e-12 &&
		FMath::Abs((Cell.Area+Cell.AreaSlope*.001)*50000.-5.)<1.e-10 &&
		Cell.Point.B.Equals(Whole.Point.B,1.e-10) && FMath::Abs(Cell.Stored-.0025)<1.e-12);
	double SplitForce=0.;
	FVector Torque=FVector::ZeroVector;
	for (const auto& Piece:Pieces)
	{
		if (!IntegrateFaces(P.Law,Roof,Piece,1,-1,&In,Cell)) return false;
		const double Load=50000.*(Cell.Area+Cell.AreaSlope*.001);
		SplitForce+=Load;
		Torque+=(Cell.Point.A^In)*Load;
	}
	TestTrue(TEXT("independent retriangulation preserves wrench"),
		FMath::Abs(SplitForce-5.)<1.e-10 && Torque.Equals((Whole.Point.B^In)*5.,1.e-10));
	for (auto& Corner:Roof) Corner.X+=.01;
	TestTrue(TEXT("partial footprint clipped on both input charts"),
		IntegrateFaces(P.Law,Roof,Triangle,1,-1,&In,Cell) && FMath::Abs(Cell.CoveredArea-.000025)<1.e-12);
	P.AreaSlope=.007;
	P.Law.Bind(A,B);
	double Gradient=0.;
	for (double Travel:{.00015,.0024,.00395,.0046})
	{
		const auto Tip=P.Law.Sample(Travel);
		const double Numerical=(P.Potential(Travel+1.e-8)-P.Potential(Travel-1.e-8))*5.e7;
		Gradient=FMath::Max(Gradient,FMath::Abs((P.Area+P.AreaSlope*Travel)*Tip.Pressure-Numerical));
	}
	TestTrue(TEXT("force is the potential gradient on both sides of saturation"),Gradient<2.e-7);
	return true;
}
}
#endif
