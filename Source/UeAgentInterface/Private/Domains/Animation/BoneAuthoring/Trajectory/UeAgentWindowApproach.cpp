#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentWindowDynamics.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace
{
// The base already contains the previous support estimate. Differentiate
// only the remaining reaction of the stops, including changes of the
// authorized drive allocation. Neither a trial nor its state is modified.
struct FStopTangent
{
	TArray<const FRow*> Face;
	TArray<TArray<double>> Effect;
	TArray<double> Motor,Motion,Rhs;
	FPivotedSystem Schur;

	bool Update(FCoupledControl& S,TConstArrayView<FRow> Rows,TArray<double>& Velocity,bool Correct)
	{
		Face.Reset();
		Effect.Reset();
		for (const auto& R:Rows)
		{
			if (R.Category!=FRow::ECategory::Limit || R.Bilateral || R.J.IsEmpty()) continue;
			if (R.Dot(Velocity)>R.Target+1.e-10 && !(Load(R,Correct)>0.)) continue;
			if (Face.Num()>=32) return false;
			Face.Add(&R);
			auto& V=Effect.AddDefaulted_GetRef();
			V.Init(0.,Velocity.Num());
			for (auto E:R.J) V[E.Column]+=E.Value;
			S.Step->Solve(*S.Model,V);
			if (!S.Differential(V,Motor,false)) return false;
			S.Response(Motor,Motion);
			for (int K=0;K<V.Num();++K) V[K]+=S.H*Motion[K];
		}
		while (!Face.IsEmpty())
		{
			const int Size=Face.Num();
			Schur.Matrix.SetNumUninitialized(Size*Size);
			Rhs.SetNumUninitialized(Size);
			for (int I=0;I<Size;++I)
			{
				const auto& R=*Face[I];
				Rhs[I]=R.Target-R.Dot(Velocity);
				for (int J=0;J<Size;++J) Schur.Matrix[I*Size+J]=R.Dot(Effect[J]);
			}
			if (!Schur.Factor(Size) || !Schur.Solve(Rhs)) return false;
			int Release=-1;
			double Slack=-1.e-12;
			for (int I=0;I<Size;++I)
			{
				const double Lambda=Load(*Face[I],Correct)+Rhs[I];
				if (Lambda<Slack) { Release=I; Slack=Lambda; }
			}
			if (Release>=0)
			{
				Face.RemoveAtSwap(Release);
				Effect.RemoveAtSwap(Release);
				continue;
			}
			for (int I=0;I<Size;++I) for (int K=0;K<Velocity.Num();++K)
				Velocity[K]+=Rhs[I]*Effect[I][K];
			return true;
		}
		return false;
	}

	static double Load(const FRow& R,bool Correct)
	{
		return R.Impact>0. || R.Arrival ? 0. : Correct?R.Impulse:R.Seed;
	}

	void Project(const FObservationRow& Aim,TArray<double>& Row)
	{
		for (int I=0;I<Face.Num();++I) Rhs[I]=Aim.Dot(Effect[I]);
		if (!Schur.Solve(Rhs,true)) return;
		// A row normal to a stop may need to release it. Retain its
		// free direction when the active-face tangent vanishes.
		TArray<double> D=Row;
		for (int I=0;I<Face.Num();++I)
			for (auto E:Face[I]->J) D[E.Column]-=Rhs[I]*E.Value;
		double Magnitude=0.,Remaining=0.;
		for (int I=0;I<Row.Num();++I)
		{
			Magnitude+=Row[I]*Row[I];
			Remaining+=D[I]*D[I];
		}
		if (Remaining>1.e-16*Magnitude) Row=MoveTemp(D);
	}
};
}
bool FCommandMap::Approach(FCoupledControl& S,TConstArrayView<FRow> Rows,TConstArrayView<FObservationRow> Aim,
	TArray<double>& Torque,bool Correct,TConstArrayView<double> Transfer) const
{
	const int Size=Aim.Num(), Width=Columns.Num(),M=S.All.Num();
	if (!Size || !Width || !M) return true;
	// Small response border. Each row costs one mass inverse action and
	// one reverse product of the saturated primary/holding allocation.
	// No column may bypass the current authorized subspace.
	const auto V=S.State->V.Num();
	TArray<double> Motion,Velocity,Seed,Projected,Adjoint,Matrix,Gain,Delta,Input;
	TArray<TArray<double>> Directions;
	Directions.SetNum(Size);
	Input=S.Input;
	Delta.Init(0.,Width);
	FPivotedSystem Gram;
	double Minimum=DBL_MAX;
	for (const auto& R:Aim) Minimum=FMath::Min(Minimum,R.Weight);
	FStopTangent Stops;
	bool FreeCached=false;
	for (int Update=0;Update<(Minimum<=1.01*S.H?6:3);++Update)
	{
		S.Response(S.Achieved,Motion);
		Velocity=S.Base;
		for (int K=0;K<V;++K) Velocity[K]+=S.H*Motion[K];
		const bool Supported=Stops.Update(S,Rows,Velocity,Correct);
		for (int K=0;K<V;++K) Velocity[K]-=S.State->V[K];
		double Peak=0.;
		Gain.SetNumUninitialized(Size);
		for (int I=0;I<Size;++I)
		{
			Gain[I]=Aim[I].Value-Aim[I].Dot(Velocity);
			Peak=FMath::Max(Peak,FMath::Abs(Gain[I])*S.H);
		}
		if (Peak<1.e-11) break;
		Matrix.SetNumUninitialized(Width*Size);
		for (int I=0;I<Size;++I)
		{
			const double Needed=Gain[I];
			auto& Direct=Directions[I];
			// Same geometry and inertia for the entire allocation. The
			// derivative of clipping below still changes on each pass.
			if (!FreeCached || Supported)
			{
				const auto& A=Aim[I];
				Seed.Init(0.,V);
				for (auto E:A.J) Seed[E.Column]+=E.Value;
				if (Supported) Stops.Project(A,Seed);
				S.Step->Solve(*S.Model,Seed);
				Direct.Init(0.,M);
				for (int J=0;J<M;++J)
				{
					const auto& X=S.All[J];
					for (const auto& G:X.Owner->Motors[X.Index].Gears)
						Direct[J]+=S.H*X.Rating*G.Ratio*Seed[G.Coordinate];
				}
			}
			if (!S.Differential(Direct,Adjoint,true,{},{},&Projected)) Projected=Direct;
			auto Product=[&](TConstArrayView<double> Gradient)
			{
				double Norm=0.;
				for (int K=0;K<Width;++K)
				{
					double U=0.;
					const auto& C=Columns[K];
					for (int J=0;J<M;++J) U+=Gradient[J]*C.Direction[J];
					Matrix[I*Width+K]=U;
					Norm+=U*U;
				}
				return Norm;
			};
			double Norm=Product(Projected);
			// Drive clipping can make the exact local derivative zero.
			// The unprojected response supplies a probe, never a bypass.
			if (!(Norm>1.e-28)) Norm=Product(Direct);
			const double Scale=Norm>1.e-28?1./FMath::Sqrt(Norm):0.;
			Gain[I]=Scale*Needed;
			for (int K=0;K<Width;++K) Matrix[I*Width+K]*=Scale;
		}
		FreeCached=!Supported;
		Gram.Matrix.SetNumUninitialized(Size*Size);
		for (int I=0;I<Size;++I) for (int J=0;J<=I;++J)
		{
			double Dot=I==J?1.e-7:0.;
			for (int K=0;K<Width;++K) Dot+=Matrix[I*Width+K]*Matrix[J*Width+K];
			Gram.Matrix[I*Size+J]=Gram.Matrix[J*Size+I]=Dot;
		}
		if (!Gram.Factor(Size) || !Gram.Solve(Gain)) break;
		double Change=0.;
		for (int K=0;K<Width;++K)
		{
			double D=0.;
			for (int I=0;I<Size;++I) D+=Matrix[I*Width+K]*Gain[I];
			if (!FMath::IsFinite(D)) return true;
			// This is a correction of the servo right hand side, NOT the
			// delivered effort. An opposing saturated request may take the
			// full signed span just to release the stop. Bound each Newton
			// increment; the physical box is still applied by Allocate.
			const double X=Delta[K]+FMath::Clamp(D,-2.,2.);
			Change=FMath::Max(Change,FMath::Abs(X-Delta[K]));
			Delta[K]=X;
		}
		if (Change<1.e-13) break;
		for (int J=0;J<M;++J)
		{
			const auto& X=S.All[J];
			double U=0.;
			for (int K=0;K<Width;++K) U+=Delta[K]*Columns[K].Direction[J];
			if ((X.High<=0. && U>0.) || (X.Low>=0. && U<0.)) U=0.;
			S.Input[J]=Input[J]+U;
		}
		if (!S.Allocate(Rows,Torque,Correct,Transfer)) return false;
	}
	return true;
}
}
