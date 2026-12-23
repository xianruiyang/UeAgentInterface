#pragma once

#include "DomainAdapters/Sequence/UeAgentSequenceMotion.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationEvaluation.h"
#include "Math/Transform.h"

class ULevelSequencePlayer;
class ALevelSequenceActor;
class UWorld;
class USceneComponent;

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
	class FEvaluation : public FSequenceEvaluation
	{
	public:
		FEvaluation(ULevelSequence& InSequence,const TArray<FRigTarget>& InTargets) : FSequenceEvaluation(InSequence), Targets(InTargets) {}
		bool Control(const FRigTarget& Target,FName Name,FTransform& World,FTransform& Basis,USceneComponent** Component=nullptr,
			const FObject& RotationObservation=nullptr) const;
		bool Reference(const FString& Name,const FRigTarget* Local,FTransform& World,USceneComponent** Component=nullptr) const;
		bool Bones(const FRigTarget& Target,const TArray<FName>& Names,TArray<FTransform>& Out) const;
	private:
		const TArray<FRigTarget>& Targets;
	};
}
