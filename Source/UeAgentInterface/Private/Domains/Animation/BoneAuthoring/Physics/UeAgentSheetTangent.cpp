#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSheetTangent.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Signed angle about the material edge AB. The two triangles have
// opposite winding along the common edge. Reverse differentiate atan2,
// normalization, and the three cross products; no acos near a flat fold.
bool FSheet::Angle(const FVector (&X)[4],double& Theta,FVector (&G)[4])
{
	const FVector E=X[1]-X[0],P=X[2]-X[0],Q=X[3]-X[0];
	const FVector U=E^P,V=Q^E;
	const double L=E.Size(),A=U.Size(),B=V.Size();
	if (!(L>0. && A>L*P.Size()*1.e-12 && B>L*Q.Size()*1.e-12)) return false;
	const FVector T=E/L,R=U/A,S=V/B;
	const double Z=T|(R^S),Y=R|S,H=Y*Y+Z*Z;
	if (!(H>.5)) return false;
	Theta=FMath::Atan2(Z,Y);
	auto Tangent=[](const FVector& N,const FVector& D,double Norm){return (D-(D|N)*N)/Norm;};
	const FVector D0=Tangent(R,Y*(S^T)-Z*S,A*H);
	const FVector D1=Tangent(S,Y*(T^R)-Z*R,B*H);
	const FVector DT=Tangent(T,Y*(R^S),L*H);
	G[1]=DT+(P^D0)+(D1^Q);
	G[2]=D0^E;
	G[3]=E^D1;
	G[0]=-G[1]-G[2]-G[3];
	return true;
}

// Compressed membranes can lose area even with finite edge stretch.
// For r=A/A0<1 use Ks*Am*(-log r+r-1-(1-r)^2/2). The slope and
// curvature both vanish at rest, so tensile and infinitesimal shear
// calibration is unchanged. Ks*Am uses *covered* reference area.
bool FSheet::FArea::Compression(FVector AB,FVector AC,FVector (&G)[3],double& Offset,double& Tangent) const
{
	const FVector Cross=AB^AC;
	const double Twice=Cross.Size();
	Offset=Tangent=0.;
	if (!(Twice>0. && Reference>0.)) return false;
	if (Twice>=Reference || Energy==0.) return true;
	const double R=Twice/Reference;
	const FVector N=Cross/(Twice*Reference);
	G[1]=AC^N;
	G[2]=N^AB;
	G[0]=-G[1]-G[2];
	Tangent=Energy*(1.-R)*(1.+R)/(R*R);
	Offset=-R*(1.-R)/(1.+R);
	return FMath::IsFinite(Tangent);
}

