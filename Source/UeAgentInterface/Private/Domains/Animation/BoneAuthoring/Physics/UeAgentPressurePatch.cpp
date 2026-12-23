#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace
{
// Integrate in a fan about the closest point. Every ray is cut at the
// actual sphere/plane silhouette. A tiny cap wholly inside a large
// triangle cannot vanish just because no corner is inside it.
struct FMeasure
{
	double Force=0.,K=0.,Area=0.,Stored=0.;
	FVector Moment=FVector::ZeroVector;
	FMeasure& operator+=(const FMeasure& Other)
	{
		Force+=Other.Force; K+=Other.K; Area+=Other.Area;
		Moment+=Other.Moment; Stored+=Other.Stored;
		return *this;
	}
};
struct FChart
{
	const FPressureLaw& Law;
	FVector N;
	double Radius,Depth,Error=0.;
	FMeasure Ray(FVector Edge,double Weight) const
	{
		FMeasure M;
		const double Rise=FMath::Max(0.,Edge|N);
		const double Lateral=FMath::Max(0.,Edge.SizeSquared()-Rise*Rise);
		const double R=Radius-Depth;
		double Top=1.;
		if (Radius>0.)
		{
			const double C=Depth*(Radius+R);
			const double B=R*Rise;
			const double Den=FMath::Sqrt(B*B+C*(Lateral+Rise*Rise))+B;
			if (Den>0.) Top=FMath::Min(1.,C/Den);
		}
		else if (Rise>Depth) Top=Depth/Rise;
		M.Area=.5*Weight*Top*Top;
		// Positive Gauss weights keep elastic work and the tangent positive.
		constexpr double X[]={.0694318442029737,.330009478207572,.669990521792428,.930568155797026};
		constexpr double W[]={.173927422568727,.326072577431273,.326072577431273,.173927422568727};
		for (int K=0;K<4;++K)
		{
			const double T=X[K]*Top;
			const double Q=T*T*Lateral;
			const double Sag=Radius>0.?Q/(Radius+FMath::Sqrt(FMath::Max(0.,Radius*Radius-Q))):0.;
			const auto P=Law.Sample(Depth-T*Rise-Sag);
			const double A=T*Top*Weight*W[K];
			M.Force+=A*P.Pressure;
			M.K+=A*P.Slope;
			M.Stored+=A*P.Potential;
			M.Moment+=Edge*(T*A*P.Pressure);
		}
		return M;
	}
	FMeasure Integrate(FVector L,FVector R,double Area,const FMeasure& Base,int Level)
	{
		const FVector Mid=(L+R)*.5;
		const FMeasure A=Ray((L+Mid)*.5,Area*.5);
		const FMeasure B=Ray((R+Mid)*.5,Area*.5);
		FMeasure Sum=A;
		Sum+=B;
		const double Size=FMath::Max(L.Size(),R.Size());
		const double E=FMath::Max3(FMath::Abs(Base.Force-Sum.Force),
			(Base.Moment-Sum.Moment).Size()/FMath::Max(Size,1.e-10),
			FMath::Abs(Base.Stored-Sum.Stored)/Depth);
		if (Level<11 && E>1.e-8+2.e-3*Sum.Force)
		{
			Sum=Integrate(L,Mid,.5*Area,A,Level+1);
			Sum+=Integrate(Mid,R,.5*Area,B,Level+1);
		}
		else Error+=E;
		return Sum;
	}
};
}

