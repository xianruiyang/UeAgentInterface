#pragma once

#include "UeAgentDocumentProvider.h"

class UBlueprint;
class UEdGraphNode;
class UEdGraph;
class USCS_Node;
class UWidgetBlueprint;
namespace UeAgentAuthoringNativeDefaults { class FScratchScope; }
namespace UeAgentDetailsAuthoringService { struct FCapturePolicy; }
namespace UE::UAI::BlueprintDraft
{
	using namespace AssetEdit;
	using FObject=TSharedPtr<FJsonObject>;
	using FValue=TSharedPtr<FJsonValue>;
	inline constexpr TCHAR Entry[]=TEXT("blueprint.hjson");
	inline constexpr TCHAR Components[]=TEXT("components.hjson");
	inline constexpr TCHAR Defaults[]=TEXT("defaults.hjson");
	inline constexpr TCHAR Widgets[]=TEXT("widgets.hjson");
	inline constexpr TCHAR AnimationSettingsFile[]=TEXT("animation.hjson");
	bool WidgetRecipe(const FJsonObject&);
	bool AnimationRecipe(const FJsonObject&);
	FObject AnimationFactoryInputs(const FJsonObject&, FIssue&);
	bool ReadWidgets(UWidgetBlueprint&,const FTarget&,IShardWriter&,FIssue&);
	bool PrepareWidgetEdits(UWidgetBlueprint&,const TArray<FDocumentEdit>&,const FObject&,FIssue&);
	bool WidgetChoices(UWidgetBlueprint&,const FJsonObject&,FObject&,FIssue&,const FJsonObject* Draft=nullptr);

	FString String(const FJsonObject& Object,const TCHAR* Field);
	FObject Group(const FObject& Parent,const FString& Name);
	FValue ValueAt(const FObject& Object,const TArray<FString>& Key);
	bool Error(FIssue& Issue,const FString& Code,const FString& Message);
	FString GraphKind(const UBlueprint& Blueprint,UEdGraph* Graph);
	UBlueprint* OpenBlueprint(const FTarget& Target,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,FIssue& Issue);
	UClass* CreationParent(const FJsonObject& Create,FIssue& Issue);
	FString FactoryLabel();

	// Per-graph pin type dependencies stay in the binary identity sidecar.
	inline constexpr auto InputSources=TEXT("$input_actions");
	inline constexpr auto AnimFieldFiles=TEXT("$anim_fields");
	struct FLayout
	{
		bool bFactorySeed = false;
		TMap<FString,UEdGraph*> GraphFiles;
		TMap<const UEdGraphNode*,FString> NodeKeys;
		TMap<FString,USCS_Node*> NodesByKey;
		TMap<const USCS_Node*,FString> ComponentKeys;
		TMap<FName,FString> VariableKeys;
		TMap<FString,FObject> Bindings;
		FLayout(UBlueprint& Blueprint,const FTarget& Target);
		UEdGraphNode* FindNode(const UEdGraph* Graph,const FString& Key) const;
	};
	const FStructProperty* AnimNodeProperty(const UEdGraphNode& Node);
	void SelectAnimSettings(const UEdGraphNode& Node,const FStructProperty& Property,UeAgentDetailsAuthoringService::FCapturePolicy& Policy);
	FObject DescribeGraph(const FLayout& Layout,UEdGraph& Graph,FIssue& Issue);
	FObject DescribeEntry(const FLayout& Layout,UBlueprint& Blueprint);
	bool ReadDocuments(const FTarget&,const TSet<FString>*,IShardWriter&,FIssue&);
	bool PrepareChanges(const FTarget&,const TArray<FDocumentEdit>&,TUniquePtr<IPreparedWrite>&,FIssue&,TFunction<void(UBlueprint&,const TMap<const UEdGraphNode*,FString>&)> Inspect = {});
	bool Find(const FTarget&,const FJsonObject&,const TArray<FString>&,const FJsonObject*,FObject&,FIssue&,UBlueprint* Proposed=nullptr);
}
