#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPairClock.h"
#include "Algo/Sort.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
double FPairClock::Before(double Budget,double Speed,double Acceleration,double Horizon)
{
	if (!(Budget>0.) || !(Horizon>0.) || !(Speed>=0.) || !(Acceleration>=0.)) return 0.;
	if (Speed==0. && Acceleration==0.) return Horizon;
	const double T=2.*Budget/(Speed+FMath::Sqrt(Speed*Speed+2.*Acceleration*Budget));
	return FMath::Max(0.,FMath::Min(Horizon,T*(1.-8.*DBL_EPSILON)));
}

double FPairClock::Margin(FVector Bary,const FVector (&P)[3])
{
	const double Twice=((P[1]-P[0])^(P[2]-P[0])).Size();
	double M=DBL_MAX;
	for (int I=0;I<3;++I)
	{
		const double Base=FVector::Distance(P[(I+1)%3],P[(I+2)%3]);
		if (Base<=1.e-12) return 0.;
		M=FMath::Min(M,Twice*Bary[I]/Base);
	}
	return FMath::Max(0.,M);
}
double FPairClock::NormalRate(const FVector (&P)[3],const FVector (&Velocity)[3])
{
	const FVector A=P[1]-P[0],B=P[2]-P[0];
	const double Base=(A^B).Size();
	if (!(Base>1.e-20)) return DBL_MAX;
	return ((Velocity[1]-Velocity[0]).Size()*B.Size()+(Velocity[2]-Velocity[0]).Size()*A.Size())/Base;
}

static double BoxArea(const FBox& B)
{
	const FVector D=B.GetSize();
	return D.X*D.Y+D.Y*D.Z+D.Z*D.X;
}

int FPairClock::Build(int I,int J,int Parent)
{
	const int Id=Tree.AddDefaulted();
	FBox Box(ForceInit);
	for (int K=I;K<J;++K) Box+=Groups[Order[K]].Bounds;
	Tree[Id].Box=Box;Tree[Id].Parent=Parent;
	Area+=BoxArea(Box);
	if (I+1==J)
	{
		Tree[Id].Part=Order[I];
		Groups[Order[I]].Node=Id;
		return Id;
	}
	const auto Size=Box.GetSize();
	const int Axis=Size.X>=FMath::Max(Size.Y,Size.Z)?0:Size.Y>=Size.Z?1:2;
	Algo::Sort(MakeArrayView(Order.GetData()+I,J-I),[&](int A,int B)
	{
		const double X=Groups[A].Bounds.GetCenter()[Axis],Y=Groups[B].Bounds.GetCenter()[Axis];
		return X==Y?A<B:X<Y;
	});
	const int Mid=I+(J-I)/2;
	const int A=Build(I,Mid,Id),B=Build(Mid,J,Id);
	Tree[Id].A=A;Tree[Id].B=B;
	return Id;
}

void FPairClock::Attach(int I)
{
	auto& L=Groups[I];
	for (int K:L.Near) Groups[K].Near.RemoveSingleSwap(I,EAllowShrinking::No);
	L.Near.Reset();
	Work.Reset();
	Work.Add(0);
	while (Work.Num())
	{
		const int Id=Work.Pop(EAllowShrinking::No);
		const auto& N=Tree[Id];
		++Visited;
		if (!N.Box.Intersect(L.Bounds)) continue;
		if (N.Part<0) { Work.Add(N.A);Work.Add(N.B); }
		else if (N.Part!=I)
		{
			L.Near.Add(N.Part);
			Groups[N.Part].Near.Add(I);
		}
	}
}
static FBox PadFor(const FBox& B,double Extra)
{
	// The pad is purely a scheduling budget. No force, witness or
	// manoeuvre limit depends on its size.
	const double Size=FMath::Max(1.e-6,B.GetExtent().GetMax());
	return B.ExpandBy(FMath::Clamp(Extra,.0625*Size,.5*Size));
}
void FPairClock::Reset(TConstArrayView<FSupportEntry> Bounds,int Count)
{
	++Restarts;
	Groups.Reset();Groups.SetNum(Count);
	Tree.Reset();Tree.Reserve(2*Bounds.Num());
	Order.Reset();Due.Reset();
	for (const auto& B:Bounds)
	{
		Order.Add(B.Index);
		auto& G=Groups[B.Index];
		G.Bounds=PadFor(FBox(B.Lo,B.Hi),0.);
	}
	Area=0.;
	Build(0,Order.Num(),-1);
	BuiltArea=Area;
	for (int I:Order) Attach(I);
}

