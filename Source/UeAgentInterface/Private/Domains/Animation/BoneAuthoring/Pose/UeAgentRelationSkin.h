#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Relations
{
struct FPathReview
{
	struct FBlock
	{
		bool Valid=false;
		int A=-1,B=-1;
		double At=0.,Length=0.;
	};
	struct FElement
	{
		FBlock Initial,Residual;
		int Open=0,Fixed=0,Intervals=0,Hits=0,Rechecked=0,Splits=0;
		double Merit=0.;
	};
	FElement Surface,Support;
	int Selection=0,Attempts=1,Alternations=0;
	double TravelError() const {return Surface.Merit+Support.Merit;}
};
struct FPoseProblem;
struct FBindingPoint
{
	struct FTerm {int Index;FVector Offset;double Weight;};
	TArray<FTerm,TInlineAllocator<4>> Blend;
	FVector Evaluate(TConstArrayView<FTransform> Pose) const
	{
		FVector P=FVector::ZeroVector;
		for (const auto& T:Blend) P+=Pose[T.Index].TransformPosition(T.Offset)*T.Weight;
		return P;
	}
	void Accumulate(const FBindingPoint& Other,double Weight);
};
struct FPairRow
{
	FBindingPoint A,B;
	FVector Axis=FVector::ZeroVector;
	double Distance=0.,Weight=0.;
	bool Contact=false;
	double Gap(TConstArrayView<FTransform> Pose) const {return Axis|(A.Evaluate(Pose)-B.Evaluate(Pose));}
};
struct FRelationSkin
{
	struct FFace
	{
		FIntVector Index;
		int Winding=0,Id=0;
		double ReferenceArea=0.;
		FVector Normal=FVector::ZeroVector;
		FBox Box{ForceInit};
	};
	struct FPatch
	{
		int Side=0,Strand=-1,Bone=-1,Order=-1;
		bool Terminal=false, Offset=false;
		FBox Box{ForceInit};
		TArray<int> Vertices;
		TArray<FFace> Faces;
		TArray<FBox> Nodes;
	};
	struct FMark
	{
		int Source=-1,Face=-1,Peer=-1,Other=-1;
		FVector Bary=FVector::ZeroVector;
		double Rank=DBL_MAX;
	};
	struct FArea
	{
		FMark Marker;
		double Total=0.,Covered=0.,GapIntegral=0.,Unoriented=0.,Alignment=0.;
		double LargestHole=0.,InsideHalf=0.,Farthest=0.;
		TMap<int,double> CoveredBy;
	};
	TArray<FArea> Coverage(double Band,const FPoseProblem* Job=nullptr,TArray<FPairRow>* Rows=nullptr,double Force=0.) const;
	struct FSummary
	{
		int Crossings=0;
		double Length=0.,Deficit=0.,Distance=0.,Largest=0.;
	};
	struct FPair
	{
		int A,B;
		double Minimum=DBL_MAX,Line=0.,Depth=0.;
		int Hits=0;
	};
	// Match the mesh topology used by the independent native surface query.
	// UV splits of the same welded vertex are one material attachment.
	TArray<int> Weld;
	bool Shared(FIntVector I,FIntVector J) const
	{
		for (int k=0;k<3;++k) for (int l=0;l<3;++l)
			if (I[k]==J[l] || (Weld[I[k]]>=0 && Weld[I[k]]==Weld[J[l]])) return true;
		return false;
	}
	TArray<FBindingPoint> Anchors;
	TArray<FVector> Positions;
	TArray<FPatch> Parts;
	TArray<FPair> Pairs;
	double Scale=1.;
	int Relation=0;
	bool SupportOnly=false;
	bool Build(const FPoseProblem& Job,int Index,bool UpstreamOnly=false);
	double Passages(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Strength,bool Report=false) const;
	double FaceSupports(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Open) const;
	void Clearance(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Factor);
	void Refit(TConstArrayView<FTransform> Pose);
	FSummary Sample(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Weight,double Attraction,bool Report=false,bool PlaneGuide=false);
};
}
