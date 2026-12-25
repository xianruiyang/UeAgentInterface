#pragma once

// No loads: preserve soft references, including unmounted shape assets.
namespace UeAgentRigAccess
{
	template <typename T>
	decltype(auto) ShapeAsset(T& Shape)
	{
		if constexpr (requires { Shape.ShapeProxy; }) return (Shape.ShapeProxy);
		else return (Shape.StaticMesh);
	}

	template <typename T>
	auto HostPath(const T& Identifier)
	{
		if constexpr (requires { Identifier.GetHostPath(); }) return Identifier.GetHostPath();
		else return Identifier.HostObject;
	}
}
