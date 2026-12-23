#pragma once

#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"

namespace UE::UAI::BoneAuthoring::Collision
{
class FSceneObservation;
/** Capture only the requested LODs. A paired anchor is frozen once.
 * fit/outside query the shared local tree, never a scene survey. */
class FContactSurfaces
{
public:
	void Request(const Solve::Hard::FContact& Contact);
	bool Requests(const FString& Alias) const { return Requested.Contains(Alias); }
	bool IsEmpty() const { return Requested.IsEmpty(); }
	void Capture(const FString& Alias, UObject& Selected);
	TSharedPtr<const FMeshLOD> RigidLOD(const FString& Binding,int32 Lod) const { return Rigid.FindRef({Binding,Lod}); }
	bool BindAll(const FString& Owner, const FSceneObservation& Scene,
	          TArray<Solve::Hard::FContact>& Contacts, AssetEdit::FIssue& Issue) const;
private:
	TMap<FString, TArray<int32>> Requested;
	TMap<TPair<FString,int32>, TSharedPtr<const FMeshLOD>> Rigid;
	TMap<TPair<FString,int32>, TSharedPtr<const Solve::Hard::IMaterialSurface>> Fields;
	TSet<TPair<FString,int32>> NeedField;
	TMap<TPair<FString,int32>, FString> Missing;
};
} // namespace UE::UAI::BoneAuthoring::Collision
