#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSwitchTime.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentDurationResponse.h"
#include "Dom/JsonObject.h"
#include <numeric>

namespace UE::UAI::BoneAuthoring::Dynamics
{
const TCHAR* FSwitchTime::Name(EKind Type)
{
	static const TCHAR* Names[]={TEXT("joint"),TEXT("envelope"),TEXT("release"),TEXT("pressure_off"),
		TEXT("bottom"),TEXT("slip"),TEXT("stick")};
	return Names[Type];
}
double FSwitchTime::First(double F0,double D0,double F1)
{
	// f(u) = f0 + d0 u + a u^2. Use the descending side.
	if (!(F0>0.)) return 1.;
	const double A=F1-F0-D0;
	if (F1>0. && (!(A>0.) || D0>=0. || D0+2.*A<=0.)) return 1.;
	const double Delta=D0*D0-4.*A*F0;
	if (Delta<0.) return 1.;
	const double D=FMath::Sqrt(Delta);
	const double U=D0<0.?2.*F0/(D-D0):(A<0.?-.5*(D0+D)/A:1.);
	return U>=0. && U<1.?U:1.;
}

bool FSwitchTime::Earlier(Input::FRational Left,Input::FRational Right,double Fraction,Input::FRational& Out)
{
	if (!(Right>Left && Fraction>0. && Fraction<1.)) return false;
	// Compute a *lower* dyadic bracket. Keep authored rational times intact.
	// Refine locally if the root would otherwise collapse onto the left end.
	const double L=Left.AsDouble(),R=Right.AsDouble();
	const double End=L+(R-L)*Fraction;
	for (int Bits=32;Bits<=52;Bits+=4)
	{
		const int64 D=int64(1)<<Bits;
		const double N=End*D;
		if (FMath::Abs(N)>=double(MAX_int64)) break;
		const Input::FRational T{FMath::FloorToInt64(N),D};
		if (T>Left && T<Right && T.AsDouble()>L && T.AsDouble()<R)
		{
			const int64 G=std::gcd(T.Numerator,D);
			Out={T.Numerator/G,D/G};
			return true;
		}
	}
	return false;
}

double FSwitchTime::SignedNormal(const FRow& R,TConstArrayView<double> V)
{
	// Bilaterals are already condensed into Response. Do not use the
	// clamped unilateral multiplier as the continuation through zero.
	return R.Effective>0.?R.Impulse+(R.Target-R.Dot(V))/R.Effective:R.Impulse;
}

bool FSwitchTime::StickMargin(const FRow& N,const FRow& X,const FRow& Y,TConstArrayView<double> V,double& Margin)
{
	if (X.Effective<0. || Y.Effective<0. || X.Response.Num()!=V.Num() || Y.Response.Num()!=V.Num()) return false;
	double A=X.Effective,B=Y.Effective,C=X.Dot(Y.Response);
	double Rx=X.Target-X.Dot(V),Ry=Y.Target-Y.Dot(V);
	const double L=N.Dot(X.Response),M=N.Dot(Y.Response);
	const double R=N.Target-N.Dot(V);
	const double W=N.Effective+N.SoftSlope;
	if (!(W>0.)) return false;
	// Solve the *unclamped* two-component static branch after eliminating
	// its normal, including local pressure compliance. The physical solve
	// below remains responsible for all the other coupled reactions.
	A-=L*L/W;B-=M*M/W;C-=L*M/W;
	const double Speed=N.Compliant()?0.:R;
	Rx-=L*Speed/W;Ry-=M*Speed/W;
	const double Det=A*B-C*C;
	if (!(A>0. && B>0. && Det>1.e-13*A*B)) return false;
	const double Xp=(B*Rx-C*Ry)/Det,Yp=(A*Ry-C*Rx)/Det;
	const double Load=N.Impulse+(Speed-L*Xp-M*Yp)/W;
	Margin=N.MuStatic*Load-FMath::Sqrt(FMath::Square(X.Impulse+Xp)+FMath::Square(Y.Impulse+Yp));
	return true;
}

double FSwitchTime::EnvelopeLoss(const FJointEnvelope& E,double X0,double Y0,double X1,double Y1)
{
	// Linear drift between the two samples. A piecewise affine envelope
	// may be violated at an internal knot despite both endpoints passing.
	double Margin=E.Sign()*(Y0-E.Value(E.Find(X0),X0)),U=0.;
	auto Segment=[&](double Next,double D)
	{
		if (D<0.) return U+(Next-U)*FMath::Max(0.,Margin)/(Margin-D);
		U=Next; Margin=D; return 1.;
	};
	if (Margin<0.) return 0.;
	const bool Up=X1>X0;
	const int N=E.Knots.Num();
	if (X1!=X0) for (int I=0;I<N;++I)
	{
		const auto& K=E.Knots[Up?I:N-I-1];
		const double T=(K.X-X0)/(X1-X0);
		if (T<=0. || T>=1.) continue;
		const double R=Segment(T,E.Sign()*(Y0+T*(Y1-Y0)-K.Y));
		if (R<1.) return R;
	}
	return Segment(1.,E.Sign()*(Y1-E.Value(E.Find(X1),X1)));
}

void FSwitchTime::Consider(EKind Type,double Fraction,double Error)
{
	if (!(Fraction>0. && Fraction<1.)) return;
	++Probes[Type];Peak[Type]=FMath::Max(Peak[Type],Error);
	// An interpolated soft transition whose whole impulse remainder fits
	// the local error budget needs no extra physics knot. This estimate
	// never suppresses the sweep or relaxes a hard inequality.
	if (!(Error>1.)) return;
	if (Fraction<U) { if (Fraction<U-1.e-12) Mask=0; U=Fraction; }
	if (Fraction<=U+1.e-12) Mask|=1u<<Type;
}

// Error of representing a stop inside the interval by its constrained
// chord. Only the motion before the hit can be lost. A pressing load
// can have arbitrarily large *free* travel at an already seated stop.
// Retain a possible initial retreat along the same signed coordinate.
static double StopExcursion(double Gap,double InitialTravel,double Over,double T)
{
	return FMath::Min(Over*T,Gap+T*FMath::Max(0.,InitialTravel))*(1.-T);
}

void FSwitchTime::Boundary(const FRow& R,const FState& State,TConstArrayView<double> V,double H,double InvScale)
{
	if (R.Bilateral || R.J.IsEmpty()) return;
	if (R.Envelope)
	{
		const auto& E=R.Envelope->Original?*R.Envelope->Original:*R.Envelope;
		const int X=E.Input,Y=E.Output;
		const double X0=State.Q[X],Y0=State.Q[Y],X1=X0+H*V[X],Y1=Y0+H*V[Y];
		if (X0!=X1 && !E.Contains(E.Find(X0),X1))
		{
			// Constraints are enforced by the solver at both ends. Check
			// every intervening knot of the exact affine drift as well.
			double Bad=1.;
			for (const auto& K:E.Knots)
			{
				const double T=(K.X-X0)/(X1-X0);
				if (T>0. && T<Bad && E.Sign()*(Y0+T*(Y1-Y0)-K.Y)<-FMotionResolution::Distance) Bad=T;
			}
			if (Bad<1.)
			{
				const double FirstAt=EnvelopeLoss(E,X0,Y0,X1,Y1);
				Consider(Envelope,FirstAt>1.e-6?FirstAt:Bad,2.);
				return;
			}
		}
	}
	if (!(R.Impulse>0.) || R.Response.Num()!=V.Num()) return;
	// Remove the new stop on the old branch. If the drift is significant,
	// let the other reactions adjust. A change of branch reverts to a
	// local predictor. Every trial still needs its own full physical step.
	TArray<double> Change;
	auto Couple=[&](double Length)
	{
		return Branch && Length*InvScale>.001 && Branch->Without(R,Change);
	};
	if (R.Region)
	{
		const auto& E=*R.Region;
		double F0=1.,F1=1.,D0=0.,Correction2=0.;
		for (int I=0;I<E.Count;++I)
		{
			const int K=E.Column[I];
			const double X=State.Q[K]-E.Center[I];
			const double Y=X+H*(V[K]-R.Response[K]*R.Impulse);
			const double Inv=E.Inverse(I,X);
			Correction2+=FMath::Square(H*R.Response[K]*R.Impulse);
			F0-=FMath::Square(Inv*X); F1-=FMath::Square(Y*E.Inverse(I,Y));
			D0-=2.*H*Inv*Inv*X*State.V[K];
		}
		const bool Coupled=F0>2.e-8 && Couple(FMath::Sqrt(Correction2));
		if (Coupled)
		{
			F1=1.;Correction2=0.;
			for (int I=0;I<E.Count;++I)
			{
				const int K=E.Column[I];
				const double Y=State.Q[K]-E.Center[I]+H*(V[K]+Change[K]);
				F1-=FMath::Square(Y*E.Inverse(I,Y));
				Correction2+=FMath::Square(H*Change[K]);
			}
		}
		if (F0>2.e-8 && F1<0.)
		{
			double T=First(F0,D0,F1);
			TArray<double> Drift;
			if (Coupled && Time && FMath::Sqrt(Correction2)*InvScale*T*(1.-T)>.001 &&
				Time->Before(*Branch,R,Change,Drift))
			{
				double D1=0.;
				for (int I=0;I<E.Count;++I)
				{
					const int K=E.Column[I];
					const double Y=State.Q[K]-E.Center[I]+H*(V[K]+Change[K]);
					D1-=2.*H*FMath::Square(E.Inverse(I,Y))*Y*Drift[K];
				}
				bool Used=false;
				T=FDurationResponse::Guarded(T,F0,D0,F1,D1,H,Used);
				Slopes+=Used;
			}
			// The unbounded counterfactual can travel far past a stop
			// during a sustained load. Account for the actual remaining
			// chord to the resolved stop, including a possible reversal.
			double Remain2=0.;
			for (int I=0;I<E.Count;++I)
			{
				const int K=E.Column[I];
				const double Reversal=V[K]*State.V[K]<0.?FMath::Abs(State.V[K])*T:0.;
				Remain2+=FMath::Square(H*(FMath::Abs(V[K])+Reversal));
			}
			const double Excursion=FMath::Min(FMath::Sqrt(Correction2)*T,FMath::Sqrt(Remain2));
			Consider(Joint,T,Excursion*InvScale*(1.-T)/.001);
		}
	}
	else if (!R.Envelope && R.J.Num()==1 && R.Effective>0.)
	{
		const double Gap=-R.Target*H;
		if (Gap<FMotionResolution::Distance) return;
		double Over=H*(R.Target-R.Dot(V)+R.Impulse*R.Effective);
		const bool Coupled=Couple(Over);
		if (Coupled) Over=H*(R.Target-R.Dot(V)-R.Dot(Change));
		if (Over>0.)
		{
			double T=First(Gap,H*R.Dot(State.V),-Over);
			TArray<double> Drift;
			if (Coupled && Time && Over*InvScale*T*(1.-T)>.001 && Time->Before(*Branch,R,Change,Drift))
			{
				bool Used=false;
				T=FDurationResponse::Guarded(T,Gap,H*R.Dot(State.V),-Over,H*R.Dot(Drift),H,Used);
				Slopes+=Used;
			}
			Consider(Joint,T,StopExcursion(Gap,H*R.Dot(State.V),Over,T)*InvScale/.001);
		}
	}
}

void FSwitchTime::Surface(const FLoadSample& P,const FLoadPatch& Old,const FRow& N,TConstArrayView<double> V0,
	TConstArrayView<double> V,double H,double InvScale)
{
	if (N.Impact>0. || !(Old.Dt>0.) || Old.Impulse<=Old.Impact) return;
	const double W=FMath::Max(0.,N.Effective);
	const double FreeSpeed=N.Dot(V)-N.BoundarySpeed;
	const double OldForce=Old.Transmitted(H);
	// Remainder is estimated in the local normal velocity metric. Use it
	// to schedule the branch re-solve, never to discard its reaction.
	// Error uses the same material length as integration. A tiny facet
	// or a split of the render mesh cannot demand a faster global clock.
	const double Scale=.001/InvScale;
	if (N.Compliant())
	{
		const auto& Pad=N.Pad;
		const double Y=-Pad.Gap,X=Y-H*FreeSpeed;
		const double Stop=Pad.Law.Stroke;
		if (Y>0. && X<=0.)
			Consider(Compression,First(Y,-H*P.Incident,X),OldForce*H*H*W/Scale);
		if (Pad.Law.Damping>0. && N.Impulse==0.)
		{
			const double Begin=1.-Pad.Law.Damping*P.Incident;
			const double End=1.-Pad.Law.Damping*FreeSpeed;
			if (Begin>0. && End<0.) Consider(Compression,Begin/(Begin-End),OldForce*H*H*W/Scale);
		}
		if (Y<Stop && X>=Stop-FContactGeometry::DistanceEpsilon)
		{
			const double Excess=FMath::Max(0.,N.Impulse-Pad.Evaluate(FreeSpeed,H).Impulse);
			if (Excess>0.)
			{
				// Only the existing, loaded patch comes here. New impacts
				// and any actual growth past the stroke are swept separately.
				const double Gap=Stop-Y,Over=H*W*Excess;
				const double T=First(Gap,H*P.Incident,Stop-X-Over);
				Consider(Bottom,T,StopExcursion(Gap,H*P.Incident,Over,T)/Scale);
			}
		}
	}
	else if (N.Impulse<=0. && FreeSpeed>0. && W>0.)
	{
		double FreeW=0.;
		const double Trial=Branch && Branch->Mobility(N,FreeW)?
			(N.Target-N.Dot(V))/(FreeW*H):SignedNormal(N,V)/H;
		if (Trial<0.)
		{
			const double T=OldForce/(OldForce-Trial);
			Consider(Release,T,H*FreeSpeed*T/Scale);
		}
	}
	if (!(N.Impulse>0.) || !(N.MuStatic>0.) || N.Kinetic==Old.Kinetic) return;
	const auto& X=(&N)[1];
	const auto& Y=(&N)[2];
	double Margin=0.;
	if ((!Branch || !Branch->StaticMargin(N,Margin)) && !StickMargin(N,X,Y,V,Margin)) return;
	const double RateX=X.Dot(V)-X.BoundarySpeed,RateY=Y.Dot(V)-Y.BoundarySpeed;
	if (!Old.Kinetic)
	{
		const double Begin=(Old.MuStatic*Old.Impulse-Old.Shear.Size())/Old.Dt,End=Margin/H;
		if (Begin>0. && End<0.)
		{
			const double T=Begin/(Begin-End);
			Consider(Slip,T,H*FMath::Sqrt(RateX*RateX+RateY*RateY)*T*(1.-T)/Scale);
		}
	}
	else if (Margin>0.)
	{
		const FVector2D Prev(X.Dot(V0)-X.BoundarySpeed,Y.Dot(V0)-Y.BoundarySpeed);
		const double Speed=Prev.Size();
		if (Speed<1.e-10 || RateX*RateX+RateY*RateY>1.e-14) return;
		// Continue the kinetic branch to its directional zero, without
		// equating a change in the sampled material arm with slip.
		const double Friction=N.Mu*N.Impulse;
		const double SW=(X.Effective*Prev.X*Prev.X+Y.Effective*Prev.Y*Prev.Y+
			2.*X.Dot(Y.Response)*Prev.X*Prev.Y)/(Speed*Speed);
		const double FreeX=RateX-X.Effective*X.Impulse-X.Dot(Y.Response)*Y.Impulse;
		const double FreeY=RateY-Y.Effective*Y.Impulse-Y.Dot(X.Response)*X.Impulse;
		const double Projected=(FreeX*Prev.X+FreeY*Prev.Y)/Speed-SW*Friction;
		if (Projected<0. && SW>0. && Friction>0.)
		{
			const double T=Speed/(Speed-Projected);
			Consider(Stick,T,H*Speed*T/Scale);
		}
	}
}

void FSwitchStats::Add(const FSwitchTime& S,bool Cut)
{
	for (int I=0;I<FSwitchTime::Count;++I)
	{
		Observed[I]+=S.Probes[I];
		Refined[I]+=Cut && ((S.Mask>>I)&1u);
		Peak[I]=FMath::Max(Peak[I],S.Peak[I]);
	}
	if (S.Branch)
	{
		Conditioned+=S.Branch->Resolved;
		Local+=S.Branch->Probes-S.Branch->Resolved;
	}
	if (Cut && (S.Mask & (S.Mask-1))) ++Grouped;
	Slopes+=S.Slopes;
}

void FSwitchStats::Write(FJsonObject& Out) const
{
	const auto Obj=MakeShared<FJsonObject>();
	for (int I=0;I<FSwitchTime::Count;++I) if (Observed[I])
	{
		const auto Item=MakeShared<FJsonObject>();
		Item->SetNumberField(TEXT("probes"),double(Observed[I]));
		Item->SetNumberField(TEXT("refined"),double(Refined[I]));
		Item->SetNumberField(TEXT("peak_estimated_ratio"),Peak[I]);
		Obj->SetObjectField(FSwitchTime::Name(FSwitchTime::EKind(I)),Item);
	}
	if (Grouped) Obj->SetNumberField(TEXT("simultaneous"),double(Grouped));
	if (Conditioned) Obj->SetNumberField(TEXT("coupled_probes"),double(Conditioned));
	if (Slopes) Obj->SetNumberField(TEXT("duration_predictions"),double(Slopes));
	if (Local) Obj->SetNumberField(TEXT("local_fallbacks"),double(Local));
	if (Obj->Values.Num()) Out.SetObjectField(TEXT("switch_trials"),Obj);
}
}
