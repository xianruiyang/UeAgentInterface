#pragma once

#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentMotionAssistance.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneMotionModels.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationNode.h"

namespace UE::UAI::BoneAuthoring::Input { struct FPhysicalChannel; }
namespace UE::UAI::BoneAuthoring::Source
{
using FNode = DomainAdapters::Sequence::Animation::FNode;
using FWindow = Input::FTimeWindow;
struct FDriver
{
	FName Bone;
	FTransform Anchor;
	FString Channel;
	uint8 Axes = 7;
	FWindow Time;
	FPath Source;
};
struct FDefinitionInput
{
	UUeAgentSkeletonDefinition* Asset = nullptr;
	USkeleton* Skeleton = nullptr;
	USkeletalMesh* DeclaredMesh = nullptr;
	TSharedPtr<const FJsonObject> Fields;
};
struct FSourceValidator
{
	ULevelSequence& Sequence;
	AssetEdit::FIssue& Issue;
	FBindings& Bindings;
	Input::FSequenceClock Clock;
	FObject Events;
	FNode ModelBinding;
	FNode Authoring;
	using FExpanded=TMap<FString,TSharedPtr<const Input::FPhysicalChannel>>;
	bool ExpandTargets(FNode& Row,FExpanded& Expanded);
	using FIntentOption=TFunctionRef<void(const FString&,const FString&,const FString&,const TCHAR*,const FObject&)>;
	bool IntentOptions(const FNode& Row,const FString& Filter,FIntentOption Emit);
	void RemapIssue(const FExpanded& Expanded);
	Models::FRegistry ModelRegistry;
	TMap<FString, FDefinitionInput> Definitions;
	using FProfileKey = TPair<UUeAgentSkeletonDefinition*, USkeletalMesh*>;
	TMap<FProfileKey, TSharedPtr<FCompiledSkeletonDefinition>> Profiles;
	FSourceValidator(ULevelSequence& S, AssetEdit::FIssue& I,FBindings& InBindings);

	bool Fail(const FNode& N, FString Why, const TCHAR* Code = TEXT("invalid_bone_animation"));
	bool Fields(const FNode& N, std::initializer_list<const TCHAR*> Allowed);
	bool Map(const FNode& N, bool Required = false);
	bool Assistance(const FNode& N, const FWindow& Scope, Input::FAssistance& Policy);
	bool Time(const FNode& N, Input::FRational& Out, bool bEvent = true);
	bool Range(const FNode& N, const FWindow* Parent, FWindow& Out, bool Inherit = false);
	bool Values(const FNode& N, int32 Dim, double* V);
	bool Frame(const FNode& N, FTransform& T);
	bool LoopDelta(const FNode& N, FTransform& Delta);
	bool LoopSettings(const FNode& Output, TOptional<FTransform>& Delta, bool& Continuous);
	bool Axes(const FNode& N, uint8& Mask);
	bool Bone(const FNode& N, const FBinding& B, FName& Name);
	bool Reference(const FNode& N, bool Contact);
	bool Targets(const FNode& N, const FBinding& Binding, const FWindow& Scope);
	bool Actions(const FNode& N, const FString& Channel, const FWindow& Scope);
	bool Components(const FNode& N, const FBinding& Binding, const FCompiledSkeletonDefinition& Profile,
	                const FJsonObject& Definition, const FWindow& Scope);
	bool Contacts(const FNode& N, const FBinding& Binding, const FWindow& Scope);
	bool BindingDefinition(const FNode& Def,const FBinding& B,FDefinitionInput*& Out);
	const FCompiledSkeletonDefinition* ProfileFor(const FNode& Role,bool RequirePhysical);
	bool ModelScope(const FNode& Role,bool NeedTree,Models::FBindingScope& Out);
	bool ModelFields(const FNode& N,std::initializer_list<const TCHAR*> Roles,const FWindow& Window);
	bool ModelRules(const FNode& Role,const FPath& Key,const FObject& Rule);
	bool ValidateBinding(const FNode& N,FExpanded* Out=nullptr);
};
} // namespace UE::UAI::BoneAuthoring::Source