bool IntegrateFace(const FPressureLaw& Law,const FVector (&V)[3],double Radius,FTouch& Contact)
{
	auto& W=Contact.Point;
	if (Radius>0. && Law.Stroke>=Radius) return false;
	// At first touch use a one-sided derivative of the expanding patch.
	const double D=FMath::Clamp(-W.Gap,FMath::Min(Law.Stroke,1.e-7),Law.Stroke);
	// A fan covers the projected face only when the chart origin is
	// inside that face. Taking unsigned wedges around a stale witness
	// otherwise invents area, even on a line or an edge-on triangle.
	const double Footprint=((V[1]-V[0])^(V[2]-V[0]))|W.N;
	if (FMath::Abs(Footprint)<=1.e-16) return false;
	FChart Chart{Law,W.N,Radius,D};
	FMeasure Total;
	for (int K=0;K<3;++K)
	{
		const auto A=V[K]-W.B,B=V[(K+1)%3]-W.B;
		const double Oriented=(A^B)|W.N;
		const double Area=FMath::Abs(Oriented);
		if (Area<=FMath::Max(1.e-16,1.e-11*FMath::Abs(Footprint))) continue;
		if (Oriented*Footprint<0.) return false;
		Total+=Chart.Integrate(A,B,Area,Chart.Ray((A+B)*.5,Area),0);
	}
	if (!(Total.Force>0.)) return false;
	const auto Tip=Law.Sample(D);
	const double Effective=Total.Force/Tip.Pressure;
	const double Rate=(Total.K-Effective*Tip.Slope)/Tip.Pressure;
	Contact.AreaSlope=FMath::Clamp(Rate,0.,Effective/D);
	Contact.Area=Effective-Contact.AreaSlope*D;
	Contact.CoveredArea=Total.Area;
	Contact.IntegrationError=Chart.Error;
	Contact.Stored=Total.Stored;
	// Move the force line to its centre of pressure. Preserve the original
	// extremal gap for the separate hard stop and for event location.
	const FVector Offset=Total.Moment/Total.Force;
	W.B+=Offset;
	const double Q=FMath::Max(0.,Offset.SizeSquared()-FMath::Square(Offset|W.N));
	const double Sag=Radius>0.?Q/(Radius+FMath::Sqrt(FMath::Max(0.,Radius*Radius-Q))):0.;
	W.A+=Offset-W.N*((Offset|W.N)+Sag);
	return true;
}

