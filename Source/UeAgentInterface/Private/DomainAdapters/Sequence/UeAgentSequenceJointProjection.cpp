#include "DomainAdapters/Sequence/UeAgentSequenceJointProjection.h"
#include "DomainAdapters/Sequence/UeAgentSequenceMotion.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
namespace
{
FVector Residual(const FJointGoal& Goal,const FTransform& End)
{
	return Goal.bRotation ? RotationVectorRadians(FQuat::MakeFromEuler(Goal.Wanted)*End.GetRotation().Inverse())*(180./UE_DOUBLE_PI)
		: Goal.Wanted-End.GetLocation();
}
double Errors(const TArray<FJointGoal>& Goals,const FJointObservation& P,TArray<double>& R,double& Worst)
{
	R.Reset(); double Sum=0.; Worst=0.;
	for (int32 G=0;G<Goals.Num();++G)
	{
		const FVector E=Residual(Goals[G],P.Ends[G]);
		Worst=FMath::Max(Worst,E.Size()); Sum+=E.SquaredLength();
		for (int32 A=0;A<3;++A) R.Add(E[A]);
	}
	return Sum;
}
// Positive-definite (J W J^T + damping I). Solve in the usually smaller endpoint space.
bool SolveDual(TArray<double>& Matrix,TArray<double>& Right)
{
	const int32 N=Right.Num();
	for(int32 I=0;I<N;++I)
	{
		for(int32 J=0;J<=I;++J)
		{
			double V=Matrix[I*N+J];
			for(int32 K=0;K<J;++K) V-=Matrix[I*N+K]*Matrix[J*N+K];
			if (I==J && !(V>0.)) return false;
			Matrix[I*N+J]=I==J ? FMath::Sqrt(V) : V/Matrix[J*N+J];
		}
		for (int32 J=0;J<I;++J) Right[I]-=Matrix[I*N+J]*Right[J];
		Right[I]/=Matrix[I*N+I];
	}
	for(int32 I=N-1;I>=0;--I)
	{
		for(int32 J=I+1;J<N;++J) Right[I]-=Matrix[J*N+I]*Right[J];
		Right[I]/=Matrix[I*N+I];
	}
	return true;
}
}
FJointProjectionResult ProjectJointGoals(const TArray<FJointGoal>& Goals,TArray<FJointVariable>& Variables,
	TFunctionRef<bool(FJointObservation&,bool)> Observe,TFunctionRef<void(const TArray<FJointVariable>&)> Write)
{
	FJointProjectionResult Result;
	if (!Observe(Result.Pose,false)) {Result.bObservable=false;return Result;}
	const int32 Rows=3*Goals.Num(),Cols=3*Variables.Num();
	TArray<double> R; double Worst;
	double Best=Errors(Goals,Result.Pose,R,Worst);
	if(Worst>1.e-3 && Variables.ContainsByPredicate([](const FJointVariable& V){return V.PriorCorrection.IsSet();}))
	{
		TArray<FVector> Original;
		for(auto& V:Variables)
		{
			Original.Add(V.Angles);
			if(V.PriorCorrection.IsSet()) V.Angles=(V.Angles+V.PriorCorrection.GetValue()).ComponentMax(V.Min).ComponentMin(V.Max);
		}
		Write(Variables);
		FJointObservation Carried;
		if(!Observe(Carried,true)) {Result.bObservable=false;return Result;}
		TArray<double> CarriedR;double CarriedWorst;
		const double CarriedScore=Errors(Goals,Carried,CarriedR,CarriedWorst);
		if(CarriedScore<Best) {Best=CarriedScore;Worst=CarriedWorst;Result.Pose=MoveTemp(Carried);R=MoveTemp(CarriedR);}
		else
		{
			for(int32 I=0;I<Variables.Num();++I) Variables[I].Angles=Original[I];
			Write(Variables);
		}
	}
	bool bUseMeasuredResponse=false;
	// Real pose feedback corrects the rigid-chain linearization. Each candidate
	// obeys native limits; all shared endpoints participate in every step.
	for (;Worst>1.e-3 && Result.Iterations<18;++Result.Iterations)
	{
		TArray<double> J,W,Normal; J.SetNumZeroed(Rows*Cols);W.SetNumZeroed(Cols);Normal.SetNumZeroed(Rows*Rows);
		for (int32 K=0;K<Variables.Num();++K)
		{
			const auto& V=Variables[K];const auto& Basis=Result.Pose.Bases[K];
			const auto& Joint=Result.Pose.Joints[K]; const FQuat At=(FTransform(FQuat::MakeFromEuler(V.Angles))*Basis).GetRotation();
			for(int32 A=0;A<3;++A)
			{
				if (V.Max[A]-V.Min[A]<1.e-7) continue;
				const int32 Column=3*K+A;
				FVector More=V.Angles;More[A]+=.01;
				const FQuat Q=(FTransform(FQuat::MakeFromEuler(More))*Basis).GetRotation();
				const FVector Axis=RotationVectorRadians(Q*At.Inverse())/.01;
				W[Column]=1./(1.+8.*V.Rigidity);
				FJointObservation Minus,Plus;
				double Range=0.;
				if (bUseMeasuredResponse)
				{
					const double Initial=Variables[K].Angles[A];
					const double Lo=FMath::Max(V.Min[A],Initial-.125),Hi=FMath::Min(V.Max[A],Initial+.125);
					Range=Hi-Lo;
					if (Range<1.e-7) continue;
					auto AtAngle=[&](double Angle,FJointObservation& Out)
					{
						if(Angle==Initial) {Out=Result.Pose;return true;}
						Variables[K].Angles[A]=Angle;Write(Variables);
						return Observe(Out,true);
					};
					const bool bMeasured=AtAngle(Lo,Minus) && AtAngle(Hi,Plus);
					Variables[K].Angles[A]=Initial;
					Write(Variables);
					if (!bMeasured) {Result.bObservable=false;return Result;}
				}
				for(int32 G:V.Goals)
				{
					FVector D;
					if (bUseMeasuredResponse)
						D=(Residual(Goals[G],Minus.Ends[G])-Residual(Goals[G],Plus.Ends[G]))/Range;
					else
						D=Goals[G].bRotation ? Axis*(180./UE_DOUBLE_PI) :
							FVector::CrossProduct(Axis,Result.Pose.Ends[G].GetLocation()-Joint.GetLocation());
					for (int32 B=0;B<3;++B) J[(3*G+B)*Cols+Column]=D[B];
				}
			}
		}
		for(int32 I=0;I<Rows;++I) for(int32 L=0;L<=I;++L)
		{
			double V=I==L ? .0001 : 0.;
			for(int32 K=0;K<Cols;++K) V+=J[I*Cols+K]*W[K]*J[L*Cols+K];
			Normal[I*Rows+L]=V;
		}
		TArray<double> Dual=R;
		if (!SolveDual(Normal,Dual)) break;
		TArray<FVector> Initial,Step;
		for(int32 K=0;K<Variables.Num();++K)
		{
			Initial.Add(Variables[K].Angles);FVector D=FVector::ZeroVector;
			for(int32 A=0;A<3;++A) for(int32 I=0;I<Rows;++I)
				D[A]+=W[3*K+A]*J[I*Cols+3*K+A]*Dual[I];
			Step.Add(D.GetClampedToMaxSize(18.));
		}
		bool Improved=false;
		for(double Scale:{1.,.5,.25,.125})
		{
			for(int32 K=0;K<Variables.Num();++K) for(int32 A=0;A<3;++A)
				Variables[K].Angles[A]=FMath::Clamp(Initial[K][A]+Scale*Step[K][A],Variables[K].Min[A],Variables[K].Max[A]);
			Write(Variables);FJointObservation Trial;
			if (!Observe(Trial,bUseMeasuredResponse)) {Result.bObservable=false;return Result;}
			TArray<double> NextR;double NextWorst;
			const double Score=Errors(Goals,Trial,NextR,NextWorst);
			if (Score<Best-1.e-12) {Best=Score;Worst=NextWorst;Result.Pose=MoveTemp(Trial);R=MoveTemp(NextR);Improved=true;break;}
		}
		if (!Improved)
		{
			for(int32 K=0;K<Variables.Num();++K) Variables[K].Angles=Initial[K];
			Write(Variables);
			if (bUseMeasuredResponse) break;
			// Retargeting and native control bases can differ from the rigid model.
			// Sample the actual endpoint response only when that model stops improving.
			bUseMeasuredResponse=true;
			FJointObservation Entered;
			if(!Observe(Entered,true)) {Result.bObservable=false;return Result;}
			Result.Pose=MoveTemp(Entered);
			Best=Errors(Goals,Result.Pose,R,Worst);
		}
	}
	Result.bReached=Worst<=1.e-3;
	return Result;
}
}
