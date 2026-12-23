#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentResponseMetric.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace CalibrationMath
{
static double Product(TConstArrayView<double> A,TConstArrayView<double> B)
{
	double Dot=0.;
	for (int I=0;I<A.Num();++I) Dot+=A[I]*B[I];
	return Dot;
}
static void Remove(TArray<double>& A,TConstArrayView<double> B,double Dot)
{
	for (int I=0;I<A.Num();++I) A[I]-=Dot*B[I];
}
static void Symmetric(Control::FMobility& A)
{
	for (int R=1;R<3;++R) for (int C=0;C<R;++C)
		A.Matrix[R][C]=A.Matrix[C][R]=.5*(A.Matrix[R][C]+A.Matrix[C][R]);
	A.Invert(0.);
}
}

void FDrive::AcceptResponse()
{
	for (const auto& R:Trial)
	{
		if (auto* Prior=Accepted.FindByPredicate([&](const auto& P){return P.Track==R.Track && P.Part==R.Part && P.Source==R.Source;}))
			*Prior=R;
		else Accepted.Add(R);
	}
	Trial.Reset();
}

void FCoupledControl::FCalibration::Reset(const FModel& Model,const FState& State,const FStep& Frame,
	TConstArrayView<FRow> Rows)
{
	using namespace CalibrationMath;
	Supports.Reset();
	FreeMass=&Frame;
	// Factor M at the very same left state. A zero step removes the
	// implicit spring/damper terms; no velocity is advanced here.
	if (Model.Elements.Num() || Model.Axes.ContainsByPredicate([](const auto& A){return A.K!=0. || A.D!=0.;}))
	{
		if (!Mass) Mass=MakeUnique<FStep>();
		FreeMass=Mass->FactorInertia(Model,State,Zero,Rows)?Mass.Get():nullptr;
	}
	if (!FreeMass) return;
	auto Add=[&](const FRow& Row)
	{
		if (Row.J.IsEmpty() || Supports.Num()>=State.V.Num()) return;
		FBasis B;
		B.Normal.Init(0.,State.V.Num());
		for (const auto& E:Row.J) B.Normal[E.Column]+=E.Value;
		B.Impulse=B.Normal;
		FreeMass->Solve(Model,B.Impulse);
		const double Scale=Product(B.Normal,B.Impulse);
		// Paired Gram-Schmidt in the physical inverse-mass metric.
		for (int Pass=0;Pass<2;++Pass) for (const auto& U:Supports)
		{
			const double C=Product(U.Normal,B.Impulse);
			Remove(B.Impulse,U.Impulse,C);
			Remove(B.Normal,U.Normal,C);
		}
		const double D=Product(B.Normal,B.Impulse);
		if (!(D>0. && D>Scale*1.e-12)) return;
		const double Z=1./FMath::Sqrt(D);
		for (double& X:B.Normal) X*=Z;
		for (double& X:B.Impulse) X*=Z;
		Supports.Add(MoveTemp(B));
	};
	for (int K=0;K<Rows.Num();++K)
	{
		const auto& R=Rows[K];
		if (R.Category==FRow::ECategory::Contact && !R.Arrival && !R.Compliant() && R.Seed>0.)
		{
			if (R.Dot(State.V)-R.BoundarySpeed>1.e-6) continue;
			Add(R);
			if (!R.Kinetic && R.MuStatic>0. && K+2<Rows.Num() &&
				Rows[K+1].Category==FRow::ECategory::Friction && Rows[K+2].Category==FRow::ECategory::Friction &&
				FMath::Square(Rows[K+1].Seed)+FMath::Square(Rows[K+2].Seed)<FMath::Square(.95*R.MuStatic*R.Seed) &&
				FMath::Square(Rows[K+1].Dot(State.V)-Rows[K+1].BoundarySpeed)+
				FMath::Square(Rows[K+2].Dot(State.V)-Rows[K+2].BoundarySpeed)<1.e-12)
			{
				Add(Rows[K+1]); Add(Rows[K+2]);
			}
		}
	}
}
void FCoupledControl::FCalibration::Project(TArray<double>& Column) const
{
	using namespace CalibrationMath;
	for (const auto& U:Supports) Remove(Column,U.Impulse,Product(U.Normal,Column));
}

