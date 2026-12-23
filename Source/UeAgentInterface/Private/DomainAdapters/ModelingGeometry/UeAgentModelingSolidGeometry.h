#pragma once

#include "CoreMinimal.h"
#include "DynamicMesh/DynamicMesh3.h"

class FJsonObject;
class UDynamicMesh;
class UWorld;
class UUeAgentModelingSolidState;

namespace UE::UAI::DomainAdapters::ModelingGeometry::Solid
{
	bool ReadPose(const FJsonObject& Object, const TCHAR* Field, FTransform& Out, FString& Error);

	// Per-command staging area. Nothing here is a registered component or a scene Actor.
	struct FEvaluation
	{
		UWorld& World;
		const FTransform ResultToWorld;
		const UUeAgentModelingSolidState* Previous;
		TMap<FString, Geometry::FDynamicMesh3> NewSources;
		TSet<FString> UsedSources;

		bool Build(FJsonObject& Recipe, Geometry::FDynamicMesh3& Out, FJsonObject& Facts, FString& Error);
	private:
		bool Operand(FJsonObject& Spec, Geometry::FDynamicMesh3& Out, FString& Error);
		bool Capture(FJsonObject& Spec, Geometry::FDynamicMesh3& Out, FString& Error);
	};
}