// Project the incident side along the bisector, keeping the original
// 3-D point through every clip. Depth and the corresponding point on V
// are affine, including when the pressure footprint cuts through an edge.
bool IntegrateFaces(const FPressureLaw& Law,const FVector (&U)[3],const FVector (&V)[3],
	int SignA,int SignB,const FVector* Incident,FTouch& Contact,bool Measure)
{
	if (!SignA || !SignB || !(Law.Stroke>0.)) return false;
	const FVector A=((U[1]-U[0])^(U[2]-U[0])).GetSafeNormal(1.e-30)*SignA;
	const FVector B=((V[1]-V[0])^(V[2]-V[0])).GetSafeNormal(1.e-30)*SignB;
	// Tangent, inverted or open charts have no certified inside.
	if (!((A|B)<0.)) return false;
	const FVector N=(A-B).GetSafeNormal();
	if (Incident && (*Incident|N)<=0.) return false;
	if (!Incident && Contact.Point.Gap>FContactGeometry::DistanceEpsilon) return false;
	const double Den=B|N;
	const auto Depth=[&](FVector X){return ((X-V[0])|B)/Den;};
	using FPolygon=TArray<FVector,TInlineAllocator<12>>;
	FPolygon Chart,Next;
	Chart.Append(U,3);
	auto Clip=[&](auto Signed)
	{
		if (Chart.Num()<3) return;
		Next.Reset();
		FVector Start=Chart.Last();
		double P=Signed(Start);
		for (auto End:Chart)
		{
			const double Q=Signed(End);
			if ((P<0. && Q>0.) || (P>0. && Q<0.))
				Next.Add(Start+(End-Start)*(P/(P-Q)));
			if (Q>=0.) Next.Add(End);
			Start=End;
			P=Q;
		}
		Swap(Chart,Next);
	};
	const double Side=Den*SignB;
	for (int I=0;I<3;++I)
	{
		const FVector Edge=V[(I+1)%3]-V[I],Base=V[I];
		Clip([&](FVector X){return Side*((Edge^(X-Base))|N);});
	}
	if (Chart.Num()<3) return false;
	double Peak=-DBL_MAX;
	FVector AtPeak=Chart[0];
	for (auto X:Chart)
	{
		const double D=Depth(X);
		if (D>Peak) { Peak=D; AtPeak=X; }
	}
	if (Peak<-FContactGeometry::DistanceEpsilon) return false;
	const FTouchPoint Deep{AtPeak,AtPeak-Peak*N,N,-Peak};
	if (!Measure) { Contact.Point=Deep;return true; }
	// Use a one-sided tangent at the first touch. The true gap, not
	// this differential, decides whether a pressure impulse exists.
	const double D=FMath::Clamp(Peak,FMath::Min(1.e-7,Law.Stroke),Law.Stroke);
	const auto Field=[&](FVector X){return Depth(X)+D-Peak;};
	Clip(Field);
	if (Chart.Num()<3) return false;
	FMeasure Total;
	double Defect=0.;
	// Degree-two triangle quadrature is exact for linear pressure,
	// its first moment and elastic energy. Refine curved pressure laws.
	auto Rule=[&](FVector X,FVector Y,FVector Z)
	{
		const double Weight=FMath::Abs(((Y-X)^(Z-X))|N)/6.;
		FMeasure M;
		if (!(Weight>0.)) return M;
		const auto Center=(X+Y+Z)/6.;
		for (const auto Q:{X,Y,Z})
		{
			const auto P=Center+.5*Q;
			const auto S=Law.Sample(Field(P));
			M.Force+=Weight*S.Pressure;
			M.K+=Weight*S.Slope;
			M.Area+=Weight;
			M.Stored+=Weight*S.Potential;
			M.Moment+=(P-AtPeak)*(Weight*S.Pressure);
		}
		return M;
	};
	auto Triangle=[&](auto&& Self,FVector X,FVector Y,FVector Z,FMeasure Coarse,int Level)->void
	{
		if (!(Coarse.Area>0.)) return;
		const FVector P=(X+Y)*.5,Q=(Y+Z)*.5,R=(Z+X)*.5;
		const FMeasure Part[]={Rule(X,P,R),Rule(P,Y,Q),Rule(Q,Z,R),Rule(P,Q,R)};
		FMeasure Fine;
		for (const auto& M:Part) Fine+=M;
		const double Len=FMath::Sqrt(FMath::Max3((Y-X).SizeSquared(),(Z-Y).SizeSquared(),(X-Z).SizeSquared()));
		const double Error=FMath::Max3(FMath::Abs(Coarse.Force-Fine.Force),
			(Coarse.Moment-Fine.Moment).Size()/FMath::Max(1.e-12,Len),FMath::Abs(Coarse.Stored-Fine.Stored)/D);
		if (Error<=FMath::Max(1.e-13,1.e-5*Fine.Force) || Level>=7)
		{
			Total+=Fine;
			Defect+=Error;
			return;
		}
		Self(Self,X,P,R,Part[0],Level+1);
		Self(Self,P,Y,Q,Part[1],Level+1);
		Self(Self,Q,Z,R,Part[2],Level+1);
		Self(Self,P,Q,R,Part[3],Level+1);
	};
	// A series pair has at most one interior saturation pressure.
	double Break=Law.Stroke;
	if (Law.Side[0]->Active() && Law.Side[1]->Active())
	{
		const double P=FMath::Min(Law.Side[0]->Pressure,Law.Side[1]->Pressure);
		Break=0.;
		for (const auto* C:Law.Side) Break+=C->Depth*FMath::Pow(P/C->Pressure,1./C->Exponent);
	}
	auto Add=[&]()
	{
		for (int I=2;I<Chart.Num();++I)
		{
			const FVector X=Chart[0],Y=Chart[I-1],Z=Chart[I];
			Triangle(Triangle,X,Y,Z,Rule(X,Y,Z),0);
		}
	};
	if (Break<D)
	{
		FPolygon Full=Chart;
		Clip([&](FVector X){return Break-Field(X);});
		Add();
		Chart=MoveTemp(Full);
		Clip([&](FVector X){return Field(X)-Break;});
	}
	Add();
	if (!(Total.Force>0. && Total.Area>1.e-16)) return false;
	const auto Tip=Law.Sample(D);
	const double Weight=Total.Force/Tip.Pressure;
	Contact.AreaSlope=FMath::Clamp((Total.K-Weight*Tip.Slope)/Tip.Pressure,0.,Weight/D);
	Contact.Area=FMath::Max(0.,Weight-Contact.AreaSlope*D);
	Contact.CoveredArea=Total.Area;
	Contact.IntegrationError=Defect;
	Contact.Stored=Total.Stored;
	const FVector Center=AtPeak+Total.Moment/Total.Force;
	Contact.Point={Center,Center-Depth(Center)*N,N,-Peak};
	return true;
}
}
