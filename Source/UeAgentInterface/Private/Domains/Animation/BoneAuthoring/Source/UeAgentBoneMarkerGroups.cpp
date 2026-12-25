#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMarkerGroups.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"

namespace UE::UAI::BoneAuthoring::Source
{
bool ReadMarkerGroups(FSourceValidator& V, const FNode& Binding, const FWindow& Scope, Input::FMarkerPlan& Out)
{
	auto Map = Binding.At(TEXT("marker_groups"));
	if (!Map.Value) return true;
	if (!V.Map(Map)) return false;
	auto Names = [](const FNode& Node) {
		TArray<FString> Result;
		if (auto Object = Node.Object()) UaiJson::GetKeys(Object->Values, Result);
		Result.Sort();
		return Result;
	};
	auto Slot = [&](const FString& Name, const FString& Channel) {
		const int Existing = Out.Find(Name, Channel);
		if (Existing != INDEX_NONE) return Existing;
		const bool Contact = Channel == TEXT("contact");
		const auto Source = Binding.At(Contact ? TEXT("contacts") : TEXT("targets")).At(Name);
		const auto Mode = Source.At(Channel).At(TEXT("mode"));
		Input::EGoalMode Kind = Input::EGoalMode::Exact;
		if (Mode.Text()) Input::Relation::ParseMode(Mode.Value->AsString(), Kind);
		const TCHAR* Unit = Channel == TEXT("orientation") ? TEXT("deg") : Input::Relation::Unit(Kind);
		const int Index = Out.Slots.Add({Name, Channel, Unit, false, {}});
		auto& S = Out.Slots[Index];
		if (!Source.Object()) S.Unavailable = Contact ? TEXT("unknown_contact") : TEXT("unknown_target");
		else if (!Contact && !Source.At(Channel).Object() && !Source.At(TEXT("transform")).Object()) S.Unavailable = TEXT("unknown_channel");
		else if (Contact && Source.At(TEXT("mode")).Named({TEXT("release")})) S.Unavailable = TEXT("release_velocity_event");
		else if (Contact && (!Source.At(TEXT("mode")).Value || Source.At(TEXT("mode")).Named({TEXT("fixed")})))
			S.Unavailable = TEXT("fixed_lock_has_no_soft_gap");
		return Index;
	};
	auto Positive = [&](const FNode& N, double& Number) {
		if (N.Number() && N.Value->TryGetNumber(Number) && FMath::IsFinite(Number) && Number > 0.) return true;
		return V.Fail(N, TEXT("Supply a positive finite marker tolerance in the selected channel's unit."));
	};
	for (const auto& Name : Names(Map))
	{
		const auto N = Map.At(Name);
		auto& Group = Out.Groups.AddDefaulted_GetRef();
		Group.Name = Name;
		if (!V.Fields(N,{TEXT("range"),TEXT("targets"),TEXT("contacts"),TEXT("depth_order")}) ||
		    !V.Range(N.At(TEXT("range")), &Scope, Group.Window, true)) return false;
		const auto Targets = N.At(TEXT("targets")), Contacts = N.At(TEXT("contacts")), Depth = N.At(TEXT("depth_order"));
		if (!V.Map(Targets) || !V.Map(Contacts) || !V.Map(Depth)) return false;
		for (const auto& Target : Names(Targets))
		{
			const auto Channel = Targets.At(Target);
			if (!V.Fields(Channel, {TEXT("position"),TEXT("orientation")})) return false;
			for (const auto& Field : Names(Channel))
			{
				auto& T = Group.Terms.AddDefaulted_GetRef();
				T.First = Slot(Target, Field);
				if (!Positive(Channel.At(Field), T.Tolerance)) return false;
			}
		}
		for (const auto& Contact : Names(Contacts))
		{
			auto& T = Group.Terms.AddDefaulted_GetRef();
			T.First = Slot(Contact, TEXT("contact"));
			if (!Positive(Contacts.At(Contact), T.Tolerance)) return false;
		}
		for (const auto& Label : Names(Depth))
		{
			const auto Order = Depth.At(Label);
			if (!V.Fields(Order, {TEXT("near"),TEXT("far"),TEXT("gap_cm"),TEXT("tolerance_cm")})) return false;
			const auto Near = Order.At(TEXT("near")), Far = Order.At(TEXT("far")), Gap = Order.At(TEXT("gap_cm"));
			if (!Near.Text() || !Far.Text()) return V.Fail(Order, TEXT("Select near and far camera projection targets."));
			auto& T = Group.Terms.AddDefaulted_GetRef();
			T.Order = Label;
			T.First = Slot(Near.Value->AsString(), TEXT("position"));
			T.Second = Slot(Far.Value->AsString(), TEXT("position"));
			Out.Slots[T.First].Depth = Out.Slots[T.Second].Depth = true;
			if (!Positive(Order.At(TEXT("tolerance_cm")), T.Tolerance)) return false;
			if (Gap.Value && (!Gap.Number() || !Gap.Value->TryGetNumber(T.Gap) || !FMath::IsFinite(T.Gap) || T.Gap<0.))
				return V.Fail(Gap, TEXT("Supply a nonnegative finite separation in centimeters."));
		}
	}
	return true;
}
}
