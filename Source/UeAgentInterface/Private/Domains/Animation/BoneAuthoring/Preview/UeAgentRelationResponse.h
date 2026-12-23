#pragma once
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentIntentSurface.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Reference samples are desired motion. No column is added to the
// articulated system and no sample is copied to a physical output track.
struct FRelationResponse
{
	struct FCurve
	{
		int Local=INDEX_NONE;
		TArray<double> Value;
		TArray<FQuat> Rotation;
		TArray<Input::FTimeWindow> Active;
		TArray<Input::FTimeWindow> Prescribed;
	};
	struct FProbe
	{
		int Node=INDEX_NONE,ResponseSlot=0;
		FVector Local=FVector::ZeroVector;
		double Radius=0.,Priority=1.;
		bool InRow=false;
		TArray<FVector> Section;
		TArray<int32,TInlineAllocator<1>> Shapes;
		TArray<int> Overrides;
		TArray<int,TInlineAllocator<3>> Upstream;
		struct FAxis
		{
			int Id=INDEX_NONE;
			bool Linear=false;
			TArray<Input::FTimeWindow> Fixed;
		};
		TArray<FAxis> Axes;
	};
	struct FEnvelope
	{
		FIntentPort Port;
		FString Name,Object;
		FVector Base=FVector::ZeroVector, Inward=FVector::ZeroVector, Across=FVector::ZeroVector;
		double Scale=0.;
		Input::FTimeWindow Range,Hold;
		TArray<int> SupportTracks,AttitudeTracks;
		TArray<FProbe> Links;
		TArray<int32,TInlineAllocator<1>> BaseShapes;
		// Barycentric material support inside the movable part of the base.
		TArray<FSensedPoint::FSample> Support;
		// Non-articulated strip before independent branches = INDEX_NONE.
		TMap<int32,int32> SurfaceSlots;
	};
	TArray<FEnvelope> Envelopes;
	int MissingSurface=0;
	void BindContact(const FParticipant& Part,const FScene& Scene,int Begin,const FContactGeometry& Geometry,
		const FDrive& Drive,TConstArrayView<int> Map);
	void Guide(const FScene& Scene,Input::FRational At,TConstArrayView<int> Selected,FDrive& Drive) const;
	TArray<FCurve> Channels;
	int Preferences=0,NotModeled=0,Unpowered=0,Driven=0;
	double PrepareMs=0.;
	bool Prepare(const FParticipant& Part,const Input::FInputSnapshot& Snap,
		const FDrive& Drive,TConstArrayView<int> Map,AssetEdit::FIssue& Issue);
	void Sample(const FParticipant& Part,TConstArrayView<int> Map,const FModel& Model,
		const FState& State,const FStep& Step,TConstArrayView<FJointCoordinates> Local,
		Input::FRational At,FDrive& Drive) const;
	void FinalSurfaces(const FScene& Scene,int Begin,const FParticipant& Part,FJsonObject& Report) const;
	void Describe(FJsonObject& Report,const FParticipant& Part,const FDrive& Drive,
		TConstArrayView<int> Map) const;
};
}
