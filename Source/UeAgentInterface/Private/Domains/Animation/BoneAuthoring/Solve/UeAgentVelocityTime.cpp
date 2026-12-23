#include "Domains/Animation/BoneAuthoring/Solve/UeAgentVelocityTime.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneSteps.h"
namespace UE::UAI::BoneAuthoring::Solve::Velocity
{
namespace
{
FVector Rotation(const FQuat &A, const FQuat &B)
{
	auto Q = B * A.Inverse();
	Q.Normalize();
	if (Q.W < 0)
		Q = Q * -1.;
	return Q.ToRotationVector();
}
FVector LogRatio(const FVector &A, const FVector &B)
{
	return {FMath::Loge(B.X / A.X), FMath::Loge(B.Y / A.Y), FMath::Loge(B.Z / A.Z)};
}
FTransform Interpolate(const FTransform &A, const FTransform &B, double T)
{
	auto M = Body(A, B, 1.);
	return Advance(M, T);
}
void Interpolate(FJointCoordinates &Q, const FJointCoordinates &To, EJointComponent C, double Alpha)
{
	if (C == EJointComponent::Orientation)
		Q.Orientation = (FQuat::MakeFromRotationVector(Alpha * Rotation(Q.Orientation, To.Orientation)) * Q.Orientation)
		                    .GetNormalized();
	else
	{
		const double A = RuleCompiler::ReadScalar(Q, C), B = RuleCompiler::ReadScalar(To, C);
		RuleCompiler::WriteScalar(
		    Q, C, C >= EJointComponent::ScaleX ? A * FMath::Exp(Alpha * FMath::Loge(B / A)) : FMath::Lerp(A, B, Alpha));
	}
}
struct FDriveScope
{
	Hard::FPlan &P;
	FGoalPose &Q;
	FTransform Component;
	TMap<int32, FJointCoordinates> Saved;
	TArray<TPair<int, FJointCoordinates>> Locks;
	TMap<int32, double> Signals;
	TArray<TPair<int, FTransform>> Refs;
	FDriveScope(Hard::FPlan &Plan, FGoalPose &Candidate, const FDriving &D, double Alpha)
	    : P(Plan), Q(Candidate), Component(P.ComponentWorld), Signals(P.Signals)
	{
		P.ComponentWorld = Interpolate(Component, D.Component, Alpha);
		for (const auto &S : D.Signals)
			if (auto *X = P.Signals.Find(S.Key))
			{
				*X = FMath::Lerp(*X, S.Value, Alpha);
				Q.Rules.SetSignal(S.Key, *X);
			}
		for (int J = 0; J < P.Fixed.Num(); ++J)
		{
			auto &F = P.Fixed[J];
			if (F.Source.IsEmpty() || F.Source.Last() != TEXT("keep_native"))
				continue;
			const auto *Native = D.NativeLocal.Find(F.Field.Bone);
			if (!Native)
				continue;
			Locks.Emplace(J, F.Value);
			Interpolate(F.Value, *Native, F.Field.Component, Alpha);
			auto L = Q.Rules.GetPose()[F.Field.Bone];
			Save(F.Field.Bone);
			Interpolate(L, F.Value, F.Field.Component, 1.);
			Q.Rules.SetPose(F.Field.Bone, L);
		}
		for (const auto &It : D.References)
			if (P.Samples.IsValidIndex(It.Key))
			{
				auto &R = P.Samples[It.Key].FrozenReferenceWorld;
				Refs.Emplace(It.Key, R);
				R = Interpolate(R, It.Value, Alpha);
			}
	}
	void Save(int B)
	{
		if (!Saved.Contains(B))
			Saved.Add(B, Q.Rules.GetPose()[B]);
	}
	~FDriveScope()
	{
		P.ComponentWorld = Component;
		for (auto &X : Locks)
			P.Fixed[X.Key].Value = X.Value;
		for (auto &X : Refs)
			P.Samples[X.Key].FrozenReferenceWorld = X.Value;
		P.Signals = MoveTemp(Signals);
		for (auto &X : P.Signals)
			Q.Rules.SetSignal(X.Key, X.Value);
		for (auto &X : Saved)
			Q.Rules.SetPose(X.Key, X.Value);
	}
};
bool EvaluateGoals(Hard::FPlan &P, FGoalPose &Q, TConstArrayView<FGoalSample> Extra, bool D, FGoalEvaluation &Out,
                   AssetEdit::FIssue &I)
{
	if (Extra.IsEmpty())
		return true;
	TArray<FGoalQuery> Query;
	Query.Reserve(Extra.Num());
	for (int J = 0; J < Extra.Num(); ++J)
	{
		const int Id = J + P.Samples.Num();
		Query.Add({&P.Graph.Goals[Id], &P.Graph.Layout[Id], &Extra[J], Id});
	}
	FGoalEvaluation More;
	if (!EvaluateQueries(P.Graph, Q, P.ComponentWorld, Query, D, More, I, true))
		return false;
	Out.Rows.Append(MoveTemp(More.Rows));
	Out.FK += More.FK;
	Out.NumericPairs += More.NumericPairs;
	Out.AnalyticPairs += More.AnalyticPairs;
	return true;
}
FVector ChannelDelta(const FGoal &G, const FVector4d &A, const FVector4d &B, double Dt, double L)
{
	if (G.Channel == EGoalChannel::Orientation)
		return Rotation(FQuat(A.X, A.Y, A.Z, A.W), FQuat(B.X, B.Y, B.Z, B.W)) / Dt;
	FVector X(A.X, A.Y, A.Z), Y(B.X, B.Y, B.Z);
	auto D = (G.Channel == EGoalChannel::Scale ? LogRatio(X, Y) : (Y - X) / L) / Dt;
	for (int K = 0; K < 3; ++K)
		if (!(G.Axes & (1 << K)))
			D[K] = 0.;
	return D;
}
} // namespace
Motion::FBodyMotion Body(const FTransform &A, const FTransform &B, double H)
{
	Motion::FBodyMotion M;
	M.World = A;
	if (H != 0.)
	{
		M.LinearCmS = (B.GetTranslation() - A.GetTranslation()) / H;
		M.AngularRadS = Rotation(A.GetRotation(), B.GetRotation()) / H;
		M.LogScalePerS = LogRatio(A.GetScale3D(), B.GetScale3D()) / H;
	}
	return M;
}
Motion::FBodyMotion Anchor(const Motion::FBodyMotion &M, const FTransform &Local)
{
	auto R = M;
	R.World = Local * M.World;
	const auto Arm = R.World.GetTranslation() - M.World.GetTranslation();
	R.LinearCmS += M.AngularRadS.Cross(Arm) +
	               M.World.GetRotation().RotateVector(M.World.GetScale3D() * Local.GetTranslation() * M.LogScalePerS);
	return R;
}
FTransform Advance(const Motion::FBodyMotion &M, double H)
{
	const auto D = M.LogScalePerS * H;
	return FTransform((FQuat::MakeFromRotationVector(M.AngularRadS * H) * M.World.GetRotation()).GetNormalized(),
	                  M.World.GetTranslation() + H * M.LinearCmS,
	                  M.World.GetScale3D() * FVector(FMath::Exp(D.X), FMath::Exp(D.Y), FMath::Exp(D.Z)));
}
bool Observe(Hard::FPlan &P, FGoalPose &Q, TConstArrayView<FGoalSample> Samples, const FDriving *D, FObservation &O,
             AssetEdit::FIssue &I)
{
	O = {};
	if (!P.Evaluate(Q, true, O.Hard, I, INDEX_NONE, &O.Goals) || !EvaluateGoals(P, Q, Samples, true, O.Goals, I))
		return false;
	O.Time.HardTime.SetNum(O.Hard.Rows.Num());
	O.Time.GoalTime.SetNum(O.Goals.Rows.Num());
	// Angular contact rows constrain actual angular velocity in the declared contact frame.
	for (auto &R : O.Hard.Rows)
		if (R.Goal != INDEX_NONE && P.Graph.Goals[R.Goal].Channel == EGoalChannel::Orientation)
		{
			const auto V = P.Samples[R.Goal].Expected.Value;
			const FQuat Desired(V.X, V.Y, V.Z, V.W);
			const int Axis = R.Side.EndsWith(TEXT(".x")) ? 0 : R.Side.EndsWith(TEXT(".y")) ? 1 : 2;
			R.Jacobian.Reset();
			for (const auto &C : O.Goals.Rows[R.Goal].Columns)
			{
				const double Vc = Desired.UnrotateVector(C.Motion)[Axis] * 180. / UE_DOUBLE_PI;
				if (Vc != 0.)
					R.Jacobian.Add({C.Variable, Vc});
			}
		}
	if (!D || D->Seconds == 0.)
		return true;
	auto Other = TArray<FGoalSample>(Samples);
	for (int J = 0; J < Other.Num(); ++J)
		if (const auto *Ref = D->References.Find(J + P.Samples.Num()))
			Other[J].FrozenReferenceWorld = *Ref;
	FDriveScope Change(P, Q, *D, 1.);
	Hard::FEvaluation H;
	FGoalEvaluation G;
	if (!P.Evaluate(Q, false, H, I, INDEX_NONE, &G) || !EvaluateGoals(P, Q, Other, false, G, I))
		return false;
	for (int J = 0; J < G.Rows.Num(); ++J)
	{
		const auto &Def = P.Graph.Goals[J];
		if (Def.ReferenceBone == INDEX_NONE && !D->References.Contains(J))
			continue;
		O.Time.GoalTime[J] = ChannelDelta(Def, O.Goals.Rows[J].Actual, G.Rows[J].Actual, D->Seconds,
		                                  P.Graph.Groups[G.Rows[J].Group].LengthCm);
	}
	for (int J = 0; J < O.Hard.Rows.Num(); ++J)
	{
		const auto &R = O.Hard.Rows[J];
		// A native-retained coordinate and its lock use the exact same sampled driver.
		if (P.Fixed.IsValidIndex(R.Fixed) && !P.Fixed[R.Fixed].Source.IsEmpty() &&
		    P.Fixed[R.Fixed].Source.Last() == TEXT("keep_native"))
		{
			if (D->NativeLocal.Contains(P.Fixed[R.Fixed].Field.Bone))
				O.Time.HardTime[J] = 0.;
			continue;
		}
		if (R.Goal != INDEX_NONE && !O.Time.GoalTime[R.Goal])
			continue;
		if (R.Goal != INDEX_NONE && P.Graph.Goals[R.Goal].Channel == EGoalChannel::Orientation)
		{
			const auto V = P.Samples[R.Goal].Expected.Value;
			const int Axis = R.Side.EndsWith(TEXT(".x")) ? 0 : R.Side.EndsWith(TEXT(".y")) ? 1 : 2;
			O.Time.HardTime[J] =
			    FQuat(V.X, V.Y, V.Z, V.W).UnrotateVector(*O.Time.GoalTime[R.Goal])[Axis] * 180. / UE_DOUBLE_PI;
			continue;
		}
		const auto Same = [&](const Hard::FRow &B) {
			return R.Rule == B.Rule && R.Goal == B.Goal && R.Side == B.Side && R.Source() == B.Source();
		};
		const auto *OtherRow = H.Rows.IsValidIndex(J) && Same(H.Rows[J]) ? &H.Rows[J] : H.Rows.FindByPredicate(Same);
		if (OtherRow)
			O.Time.HardTime[J] = (OtherRow->Raw - R.Raw) / D->Seconds;
	}
	return true;
}
bool MaterialDrive(Hard::FPlan& P,FGoalPose& Q,const FDriving& Drive,TConstArrayView<TPair<int,FVector>> Points,
                   TArray<FVector>& CmS,AssetEdit::FIssue& I)
{
	if(!Drive.Seconds || !FMath::IsFinite(Drive.Seconds))return false;
	const double Dt=FMath::Sign(Drive.Seconds)*FMath::Min(1.e-5,FMath::Abs(Drive.Seconds));
	auto Read=[&](TArray<FVector>& X)
	{
		TMap<int,FTransform> Bones;
		for(const auto& A:Points)
		{
			auto* Bone=Bones.Find(A.Key);
			if(!Bone){FTransform T;if(!Q.Rules.ReadComponentTransform(A.Key,T,I))return false;Bone=&Bones.Add(A.Key,T);}
			X.Add(P.ComponentWorld.TransformPosition(Bone->TransformPosition(A.Value)));
		}
		return true;
	};
	TArray<FVector> Now,Other;
	if(!Read(Now))return false;
	FDriveScope Change(P,Q,Drive,Dt/Drive.Seconds);
	if(!Q.Rules.EvaluateKnown(I) || !Read(Other))return false;
	CmS.Reset(Points.Num());
	for(int J=0;J<Now.Num();++J)CmS.Add((Other[J]-Now[J])/Dt);
	return true;
}
bool Bodies(Hard::FPlan &P, FGoalPose &Q, const FDriving *D, const TMap<FRuleScalar, FVector> &Rates,
            TConstArrayView<int32> Bones, TMap<int32, Motion::FBodyMotion> &Out, AssetEdit::FIssue &I)
{
	if (!D || D->Seconds == 0.)
		return true;
	const double Step = FMath::Sign(D->Seconds) * FMath::Min(1e-5, FMath::Abs(D->Seconds));
	TMap<int, FTransform> At;
	for (int B : Bones)
	{
		FTransform T;
		if (!Q.Rules.ReadComponentTransform(B, T, I))
			return false;
		At.Add(B, T * P.ComponentWorld);
	}
	FDriveScope Change(P, Q, *D, Step / D->Seconds);
	for (const auto &Item : Rates)
	{
		const auto *Vars = P.Graph.CoordinateVariables.Find(Item.Key);
		if (!Vars || Vars->IsEmpty())
			continue;
		const auto C = Item.Key.Component;
		const int B = Item.Key.Bone;
		Change.Save(B);
		auto L = Q.Rules.GetPose()[B];
		if (C == EJointComponent::Orientation)
			L.Orientation = (FQuat::MakeFromRotationVector(Item.Value * Step) * L.Orientation).GetNormalized();
		else
		{
			const double V = Item.Value[P.Graph.Variables[(*Vars)[0]].Axis], A = RuleCompiler::ReadScalar(L, C);
			RuleCompiler::WriteScalar(L, C,
			                          C >= EJointComponent::ScaleX
			                              ? A * FMath::Exp(V * Step)
			                              : A + Step * V * (C >= EJointComponent::SlideX ? 1. : 180. / UE_DOUBLE_PI));
		}
		Q.Rules.SetPose(B, L);
	}
	if (!Q.Rules.EvaluateKnown(I))
		return false;
	for (auto &X : At)
	{
		FTransform T;
		if (!Q.Rules.ReadComponentTransform(X.Key, T, I))
			return false;
		Out.Add(X.Key, Body(X.Value, T * P.ComponentWorld, Step));
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Velocity
