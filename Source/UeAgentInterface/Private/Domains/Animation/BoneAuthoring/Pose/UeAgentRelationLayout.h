#pragma once

#include "Domains/Animation/BoneAuthoring/Definition/UeAgentRelationBundle.h"
namespace UE::UAI::BoneAuthoring::Relations
{
struct FRequest;
struct FSlot
{
	int Side=0, Strand=0;
	double Center=0., Radius=0., Lateral=0.;
};
struct FPassage
{
	int Side=0, Strand=0, Left=0, Right=0;
	double Clear[2]={};
};
struct FPermutation
{
	TArray<FSlot> Slots;
	TArray<FPassage> Narrow;
	double Score=0.;
	int Alternations=0, Reversed=0;
};
struct FLayout
{
	double Sign[2]={1.,1.}, Scale=0.;
	TArray<FPermutation> Options;
	TArray<TPair<int,int>> Links[2];
	bool Linear=false;
	void Build(const FRequest& Request,const FBundle (&Sides)[2]);
	TSharedPtr<FJsonObject> Describe(const FBundle (&Sides)[2]) const;
};
}
