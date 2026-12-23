#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentWindowDynamics.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Use the pullback of each approaching observation through the physical
// inverse mass and the actual transmission. Separate early and late
// command supports: a late-only proposal must have a measured response
// of its own rather than truncating a global direction after the fact.
// Orthonormalize in the exact coefficient ordering used by Allocate.
void FArrivalSweep::Start(const FCoupledControl& Drive,const FCommandMap& Map,const FCommandWindow& Control,
	double At,TConstArrayView<FObservationRow> Aim)
{
	if (Basis || Map.Columns.IsEmpty() || Control.Nodes.Num()<3 || Aim.IsEmpty()) return;
	const int N=Drive.Model->Axes.Num(),M=Drive.All.Num();
	auto B=MakeShared<FColumns>();
	B->Width=Control.Values.Num();
	if (!M || M!=Control.Width || B->Width!=M*Control.Nodes.Num()) return;
	double First=Control.End;
	for (const auto& A:Aim) if (A.Weight>0.) First=FMath::Min(First,At+A.Weight);
	int Tail=0;
	// The left boundary of each hat is the preceding knot. Choose an
	// interior cut before the first observation, with variables on both
	// sides. Respect even a very short, nonuniform event interval.
	double Nearest=DBL_MAX;
	for (int I=2;I+1<Control.Nodes.Num() && Control.Nodes[I-1]<First;++I)
	{
		const double Gap=FMath::Abs(Control.Nodes[I-1]-.5*(At+First));
		if (Gap<Nearest) {Nearest=Gap;Tail=I;}
	}
	B->Tail=Tail*M;
	TArray<double> Accel,Effort,Spatial;
	auto Add=[&](double End,int Moment)
	{
		TArray<double> V;
		V.Init(0.,B->Width);
		double Norm=0.;
		for (int I=1;I+1<Control.Nodes.Num();++I)
		{
			if (Control.Nodes[I-1]>=End || Control.Nodes[I+1]<=At) continue;
			const double S=FMath::Clamp((Control.Nodes[I]-At)/FMath::Max(End-At,1.e-12),0.,1.);
			const double W=Tail?double((I>=Tail)==bool(Moment)):(Moment?2.*S-1.:1.);
			for (int J=0;J<M;++J)
			{
				V[I*M+J]=Spatial[J]*W;
				Norm+=FMath::Square(V[I*M+J]);
			}
		}
		if (!(Norm>1.e-26) || !FMath::IsFinite(Norm)) return;
		for (int Pass=0;Pass<2;++Pass) for (const auto& Q:B->Q)
		{
			double Dot=0.;
			for (int I=0;I<V.Num();++I) Dot+=Q[I]*V[I];
			for (int I=0;I<V.Num();++I) V[I]-=Q[I]*Dot;
		}
		double Left=0.;
		for (double X:V) Left+=X*X;
		if (!(Left>Norm*1.e-12)) return;
		const double Scale=1./FMath::Sqrt(Left);
		for (double& X:V) X*=Scale;
		B->Starts.Add(Tail && Moment?Control.Nodes[Tail-1]:At);
		B->Q.Add(MoveTemp(V));
	};
	for (const auto& A:Aim)
	{
		if (Input::FNativePhase::Cancelled()) return;
		Accel.Init(0.,N);
		for (auto E:A.J) if (Accel.IsValidIndex(E.Column)) Accel[E.Column]+=E.Value;
		Drive.Step->Solve(*Drive.Model,Accel);
		Effort.Init(0.,M);
		for (int I=0;I<M;++I)
		{
			const auto& D=Drive.All[I];
			for (const auto& G:D.Owner->Motors[D.Index].Gears)
				Effort[I]+=D.Rating*G.Ratio*Accel[G.Coordinate];
		}
		Spatial.Init(0.,M);
		for (const auto& C:Map.Columns)
			for (int I=0;I<M;++I) Spatial[C.Motor]+=C.Direction[I]*Effort[I];
		Add(At+A.Weight,0);
		Add(At+A.Weight,1);
	}
	if (B->Q.IsEmpty()) return;
	Basis=B;
	State.SetNum(B->Q.Num());
	for (auto& V:State) V.Init(0.,2*N);
	Reduced.AddZeroed(Value.Num()*State.Num());
}

void FArrivalSweep::Observe(TConstArrayView<FObservationRow> Rows)
{
	for (const auto& R:Rows)
	{
		Value.Add(R.Value);
		for (const auto& X:State) Reduced.Add(R.Dot(X));
	}
}

bool FArrivalSweep::Expand(int Width,TArray<double>& Jacobian) const
{
	if (!Basis || Width!=Basis->Width || Value.IsEmpty() || Reduced.Num()!=Value.Num()*State.Num()) return false;
	Jacobian.Init(0.,Width*Value.Num());
	for (int R=0;R<Value.Num();++R)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		for (int K=0;K<State.Num();++K)
		{
			const double Gain=Reduced[R*State.Num()+K];
			if (!FMath::IsFinite(Gain)) return false;
			if (Gain!=0.) for (int J=0;J<Width;++J)
				Jacobian[R*Width+J]+=Gain*Basis->Q[K][J];
		}
	}
	return true;
}

bool FArrivalSweep::Multiply(TConstArrayView<double> U,TArray<double>& Out,bool Baseline,double& Energy) const
{
	if (!Basis || U.Num()!=Basis->Width || Reduced.Num()!=Value.Num()*State.Num()) return false;
	TArray<double> Input,Result;
	Input.Init(0.,State.Num());Result.Init(0.,State.Num());
	for (int K=0;K<State.Num();++K)
		for (int J=0;J<U.Num();++J) Input[K]+=Basis->Q[K][J]*U[J];
	Energy=0.;
	for (int R=0;R<Value.Num();++R)
	{
		double V=Baseline?Value[R]:0.;
		for (int K=0;K<State.Num();++K) V+=Reduced[R*State.Num()+K]*Input[K];
		Energy+=V*V;
		for (int K=0;K<State.Num();++K) Result[K]+=Reduced[R*State.Num()+K]*V;
	}
	Out.Init(0.,U.Num());
	for (int K=0;K<State.Num();++K)
		for (int J=0;J<U.Num();++J) Out[J]+=Basis->Q[K][J]*Result[K];
	return FMath::IsFinite(Energy);
}

int64 FArrivalSweep::Bytes() const
{
	int64 B=sizeof(*this)+State.GetAllocatedSize()+Value.GetAllocatedSize()+Reduced.GetAllocatedSize();
	for (const auto& X:State) B+=X.GetAllocatedSize();
	if (Basis)
	{
		B+=sizeof(FColumns)+Basis->Q.GetAllocatedSize()+Basis->Starts.GetAllocatedSize();
		for (const auto& C:Basis->Q) B+=C.GetAllocatedSize();
	}
	return B;
}
}
