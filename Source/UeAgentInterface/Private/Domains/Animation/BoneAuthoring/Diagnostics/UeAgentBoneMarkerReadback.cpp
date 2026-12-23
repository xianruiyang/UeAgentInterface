#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMarkerReadback.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneContactReadback.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Algo/BinarySearch.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
using Input::FRational;
void FMarkerReadback::BindLinks(Readback::FContext& In, const FCompiledSkeletonDefinition& Tree)
{
	// A slot can have many actions. Compare only complete joint origins in
	// exactly the same reference, independent of the action at a handoff.
	using FSeries = Readback::FSeries;
	auto SameFrame = [](const Input::FReference& A,const Input::FReference& B) {
		return A.Kind==B.Kind && A.Binding.Equals(B.Binding,ESearchCase::CaseSensitive) &&
		       A.Bone==B.Bone && A.Anchor.Equals(B.Anchor,0.);
	};
	TArray<const FSeries*> Origins;
	Origins.Init(nullptr,In.Markers.Slots.Num());
	TBitArray<> Excluded(false,Origins.Num());
	for (const auto& S : In.Series)
	{
		const int Id=S.MarkerSlot;
		if (!Origins.IsValidIndex(Id) || Excluded[Id] || !In.Markers.Slots[Id].Unavailable.IsEmpty()) continue;
		const auto* Prior=Origins[Id];
		if (S.Contact || S.Channel!=Readback::EChannel::Position || S.Axes!=7 ||
		    S.Goal.Mode!=Input::EGoalMode::Exact || !S.Anchor.GetTranslation().IsZero() ||
		    (Prior && (S.Bone!=Prior->Bone || !SameFrame(S.Ref,Prior->Ref))))
		{
			Excluded[Id]=true;
			Origins[Id]=nullptr;
		}
		else Origins[Id]=&S;
	}
	for (auto& Group : In.Markers.Groups)
	{
		Group.FixedLinks.Reset();
		TMap<FName,TArray<int>> ByBone;
		for (int K=0; K<Group.Terms.Num(); ++K)
			if (Group.Terms[K].Second==INDEX_NONE)
				if (const auto* S=Origins[Group.Terms[K].First]) ByBone.FindOrAdd(S->Bone).Add(K);
		for (int K=0; K<Group.Terms.Num(); ++K)
		{
			if (Group.Terms[K].Second!=INDEX_NONE) continue;
			const auto* Child=Origins[Group.Terms[K].First];
			const int* Id=Child ? Tree.IndexByName.Find(Child->Bone) : nullptr;
			if (!Id || Tree.Bones[*Id].Frame.SlideAxes) continue;
			const int Parent=Tree.Bones[*Id].Parent;
			if (Parent==INDEX_NONE) continue;
			const auto* Parents=ByBone.Find(Tree.Bones[Parent].Frame.Name);
			if (!Parents) continue;
			bool Fixed=true;
			for (int J=Parent; J!=INDEX_NONE; J=Tree.Bones[J].Parent)
			{
				const auto& Frame=Tree.Bones[J].Frame;
				const auto Scale=Frame.ZeroLocal.GetScale3D();
				if (Frame.ScaleAxes || !(Scale.X>0.) || Scale.X!=Scale.Y || Scale.X!=Scale.Z)
				{ Fixed=false; break; }
			}
			if (Fixed) for (int P : *Parents)
				if (SameFrame(Origins[Group.Terms[P].First]->Ref,Child->Ref)) Group.FixedLinks.Add({P,K});
		}
	}
}
void FMarkerReadback::Observe(const Readback::FSeries& S, int Index, const TOptional<FVector4d>& Actual,
                              TOptional<double> Depth, const TCHAR* Missing)
{
	const auto& P = S.Points[Index];
	const int I = Algo::LowerBound(Context.MarkerTimes,P.Time);
	if (!Context.MarkerTimes.IsValidIndex(I) || Context.MarkerTimes[I]!=P.Time) return;
	FSample Value;
	Value.Depth = Depth;
	if (!NativeAvailable) Value.Missing = TEXT("native_unavailable");
	else if (!Actual) Value.Missing = Missing ? Missing : TEXT("pose_or_reference");
	else if (S.Contact)
	{
		const auto Gap = S.SoftContact ? FContactReadback::GapError(*S.SoftContact,*Actual) : TOptional<double>();
		if (Gap) Value.Error = *Gap;
		else Value.Missing = TEXT("contact_offset_or_gap_unavailable");
	}
	else if (Input::Relation::Band(S.Goal))
		Value.Error = FMath::Abs(Actual->X - Input::Relation::Clamp(S.Goal,Actual->X));
	else if (!P.PlanKnown) Value.Missing = TEXT("plan_unavailable");
	else if (S.Channel == Readback::EChannel::Orientation)
	{
		// A half turn still has a unique angular distance.
		const auto& A = P.Plan;
		const auto& B = *Actual;
		Value.Error = FMath::RadiansToDegrees(FQuat(A.X,A.Y,A.Z,A.W).AngularDistance(FQuat(B.X,B.Y,B.Z,B.W)));
	}
	else
	{
		FVector Delta;
		if (Readback::Difference(S.Channel,S.Axes,P.Plan,*Actual,Delta)) Value.Error = Delta.Size();
		else Value.Missing = TEXT("undefined_difference");
	}
	if (!FMath::IsFinite(Value.Error)) Value.Missing = TEXT("non_finite");
	if (!Value.Missing && !S.Contact && S.Channel==Readback::EChannel::Position &&
	    S.Goal.Mode==Input::EGoalMode::Exact && Actual && P.PlanKnown)
	{
		Value.Position=&P;
		Value.Native=FVector(*Actual);
	}
	const FIntPoint Key(I,S.MarkerSlot);
	if (Index > 0) Incoming.Add(Key,Value);
	if (Index+1 < S.Points.Num()) Outgoing.Add(Key,Value);
}
namespace
{
struct FMarkerCoverage
{
	double Satisfied = 0., Interrupted = 0., Missing = 0., Longest = 0.;
	int Measured = 0, Passing = 0, Unknown = 0;
	FRational RunBegin, Begin, End;
	bool InRun = false;
	void Side(bool Known, bool Pass)
	{
		if (!Known) ++Unknown;
		else { ++Measured; Passing += int(Pass); }
	}
	void Span(FRational A, FRational B, bool Known, bool Pass)
	{
		const double Seconds = B.AsDouble() - A.AsDouble();
		if (!Known) Missing += Seconds;
		else if (Pass) Satisfied += Seconds;
		else
		{
			Interrupted += Seconds;
			if (!InRun) RunBegin = A;
			const double Duration = B.AsDouble() - RunBegin.AsDouble();
			if (Duration > Longest) { Longest = Duration; Begin = RunBegin; End = B; }
		}
		InRun = Known && !Pass;
	}
	void Write(FJsonObject& Row) const
	{
		Row.SetNumberField(TEXT("measured_sides"),Measured);
		Row.SetNumberField(TEXT("satisfied_sides"),Passing);
		Row.SetNumberField(TEXT("missing_sides"),Unknown);
		Row.SetNumberField(TEXT("satisfied_s"),Satisfied);
		Row.SetNumberField(TEXT("interrupted_s"),Interrupted);
		Row.SetNumberField(TEXT("missing_s"),Missing);
		Row.SetNumberField(TEXT("longest_interruption_s"),Longest);
		if (Longest>0.) Row.SetObjectField(TEXT("longest_interruption"),Readback::Range(Begin,End));
	}
};
struct FMarkerMember
{
	FMarkerCoverage Coverage;
	FString Label, MissingSource;
	const TCHAR* Reason = nullptr;
	FRational FirstMissing, At;
	double Peak = -1.;
};
struct FLinkObservation
{
	FRational At;
	bool Incoming=false;
	double Plan=0., Played=0., Mismatch=0., Center=0., ParentError=0., ChildError=0.;
	TSharedRef<FJsonObject> Write(double Budget) const
	{
		auto Row=MakeShared<FJsonObject>();
		Row->SetNumberField(TEXT("at_s"),At.AsDouble());
		Row->SetStringField(TEXT("side"),Incoming ? TEXT("incoming") : TEXT("outgoing"));
		Row->SetNumberField(TEXT("plan_length_cm"),Plan);
		Row->SetNumberField(TEXT("native_length_cm"),Played);
		Row->SetNumberField(TEXT("length_mismatch_cm"),Mismatch);
		Row->SetNumberField(TEXT("midpoint_error_cm"),Center);
		Row->SetNumberField(TEXT("parent_error_cm"),ParentError);
		Row->SetNumberField(TEXT("child_error_cm"),ChildError);
		Row->SetNumberField(TEXT("max_endpoint_error_floor_cm"),.5*Mismatch);
		const double Floor=Mismatch/Budget;
		if (FMath::IsFinite(Floor)) Row->SetNumberField(TEXT("max_ratio_floor"),Floor);
		return Row;
	}
};
struct FLinkSummary
{
	int Measured=0;
	FLinkObservation LengthPeak, CenterPeak;
};
FString MarkerSource(const Input::FMarkerSlot& Slot)
{
	return Slot.Channel == TEXT("contact") ? TEXT("contacts.") + Slot.Name :
	       TEXT("targets.") + Slot.Name + TEXT(".") + Slot.Channel;
}
}
void FMarkerReadback::Publish(FJsonObject& Motion) const
{
	const auto& Plan = Context.Markers;
	const auto& Times = Context.MarkerTimes;
	auto Reports = MakeShared<FJsonObject>();
	for (const auto& Group : Plan.Groups)
	{
		FMarkerCoverage Overall;
		TArray<FMarkerMember> Members;
		TArray<FLinkSummary> Links;
		Links.SetNum(Group.FixedLinks.Num());
		for (const auto& T : Group.Terms)
			Members.AddDefaulted_GetRef().Label = T.Second==INDEX_NONE ? MarkerSource(Plan.Slots[T.First]) : TEXT("depth_order.") + T.Order;
		const int Start = Algo::LowerBound(Times,Group.Window.Begin);
		for (int I=Start; I+1<Times.Num() && Times[I+1]<=Group.Window.End; ++I)
		{
			const auto A = Times[I], B = Times[I+1];
			const bool Selected = Context.Full || Context.Selected.ContainsByPredicate([&](const auto& W) {
				return W.Begin<=A && B<=W.End;
			});
			bool Complete[2] = {!Members.IsEmpty(),!Members.IsEmpty()}, Pass[2] = {true,true};
			for (int K=0; K<Members.Num(); ++K)
			{
				const auto& T = Group.Terms[K];
				auto& Stats = Members[K];
				bool Known[2] = {}, Good[2] = {};
				for (int Side=0; Side<2; ++Side)
				{
					const int At = I+Side;
					const auto& Samples = Side ? Incoming : Outgoing;
					int MissingSlot = INDEX_NONE;
					const TCHAR* Reason = nullptr;
					auto Read = [&](int Slot) -> const FSample* {
						const auto& Field = Plan.Slots[Slot];
						const auto* Value = Samples.Find(FIntPoint(At,Slot));
						if (!Field.Unavailable.IsEmpty()) Reason = *Field.Unavailable;
						else if (!Selected) Reason = TEXT("outside_readback");
						else if (!Value) Reason = TEXT("inactive_in_interval");
						else if (Value->Missing) Reason = Value->Missing;
						if (Reason) { MissingSlot = Slot; return nullptr; }
						return Value;
					};
					const auto* First = Read(T.First);
					double Error = First ? First->Error : 0.;
					if (First && T.Second!=INDEX_NONE)
					{
						const auto* Second = Read(T.Second);
						if (Second)
						{
							if (!T.Comparable) Reason = TEXT("incompatible_camera_pair");
							else if (!First->Depth || !Second->Depth) Reason = TEXT("depth_unavailable");
							else Error = FMath::Max(0.,T.Gap - (*Second->Depth - *First->Depth));
						}
					}
					if (Reason)
					{
						if (!Stats.Reason)
						{
							Stats.Reason = Reason;
							Stats.FirstMissing = Times[At];
							if (MissingSlot!=INDEX_NONE) Stats.MissingSource = MarkerSource(Plan.Slots[MissingSlot]);
						}
					}
					else
					{
						Known[Side] = true;
						Good[Side] = Error<=T.Tolerance;
						if (Error>Stats.Peak) { Stats.Peak=Error; Stats.At=Times[At]; }
					}
					Complete[Side] &= Known[Side];
					Pass[Side] &= Good[Side];
					Stats.Coverage.Side(Known[Side],Good[Side]);
				}
				Stats.Coverage.Span(A,B,Known[0] && Known[1],Good[0] && Good[1]);
			}
			for (int Side=0; Side<2; ++Side)
			{
				Overall.Side(Complete[Side],Pass[Side]);
				if (!Selected || Links.IsEmpty()) continue;
				const int At=I+Side;
				const auto* Pose=Context.Frames.Find(Times[At]);
				if (!Pose) continue;
				// Readback uses rotated world centimetres. A non-uniform
				// component scale would make length depend on orientation.
				const auto Scale=Pose->Component.GetScale3D();
				if (!(Scale.X>0.) || Scale.X!=Scale.Y || Scale.X!=Scale.Z) continue;
				const auto& Samples=Side ? Incoming : Outgoing;
				for (int J=0; J<Links.Num(); ++J)
				{
					const auto Pair=Group.FixedLinks[J];
					const auto* Parent=Samples.Find(FIntPoint(At,Group.Terms[Pair.X].First));
					const auto* Child=Samples.Find(FIntPoint(At,Group.Terms[Pair.Y].First));
					if (!Parent || !Child || !Parent->Position || !Child->Position) continue;
					const FVector P(Parent->Position->Plan), C(Child->Position->Plan);
					FLinkObservation V;
					V.At=Times[At];
					V.Incoming=Side!=0;
					V.Plan=(C-P).Size();
					V.Played=(Child->Native-Parent->Native).Size();
					V.Mismatch=FMath::Abs(V.Played-V.Plan);
					V.Center=.5*((Child->Native-C)+(Parent->Native-P)).Size();
					V.ParentError=Parent->Error;
					V.ChildError=Child->Error;
					if (!FMath::IsFinite(V.Mismatch) || !FMath::IsFinite(V.Center)) continue;
					auto& Link=Links[J];
					if (!Link.Measured || V.Mismatch>Link.LengthPeak.Mismatch) Link.LengthPeak=V;
					if (!Link.Measured || V.Center>Link.CenterPeak.Center) Link.CenterPeak=V;
					++Link.Measured;
				}
			}
			Overall.Span(A,B,Complete[0] && Complete[1],Pass[0] && Pass[1]);
		}
		auto Report = Readback::Range(Group.Window.Begin,Group.Window.End);
		Overall.Write(*Report);
		if (!Links.IsEmpty())
		{
			TArray<TSharedPtr<FJsonValue>> Results;
			for (int J=0; J<Links.Num(); ++J)
			{
				const auto Pair=Group.FixedLinks[J];
				const auto& Link=Links[J];
				auto Row=MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("parent"),Members[Pair.X].Label);
				Row->SetStringField(TEXT("child"),Members[Pair.Y].Label);
				Row->SetNumberField(TEXT("measured_sides"),Link.Measured);
				Row->SetNumberField(TEXT("unmeasured_sides"),Overall.Measured+Overall.Unknown-Link.Measured);
				if (Link.Measured)
				{
					const double Budget=Group.Terms[Pair.X].Tolerance+Group.Terms[Pair.Y].Tolerance;
					if (FMath::IsFinite(Budget)) Row->SetNumberField(TEXT("tolerance_sum_cm"),Budget);
					Row->SetObjectField(TEXT("worst_length"),Link.LengthPeak.Write(Budget));
					if (Link.LengthPeak.At!=Link.CenterPeak.At || Link.LengthPeak.Incoming!=Link.CenterPeak.Incoming)
						Row->SetObjectField(TEXT("worst_midpoint"),Link.CenterPeak.Write(Budget));
				}
				Results.Add(MakeShared<FJsonValueObject>(Row));
			}
			Report->SetArrayField(TEXT("fixed_links"),MoveTemp(Results));
			Report->SetStringField(TEXT("fixed_link_basis"),TEXT("Same-side joint origins in one reference. Floors assume the observed native length. A shared midpoint peak is reported under worst_length. No feasibility verdict."));
		}
		TArray<TSharedPtr<FJsonValue>> Terms;
		int Worst = INDEX_NONE;
		double WorstRatio = -1.;
		for (int K=0; K<Members.Num(); ++K)
		{
			const auto& T = Group.Terms[K];
			const auto& Stats = Members[K];
			const auto& Slot = Plan.Slots[T.First];
			auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("source"),Stats.Label);
			Row->SetNumberField(TEXT("tolerance"),T.Tolerance);
			Row->SetStringField(TEXT("unit"),T.Second==INDEX_NONE ? Slot.Unit : FString(TEXT("cm")));
			if (T.Second!=INDEX_NONE)
			{
				Row->SetStringField(TEXT("near"),Slot.Name);
				Row->SetStringField(TEXT("far"),Plan.Slots[T.Second].Name);
				Row->SetNumberField(TEXT("gap_cm"),T.Gap);
			}
			if (Stats.Reason)
			{
				Row->SetStringField(TEXT("first_missing_reason"),Stats.Reason);
				Row->SetNumberField(TEXT("first_missing_s"),Stats.FirstMissing.AsDouble());
				if (!Stats.MissingSource.IsEmpty()) Row->SetStringField(TEXT("missing_source"),Stats.MissingSource);
			}
			if (Stats.Peak>=0.)
			{
				Row->SetNumberField(TEXT("max_error"),Stats.Peak);
				Row->SetNumberField(TEXT("at_s"),Stats.At.AsDouble());
				const double Ratio = Stats.Peak/T.Tolerance;
				if (Ratio>WorstRatio) { Worst=K; WorstRatio=Ratio; }
			}
			Stats.Coverage.Write(*Row);
			Terms.Add(MakeShared<FJsonValueObject>(Row));
		}
		if (Worst!=INDEX_NONE)
		{
			Report->SetStringField(TEXT("worst_observed_term"),Members[Worst].Label);
			Report->SetNumberField(TEXT("at_s"),Members[Worst].At.AsDouble());
			if (FMath::IsFinite(WorstRatio)) Report->SetNumberField(TEXT("max_ratio"),WorstRatio);
		}
		if (Terms.IsEmpty()) Report->SetStringField(TEXT("unavailable"),TEXT("no_members"));
		Report->SetArrayField(TEXT("members"),MoveTemp(Terms));
		Reports->SetObjectField(Group.Name,Report);
	}
	Motion.SetStringField(TEXT("marker_group_basis"),TEXT("Exact native playback at keys, half intervals and declared boundaries. Each action supplies its own endpoint plan. Both ends of a measured span must satisfy every member. No continuous or mesh-contact certificate."));
	Motion.SetObjectField(TEXT("marker_groups"),Reports);
}
}
