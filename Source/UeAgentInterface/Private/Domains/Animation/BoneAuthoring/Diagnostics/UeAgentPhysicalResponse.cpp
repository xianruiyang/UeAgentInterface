#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "UeAgentJsonFields.h"
#include "UeAgentAssetEdit.h"
#include "Algo/BinarySearch.h"
#include "Dom/JsonObject.h"
#include "Misc/ScopeLock.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
namespace Recorded
{
using FObject=TSharedRef<FJsonObject>;
static FCriticalSection Guard;
static TArray<TSharedPtr<FPhysicalTrace>> Recent;
static uint64 Serial=0;
static constexpr int64 Limit=32ll*1024*1024;

// JSON cannot represent NaN or infinity. A failed projection must still
// expose the accepted state and the location of the faulty component.
// Copy on change, since the stored report may have concurrent readers.
static TSharedPtr<FJsonValue> DiagnosticValue(const TSharedPtr<FJsonValue>& V)
{
	if (!V) return V;
	if (V->Type==EJson::Number && !FMath::IsFinite(V->AsNumber()))
		return MakeShared<FJsonValueString>(TEXT("nonfinite"));
	if (V->Type==EJson::Object)
	{
		const auto& Source=V->AsObject();
		TSharedPtr<FJsonObject> Out;
		for (const auto& Item:Source->Values)
		{
			const auto Safe=DiagnosticValue(Item.Value);
			if (Safe==Item.Value) continue;
			if (!Out) Out=MakeShared<FJsonObject>(*Source);
			Out->SetField(Item.Key,Safe);
		}
		if (Out) return MakeShared<FJsonValueObject>(Out);
	}
	else if (V->Type==EJson::Array)
	{
		const auto& Data=V->AsArray();
		TArray<TSharedPtr<FJsonValue>> Out;
		for (int I=0;I<Data.Num();++I)
		{
			const auto Safe=DiagnosticValue(Data[I]);
			if (Safe==Data[I]) continue;
			if (Out.IsEmpty()) Out=Data;
			Out[I]=Safe;
		}
		if (!Out.IsEmpty()) return MakeShared<FJsonValueArray>(Out);
	}
	return V;
}

static void Copy(const FJsonObject& A,FJsonObject& B,std::initializer_list<const TCHAR*> Keys)
{
	for (const auto* K:Keys) if (const auto V=A.TryGetField(K)) B.SetField(K,V);
}
static void Point(FJsonObject& Row,const TCHAR* Name,const FVector& V)
{
	Row.SetArrayField(Name,{MakeShared<FJsonValueNumber>(V.X),MakeShared<FJsonValueNumber>(V.Y),MakeShared<FJsonValueNumber>(V.Z)});
}
static bool MatchesShape(const FString& Name,const FString& Which)
{
	return Which.IsEmpty() || Name==Which || Name.StartsWith(Which+TEXT("."),ESearchCase::CaseSensitive);
}
static bool MatchesGoal(const FResponseIndex::FTarget& T,const TArray<FString>& Key,bool All)
{
	if (Key.Num()<2 || (!All && T.Alias!=Key[1])) return false;
	if (Key.Num()<4) return true;
	if (Key[2]==TEXT("bones")) return T.Bone==Key[3];
	if (Key[2]!=TEXT("targets")) return true;
	if (!T.Path.IsValidIndex(3) || T.Path[3]!=Key[3]) return false;
	if (All || Key.Num()==4) return true;
	if (T.Path.Num()<Key.Num()) return false;
	for (int K=4;K<Key.Num();++K) if (T.Path[K]!=Key[K]) return false;
	return true;
}
static FObject StateAt(const FPhysicalTrace& Trace,const FPhysicalReading& Reading,
	const TArray<FString>& Key,bool All,const FString& Which={},const FString& View={})
{
	auto Out=MakeShared<FJsonObject>();
	Out->SetNumberField(TEXT("time_s"),Reading.Time);
	if (Reading.Assistance && (All || View==TEXT("assistance")))
	{
		if (Reading.GoalLayout==Trace.Index.GoalLayout) Out->SetObjectField(TEXT("assistance"),Reading.Assistance);
		else
		{
			// Remap only the response being requested. A shared checkpoint
			// remains usable by consumers with a different set of tracks.
			auto Report=MakeShared<FJsonObject>();
			for (const auto& Source:Reading.Assistance->Values)
			{
				auto Fields=MakeShared<FJsonObject>(*Source.Value->AsObject());
				const TArray<TSharedPtr<FJsonValue>>* Data=nullptr;
				if (Fields->TryGetArrayField(TEXT("observations"),Data))
				{
					TArray<TSharedPtr<FJsonValue>> Values;
					Values.Reserve(Data->Num());
					for (const auto& Item:*Data)
					{
						const auto& Old=Item->AsObject();
						int32 Local;
						if (!Old->TryGetNumberField(TEXT("goal"),Local)) {Values.Add(Item);continue;}
						const int32 Slot=Trace.Index.Resolve(Reading,Local);
						if (Slot==Local) {Values.Add(Item);continue;}
						auto Details=MakeShared<FJsonObject>(*Old);
						if (Slot<0) Details->RemoveField(TEXT("goal"));
						else Details->SetNumberField(TEXT("goal"),Slot);
						Values.Add(MakeShared<FJsonValueObject>(Details));
					}
					Fields->SetArrayField(TEXT("observations"),MoveTemp(Values));
				}
				Report->SetObjectField(Source.Key,Fields);
			}
			Out->SetObjectField(TEXT("assistance"),Report);
		}
	}
	if (View==TEXT("assistance") && !All) return Out;
	const TCHAR* Names[]={TEXT("inertial_bias"),TEXT("mechanical_passive"),TEXT("external"),TEXT("motor"),TEXT("limit"),TEXT("lock"),
		TEXT("contact"),TEXT("boundary_and_remainder"),TEXT("total")};
	if ((All || (Key.Num()>=4 && View!=TEXT("contacts"))) && Reading.Decomposed)
		Out->SetStringField(TEXT("linearization"),TEXT("Last step only. Fixed mass and observed impulses. Boundary, finite-step and branch residual is separate. No counterfactual attribution."));
	Out->SetNumberField(TEXT("frame"),Reading.Time*Trace.DisplayHz);
	Out->SetNumberField(TEXT("last_step_s"),Reading.Step);
	if (Reading.Step>0. && Reading.Step<1.e-4) Out->SetNumberField(TEXT("last_step_ns"),Reading.Step*1.e9);
	Out->SetNumberField(TEXT("row_residual"),Reading.Residual);
	const bool ByBone=Key.Num()>=4 && Key[2]==TEXT("bones");
	const auto& Index=Trace.Index;
	// A coordinate name and an actuator ID need not start with the bone name.
	// Filter the selected binding through measured columns and actual gears.
	const bool ByTarget=Key.Num()>=4 && Key[2]==TEXT("targets") && View==TEXT("drive") && !All;
	TSet<int32> Selected;
	if (ByTarget)
	{
		for (const auto& Goal:Reading.Goals)
		{
			const int32 Slot=Index.Resolve(Reading,Goal.Index);
			if (!Index.Goals.IsValidIndex(Slot) || !MatchesGoal(Index.Goals[Slot],Key,false)) continue;
			for (int K=Goal.Start;K<Goal.Start+Goal.Count && Reading.Sensitivity.IsValidIndex(K);++K)
				Selected.Add(Reading.Sensitivity[K].Key);
		}
		if (!Selected.IsEmpty())
			Out->SetStringField(TEXT("channel_scope"),TEXT("Selected rig's measured axes and their transmissions. Use contacts for surfaces or full replay for all coupled axes."));
	}
	auto AxisMatches=[&](int32 J)
	{
		if (!Index.Axes.IsValidIndex(J)) return false;
		const auto& Axis=Index.Axes[J];
		if (ByBone) return Axis.Bone==Key[3] || Axis.Name==Key[3] ||
			(Axis.Bone.IsEmpty() && Axis.Name.StartsWith(Key[3]+TEXT(".")));
		return Selected.IsEmpty() || Selected.Contains(J);
	};
	auto Axes=MakeShared<FJsonObject>();
	if (View!=TEXT("contacts"))
	for (int J=0;J<Index.Axes.Num();++J)
	{
		const auto& Axis=Index.Axes[J];
		if (!All && Axis.Alias!=Key[1]) continue;
		if (!AxisMatches(J)) continue;
		if (!Reading.State.Q.IsValidIndex(J) || !Reading.State.V.IsValidIndex(J)) continue;
		auto A=MakeShared<FJsonObject>();
		A->SetNumberField(Axis.Linear?TEXT("m"):TEXT("rad"),Reading.State.Q[J]);
		A->SetNumberField(Axis.Linear?TEXT("m_s"):TEXT("rad_s"),Reading.State.V[J]);
		if (Reading.Axes.IsValidIndex(J))
		{
			const auto& V=Reading.Axes[J];
			A->SetNumberField(TEXT("request"),V.Requested);
			A->SetNumberField(TEXT("hold_request"),V.Hold);
			A->SetNumberField(Axis.Linear?TEXT("force_n"):TEXT("torque_nm"),V.Output);
			if (V.HasHold) A->SetNumberField(TEXT("hold_strength"),V.Stiffness);
			if (V.PassiveEffort!=0.) A->SetNumberField(Axis.Linear?TEXT("passive_n"):TEXT("passive_nm"),V.PassiveEffort);
			if (V.Stop!=0.) A->SetNumberField(TEXT("limit_impulse"),V.Stop);
			if (V.Lock!=0.) A->SetNumberField(TEXT("lock_impulse"),V.Lock);
			if (V.Contact!=0.) A->SetNumberField(TEXT("contact_impulse"),V.Contact);
			if (Reading.Decomposed && (All || ByBone))
			{
				auto D=MakeShared<FJsonObject>();
				for (int K=0;K<FAxisResponse::Count;++K) D->SetNumberField(Names[K],V.RateChange[K]);
				A->SetObjectField(Axis.Linear?TEXT("delta_m_s"):TEXT("delta_rad_s"),D);
			}
		}
		Axes->SetObjectField(Axis.Alias+TEXT(".")+Axis.Name,A);
	}
	if (!Axes->Values.IsEmpty()) Out->SetObjectField(TEXT("axes"),Axes);
	auto Motors=MakeShared<FJsonObject>();
	if (View!=TEXT("contacts"))
	for (int I=0;I<Index.Motors.Num() && I<Reading.Motors.Num();++I)
	{
		const auto& M=Index.Motors[I];
		if (!All && M.Alias!=Key[1]) continue;
		if (!All && (ByBone || !Selected.IsEmpty()) && !M.Transmission.ContainsByPredicate(AxisMatches) &&
			!(ByBone && M.Name==Key[3])) continue;
		const auto& R=Reading.Motors[I];
		auto A=MakeShared<FJsonObject>();
		A->SetNumberField(TEXT("request"),R.Request);
		A->SetNumberField(M.Linear?TEXT("force_n"):TEXT("torque_nm"),R.Actual);
		A->SetNumberField(TEXT("min"),R.Low);
		A->SetNumberField(TEXT("max"),R.High);
		const bool Limited=R.Actual<=R.Low+1.e-9 || R.Actual>=R.High-1.e-9;
		if (Limited) A->SetStringField(TEXT("capacity"),R.High==R.Low?TEXT("fixed"):R.Actual>=R.High-1.e-9?TEXT("upper"):TEXT("lower"));
		Motors->SetObjectField(M.Alias+TEXT(".")+M.Name,A);
	}
	if (!Motors->Values.IsEmpty()) Out->SetObjectField(TEXT("actuators"),Motors);
	TArray<TSharedPtr<FJsonValue>> Goals;
	if (View!=TEXT("contacts"))
	for (const auto& V:Reading.Goals)
	{
		const int32 Slot=Index.Resolve(Reading,V.Index);
		if (!Index.Goals.IsValidIndex(Slot)) continue;
		const auto& T=Index.Goals[Slot];
		if (!MatchesGoal(T,Key,All)) continue;
		auto A=MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Path;
		for (const auto& K:T.Path) Path.Add(MakeShared<FJsonValueString>(K));
		A->SetArrayField(TEXT("key"),MoveTemp(Path));
		A->SetStringField(TEXT("bone"),T.Bone);
		if (!T.Member.IsEmpty()) A->SetStringField(TEXT("member"),T.Member);
		A->SetStringField(TEXT("unit"),T.Unit);
		A->SetNumberField(TEXT("axis_mask"),T.Axes);
		auto Value=[&](const TCHAR* Name,const FVector4d& X)
		{
			if (!T.Angular) { Point(*A,Name,FVector(X));return; }
			A->SetArrayField(Name,{MakeShared<FJsonValueNumber>(X.X),MakeShared<FJsonValueNumber>(X.Y),
				MakeShared<FJsonValueNumber>(X.Z),MakeShared<FJsonValueNumber>(X.W)});
		};
		Value(TEXT("target"),V.Target);
		Point(*A,T.Angular?TEXT("target_rate_rad_s"):TEXT("target_rate_s"),V.Rate);
		if (V.HasReading) Value(T.Aim?TEXT("aim_axis_before_step"):TEXT("measured_before_step"),V.Observed);
		if (V.HasRelative) Point(*A,TEXT("reference_origin_in_bone_m"),V.Relative);
		if (V.NearestTriangle>=0)
		{
			A->SetNumberField(TEXT("region_triangle"),V.NearestTriangle);
			A->SetNumberField(TEXT("region_to_shape_mm"),V.SurfaceGap*1000.);
			Point(*A,TEXT("region_point_m"),V.SkinPoint);
			Point(*A,TEXT("shape_point_m"),V.RigidPoint);
		}
		A->SetNumberField(TEXT("weight"),V.Weight);
		if (T.Aim) A->SetStringField(TEXT("angular_error_basis"),TEXT("world"));
		A->SetNumberField(TEXT("active_columns"),V.Columns);
		A->SetNumberField(TEXT("lever"),V.Lever);
		if (V.Missing) A->SetBoolField(TEXT("unobserved"),true);
		if (V.Band) A->SetBoolField(TEXT("inside_band"),true);
		const bool Direct=T.Unit==TEXT("N") || T.Unit==TEXT("N m") || T.Unit==TEXT("fraction");
		if (!Direct && !V.Missing)
		{
			Point(*A,(T.Angular || T.Aim)?TEXT("error_rad"):TEXT("error_si"),V.Error);
			Point(*A,(T.Angular || T.Aim)?TEXT("rate_error_rad_s"):TEXT("rate_error_si"),V.RateError);
		}
		if (Direct) A->SetStringField(TEXT("mode"),TEXT("effort_request"));
		if (V.Gain)
		{
			const auto& G=*V.Gain;
			auto Item=MakeShared<FJsonObject>();
			Item->SetNumberField(TEXT("settle_s"),G.Settle);
			Item->SetNumberField(TEXT("blend_fraction"),G.Blend);
			Item->SetNumberField(TEXT("free_mass_max_si"),G.Free);
			Item->SetNumberField(TEXT("used_mass_max_si"),G.Loaded);
			Item->SetNumberField(TEXT("available_accel_max_si"),G.Acceleration);
			Item->SetNumberField(TEXT("reciprocal_trace_si"),G.Compliance);
			Item->SetNumberField(TEXT("powered_directions"),G.Rank);
			Item->SetNumberField(TEXT("blocked_directions"),G.Blocked);
			Item->SetNumberField(TEXT("support_rank"),G.Supports);
			A->SetObjectField(TEXT("auto_response"),Item);
		}
		// Return the sparse chain only on the selected target. Unrelated
		// joints may contribute through coupling even with no local motor.
		if ((All || (Key.Num()>=4 && Key[2]==TEXT("targets"))) && V.Count>0 && V.Start>=0 && V.Start+V.Count<=Reading.Sensitivity.Num())
		{
			auto Basis=MakeShared<FJsonObject>();
			FVector Contributions[FAxisResponse::Count]={};
			for (auto& W:Contributions) W=FVector::ZeroVector;
			for (int J=V.Start;J<V.Start+V.Count;++J)
			{
				const auto& Pair=Reading.Sensitivity[J];
				const int Col=Pair.Key;
				if (!Index.Axes.IsValidIndex(Col) || !Reading.Axes.IsValidIndex(Col)) continue;
				const auto& Axis=Index.Axes[Col];
				Point(*Basis,*(Axis.Alias+TEXT(".")+Axis.Name),Pair.Value);
				if (Reading.Decomposed) for (int K=0;K<FAxisResponse::Count;++K)
					Contributions[K]+=Pair.Value*Reading.Axes[Col].RateChange[K];
			}
			A->SetObjectField(TEXT("jacobian"),Basis);
			if (Reading.Decomposed)
			{
				auto D=MakeShared<FJsonObject>();
				for (int K=0;K<FAxisResponse::Count;++K) Point(*D,Names[K],Contributions[K]);
				A->SetObjectField(TEXT("projected_rate_change"),D);
			}
		}
		Goals.Add(MakeShared<FJsonValueObject>(A));
	}
	if (Goals.Num()) Out->SetArrayField(TEXT("goals"),MoveTemp(Goals));
	TArray<TSharedPtr<FJsonValue>> Pairs;
	if (!ByTarget)
	for (const auto& V:Reading.Contacts)
	{
		if (!Index.Shapes.IsValidIndex(V.A) || !Index.Shapes.IsValidIndex(V.B)) continue;
		if (!MatchesShape(Index.Shapes[V.A],Which) && !MatchesShape(Index.Shapes[V.B],Which)) continue;
		auto R=MakeShared<FJsonObject>();
		R->SetStringField(TEXT("a"),Index.Shapes[V.A]);
		R->SetStringField(TEXT("b"),Index.Shapes[V.B]);
		Point(*R,TEXT("point_a_m"),V.PositionA);
		Point(*R,TEXT("point_b_m"),V.PositionB);
		Point(*R,TEXT("normal"),V.Normal);
		Point(*R,TEXT("tangential_ns"),V.Shear);
		Point(*R,TEXT("relative_m_s"),V.Relative);
		R->SetNumberField(TEXT("normal_ns"),V.Load);
		R->SetNumberField(TEXT("static_friction"),V.MuStatic);
		R->SetNumberField(TEXT("friction"),V.Mu);
		R->SetStringField(TEXT("friction_mode"),V.MuStatic<=0.?TEXT("frictionless"):V.Kinetic?TEXT("sliding"):TEXT("static"));
		R->SetNumberField(TEXT("static_margin_ns"),V.MuStatic*V.Load-V.Shear.Size());
		R->SetNumberField(TEXT("slip_m_s"),(V.Relative-(V.Relative|V.Normal)*V.Normal).Size());
		R->SetNumberField(TEXT("sliding_m"),V.Travel);
		R->SetNumberField(TEXT("entry_gap_mm"),1000.*V.EntryGap);
		R->SetNumberField(TEXT("recovery_m_s"),V.Separation);
		R->SetNumberField(TEXT("patch"),double(V.Patch));
		R->SetNumberField(TEXT("incident"),double(V.Incident));
		R->SetNumberField(TEXT("age_s"),V.Age);
		if (V.Area>0. || V.Elastic>0. || V.Stop>0.)
		{
			R->SetNumberField(TEXT("pressure_area_mm2"),V.Area*1.e6);
			R->SetNumberField(TEXT("elastic_ns"),V.Elastic);
			R->SetNumberField(TEXT("stop_ns"),V.Stop);
			R->SetNumberField(TEXT("depth_mm"),V.Depth*1000.);
			R->SetNumberField(TEXT("stored_j"),V.Stored);
		}
		R->SetNumberField(TEXT("impact_ns"),V.Impact);
			if (V.IncomingDt>0.)
				R->SetNumberField(TEXT("incoming_duration_ns"),V.IncomingDt*1.e9);
		if (V.Dt>0.)
		{
			R->SetNumberField(TEXT("load_step_s"),V.Dt);
			R->SetNumberField(TEXT("mean_normal_n"),V.Load/V.Dt);
		}
		if (V.Fold) R->SetObjectField(TEXT("reference_fold"),V.Fold);
		for (int Side=0;Side<2;++Side)
		{
			const auto& Material=V.Material[Side];
			auto M=MakeShared<FJsonObject>();
			if (Material.Face>=0) M->SetNumberField(TEXT("feature"),Material.Face);
			if (!Material.Regions.IsEmpty())
			{
				TArray<TSharedPtr<FJsonValue>> RegionNames;
				for (const auto& Name:Material.Regions) RegionNames.Add(MakeShared<FJsonValueString>(Name));
				M->SetArrayField(TEXT("regions"),MoveTemp(RegionNames));
			}
			if (Material.Triangle>=0)
			{
				M->SetNumberField(TEXT("triangle"),Material.Triangle);
				Point(*M,TEXT("barycentric"),Material.Bary);
			}
			TArray<TSharedPtr<FJsonValue>> Shares;
			for (const auto& Node:Material.Nodes)
			{
				auto D=MakeShared<FJsonObject>();
				if (Index.Nodes.IsValidIndex(Node.Id)) D->SetStringField(TEXT("node"),Index.Nodes[Node.Id]);
				D->SetNumberField(TEXT("weight"),Node.Weight);
				Point(*D,TEXT("local_m"),Node.Local);
				const FVector Impulse=(V.Normal*V.Load+V.Shear)*(Side?Node.Weight:-Node.Weight);
				Point(*D,TEXT("impulse_ns"),Impulse);
				if (V.Dt>0.)
				{
					Point(*D,TEXT("arm_m"),Node.Arm);
					Point(*D,TEXT("angular_impulse_nms"),Node.Arm^Impulse);
				}
				Shares.Add(MakeShared<FJsonValueObject>(D));
			}
			M->SetArrayField(TEXT("shares"),MoveTemp(Shares));
			R->SetObjectField(Side?TEXT("material_b"):TEXT("material_a"),M);
		}
		Pairs.Add(MakeShared<FJsonValueObject>(R));
	}
	if (Pairs.Num()) Out->SetArrayField(TEXT("contacts"),MoveTemp(Pairs));
	return Out;
}
// Only integrate comparable, retained clock edges. Interval peak witnesses may
// fall off the output grid and are intentionally not mixed into this measure.
static void RelativeDrift(FJsonObject& Out,const FPhysicalTrace& Trace,const TArray<FString>& Key,double Start,double End)
{
	struct FSpan
	{
		int32 Index;
		TArray<TPair<double,FVector>> Points;
	};
	TArray<FSpan> Series;
	for (const auto& P:Trace.Points)
	{
		if (P->Time<Start-1.e-10 || P->Time>End+1.e-10) continue;
		for (const auto& V:P->Goals)
		{
			const int32 Slot=Trace.Index.Resolve(*P,V.Index);
			if (!V.HasRelative || !Trace.Index.Goals.IsValidIndex(Slot)) continue;
			const auto& T=Trace.Index.Goals[Slot];
			if (!MatchesGoal(T,Key,false)) continue;
			auto* S=Series.FindByPredicate([&](const FSpan& A){return A.Index==Slot;});
			if (!S) S=&Series.Add_GetRef(FSpan{Slot,{}});
			S->Points.Emplace(P->Time,V.Relative);
		}
	}
	if (Series.IsEmpty()) return;
	TArray<TSharedPtr<FJsonValue>> Rows;
	for (const auto& S:Series)
	{
		const auto& T=Trace.Index.Goals[S.Index];
		const auto& A=S.Points[0];
		const auto& B=S.Points.Last();
		auto Row=MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("bone"),T.Bone);
		if (!T.Member.IsEmpty()) Row->SetStringField(TEXT("member"),T.Member);
		Row->SetNumberField(TEXT("samples"),S.Points.Num());
		Row->SetNumberField(TEXT("first_s"),A.Key);
		Row->SetNumberField(TEXT("last_s"),B.Key);
		Point(*Row,TEXT("first_m"),A.Value);
		Point(*Row,TEXT("last_m"),B.Value);
		if (S.Points.Num()>1)
		{
			double Peak=-1.,At=0.,MaxInterval=0.,Previous=A.Key;
			for (const auto& P:S.Points)
			{
				const double D=FVector::DistSquared(P.Value,B.Value);
				if (D>Peak) { Peak=D;At=P.Key; }
				MaxInterval=FMath::Max(MaxInterval,P.Key-Previous);
				Previous=P.Key;
			}
			Row->SetNumberField(TEXT("max_sample_gap_s"),MaxInterval);
			Row->SetNumberField(TEXT("peak_from_last_mm"),1000.*FMath::Sqrt(Peak));
			Row->SetNumberField(TEXT("peak_s"),At);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Out.SetArrayField(TEXT("reference_origin_in_bone_edges"),MoveTemp(Rows));
}
static FObject Focus(const FPhysicalTrace& Trace,const FJsonObject& Full,const TArray<FString>& Key,
	const FJsonObject& Request,const FString& View,const FString& Which)
{
	auto Out=View==TEXT("summary")?PhysicalSummary(Full):MakeShared<FJsonObject>();
	Copy(Full,*Out,{TEXT("run"),TEXT("phase"),TEXT("failure"),TEXT("message"),TEXT("recorded_edges"),TEXT("omitted_edges")});
	Out->SetStringField(TEXT("view"),View);
	if (View==TEXT("assistance")) Copy(Full,*Out,{TEXT("assistance"),TEXT("work")});
	double Start=-DBL_MAX,End=DBL_MAX;
	const TArray<TSharedPtr<FJsonValue>>* Range=nullptr;
	const bool Bounded=Request.TryGetArrayField(TEXT("_response_range"),Range) && Range->Num()==2 && Trace.DisplayHz>0.;
	if (Bounded)
	{
		Start=(*Range)[0]->AsNumber()/Trace.DisplayHz;
		End=(*Range)[1]->AsNumber()/Trace.DisplayHz;
		Out->SetArrayField(TEXT("range"),*Range);
	}
	if (View==TEXT("motion"))
	{
		Copy(Full,*Out,{TEXT("proposal"),TEXT("reopened"),TEXT("object_tracks")});
		const TSharedPtr<FJsonObject>* Sources=nullptr;
		if (Full.TryGetObjectField(TEXT("sources"),Sources))
		{
			auto Materials=MakeShared<FJsonObject>();
			for (const auto& Binding:(*Sources)->Values)
			{
				const TSharedPtr<FJsonObject>* Body=nullptr;
				const TSharedPtr<FJsonObject>* Layers=nullptr;
				if (!MatchesShape(UaiJson::Name(Binding.Key),Which) || !Binding.Value->TryGetObject(Body) ||
					!(*Body)->TryGetObjectField(TEXT("layers"),Layers)) continue;
				auto Parts=MakeShared<FJsonObject>();
				for (const auto& Piece:(*Layers)->Values)
				{
					const TSharedPtr<FJsonObject>* Info=nullptr;
					if (!Piece.Value->TryGetObject(Info)) continue;
					auto M=MakeShared<FJsonObject>();
					Copy(**Info,*M,{TEXT("motion"),TEXT("force_feedback"),TEXT("uncovered"),TEXT("native_surface_written"),
						TEXT("material_nodes"),TEXT("nodes"),TEXT("patches"),TEXT("from_s"),TEXT("until_s"),TEXT("existing_inertia"),
						TEXT("extra_mass_kg"),TEXT("end_support_sum_n"),TEXT("end_max_strain"),TEXT("end_max_bend_rad"),
						TEXT("end_max_skin_offset_mm"),TEXT("last_cg_residual")});
					Parts->SetObjectField(Piece.Key,M);
				}
				if (!Parts->Values.IsEmpty()) Materials->SetObjectField(Binding.Key,Parts);
			}
			if (!Materials->Values.IsEmpty()) Out->SetObjectField(TEXT("layers"),Materials);
		}
	}
	else if (View==TEXT("timing"))
	{
		for (const auto& K:Full.Values)
			if ((FStringView(K.Key).StartsWith(TEXT("process_")) && FStringView(K.Key).EndsWith(TEXT("_bytes"))) || FStringView(K.Key).EndsWith(TEXT("_ms")) || FStringView(K.Key).EndsWith(TEXT("_calls"))) Out->SetField(K.Key,K.Value);
		Copy(Full,*Out,{TEXT("work"),TEXT("trial_outcome_ms"),TEXT("history"),TEXT("trial_outcomes"),TEXT("steps"),TEXT("steps_attempted"),
			TEXT("impact_steps"),TEXT("trial_ms"),TEXT("costliest_intervals"),TEXT("worker_exit"),TEXT("steps_replayed"),
			TEXT("replayed_steps"),TEXT("max_replay_error"),TEXT("replay_max_impulse_difference"),
			TEXT("min_islands"),TEXT("island_changes"),TEXT("completed_impact_probes"),TEXT("indeterminate_sweeps"),
			TEXT("key_samples_written"),TEXT("proposal_key_samples"),TEXT("equal_encoded_tracks"),TEXT("changed_tracks"),
			TEXT("mutations_applied"),TEXT("packages_in_commit"),TEXT("commit_result"),TEXT("max_islands")});
		const TSharedPtr<FJsonObject>* Controller=nullptr;
		if (Full.TryGetObjectField(TEXT("window"),Controller))
		{
			auto C=MakeShared<FJsonObject>();
			Copy(**Controller,*C,{TEXT("start_s"),TEXT("end_s"),TEXT("selection"),TEXT("trials"),TEXT("improvements"),
				TEXT("incoming_residual"),TEXT("predictive_horizon_s"),TEXT("predictive_replays"),TEXT("unaided_entry"),
				TEXT("linearization_ms"),TEXT("replay_ms"),TEXT("substitution_ms"),TEXT("window_ms"),
				TEXT("tangent_bytes"),TEXT("untouched_steps_across_trials"),TEXT("support_expansions")});
			Out->SetObjectField(TEXT("controller"),C);
		}
		const TArray<TSharedPtr<FJsonValue>>* Rows=nullptr;
		if (Bounded && Full.TryGetArrayField(TEXT("interval_costs"),Rows))
		{
			TArray<TSharedPtr<FJsonValue>> Overlap;
			for (const auto& V:*Rows)
			{
				double L,R;
				if (V->AsObject()->TryGetNumberField(TEXT("from_s"),L) && V->AsObject()->TryGetNumberField(TEXT("through_s"),R)
					&& L<=End && R>=Start) Overlap.Add(V);
			}
			Out->SetArrayField(TEXT("intersecting_cost_buckets"),MoveTemp(Overlap));
		}
	}
	else if (View==TEXT("contacts"))
	{
		const TSharedPtr<FJsonObject>* C=nullptr;
		if (Full.TryGetObjectField(TEXT("contacts"),C))
		{
			auto Exposure=MakeShared<FJsonObject>();
			Copy(**C,*Exposure,{TEXT("first_s"),TEXT("loaded_at_end"),TEXT("normal_ns"),TEXT("friction_ns"),TEXT("longest_material_load_s"),TEXT("max_overlap_m")});
			Out->SetObjectField(TEXT("whole_scene"),Exposure);
			if (!Which.IsEmpty()) Out->SetStringField(TEXT("participant"),Which);
			TArray<TSharedPtr<FJsonValue>> Pairs;
			const TArray<TSharedPtr<FJsonValue>>* Rows=nullptr;
			if ((*C)->TryGetArrayField(TEXT("pairs"),Rows)) for (const auto& V:*Rows)
			{
				const auto& Pair=*V->AsObject();
				FString A,B;
				Pair.TryGetStringField(TEXT("a"),A);
				Pair.TryGetStringField(TEXT("b"),B);
				if (!MatchesShape(A,Which) && !MatchesShape(B,Which)) continue;
				double L=0.,R=0.;
				if (Bounded && ((Pair.TryGetNumberField(TEXT("first_s"),L) && L>End) ||
					(Pair.TryGetNumberField(TEXT("last_s"),R) && R<Start))) continue;
				Pairs.Add(V);
			}
			// Pair totals include non-contiguous load intervals; never prorate
			// them over an arbitrary range or treat a boundary sample as a sum.
			Out->SetArrayField(TEXT("whole_pair_totals"),MoveTemp(Pairs));
		}
	}
	else if (View==TEXT("drive"))
		Copy(Full,*Out,{TEXT("max_tracking_si"),TEXT("peak_capacity_fraction"),TEXT("saturated_steps"),
			TEXT("no_active_column"),TEXT("unavailable_observations"),TEXT("limit_steps"),TEXT("max_hard_gap"),TEXT("motor_approximate")});
	if (Bounded && View!=TEXT("timing"))
	{
		int Edges=0,Loaded=0,Active=0;
		double First=DBL_MAX,Last=-DBL_MAX,Best=-1.;
		const FPhysicalReading* Peak=nullptr;
		auto Inspect=[&](const FPhysicalReading& P)
		{
			if (P.Time<Start-1.e-10 || P.Time>End+1.e-10) return;
			bool Matched=false;
			double Score=0.;
			if (View==TEXT("contacts"))
			{
				for (const auto& C:P.Contacts)
				{
					if (!Trace.Index.Shapes.IsValidIndex(C.A) || !Trace.Index.Shapes.IsValidIndex(C.B)) continue;
					if (!MatchesShape(Trace.Index.Shapes[C.A],Which) && !MatchesShape(Trace.Index.Shapes[C.B],Which)) continue;
					Score+=C.Load;
					Matched=true;
				}
				Loaded+=Score>0.;
			}
			else
			{
				for (const auto& G:P.Goals)
				{
					const int32 Slot=Trace.Index.Resolve(P,G.Index);
					if (!Trace.Index.Goals.IsValidIndex(Slot) || !MatchesGoal(Trace.Index.Goals[Slot],Key,false) || G.Missing) continue;
					// Different units cannot be ranked together. A binding query
					// returns the latest state. Only rank one comparable goal.
					if (Key.Num()>=5 && Key[2]==TEXT("targets")) Score=FMath::Max(Score,G.Error.Size());
					else Score=P.Time-Start;
					Matched=true;
				}
				Active+=Matched;
			}
			if (Matched && Score>=Best) { Best=Score;Peak=&P; }
		};
		for (const auto& P:Trace.Points)
		{
			if (P->Time>=Start-1.e-10 && P->Time<=End+1.e-10)
			{
				++Edges;
				First=FMath::Min(First,P->Time);
				Last=FMath::Max(Last,P->Time);
				Inspect(*P);
			}
			if (P->Peak) Inspect(*P->Peak);
		}
		auto Window=MakeShared<FJsonObject>();
		Window->SetNumberField(TEXT("edges"),Edges);
		if (View==TEXT("drive") && Key.Num()>=4 && Key[2]==TEXT("targets"))
			RelativeDrift(*Window,Trace,Key,Start,End);
		if (Edges)
		{
			Window->SetNumberField(TEXT("first_edge_s"),First);
			Window->SetNumberField(TEXT("last_edge_s"),Last);
		}
		Window->SetStringField(TEXT("scope"),TEXT("Retained edges and interval witnesses only. Overall totals refer to the entire run."));
		Window->SetNumberField(View==TEXT("contacts")?TEXT("loaded_records"):TEXT("active_records"),View==TEXT("contacts")?Loaded:Active);
		if (Peak)
		{
			Window->SetStringField(TEXT("criterion"),View==TEXT("contacts")?TEXT("largest_normal_impulse"):
				Key.Num()>=5 && Key[2]==TEXT("targets")?TEXT("largest_target_error"):TEXT("latest_active_record"));
			Window->SetObjectField(TEXT("witness"),StateAt(Trace,*Peak,Key,false,Which,View));
		}
		Out->SetObjectField(TEXT("window"),Window);
	}
	return Out;
}
}
// Attribution uses the factorization from the last accepted trial. This
// separates simultaneous impulses on a *fixed* branch. It does not predict
// the branch that would result from removing one of those inputs.
void FPhysicalReading::Decompose(const Dynamics::FStep& Left,const Dynamics::FModel& Model,
	const Dynamics::FState& Before,TConstArrayView<double> Effort)
{
	using V=FAxisResponse;
	const int N=Axes.Num();
	if (!N || !(Step>0.) || Left.Net.Num()!=N || Left.LoadImpulse.Num()!=N ||
		Before.Q.Num()!=N || Before.V.Num()!=N || State.V.Num()!=N || Effort.Num()!=N || Left.Singular>=0) return;
	for (int I=0;I<N;++I)
	{
		auto& U=Axes[I];
		U.RateChange[V::Bias]=Left.Net[I]-Left.LoadImpulse[I];
		U.RateChange[V::External]=Left.LoadImpulse[I];
		if (Left.CatchGain(I)>0.)
			U.RateChange[V::External]-=Step*Left.CatchGain(I)*(State.V[I]-Before.V[I]);
		U.RateChange[V::Motor]=Effort[I]*Step;
		U.RateChange[V::Limit]=U.Stop;
		U.RateChange[V::Fixed]=U.Lock;
		U.RateChange[V::Touch]=U.Contact;
		U.RateChange[V::Total]=State.V[I]-Before.V[I];
		U.RateChange[V::Remainder]=U.RateChange[V::Total];
	}
	// Recover every physical spring impulse at the accepted outgoing
	// rate. Per-axis elements live on the tree diagonal, transmissions
	// are assembled separately. The predictor used the incoming rate.
	bool Elastic=!Model.Elements.IsEmpty() || !Left.RateLaw.IsEmpty();
	for (int I=0;I<N;++I)
	{
		const auto& A=Model.Axes[I];
		if (A.K==0. && A.D==0.) continue;
		Elastic=true;
		const double K=A.K*(A.Rest-Before.Q[I]),D=A.D+Step*A.K;
		Axes[I].RateChange[V::Bias]-=Step*(K-D*Before.V[I]);
		Axes[I].PassiveEffort=K-D*State.V[I];
		Axes[I].RateChange[V::Passive]=Axes[I].PassiveEffort*Step;
	}
	for (const auto& E:Model.Elements)
	{
		double Q=0.,BeforeRate=0.,AfterRate=0.;
		for (const auto& G:E.Gears)
		{
			const int J=G.Coordinate;
			Q+=G.Ratio*Before.Q[J];
			BeforeRate+=G.Ratio*Before.V[J];
			AfterRate+=G.Ratio*State.V[J];
		}
		const double K=E.K*(E.Rest-Q),D=E.D+Step*E.K;
		for (const auto& G:E.Gears)
		{
			auto& Axis=Axes[G.Coordinate];
			Axis.RateChange[V::Bias]-=Step*G.Ratio*(K-D*BeforeRate);
			Axis.PassiveEffort+=G.Ratio*(K-D*AfterRate);
			Axis.RateChange[V::Passive]=Axis.PassiveEffort*Step;
		}
	}
	// PassiveEffort already includes the implicit response. Inverting
	// (M+hD+h^2K) here would apply the same damping twice. Reconstruct
	// the bare mass only for instrumented states that require it.
	TUniquePtr<Dynamics::FStep> Inertial;
	if (Elastic)
	{
		Inertial=MakeUnique<Dynamics::FStep>();
		TArray<Dynamics::FLoad> Zero;
		if (!Inertial->FactorInertia(Model,Before,Zero)) return;
	}
	const auto& Response=Elastic?*Inertial:Left;
	TArray<double> RHS;
	RHS.SetNumUninitialized(N);
	for (int K=0;K<V::Remainder;++K)
	{
		bool Active=false;
		for (int J=0;J<N;++J)
		{
			RHS[J]=Axes[J].RateChange[K];
			Active|=RHS[J]!=0.;
		}
		if (!Active) continue;
		// Projecting through the anchors here would annihilate J_lock^T lambda
		// and incorrectly fold its reaction into every other input.
		Response.InvertFreeMass(Model,RHS);
		for (int J=0;J<N;++J)
		{
			auto& D=Axes[J].RateChange;
			D[K]=RHS[J];
			D[V::Remainder]-=RHS[J];
		}
	}
	Decomposed=true;
}

int64 FPhysicalReading::Bytes() const
{
	int64 Parts=0;
	for (const auto& V:Contacts) for (const auto& M:V.Material)
	{
		Parts+=M.Nodes.GetAllocatedSize()+M.Regions.GetAllocatedSize();
		for (const auto& Region:M.Regions) Parts+=Region.GetAllocatedSize();
	}
	return Parts+(Peak?Peak->Bytes():0)+sizeof(*this)+State.Q.GetAllocatedSize()+State.V.GetAllocatedSize()+Axes.GetAllocatedSize()+
		Sensitivity.GetAllocatedSize()+Motors.GetAllocatedSize()+Goals.GetAllocatedSize()+Contacts.GetAllocatedSize();
}
void FPhysicalTrace::Add(TSharedPtr<const FPhysicalReading> Point)
{
	if (!Point) { ++Missed;return; }
	if (Bytes+Point->Bytes()>Recorded::Limit && Points.Num()>2)
	{
		// Preserve temporal coverage and both boundaries on very long clips.
		int K=1;
		for (int I=1;I<Points.Num();++I)
			if (I%2) {Bytes-=Points[I]->Bytes();++Missed;}
			else Points[K++]=Points[I];
		Points.SetNum(K,EAllowShrinking::No);
	}
	Bytes+=Point->Bytes();
	Points.Add(MoveTemp(Point));
}

void FPhysicalTrace::Store(const AssetEdit::FIssue& Failure)
{
	if (Producer.IsEmpty() || Reports.IsEmpty()) return;
	FScopeLock Scope(&Recorded::Guard);
	Number=++Recorded::Serial;
	for (auto& R:Reports)
	{
		// Decoding and saving occur later. Never let readers observe a metric
		// while its writer is extending the top-level object on another thread.
		auto O=R.Value;
		O->SetNumberField(TEXT("run"),double(Number));
		R.Value=MakeShared<FJsonObject>(*O);
		auto& D=*R.Value;
		D.SetStringField(TEXT("phase"),Status);
		D.SetNumberField(TEXT("recorded_edges"),Points.Num());
		D.SetNumberField(TEXT("omitted_edges"),Missed);
		D.SetNumberField(TEXT("worker_ms"),WallMs);
		if (!Failure.Code.IsEmpty())
		{
			D.SetStringField(TEXT("failure"),Failure.Code);
			D.SetStringField(TEXT("message"),Failure.Message);
			if (Failure.ConstraintEvidence) D.SetObjectField(TEXT("proof"),Failure.ConstraintEvidence);
		}
	}
	auto Saved=MakeShared<FPhysicalTrace>(MoveTemp(*this));
	int64 Total=Saved->Bytes;
	for (int I=Recorded::Recent.Num()-1;I>=0;--I)
	{
		Total+=Recorded::Recent[I]->Bytes;
		if (Total>Recorded::Limit || Recorded::Recent.Num()-I>4)
		{
			Recorded::Recent.RemoveAt(0,I+1);
			break;
		}
	}
	Recorded::Recent.Add(MoveTemp(Saved));
}

void UpdatePhysicalReport(const FString& Package,const FString& Alias,const FJsonObject& Details,const FString& Phase)
{
	double Id;
	if (!Details.TryGetNumberField(TEXT("run"),Id)) return;
	FScopeLock Scope(&Recorded::Guard);
	for (const auto& T:Recorded::Recent)
		if (T->Producer==Package && T->Number==uint64(Id))
			if (auto* R=T->Reports.Find(Alias))
			{
				auto New=MakeShared<FJsonObject>(**R);
				for (const auto& V:Details.Values) New->SetField(V.Key,V.Value);
				New->SetStringField(TEXT("phase"),Phase);
				*R=MoveTemp(New);
				return;
			}
}

TSharedRef<FJsonObject> PhysicalSummary(const FJsonObject& Details)
{
	auto O=MakeShared<FJsonObject>();
	Recorded::Copy(Details,*O,{TEXT("solver"),TEXT("run"),TEXT("physical_estimate"),TEXT("preview"),TEXT("steps"),TEXT("total_ms"),TEXT("drive_ms"),TEXT("step_ms"),
		TEXT("max_tracking_si"),TEXT("peak_capacity_fraction"),TEXT("saturated_steps"),TEXT("limit_steps"),
		TEXT("max_hard_gap"),TEXT("no_active_column"),TEXT("unavailable_observations"),TEXT("readback_ms")});
	const TSharedPtr<FJsonObject>* Section=nullptr;
	if (Details.TryGetObjectField(TEXT("contacts"),Section))
	{
		auto Contacts=MakeShared<FJsonObject>();
		Recorded::Copy(**Section,*Contacts,{TEXT("first_s"),TEXT("normal_ns"),TEXT("friction_ns"),TEXT("sticking"),TEXT("sliding"),TEXT("released"),TEXT("loaded_at_end"),
			TEXT("slip_m_s"),TEXT("max_overlap_m"),TEXT("peak_a"),TEXT("peak_b")});
		// A zero slip-work residual alone does not imply an admissible load.
		// Surface nonzero disk excess and optimality errors independently.
		for (const TCHAR* Field : {TEXT("cone_excess_ns"),TEXT("sliding_cone_excess_ns"),TEXT("friction_dual_gap_j")})
		{
			double Error=0.;
			if ((*Section)->TryGetNumberField(Field,Error) && Error>0.) Contacts->SetNumberField(Field,Error);
		}
		O->SetObjectField(TEXT("contacts"),Contacts);
	}
	if (Details.TryGetObjectField(TEXT("reopened"),Section) || Details.TryGetObjectField(TEXT("proposal"),Section))
	{
		auto Native=MakeShared<FJsonObject>();
		Recorded::Copy(**Section,*Native,{TEXT("position_cm"),TEXT("rotation_deg"),TEXT("sample_gap_mm"),TEXT("local_codec_gap_mm"),TEXT("decoded")});
		O->SetObjectField(Details.HasField(TEXT("reopened"))?TEXT("reopened"):TEXT("proposal"),Native);
	}
	Recorded::Copy(Details,*O,{TEXT("worker_ms"),TEXT("group_commit_ms"),TEXT("phase"),TEXT("steps_attempted")});
	if (Details.TryGetObjectField(TEXT("history"),Section))
	{
		auto Cache=MakeShared<FJsonObject>();
		Recorded::Copy(**Section,*Cache,{TEXT("match"),TEXT("recomputed_steps"),TEXT("reused_steps")});
		O->SetObjectField(TEXT("history"),Cache);
	}
	const TArray<TSharedPtr<FJsonValue>>* Worst=nullptr;
	if (Details.TryGetArrayField(TEXT("costliest_intervals"),Worst) && !Worst->IsEmpty())
	{
		auto Peak=MakeShared<FJsonObject>();
		Recorded::Copy(*(*Worst)[0]->AsObject(),*Peak,{TEXT("from_s"),TEXT("through_s"),TEXT("ms"),TEXT("trials")});
		O->SetObjectField(TEXT("costliest_interval"),Peak);
	}
	O->SetStringField(TEXT("detail"),TEXT("physical_response"));
	return O;
}

TSharedRef<FJsonObject> LastPhysicalResponse(const FString& Package,const TArray<FString>& Key,
	const FJsonObject& Request,const TSharedPtr<FJsonObject>& Selected,bool Replay)
{
	auto Out=MakeShared<FJsonObject>();
	TSharedPtr<const FPhysicalTrace> Trace;
	{
		FScopeLock Scope(&Recorded::Guard);
		for (int I=Recorded::Recent.Num()-1;I>=0;--I)
		{
			const auto& T=Recorded::Recent[I];
			if (T->Producer!=Package) continue;
			const auto* Report=T->Reports.Find(Key[1]);
			if (!Report) continue;
			Out=MakeShared<FJsonObject>(**Report);
			Trace=T;
			break;
		}
	}
	if (!Trace)
	{
		Out->SetStringField(TEXT("phase"),TEXT("no_retained_attempt"));
		return Out;
	}
	FString View,Which;
	Request.TryGetStringField(TEXT("_response_view"),View);
	Request.TryGetStringField(TEXT("_response_participant"),Which);
	if (!View.IsEmpty() && !Replay) Out=Recorded::Focus(*Trace,*Out,Key,Request,View,Which);
	Out->SetStringField(TEXT("source"),TEXT("last_attempt_not_live_draft"));
	Out->SetNumberField(TEXT("display_hz"),Trace->DisplayHz);
	if (Selected)
		if (const auto* Stored=Trace->Intent.Find(Key[1]))
		{
			auto Subset=[](const FJsonObject& Obj)
			{
				auto Pick=MakeShared<FJsonObject>();
				for (const auto* K:{TEXT("targets"),TEXT("contacts"),TEXT("bones"),TEXT("effort"),
					TEXT("range"),TEXT("output"),TEXT("temporary_limits"),TEXT("skeleton_definition"),TEXT("base"),TEXT("assistance")})
				{
					const auto Value=Obj.TryGetField(K);
					if (Value && (Value->Type!=EJson::Object || Value->AsObject()->Values.Num())) Pick->SetField(K,Value);
				}
				return FJsonValueObject(Pick);
			};
			Out->SetBoolField(TEXT("binding_fields_equal"),FJsonValue::CompareEqual(Subset(**Stored),Subset(*Selected)));
		}
	if (const auto Frame=Request.TryGetField(TEXT("_sample_frame")))
	{
		double N=0.;
		if (Frame->Type==EJson::Number && Frame->TryGetNumber(N) && Trace->DisplayHz>0.)
		{
			const double Time=N/Trace->DisplayHz;
			const auto& P=Trace->Points;
			const int I=Algo::UpperBoundBy(P,Time+1.e-10,[](const auto& V){return V->Time;})-1;
			if (I>=0 && Time<=P.Last()->Time+1.e-10)
			{
				Out->SetObjectField(TEXT("state"),Recorded::StateAt(*Trace,*P[I],Key,Replay,Which,View));
				const int Interval=FMath::Abs(P[I]->Time-Time)>1.e-10 && P.IsValidIndex(I+1)?I+1:I;
				if (const auto& Strongest=P[Interval]->Peak)
					Out->SetObjectField(TEXT("interval_peak"),Recorded::StateAt(*Trace,*Strongest,Key,Replay,Which,View));
				if (FMath::Abs(P[I]->Time-Time)>1.e-10)
					Out->SetStringField(TEXT("selection"),TEXT("previous_recorded_edge"));
			}
			else Out->SetStringField(TEXT("selection"),TEXT("outside_recorded_span"));
		}
		else Out->SetStringField(TEXT("selection"),TEXT("use_numeric_display_frame"));
	}
	if (Replay)
	{
		double Load=0.;
		const FPhysicalReading* Peak=nullptr;
		for (const auto& P:Trace->Points) if (P->Peak)
		{
			double Sum=0.;
			for (const auto& C:P->Peak->Contacts) Sum+=C.Load;
			if (Sum>Load) {Peak=P->Peak.Get();Load=Sum;}
		}
		if (Peak) Out->SetObjectField(TEXT("peak_load_step"),Recorded::StateAt(*Trace,*Peak,Key,true));
	}
	auto Trial=[&](const TCHAR* Name,const FPhysicalTrace::FTrial& T)
	{
		if (!T.Before && !T.After) return;
		auto Pair=MakeShared<FJsonObject>();
		Pair->SetStringField(TEXT("stage"),T.Stage);
		Pair->SetNumberField(TEXT("residual"),T.Error);
		if (T.Error>0. && T.Error<1.e-5) Pair->SetStringField(TEXT("residual_scientific"),FString::Printf(TEXT("%.9g"),T.Error));
		if (T.Before) Pair->SetNumberField(TEXT("at_s"),T.Before->Time);
		if (T.Stage==TEXT("impact_split")) Pair->SetStringField(TEXT("unit"),TEXT("remaining_step_s"));
		if (Replay)
		{
			if (T.Before) Pair->SetObjectField(TEXT("accepted"),Recorded::StateAt(*Trace,*T.Before,Key,true));
			if (T.After) Pair->SetObjectField(TEXT("candidate"),Recorded::StateAt(*Trace,*T.After,Key,true));
		}
		Out->SetObjectField(Name,Pair);
	};
	Trial(TEXT("first_trial"),Trace->First);
	Trial(TEXT("stopped"),Trace->Last);
	if (Trace->Last.Before || Out->HasField(TEXT("failure")))
		for (auto& Field:Out->Values) Field.Value=Recorded::DiagnosticValue(Field.Value);
	return Out;
}
}