void FPairClock::Pairs(TConstArrayView<FSupportEntry> Bounds,int Count,double H,TFunctionRef<void(int,int)> Visit,TConstArrayView<int32> Planes)
{
	if (Bounds.IsEmpty()) return;
	bool Fresh=Groups.Num()!=Count || Order.Num()!=Bounds.Num() || Area>2.*BuiltArea;
	if (!Fresh) for (auto& B:Bounds) if (Groups[B.Index].Node<0) {Fresh=true;break;}
	if (Fresh) Reset(Bounds,Count);
	Sequence.SetNumUninitialized(Count,EAllowShrinking::No);
	for (int I=0;I<Bounds.Num();++I) Sequence[Bounds[I].Index]=I;
	// Alarms order rechecks. Containment of the actual proposed envelope
	// is still required even for a stationary group after a new impulse.
	Time+=FMath::Max(0.,H);
	auto Check=[&](int I)
	{
		const auto& B=Bounds[Sequence[I]];
		auto& G=Groups[I];
		const FBox Actual(B.Lo,B.Hi);
		if (G.Bounds.IsInsideOrOn(Actual.Min) && G.Bounds.IsInsideOrOn(Actual.Max)) { ++Valid;return; }
		const FVector Travel=(Actual.GetCenter()-G.Bounds.GetCenter()).GetAbs();
		if (Time<G.Expiry) ++Early;
		++Expired;
		const double Step=Travel.GetMax();
		const double Elapsed=Time-G.Charged;
		G.Speed=Elapsed>0.?Step/Elapsed:0.;
		G.Charged=Time;
		G.Bounds=PadFor(Actual,2.*Step);
		const double Left=(G.Bounds.Max-Actual.Max).GetMin();
		G.Expiry=Time+Before(Left,G.Speed,0.,.25);
		++G.Ticket;
		Due.HeapPush(FAlarm{G.Expiry,I,G.Ticket});
		for (int Id=G.Node;Id>=0;Id=Tree[Id].Parent)
		{
			auto& N=Tree[Id];
			const FBox Proposed=N.Part>=0?G.Bounds:Tree[N.A].Box+Tree[N.B].Box;
			if (N.Box.Min==Proposed.Min && N.Box.Max==Proposed.Max) break;
			Area+=BoxArea(Proposed)-BoxArea(N.Box);
			N.Box=Proposed;
		}
		Attach(I);
	};
	TBitArray<TInlineAllocator<16>> Checked(false,Count);
	while (Due.Num() && Due.HeapTop().Time<=Time)
	{
		FAlarm A;
		Due.HeapPop(A,EAllowShrinking::No);
		auto& G=Groups[A.Index];
		if (A.Ticket!=G.Ticket || Checked[A.Index]) continue;
		Check(A.Index);
		Checked[A.Index]=true;
	}
	for (const auto& B:Bounds) if (!Checked[B.Index]) Check(B.Index);
	if (Due.Num()>3*Count)
	{
		Due.Reset();
		for (int I:Order) if (Groups[I].Expiry>Time) Due.HeapPush(FAlarm{Groups[I].Expiry,I,Groups[I].Ticket});
	}
	int64 Tested=0;
	for (int I=0;I<Bounds.Num();++I)
	{
		const auto& A=Bounds[I];
		Work.Reset();
		for (const int Id:Groups[A.Index].Near)
		{
			const int J=Sequence[Id];
			if (I>=J) continue;
			const auto& B=Bounds[J];
			++Tested;
			if (FBox(A.Lo,A.Hi).Intersect(FBox(B.Lo,B.Hi))) Work.Add(J);
		}
		Work.Sort();
		for (int J:Work) Visit(A.Index,Bounds[J].Index);
		for (int J:Planes) Visit(J,A.Index);
	}
	PairTests+=Tested;
	Pruned+=int64(Bounds.Num())*(Bounds.Num()-1)/2-Tested;
}
int64 FPairClock::Bytes() const
{
	int64 Total=Groups.GetAllocatedSize()+Tree.GetAllocatedSize()+Due.GetAllocatedSize()+
		Order.GetAllocatedSize()+Work.GetAllocatedSize()+Sequence.GetAllocatedSize();
	for (const auto& G:Groups) Total+=G.Near.GetAllocatedSize();
	return Total;
}
}
