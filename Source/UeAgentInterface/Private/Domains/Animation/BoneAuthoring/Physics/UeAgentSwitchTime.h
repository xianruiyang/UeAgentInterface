#pragma once

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FReactionBranch;
struct FDurationResponse;
// A trial curve is a predictor only. Its root never provides a transferable
// velocity or an impulse. Every new duration runs the real coupled step.
struct FSwitchTime
{
	enum EKind : uint8 { Joint, Envelope, Release, Compression, Bottom, Slip, Stick, Count };
	static const TCHAR* Name(EKind Type);
	// Smallest zero of a positive margin at time u in [0,1]. The
	// interpolant has initial derivative H*d0 and endpoint F1. A double
	// root is a candidate even in the absence of a sign change.
	static double First(double F0,double D0,double F1);
	static bool Earlier(Input::FRational Left,Input::FRational Right,double Fraction,Input::FRational& Out);
	static double SignedNormal(const FRow&,TConstArrayView<double>);
	static bool StickMargin(const FRow& Normal,const FRow& X,const FRow& Y,TConstArrayView<double> V,double& Margin);
	static double EnvelopeLoss(const FJointEnvelope& E,double X0,double Y0,double X1,double Y1);
	FReactionBranch* Branch=nullptr;
	const FDurationResponse* Time=nullptr;
	int32 Slopes=0;
	double U=1.;
	uint32 Mask=0;
	int32 Probes[Count]{};
	double Peak[Count]{};
	void Consider(EKind Type,double Fraction,double Error);
	void Boundary(const FRow& Row,const FState& Start,TConstArrayView<double> V,double H,double InvScale=1.);
	void Surface(const FLoadSample& Point,const FLoadPatch& Last,const FRow& Normal,TConstArrayView<double> V0,
		TConstArrayView<double> V,double H,double InvScale);
};

struct FSwitchStats
{
	int64 Observed[FSwitchTime::Count]{},Refined[FSwitchTime::Count]{};
	double Peak[FSwitchTime::Count]{};
	int64 Grouped=0,Conditioned=0,Local=0;
	int64 Slopes=0;
	void Add(const FSwitchTime& S,bool Cut);
	void Write(FJsonObject& Out) const;
};
}