void FSheetTangent::Build(const FModel& Model,const FState& State,FStep& Step,double H)
{
	Terms.Reset();Interface.Reset();
	Entries.Reset();
	LeftAngles.Reset();
	Valid=true;Converged=true;WorstResidual=0.;Iterations=0;
	if (H<=0.) return;
	Start.Reset();
	StartLink=Model.Sheets.IsEmpty()?0:Model.Sheets[0].FirstLink;
	for (int I=StartLink;I<Model.Links.Num();++I) Start.Add(Step.World[I].GetTranslation());
	int Head=0;
	auto Add=[&](int I,double X)
	{
		if (X==0.) return;
		Entries.Add({I,X});
	};
	auto Node=[&](int L,FVector D)
	{
		for (int I:Model.Links[L].Axes) Add(I,D[Model.Axes[I].Dimension]);
	};
	auto Position=[&](int I){return Step.World[I].GetTranslation();};
	auto Row=[&](double Error,double Rate,double K,double D)
	{
		const double C=H*(D+H*K);
		if (C>0. && Entries.Num()>Head)
		{
			const double P=-H*K*Error-C*Rate;
			const double R=FMath::Sqrt(C);
			// A multi-weight pin can visit an ancestor more than once.
			// Accumulate, not overwrite. Driven channels enter the bias
			// and the signed reaction, but have zero free mobility.
			int Write=Head;
			for (int I=Head;I<Entries.Num();++I)
			{
				const auto A=Entries[I];
				Step.Net[A.I]+=P*A.X;
				if (!Step.DrivenAxes.IsEmpty())
					for (int J=Head;J<Entries.Num();++J)
					{
						const auto& B=Entries[J];
						if (B.I<=A.I && (Step.Prescribed[A.I] || Step.Prescribed[B.I]))
							Step.BoundaryTerms.Add({A.I,B.I,C*A.X*B.X});
					}
			}
			for (int I=Head;I<Entries.Num();++I)
				if (!Step.Prescribed[Entries[I].I]) Entries[Write++]={Entries[I].I,R*Entries[I].X};
			if (Write>Head) Terms.Add({Head,Write,H*H*K/C,H*H*K*Rate/R});
			Head=Write;
		}
		Entries.SetNum(Head,EAllowShrinking::No);
	};
	for (const auto& Sheet:Model.Sheets)
	{
		for (const auto& E:Sheet.Edges)
		{
			const FVector X=Position(E.A)-Position(E.B);
			const double L=X.Size();
			if (!(L>E.Rest*1.e-12)) {Valid=false;return;}
			const FVector D=X/L;
			Node(E.A,D);Node(E.B,-D);
			Row(L-E.Rest,D|(Step.Velocity[E.A].Linear-Step.Velocity[E.B].Linear),E.K,E.D);
		}
		for (int J=0;J<Sheet.Metric.Num();++J)
		{
			const FIntVector T=Sheet.Triangles[J];
			const auto& Law=Sheet.Metric[J];
			FVector G[3];
			double Offset=0.,Tangent=0.;
			const FVector X=Position(T.X);
			if (!Law.Compression(Position(T.Y)-X,Position(T.Z)-X,G,Offset,Tangent))
			{Valid=false;return;}
			if (Tangent==0.) continue;
			double Rate=0.;
			for (int I=0;I<3;++I)
			{
				Node(T[I],G[I]);
				Rate+=G[I]|Step.Velocity[T[I]].Linear;
			}
			Row(Offset,Rate,Tangent,Law.Relax*Tangent);
		}
		for (const auto& B:Sheet.Hinges)
		{
			const int Ids[]={B.A,B.B,B.C,B.D};
			const FVector X[]={Position(B.A),Position(B.B),Position(B.C),Position(B.D)};
			double Phi=0.,Rate=0.;
			FVector G[4];
			if (!FSheet::Angle(X,Phi,G)) {Valid=false;return;}
			const int Index=LeftAngles.Num();
			const double From=State.Unwrapped.IsValidIndex(Index)?State.Unwrapped[Index]:B.Rest;
			Phi=From+FMath::UnwindRadians(Phi-From);
			LeftAngles.Add(Phi);
			for (int J=0;J<4;++J)
			{
				Node(Ids[J],G[J]);
				Rate+=G[J]|Step.Velocity[Ids[J]].Linear;
			}
			Row(Phi-B.Rest,Rate,B.Stiffness,B.Damping);
		}
		for (const auto& P:Sheet.Pins)
		{
			FVector X=FVector::ZeroVector;
			if (P.Material.IsEmpty()) X=Position(P.Node);
			else for (const auto& A:P.Material) X+=A.W*Position(A.Link);
			FVector Y=FVector::ZeroVector;
			for (const auto& W:P.Support)
				Y+=W.W*Step.World[W.Link].TransformPosition(W.Local);
			// Co-rotated pin. Evaluate both sides at the loaded point
			// including the lever arm X-Y so even damping has zero net torque.
			for (int J=0;J<3;++J)
			{
				double Rate=0.;
				auto ContactNode=[&](int I,double Coefficient)
				{
					Add(Model.Links[I].Axes[J],Coefficient);
					Rate+=Step.Velocity[I].Linear[J]*Coefficient;
				};
				if (P.Material.IsEmpty()) ContactNode(P.Node,1.);
				else for (const auto& A:P.Material) ContactNode(A.Link,A.W);
				for (const auto& W:P.Support)
				{
					const FVector Q=Step.World[W.Link].TransformPosition(W.Local)+(X-Y);
					Rate-=W.W*Step.Velocity[W.Link].At(Q)[J];
					for (int I:Model.Links[W.Link].Path)
						Add(I,-W.W*Step.Columns[I].At(Q)[J]);
					Step.DependentColumns(Model,W.Link,[&](int I,const FTwist& Axis,double Gain)
					{ Add(I,-W.W*Gain*Axis.At(Q)[J]); });
				}
				Row(X[J]-Y[J],Rate,P.K,P.D);
			}
		}
	}
	Condense(Model,Step);
}

