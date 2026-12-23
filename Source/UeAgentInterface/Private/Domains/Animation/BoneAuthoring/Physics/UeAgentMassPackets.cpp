#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMotionPacket.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FStep::PackFactor(const FModel& Model)
{
	const int N=Model.Axes.Num();
	Packets.Reset();
	PrefixRows.Reset();
	PrefixAxes.Reset();
	if (N<16) return;
	Packets.Reserve(N/4);
	PrefixAxes.Reserve(Model.Slots/4);
	PrefixRows.Reserve(Model.Slots/4);
	for (int I=0;I+3<N;I+=4)
	{
		FPacket& P=Packets.AddDefaulted_GetRef();
		P.Begin=PrefixAxes.Num();
		// Paths increase from root to leaf. Merge only their live entries;
		// a branching rig never needs a dense matrix of all pairs.
		int Pos[4]{},J=I;
		const int32* Path[4];
		const double* Row[4];
		for (int L=0;L<4;++L)
		{
			const auto& Axis=Model.Axes[I+L];
			Path[L]=Model.Links[Axis.Node].Path.GetData();
			Row[L]=Mass.GetData()+Axis.Offset;
			P.Diag[L]=Row[L][Axis.Depth];
			J=FMath::Min(J,Path[L][0]);
		}
		while (J<I)
		{
			auto& Values=PrefixRows.Emplace_GetRef(0.,0.,0.,0.);
			PrefixAxes.Add(J);
			int Next=I;
			for (int L=0;L<4;++L)
			{
				if (Path[L][Pos[L]]==J) Values[L]=Row[L][Pos[L]++];
				Next=FMath::Min(Next,Path[L][Pos[L]]);
			}
			J=Next;
		}
		P.End=PrefixAxes.Num();
		auto Entry=[&](int L,int K)
		{
			return Path[L][Pos[L]]==I+K?Row[L][Pos[L]++]:0.;
		};
		P.A10=Entry(1,0);
		P.A20=Entry(2,0);P.A21=Entry(2,1);
		P.A30=Entry(3,0);P.A31=Entry(3,1);P.A32=Entry(3,2);
	}
}

template<class Packet>
static FORCENOINLINE void Substitute(const FStep& Step,double* V)
{
	const auto& Packets=Step.Packets;
	const auto& PrefixRows=Step.PrefixRows;
	const auto& PrefixAxes=Step.PrefixAxes;
	const auto* Lane=Packets.GetData();
	const auto* RESTRICT A=PrefixRows.GetData();
	const auto* RESTRICT Index=PrefixAxes.GetData();
	for (int K=Packets.Num()-1;K>=0;--K)
	{
		double* D=V+4*K;
		if (D[3]==0. && D[2]==0. && D[1]==0. && D[0]==0.) continue;
		const FStep::FPacket& P=Lane[K];
		const double W=D[3];
		const double Z=D[2]-P.A32*W;
		const double Y=(D[1]-P.A31*W)-P.A21*Z;
		const double X=((D[0]-P.A30*W)-P.A20*Z)-P.A10*Y;
		D[3]=W/P.Diag[3];D[2]=Z/P.Diag[2];
		D[1]=Y/P.Diag[1];D[0]=X/P.Diag[0];
		for (int J=P.Begin;J<P.End;++J)
		{
			double& U=V[Index[J]];
			U=(((U-A[J].W*W)-A[J].Z*Z)-A[J].Y*Y)-A[J].X*X;
		}
	}
	for (int K=0;K<Packets.Num();++K)
	{
		double* D=V+4*K;
		const FStep::FPacket& P=Lane[K];
		// Independent rows are SIMD lanes, never a horizontal reduction.
		// Each row still sees its ancestors in the original order.
		typename Packet::V U=Packet::Read(D);
		for (int J=P.Begin;J<P.End;++J)
			U=Packet::Sub(U,Packet::Mul(Packet::Read(&A[J].X),Packet::All(V[Index[J]])));
		Packet::Write(U,D);
		D[1]-=P.A10*D[0];
		D[2]=(D[2]-P.A20*D[0])-P.A21*D[1];
		D[3]=((D[3]-P.A30*D[0])-P.A31*D[1])-P.A32*D[2];
	}
}

void FStep::SubstitutePackets(double* V) const
{
#if UAI_DYNAMIC_AVX2
	if (FWidePacket::Supported()) return Substitute<FWidePacket>(*this,V);
#endif
	Substitute<FNativePacket>(*this,V);
}
}
