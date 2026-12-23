#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// The predicted impulses are trial unknowns only. Only the approved
// motor changes are sent to Advance, where the real law and momentum
// are independently evaluated. Nonlinear retractions re-enter here.
bool FCoupledControl::PredictReaction(TConstArrayView<FRow> Rows,TConstArrayView<double> Used,TArray<double>& Next)
{
	FReactionRows Branch;
	Branch.Collect(Rows,Step->Predicted);
	const auto& Block=Branch.Block;
	if (Block.IsEmpty()) return false;
	const int K=Block.Num(), M=Used.Num(), N=State->V.Num();
	TArray<double> B,D,Signal,Raw,DeltaX,V;
	Signal.SetNumUninitialized(M);
	for (int I=0;I<M;++I) Signal[I]=Used[I]-Achieved[I];
	Response(Signal,V);
	for (double& Z:V) Z*=H;
	Branch.Evaluate(V,{},B);
	auto Product=[&](TConstArrayView<double> X,TArray<double>& Y)
	{
		++JointColumns;
		Raw.Init(0.,N);
		for (int I=0;I<K;++I) if (X[I]!=0.)
			for (auto G:Block[I].Row->J) Raw[G.Column]+=G.Value*Block[I].Scale*X[I];
		Step->Solve(*Model,Raw);++ResponseCalls;
		if (!Differential(Raw,DeltaX)) return false;
		Response(DeltaX,V);
		for (int I=0;I<N;++I) V[I]=Raw[I]+H*V[I];
		Branch.Evaluate(V,X,Y);
		return true;
	};
	TArray<double> Check;
	if (!Allocation::Schur(Product,B,D,Stats) || !Product(D,Check)) return false;
	double Initial=0.,After=0.,Alpha=1.;
	for (int I=0;I<K;++I)
	{
		const auto& E=Block[I];
		Initial+=B[I]*B[I];
		After+=FMath::Square(B[I]-Check[I]);
		if (E.Row->Category!=FRow::ECategory::Friction && D[I]<0.)
			Alpha=FMath::Min(Alpha,-E.Row->Impulse/(D[I]*E.Scale));
	}
	if (!(After<=.25*Initial && Initial>1.e-27)) return false;
	for (int I=0;I<M;++I)
	{
		const double DX=DeltaX[I];
		if (!FMath::IsFinite(DX)) return false;
		if (DX!=0.) Alpha=FMath::Min(Alpha,((DX>0.?All[I].High:All[I].Low)-Achieved[I])/DX);
	}
	if (!(Alpha>1.e-8)) return false;
	Next=Achieved;
	for (int I=0;I<M;++I) Next[I]=FMath::Clamp(Next[I]+Alpha*DeltaX[I],All[I].Low,All[I].High);
	++JointPredictions;
	return true;
}
}
