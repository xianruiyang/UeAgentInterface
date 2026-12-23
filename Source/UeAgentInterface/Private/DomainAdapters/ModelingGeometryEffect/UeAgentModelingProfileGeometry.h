#pragma once

#include "CoreTypes.h"
#include "Containers/UnrealString.h"

class FJsonObject;

namespace UE::Geometry
{
	class FDynamicMesh3;
}

namespace UE::UAI::ModelingProfileGeometry
{
	// All input and output positions are in solid-local centimeters. A profile
	// is drawn in its own XY plane and its optional rigid pose places that plane.
	bool BuildLoft(const FJsonObject& Recipe, UE::Geometry::FDynamicMesh3& Out, FString& Error, FJsonObject& Facts);

	// LatitudeSteps counts intervals from the equator to the single upper pole.
	bool BuildHemisphere(double RadiusCm, int32 LongitudeSteps, int32 LatitudeSteps,
		UE::Geometry::FDynamicMesh3& Out, FString& Error);
}
