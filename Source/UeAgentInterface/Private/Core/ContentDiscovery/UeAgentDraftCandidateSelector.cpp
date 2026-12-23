#include "Core/ContentDiscovery/UeAgentDraftCandidateSelector.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::ContentDiscovery
{
bool DraftCandidateSelector(const TArray<FNameSelectionEntry>& Catalog, int32 Index, TSharedPtr<FJsonObject>& Out, Contract::FDiagnostic& Error)
{
	const auto& Candidate = Catalog[Index];
	auto Accept = [&](const TMap<FString,FString>& Select)
	{
		int32 Found = INDEX_NONE;
		if (!TryResolveNameSelection(Catalog, Candidate.Name, Select, Found, Error) || Found == INDEX_NONE
			|| Catalog[Found].Identity != Candidate.Identity) return false;
		Out = MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("name"), Candidate.Name);
		auto Values = MakeShared<FJsonObject>();
		for (const auto& Part : Select) Values->SetStringField(Part.Key, Part.Value);
		if (!Values->Values.IsEmpty()) Out->SetObjectField(TEXT("select"), Values);
		return true;
	};
	if (Accept({})) return true;
	TArray<FString> Keys;
	Candidate.Select.GetKeys(Keys);
	Keys.Sort([&](const FString& A,const FString& B) {
		const int32 Left = A.Len()+Candidate.Select[A].Len(), Right = B.Len()+Candidate.Select[B].Len();
		return Left==Right ? A<B : Left<Right;
	});
	for (const auto& Key : Keys) if (Accept({{Key,Candidate.Select[Key]}})) return true;
	for (int32 I=0; I<Keys.Num(); ++I)
		for (int32 J=I+1; J<Keys.Num(); ++J)
			if (Accept({{Keys[I],Candidate.Select[Keys[I]]},{Keys[J],Candidate.Select[Keys[J]]}})) return true;
	return false;
}
}
