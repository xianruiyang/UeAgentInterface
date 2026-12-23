#pragma once
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Output::Played
{
using Input::FRational;
// Compare only the regular playback grid. Extra event witnesses may be
// arbitrarily close to a key and cannot be used as a uniform speed test.
struct FTurns
{
	struct FProbe
	{
		int32 Bone=INDEX_NONE;
		double Time=0.,Before=0.,After=0.,Value=0.,Cosine=0.;
		void Record(int32 ID,double T,const FVector& Left,const FVector& Right,double A,double B,double Score)
		{
			if (Score<=Value) return;
			Bone=ID;Time=T;Before=Left.Size()/A;After=Right.Size()/B;Value=Score;
			Cosine=(Left|Right)/FMath::Max(1.e-30,Left.Size()*Right.Size());
		}
		void Describe(FJsonObject& Out,const TCHAR* Key,const FConstraintProgram& Tree,double Scale,const TCHAR* Units) const
		{
			if (Bone==INDEX_NONE) return;
			auto O=MakeShared<FJsonObject>();
			O->SetStringField(TEXT("bone"),Tree.Skeleton.Bones[Bone].Frame.Name.ToString());
			O->SetNumberField(TEXT("at_s"),Time);
			O->SetNumberField(TEXT("value"),Value*Scale);
			O->SetStringField(TEXT("unit"),Units);
			O->SetNumberField(TEXT("before_per_s"),Before*Scale);
			O->SetNumberField(TEXT("after_per_s"),After*Scale);
			O->SetNumberField(TEXT("direction_cosine"),Cosine);
			Out.SetObjectField(Key,O);
		}
	};
	struct FSample
	{
		FTransform Pose;
		FVector Displacement,Rotation;
	};
	TArray<FSample> Previous;
	int32 Count=0;
	double Time=0.,Duration=0.;
	FProbe Reversal,Turn,Speed,Spin;
	void Observe(const TArray<FTransform>& Pose,TConstArrayView<int32> Tracks,double At)
	{
		if (!Count) Previous.SetNum(Pose.Num());
		const double H=At-Time;
		for (int32 I=0;I<Pose.Num();++I)
		{
			if (Tracks[I]<0) continue;
			auto& P=Previous[I];
			if (Count && H>0.)
			{
				const FVector Delta=Pose[I].GetLocation()-P.Pose.GetLocation();
				auto Q=(Pose[I].GetRotation()*P.Pose.GetRotation().Inverse()).GetNormalized();
				if (Q.W<0.) Q=-Q;
				const FVector Rotation=Q.ToRotationVector();
				if (Count>1 && Duration>0.)
				{
					const auto Measure=[&](FProbe& Back,FProbe& Jump,const FVector& U,const FVector& V)
					{
						Back.Record(I,Time,U,V,Duration,H,U.Size()+V.Size()-(U+V).Size());
						Jump.Record(I,Time,U,V,Duration,H,(V/H-U/Duration).Size());
					};
					Measure(Reversal,Speed,P.Displacement,Delta);
					Measure(Turn,Spin,P.Rotation,Rotation);
				}
				P.Displacement=Delta;
				P.Rotation=Rotation;
			}
			P.Pose=Pose[I];
		}
		++Count;
		Time=At;
		Duration=H;
	}
	TSharedRef<FJsonObject> Describe(const FConstraintProgram& Tree,double ToMM=1000.) const
	{
		auto O=MakeShared<FJsonObject>();
		O->SetNumberField(TEXT("observations"),Count);
		const double D=180./UE_DOUBLE_PI;
		Reversal.Describe(*O,TEXT("reversal"),Tree,ToMM,TEXT("mm"));
		Turn.Describe(*O,TEXT("rotational_reversal"),Tree,D,TEXT("deg"));
		Speed.Describe(*O,TEXT("velocity_change"),Tree,ToMM,TEXT("mm/s"));
		Spin.Describe(*O,TEXT("angular_velocity_change"),Tree,D,TEXT("deg/s"));
		return O;
	}
};

struct FPeaks
{
	struct FWitness
	{
		int Rule=INDEX_NONE;
		FRational At;
		double Error=0.;
		bool Inside=false;
	};
	FWitness Degrees,Cm,Region,Ratio,First;
	double LockCm=0.,LockDeg=0.;
	int Locks=0, Evaluated=0, Unknown=0;
	FRational LockTimeCm,LockTimeDeg;
	void Observe(const FConstraintProgram& Program,const FRuleCandidate& Rules,FRational Time,bool Between)
	{
		Unknown+=Rules.GetUncoveredRules().Num();
		for (int I=0;I<Program.Rules.Num();++I)
		{
			const auto& R=Program.Rules[I];
			const auto& V=Rules.GetRows()[I];
			if (!V.bActive) continue;
			++Evaluated;
			double Error=0.;
			if (V.Lower) Error=FMath::Max(Error,-V.LowerSlack());
			if (V.Upper) Error=FMath::Max(Error,-V.UpperSlack());
			FWitness* Peak=R.Kind==EConstraintKind::Region ? &Region : R.Unit==ERuleUnit::Degrees ? &Degrees :
				R.Unit==ERuleUnit::Centimeters ? &Cm : &Ratio;
			if (R.Kind==EConstraintKind::Region) Error=FMath::Max(0.,FMath::Sqrt(FMath::Max(0.,V.Measured))-1.);
			if (Error>Peak->Error) *Peak={I,Time,Error,Between};
			if (Error>0. && (First.Rule<0 || Time<First.At)) First={I,Time,Error,Between};
		}
	}
	bool Exceeds(const FPeaks& Ref) const
	{
		return Degrees.Error>Ref.Degrees.Error || Cm.Error>Ref.Cm.Error ||
			Ratio.Error>Ref.Ratio.Error || Region.Error>Ref.Region.Error ||
			LockCm>Ref.LockCm || LockDeg>Ref.LockDeg;
	}
	void Merge(const FPeaks& B)
	{
		if (B.Degrees.Error>Degrees.Error) Degrees=B.Degrees;
		if (B.First.Rule>=0 && (First.Rule<0 || B.First.At<First.At)) First=B.First;
		if (B.Cm.Error>Cm.Error) Cm=B.Cm;
		if (B.Region.Error>Region.Error) Region=B.Region;
		if (B.Ratio.Error>Ratio.Error) Ratio=B.Ratio;
		if (B.LockCm>LockCm) { LockCm=B.LockCm; LockTimeCm=B.LockTimeCm; }
		if (B.LockDeg>LockDeg) { LockDeg=B.LockDeg; LockTimeDeg=B.LockTimeDeg; }
		Locks+=B.Locks;
		Evaluated+=B.Evaluated;
		Unknown+=B.Unknown;
	}
	template<class F> void VisitRisks(F&& Visit) const
	{
		for (const FWitness* Peak : {&Degrees,&Cm,&Region,&Ratio})
			if (Peak->Rule!=INDEX_NONE) Visit(Peak->At);
		if (LockCm>0.) Visit(LockTimeCm);
		if (LockDeg>0.) Visit(LockTimeDeg);
	}
	TSharedRef<FJsonObject> Describe(const FConstraintProgram& Program) const
	{
		auto Out=MakeShared<FJsonObject>();
		Out->SetNumberField(TEXT("evaluations"),Evaluated);
		Out->SetNumberField(TEXT("unmeasured"),Unknown);
		auto Where=MakeShared<FJsonObject>();
		auto DescribePeak=[&](const TCHAR* Key,const FWitness& W)
		{
			Out->SetNumberField(Key,W.Error);
			if (W.Rule==INDEX_NONE) return;
			const auto& R=Program.Rules[W.Rule];
			auto Value=MakeShared<FJsonObject>();
			Value->SetNumberField(TEXT("time_s"),W.At.AsDouble());
			// The compact public number writer rounds to six places.
			// Preserve the scale of an observed excess that would print as zero.
			if (W.Error>0. && W.Error<1.e-6)
				Value->SetStringField(TEXT("magnitude"),FString::Printf(TEXT("%.10g"),W.Error));
			Value->SetBoolField(TEXT("between"),W.Inside);
			Value->SetStringField(TEXT("rule"),FString::Join(R.SharedSource?*R.SharedSource:R.Source,TEXT(".")));
			if (&W==&First) Value->SetStringField(TEXT("unit"),R.Kind==EConstraintKind::Region?TEXT("radius"):R.Unit==ERuleUnit::Degrees?TEXT("deg"):R.Unit==ERuleUnit::Centimeters?TEXT("cm"):TEXT("ratio"));
			Where->SetObjectField(Key,Value);
		};
		DescribePeak(TEXT("over_deg"),Degrees);
		DescribePeak(TEXT("over_cm"),Cm);
		DescribePeak(TEXT("over_radius"),Region);
		DescribePeak(TEXT("over_ratio"),Ratio);
		if (First.Rule>=0) DescribePeak(TEXT("first_sampled_excess"),First);
		if (!Where->Values.IsEmpty()) Out->SetObjectField(TEXT("witness"),Where);
		if (Locks)
		{
			Out->SetNumberField(TEXT("lock_samples"),Locks);
			Out->SetNumberField(TEXT("lock_cm"),LockCm);
			Out->SetNumberField(TEXT("lock_deg"),LockDeg);
			if (LockDeg>0.) Out->SetNumberField(TEXT("lock_deg_time_s"),LockTimeDeg.AsDouble());
			if (LockCm>0.) Out->SetNumberField(TEXT("lock_cm_time_s"),LockTimeCm.AsDouble());
		}
		return Out;
	}
};
}
