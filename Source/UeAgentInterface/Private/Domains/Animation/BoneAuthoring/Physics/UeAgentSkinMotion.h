#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FScene;

// Derivatives are with respect to the fraction of ONE candidate duration.
// No duration or shortest-angle inferred from a rendered animation key.
struct FTrialMotion
{
	struct FArc
	{
		int32 Parent=INDEX_NONE;
		FQuat Base=FQuat::Identity,Chart=FQuat::Identity;
		FVector P=FVector::ZeroVector,DP=FVector::ZeroVector,Scale=FVector::OneVector;
		FVector Q=FVector::ZeroVector,DQ=FVector::ZeroVector;
		double Spin=0.,AngularAccel=0.,Accel=0.,Speed=0.;
		// Parent-relative bounds already evaluated in Build. A skinned
		// span may visit this arc in many different relative charts.
		double Turn=0.,Shift=0.,Reach=0.;
		bool Tangent=false,Ball=false;
		FQuat StartRotation=FQuat::Identity;
		bool ConstantRotation=false;
		double Error(double WorldArm) const
		{
			return .125*(Accel+(AngularAccel+Spin*Spin)*WorldArm);
		}
		FTransform Local(double T) const
		{
			if (ConstantRotation) return FTransform(StartRotation,P+T*DP,Scale);
			FVector V=Q+T*DQ;
			const double Twist=V.X;
			if (Ball) V.X=0.;
			FQuat Delta=Tangent ? ExpRotation(T*DQ)*StartRotation : ExpRotation(V);
			if (Ball) Delta=Delta*FQuat(FVector::XAxisVector,Twist);
			return FTransform((Base*Delta*Chart).GetNormalized(),P+T*DP,Scale);
		}
	};
	// The same motion can be sampled by many independently scheduled pairs.
	uint64 Generation=0;
	TArray<FArc> Arcs;
	TArray<double> Initial;
	TArray<double> Sag;
	FTransform Pose(int Node,double Fraction) const
	{
		const auto& A=Arcs[Node];
		return A.Parent<0 ? A.Local(Fraction) : A.Local(Fraction)*Pose(A.Parent,Fraction);
	}
	void Build(const FScene& Scene,TConstArrayView<FTransform> Start,double H);
};

// Signed distance along a fixed separating direction has a conservative
// endpoint chord bound also for changing support features. Its minimum
// is computed without subtracting two nearly equal roots.
inline double ChordMinimum(double L,double R,double Sag)
{
	if (Sag<=0. || FMath::Abs(R-L)>=4.*Sag) return FMath::Min(L,R);
	const double A=.5-(R-L)/(8.*Sag);
	return L+A*((R-L)-4.*Sag*(1.-A));
}

// Signed distance of one material point against a fixed supporting plane.
// A face minimum switches vertices as it rolls. Keep the release state per
// material vertex, including vertices initially hidden by another corner.
template<class FDistance,class FStop>
double TracePointPlane(double H,double V,double Sag,double Band,double Left,double Right,FDistance&& Gap,FStop&& Stop)
{
	bool Released=Left>Band;
	constexpr double Guard=1.e-12;
	double Found=1.;
	int32 Visits=0;
	auto Visit=[&](auto&& Self,double A,double B,double X,double Y)->bool
	{
		const double Width=B-A;
		if ((++Visits&63)==0 && Stop()) return true;
		const double Bend=Sag*Width*Width+1.e-13;
		// A strictly positive lower bound excludes contact even if the
		// endpoint was deliberately placed inside the numerical band.
		if (!Released && -ChordMinimum(-X,-Y,Bend)<=Band) return false;
		if (ChordMinimum(X,Y,Bend)>Guard)
		{
			if (Released || X>Band || Y>Band || Bend<=Guard)
			{
				Released=true;
				return false;
			}
		}
		if (Released && X<=Guard) { Found=A; return true; }
		const double M=.5*(A+B);
		if ((H*Width<=1.e-9 && V*Width<=Band*.125) || M==A || M==B)
		{
			if (Released)
			{
				Found=Y<=Guard && X>Y ? A+Width*X/(X-Y) : B;
				return true;
			}
			Released=Y>Band;
			return false;
		}
		const double D=Gap(M);
		return Self(Self,A,M,X,D) || Self(Self,M,B,D,Y);
	};
	Visit(Visit,0.,1.,Left,Right);
	return Found;
}

// Isolate the earliest encounter on the physical path. Sample() calls FK,
// not interpolation of endpoint mesh positions. Project() returns a lower
// support gap along a fixed unit vector. Cover() gives the deviation of a
// legal interpolated pair of material points from its chord (upper bound).
// A nonzero result always identifies an actual sampled point in the band.
template<class FSample,class FQuery,class FProject,class FCover,class FClosed,class FStop,class FAxis=std::nullptr_t>
bool TraceEncounter(double Speed,double Sag,double Band,const FSample& First,
	const FSample& Last,FQuery&& Sample,FProject&& Project,FCover&& Cover,FClosed&& Closed,FStop&& Stop,FSample& Found,
	FAxis AxisAt=nullptr)
{
	bool Outside=First.W.Gap>Band;
	const auto Normal=[&](const FSample& P)
	{
		if constexpr (std::is_same_v<FAxis,std::nullptr_t>) return P.W.N;
		else return AxisAt(P);
	};
	const auto Down=[&](const FSample& A,const FSample& B,double Deviation,FVector Axis,double Threshold=1.e-12)
	{
		return Axis.SizeSquared()>.5 && ChordMinimum(Project(A,Axis),Project(B,Axis),Deviation)>Threshold;
	};
	int Count=0;
	auto Visit=[&](auto&& Self,const FSample& A,const FSample& B)->bool
	{
		const double Dt=B.T-A.T;
		if (!(Dt>0.) || ((++Count&63)==0 && Stop())) return false;
		const double Deviation=Sag*Dt*Dt+1.e-13;
		if (Outside)
		{
			if (A.W.Gap<=Band*.25) {Found=A;return true;}
			if (Down(A,B,Deviation,Normal(A)) || Down(A,B,Deviation,Normal(B))) return false;
		}
		else
		{
			// Only this local feature is in contact. A separating and
			// re-entering feature cannot use the sustained-load shortcut.
			const double Far=FMath::Max(A.W.Gap,B.W.Gap);
			if (Far<=Band && Far+Deviation+Cover(A,B)<=Band) return false;
			if (Far<=Band && Far+.5*Speed*Dt<=Band) return false;
			if (Far<=1.e-11 && Closed(A,B,Deviation)) return false;
			// Positive support over the whole interval excludes physical
			// re-entry, even when the minimum hovers on the band boundary.
			// Preserve a possible release for the following interval.
			if (Down(A,B,Deviation,Normal(B),B.W.Gap>Band?1.e-12:Band*.5))
			{
				Outside=true;
				return false;
			}
		}
		const double Half=A.T+.5*Dt;
		// Speed bounds relative travel over normalized time. Once the entire
		// interval fits inside the contact hysteresis it cannot contain both a
		// release and a new impact. Bound position error, not clock precision.
		if (Speed*Dt<=Band*.125 || Half<=A.T || Half>=B.T)
		{
			if (Outside && B.W.Gap<=Band*.5) { Found=B; return true; }
			if (B.W.Gap>Band) Outside=true;
			return false;
		}
		FSample Middle;
		Sample(Half,Middle);
		return Self(Self,A,Middle) || Self(Self,Middle,B);
	};
	return Visit(Visit,First,Last);
}
}