FString FSheetTangent::Explain(const FModel& Model,const FStep& Step) const
{
	if (!Valid) return TEXT("degenerate left metric");
	if (!Converged) return FString::Printf(TEXT("CG not converged after %d iterations"),Iterations);
	double Minimum=DBL_MAX,Largest=0.,Speed=0.,Relative=0.;
	int Face=-1,Which=-1;
	for (const auto& S:Model.Sheets)
	{
		auto P=[&](int I){return Step.World[I].GetTranslation();};
		auto Q=[&](int I){return Start[I-StartLink];};
		for (const auto& F:S.Triangles)
		{
			const FVector A=Q(F.X),B=Q(F.Y),C=Q(F.Z);
			const FVector X=P(F.X),Y=P(F.Y),Z=P(F.Z);
			const FVector Before=(B-A)^(C-A);
			const FVector After=(Y-X)^(Z-X);
			const double Ratio=(Before|After)/Before.SizeSquared();
			if (Ratio<Minimum) {Minimum=Ratio;Face=F.X;}
			if (Before.SizeSquared()>0.) Largest=FMath::Max(Largest,FMath::Max((B-A).SizeSquared(),(C-A).SizeSquared())/Before.Size());
		}
		for (const auto& E:S.Edges)
			Relative=FMath::Max(Relative,FMath::Abs((P(E.A)-P(E.B)).Size()/E.Rest-1.));
		for (int I=S.FirstLink;I<S.FirstLink+S.Count;++I)
		{
			const double U=Step.Velocity[I].Linear.Size();
			if (U>Speed) {Speed=U;Which=I;}
		}
	}
	return FString::Printf(TEXT("area ratio %.9g (link %d), left aspect %.9g, peak strain %.9g, speed %.9g m/s (link %d), interface %d"),
		Minimum,Face,Largest,Relative,Speed,Which,Interface.Num());
}

// Reject a trial that collapsed or flipped an element within one
// unresolved step. Only the accepted state carries unwrapped angles.
bool FSheetTangent::Move(const FModel& Model,const FStep& Step,FState& Trial,double& Error) const
{
	int Index=0;
	Trial.Unwrapped.SetNumUninitialized(LeftAngles.Num());
	Error=0.;
	for (const auto& S:Model.Sheets)
	{
		auto X=[&](int I){return Step.World[I].GetTranslation();};
		for (const auto& T:S.Triangles)
		{
			const FVector A=X(T.X),B=X(T.Y),C=X(T.Z);
			const FVector U=Start[T.X-StartLink],V=Start[T.Y-StartLink],W=Start[T.Z-StartLink];
			const FVector R=(V-U)^(W-U);
			const FVector Q=(B-A)^(C-A);
			const FVector M=.5*(((V-U)^(C-A))+((B-A)^(W-U)));
			// Quadratic Bernstein control vectors for swept area.
			if (!(FMath::Min(R|M,R|Q)>1.e-9*R.SizeSquared())) return false;
		}
		for (const auto& E:S.Edges)
		{
			const FVector A=Start[E.A-StartLink]-Start[E.B-StartLink],B=X(E.A)-X(E.B);
			const double L=A.Size();
			Error=FMath::Max(Error,FMath::Abs(B.Size()-(A|B)/L)/E.Rest);
		}
		for (const auto& B:S.Hinges)
		{
			const FVector P[]={X(B.A),X(B.B),X(B.C),X(B.D)};
			double Angle;FVector G[4];
			if (!FSheet::Angle(P,Angle,G)) return false;
			const double D=FMath::UnwindRadians(Angle-LeftAngles[Index]);
			if (FMath::Abs(D)>.5*UE_DOUBLE_PI) return false;
			Trial.Unwrapped[Index]=LeftAngles[Index]+D;
			const int Links[]={B.A,B.B,B.C,B.D};
			double Predicted=0.;
			for (int K=0;K<4;++K) Predicted+=G[K]|(P[K]-Start[Links[K]-StartLink]);
			Error=FMath::Max(Error,FMath::Abs(Predicted-D));
			++Index;
		}
	}
	return true;
}
}