bool FCoupledControl::FCalibration::Evaluate(FCoupledControl& Control,FDrive& Drive,const FDrive::FSignal& Task,int First,int Offset,int Source)
{
	using namespace CalibrationMath;
	const auto& Law=Source==INDEX_NONE?Task.Auto:Drive.Motors[Source].Profile.Automatic;
	auto Matches=[&](const auto& S){return S.Track==Task.Track && S.Part==Task.Part && S.Source==Source;};
	const auto* Old=Drive.Accepted.FindByPredicate(Matches);
	const double T=Law.Settle>0.?Law.Settle:(Task.Span>0.?Task.Span:(Old?Old->Time:0.));
	if (!FreeMass || !(T>0.)) return false;
	struct FMap
	{
		int M;
		FVector Force=FVector::ZeroVector,Scaled=FVector::ZeroVector,Free=FVector::ZeroVector,Loaded=FVector::ZeroVector;
	};
	TArray<FMap,TInlineAllocator<12>> Map;
	// J includes every measured degree. Only an authorized transmission
	// contributes actuator columns, including its actual bystander gears.
	for (int I=Task.First;I<Task.Last;++I)
	{
		const auto& A=Drive.Observations[I];
		if (!A.Authorized) continue;
		bool Receives=true;
		if (Source!=INDEX_NONE)
		{
			const int Profile=Drive.Ports[Task.Port].GainSource[A.Axis];
			if (Profile<0) continue;
			const auto& Rule=Drive.Motors[Profile].Profile.Automatic;
			if (!Rule.Enabled) continue;
			// Each law sees the same total auto-authorized response. Only
			// its own gears receive this law's contribution to virtual work.
			Receives=Rule==Law;
		}
		for (const auto& X:Drive.Ports[Task.Port].Projection[A.Axis])
		{
			const int M=Offset+X.Motor;
			const auto& Motor=Control.All[M];
			if (!(Motor.Low<Motor.High)) continue;
			auto* Entry=Map.FindByPredicate([M](const auto& V){return V.M==M;});
			if (!Entry) {Entry=&Map.AddDefaulted_GetRef();Entry->M=M;}
			Entry->Force+=X.Factor*A.J;
			if (Receives) Entry->Scaled+=X.Factor*(Task.Secondary?1.:Drive.Modulation[A.Axis])*A.J;
		}
	}
	auto& Out=Drive.Trial.AddDefaulted_GetRef();
	Out.Track=Task.Track;Out.Part=Task.Part;Out.Time=T;Out.Support=Supports.Num();Out.Source=Source;
	Out.ObservationFrame=Task.ObservationFrame;
	if (!Map.Num()) return true;
	Control::FMobility FreeMetric;
	for (int K=0;K<3;++K)
	{
		auto& Column=Control.Work;
		Column.Init(0.,Control.State->V.Num());
		bool Nonzero=false;
		for (int I=Task.First;I<Task.Last;++I)
		{
			const auto& A=Drive.Observations[I];
			Column[A.Axis]+=A.J[K];
			Nonzero|=A.J[K]!=0.;
		}
		if (!Nonzero) continue;
		// The nominal gain is determined by inertia before any lock.
		// Solve() projects anchors and can leave only roundoff in a
		// locked direction. Inverting that residual invents huge gains
		// that survive release through the response filter.
		FreeMass->InvertFreeMass(*Control.Model,Column);
		for (int I=Task.First;I<Task.Last;++I)
		{
			const auto& A=Drive.Observations[I];
			Out.FreeCompliance+=A.J[K]*Column[A.Axis];
		}
		auto Transpose=[&](FMap& E)
		{
			const auto& A=Control.All[E.M];
			double Work=0.;
			for (const auto& G:A.Owner->Motors[A.Index].Gears) Work+=G.Ratio*Column[G.Coordinate];
			return Work*A.Rating;
		};
		for (auto& E:Map) E.Free[K]=Transpose(E);
		for (const auto& Anchor:FreeMass->Anchors) Anchor.AddTo(Column,-Anchor.Read(Column));
		Project(Column);
		for (auto& E:Map)
		{
			E.Loaded[K]=Transpose(E);
			for (int J=0;J<3;++J)
			{
				FreeMetric.Matrix[K][J]+=E.Free[K]*E.Force[J];
			}
		}
	}
	Symmetric(FreeMetric);
	const double W=4.74386451839058/T;
	const FVector Intent=Task.Error*W+2.*Law.Damping*Task.Rate;
	const double Blend=Law.Blend>=0.?Law.Blend:T*.25;
	Out.Beta=Old && Blend>0.?1.-FMath::Exp(-Control.H/Blend):1.;
	for (int I=0;I<3;++I)
	{
		const FVector Axis=FreeMetric.Axis[I];
		const double Gamma=FreeMetric.Matrix[I][I];
		if (!(Gamma>0. && FreeMetric.Inertia[I]>0.)) continue;
		const double Sign=(Intent|Axis)<0.?-1.:1.;
		double FreeBound=0.,LoadedBound=0.,Measured=0.,Scale=0.;
		for (const auto& E:Map)
		{
			const auto& A=Control.All[E.M];
			const double Committed=FMath::Clamp(Control.Input[E.M],A.Low,A.High);
			auto Bound=[&](double U){return FMath::Max(Sign*U*(A.Low-Committed),Sign*U*(A.High-Committed));};
			FreeBound+=Bound(E.Free|Axis);
			LoadedBound+=Bound(E.Loaded|Axis);
			Measured+=(E.Loaded|Axis)*(E.Force|Axis);
			Scale+=E.Free.Size()*E.Force.Size();
		}
		if (!(FreeBound>0.) || Gamma<=1.49e-8*Scale) { ++Out.Blocked;continue; }
		const double Ref=1./Gamma;
		const bool Supported=LoadedBound>0. && Measured>1.49e-8*Gamma;
		// On a blocked direction retain the free request, including pressing
		// against a stop. An active support never raises the free-space cap.
		const double Gain=Supported?FMath::Min(Ref,1./Measured):Ref;
		if (!Supported) ++Out.Blocked;
		Out.FreeMass=FMath::Max(Out.FreeMass,Ref);
		Out.LoadedMass=FMath::Max(Out.LoadedMass,Gain);
		Out.Capacity=FMath::Max(Out.Capacity,LoadedBound);
		++Out.Rank;
		for (int K=0;K<3;++K)
		{
			const FVector A=Axis*(Gain*Axis[K]);
			Out.P[K]+=A*(W*W);
			Out.V[K]+=A*(2.*Law.Damping*W);
		}
	}
	if (Old)
	{
		// Basis maps the observation coordinates to inertial coordinates.
		// A contact-normal scalar or a joint coordinate is a 1-d chart,
		// not the X projection of a spatial tensor. Those store identity.
		const FQuat R=(Out.ObservationFrame.Inverse()*Old->ObservationFrame).GetNormalized();
		const bool Same=R.X==0. && R.Y==0. && R.Z==0.;
		const double Alpha=Out.Rank?Out.Beta:0.;
		for (int I=0;I<3;++I)
		{
			FVector E(0.);E[I]=1.;
			const FVector U=R.UnrotateVector(E);
			auto Mix=[&](const FVector* Prev,FVector& Next)
			{
				const FVector Value=Same?Prev[I]:R.RotateVector(FResponseSample::Apply(Prev,U));
				Next=Value+Alpha*(Next-Value);
			};
			Mix(Old->P,Out.P[I]);
			Mix(Old->V,Out.V[I]);
		}
	}
	for (const auto& E:Map)
	{
		const FVector X=E.Scaled*Task.Weight;
		const FVector K=Task.RateOnly?FVector::ZeroVector:FResponseSample::Apply(Out.P,X);
		const FVector D=FResponseSample::Apply(Out.V,X);
		if (Task.Secondary && Task.Supply!=0.) Control.Reserve[E.M]+=X.X*Task.Supply;
		if (K.IsZero() && D.IsZero()) continue;
		int I=First;
		while (I<Control.Returns.Num() && Control.Returns[I].Motor!=E.M) ++I;
		if (I==Control.Returns.Num()) Control.Returns.Add({E.M,K,D});
		else { Control.Returns[I].Stiffness+=K; Control.Returns[I].Damping+=D; }
	}
	return Control.Returns.Num()>=First;
}
}
