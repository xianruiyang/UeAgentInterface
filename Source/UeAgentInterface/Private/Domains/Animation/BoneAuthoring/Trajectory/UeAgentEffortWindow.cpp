#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentEffortWindow.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FWindowMeasure::ObserveArrival(TConstArrayView<FObservationRow> Rows,TConstArrayView<FIntVector> Keys,double Time)
{
	// Rows from an attachment are contiguous: owner, link, then the
	// position axes selected by its mask and the optional rotation log.
	// Evaluate the two vector lengths on this single arrival, never as
	// one mixed scalar or as unrelated per-axis distances.
	for (int I=0; I<Rows.Num();)
	{
		const FIntVector Key=Keys[I];
		FVector Position=FVector::ZeroVector,Rotation=FVector::ZeroVector;
		do
		{
			const int Axis=Keys[I].Z;
			const double V=Rows[I].Value;
			(Axis<3?Position:Rotation)[Axis%3]=V;
			PeakEntry=FMath::Max(PeakEntry,FMath::Abs(V));
			Incoming.Add(V);
			EntryKeys.Add(Keys[I]);
			EntryNorm+=V*V;
			++Entries;
			++I;
		} while (I<Rows.Num() && Keys[I].X==Key.X && Keys[I].Y==Key.Y);
		const double D=Position.Size(),A=Rotation.Size();
		ArrivalDistance=FMath::Max(ArrivalDistance,D);
		ArrivalAngle=FMath::Max(ArrivalAngle,A);
		if (FMotionResolution::EntryRatio(D,A)>1.) FirstMiss=FMath::Min(FirstMiss,Time);
	}
}

void FMeasureStep::Add(const FObserved& O)
{
	if (O.Missing) return;
	Tracking+=O.Error.SizeSquared();
	Rate+=O.SpeedError.SizeSquared();
	++Observations;
}

TSharedPtr<FJsonObject> FSeam::Describe() const
{
	auto R=MakeShared<FJsonObject>();
	R->SetNumberField(TEXT("max_position_m"),Position);
	R->SetNumberField(TEXT("max_angle_rad"),Rotation);
	R->SetNumberField(TEXT("max_speed_m_s"),Linear);
	R->SetNumberField(TEXT("max_spin_rad_s"),Angular);
	R->SetNumberField(TEXT("max_material_m"),Material);
	R->SetNumberField(TEXT("changed_contacts"),Changed);
	R->SetNumberField(TEXT("changed_friction_or_load"),ModeChanges);
	R->SetNumberField(TEXT("material_face_transfers"),SurfaceTransitions);
	R->SetNumberField(TEXT("initial_to_end_pair_changes"),ColdChanges);
	R->SetNumberField(TEXT("max_depth_change_m"),DepthChange);
	R->SetNumberField(TEXT("max_continuous_load_change_n"),ForceChange);
	R->SetNumberField(TEXT("max_slip_rate_change_m_s"),ContactSlip);
	R->SetNumberField(TEXT("changed_signal_domains"),DomainChanges);
	R->SetNumberField(TEXT("changed_controller_modes"),GainsChanged);
	R->SetNumberField(TEXT("common_controller_samples"),GainCount);
	R->SetNumberField(TEXT("max_relative_response_change"),GainChange);
	R->SetNumberField(TEXT("outgoing_step_s"),FirstStep);
	R->SetNumberField(TEXT("incoming_step_s"),LastStep);
	return R;
}

void FWindowMeasure::BeginCycle(const TMap<int32,FTransform>& Cycles,const FContactMemory& Memory)
{
	for (const auto& P:Cycles) Periodic.Add(P.Key,P.Value.GetRotation());
	InitialContact=Memory.History;
}

void FWindowMeasure::Observe(int32 Id,const FDrive& Driver,bool Initial)
{
	const auto* LoopTurn=Periodic.Find(Id);
	if (!LoopTurn) return;
	FControllerEdge Edge;
	Edge.Owner=Id;
	for (const auto& S:Driver.Signals)
	{
		const FIntPoint Key(S.Track,S.Part);
		Edge.Active.AddUnique(Key);
	}
	if (Initial)
	{
		Edge.Response=Driver.Trial;
		FirstDrives.Add(MoveTemp(Edge));
		return;
	}
	const auto* Start=FirstDrives.FindByPredicate([Id](const auto& E){return E.Owner==Id;});
	if (!Start) { Seam.DomainChanges+=Edge.Active.Num();return; }
	for (auto K:Edge.Active) Seam.DomainChanges+=!Start->Active.Contains(K);
	for (auto K:Start->Active) Seam.DomainChanges+=!Edge.Active.Contains(K);
	// Compare the controller on the two incident one-sided intervals.
	// Stale calibration entries for currently inactive axes are not live.
	TBitArray<> Used(false,Driver.Accepted.Num());
	for (const auto& A:Start->Response)
	{
		const int I=Driver.Accepted.IndexOfByPredicate([&](const auto& B)
			{return A.Track==B.Track && A.Source==B.Source && A.Part==B.Part;});
		if (I<0 || !Edge.Active.Contains(FIntPoint(A.Track,A.Part)))
			{ ++Seam.GainsChanged;continue; }
		Used[I]=true;
		const auto& B=Driver.Accepted[I];
		++Seam.GainCount;
		Seam.GainsChanged+=A.Rank!=B.Rank || A.Blocked!=B.Blocked || A.Support!=B.Support;
		// The two physical endpoints need not share a moving observation
		// basis. Scalar joint charts never inherit the root turn.
		const FQuat Motion=A.Track<0 || (A.ObservationFrame==FQuat::Identity &&
			B.ObservationFrame==FQuat::Identity)?FQuat::Identity:*LoopTurn;
		const FQuat R=(B.ObservationFrame.Inverse()*Motion*A.ObservationFrame).GetNormalized();
		auto Drift=[&](const FVector* X,const FVector* Y)
		{
			double Before=0.,After=0.,Difference=0.;
			for (int K=0;K<3;++K)
			{
				FVector E(0.);E[K]=1.;
				const auto Value=R.RotateVector(FResponseSample::Apply(X,R.UnrotateVector(E)));
				Difference+=(Y[K]-Value).SizeSquared();
				Before+=X[K].SizeSquared();
				After+=Y[K].SizeSquared();
			}
			const double Norm=FMath::Max(Before,After);
			if (Norm>0.) Seam.GainChange=FMath::Max(Seam.GainChange,FMath::Sqrt(Difference/Norm));
		};
		Drift(A.P,B.P);Drift(A.V,B.V);
	}
	for (int I=0;I<Used.Num();++I)
	{
		const auto& B=Driver.Accepted[I];
		if (!Used[I] && Edge.Active.Contains(FIntPoint(B.Track,B.Part))) ++Seam.GainsChanged;
	}
}

void FWindowMeasure::Accept(const FScene& Scene,const FContactGeometry& Geo,const FContactMemory& Touch,
	const FMeasureStep& Control,double H,TConstArrayView<int32> AvoidOwners)
{
	if (!Steps++) {First=Touch.History;Seam.FirstStep=H;}
	Seam.LastStep=H;
	Duration+=H;
	if (Control.Observations)
	{
		GoalTime+=H;
		Tracking+=H*Control.Tracking/Control.Observations;
		Speed+=H*Control.Rate/Control.Observations;
	}
	// Record changes in active geometry, load regime and constraint
	// branch. A different count of identical interior steps is not a
	// different event sequence. Compare exact entries, not fingerprints.
	const int Begin=Branch.Num();
	Branch.Add(Touch.History.Num());
	for (const auto& K:Touch.History)
	{
		Branch.Add(K.A);Branch.Add(K.B);
		Branch.Add(K.Skin[0].Triangle);Branch.Add(K.Skin[1].Triangle);
		Branch.Add(K.Feature.X);Branch.Add(K.Feature.Y);
		Branch.Add(int(K.Kinetic)+2*int(K.Impact>0.)+4*int(K.Stop>0.)+
			8*int(K.Elastic>0.)+16*int(K.Impulse>0.));
	}
	Branch.Add(Control.Saturated.Num());
	Branch.Append(Control.Saturated);
	const int Head=Branch.Add(0);
	int Active=0;
	for (int I=0;I<Scene.Rows.Num();++I)
	{
		const auto& R=Scene.Rows[I];
		if (R.Category==FRow::ECategory::Limit && R.Impulse!=0.)
		{
			++Active;
			Branch.Add(I);Branch.Add(R.Piece);Branch.Add(R.J.Num());
			for (const auto J:R.J) Branch.Add(J.Column);
		}
	}
	Branch[Head]=Active;
	if (LastBranch>=0 && Begin-LastBranch==Branch.Num()-Begin &&
		!FMemory::Memcmp(Branch.GetData()+LastBranch,Branch.GetData()+Begin,
			(Begin-LastBranch)*sizeof(int32)))
		Branch.SetNum(Begin,EAllowShrinking::No);
	else LastBranch=Begin;
	if (Previous.IsEmpty())
	{
		Previous.Init(0.,Scene.Tau.Num());
		Delta.Init(0.,Scene.Tau.Num());
	}
	for (int I=0;I<Scene.Tau.Num();++I)
	{
		const double Torque=Scene.Tau[I], Diff=Torque-Previous[I];
		Peak=FMath::Max(Peak,FMath::Abs(Torque));
		if (Steps>2 && Diff*Delta[I]<0. && !Active && Touch.History.IsEmpty())
		{
			// A reversal in actuator effort is different from actual
			// recoil or an impact, which are never edited or penalized.
			const double Scale=FMath::Max3(1.,FMath::Abs(Torque),FMath::Abs(Previous[I]));
			Variation+=H*FMath::Square(FMath::Min(FMath::Abs(Diff),FMath::Abs(Delta[I]))/Scale);
		}
		Previous[I]=Torque;
		Delta[I]=Diff;
	}
	if (AvoidOwners.IsEmpty()) return;
	++Probes;
	double Deficit=Control.Clearance,Depth=0.,Cut=0.;
	for (int J:Control.Axes) Axes.AddUnique(J);
	auto Inspect=[&](const FTouch& P)
	{
		const auto& A=Geo.Proxies[P.A];
		const auto& B=Geo.Proxies[P.B];
		const bool EditA=AvoidOwners.Contains(A.Site),EditB=AvoidOwners.Contains(B.Site);
		if (!EditA && !EditB) return;
		// A clearance shortfall, signed overlap and a crossing on an
		// open surface are three distinct measurements. A line on one
		// triangle pair is not a penetration depth or a pressure.
		const double Shortfall=Geo.Requested(A,B)-FMath::Max(0.,P.Point.Gap);
		const double Penetration=-P.Point.Gap-FContactGeometry::DistanceEpsilon;
		if (Shortfall<=0. && Penetration<=0. && P.Crossing<=0.) return;
		for (int K=0;K<2;++K)
		{
			if (!(K?EditB:EditA)) continue;
			auto Include=[&](int Node)
			{
				if (Scene.Model.Links.IsValidIndex(Node))
					for (int J:Scene.Model.Links[Node].Path) Axes.AddUnique(J);
			};
			if (P.On[K].Bones.IsEmpty()) Include(K?B.Node:A.Node);
			else for (const auto& Term:P.On[K].Bones) Include(Term.Node);
		}
		Deficit=FMath::Max(Deficit,Shortfall);
		Depth=FMath::Max(Depth,Penetration);
		Cut=FMath::Max(Cut,P.Crossing);
	};
	for (const auto& P:Geo.Patches) Inspect(P);
	for (const auto& P:Geo.Proximity) Inspect(P);
	// Use a maximum per step. Splitting one region into smaller
	// triangles must not multiply the same time in violation.
	Clearance+=H*Deficit*Deficit;
	Overlap+=H*Depth*Depth;
	Crossing+=H*Cut*Cut;
	PeakOverlap=FMath::Max(PeakOverlap,Depth);
	PeakSegment=FMath::Max(PeakSegment,Cut);
	PeakShortfall=FMath::Max(PeakShortfall,Deficit);
	Unconfirmed+=Depth>0. || Cut>0.;
}

void FWindowMeasure::Finish(const FScene& Scene,const FState& Start,const FContactMemory& Touch,
	const TMap<int32,FTransform>& Cycles)
{
	auto Add=[&](double V){Residual.Add(V);Total+=V*V;};
	const double Time=FMath::Max(1.e-12,Duration);
	Add(FMath::Sqrt(Tracking/Time));
	Add(.025*FMath::Sqrt(Speed/Time));
	Add(.015*FMath::Sqrt(Variation/Time));
	Add(20.*FMath::Sqrt(Overlap/Time));
	Add(4.*PeakOverlap);
	Add(20.*FMath::Sqrt(Crossing/Time));
	Add(20.*FMath::Sqrt(Clearance/Time));
	if (Tape) Tape->Seal(TapeSteps);
	if (Cycles.IsEmpty()) return;
	FStep Initial;
	Initial.Kinematics(Scene.Model,Start);
	auto Vector=[&](FVector V) { Add(V.X);Add(V.Y);Add(V.Z); };
	for (const auto& Pair:Cycles)
	{
		const auto& Site=Scene.Sites[Pair.Key];
		const FTransform LoopMotion=Pair.Value;
		const FQuat D=LoopMotion.GetRotation();
		// Compare the world position of the moving root and the intrinsic
		// joint coordinates of each branch only once, without counting
		// the same root translation once for every descendant.
		const auto Compare=[&](int Node,bool Root)
		{
			const int Parent=Scene.Model.Links[Node].Parent;
			const auto Sample=[&](const FStep& Step,FTransform& T,FVector& V,FVector& W)
			{
				T=Step.World[Node];
				auto Twist=Step.Velocity[Node];
				if (!Root && Parent>=0)
				{
					const auto& P=Step.World[Parent];
					Twist.Add(Step.Velocity[Parent],-1.);
					V=P.GetRotation().UnrotateVector(Twist.At(T.GetLocation()));
					W=P.GetRotation().UnrotateVector(Twist.Angular);
					T=T.GetRelativeTransform(P);
				}
				else {V=Twist.At(T.GetLocation());W=Twist.Angular;}
			};
			FTransform A,B;
			FVector VA,VB,WA,WB;
			Sample(Initial,A,VA,WA);
			Sample(Scene.Step,B,VB,WB);
			if (Root) {A=A*LoopMotion; VA=LoopMotion.TransformVector(VA);WA=D.RotateVector(WA);}
			const auto X=B.GetLocation()-A.GetLocation();
			const auto R=RotationLog(B.GetRotation()*A.GetRotation().Inverse());
			Seam.Position=FMath::Max(Seam.Position,X.Size());
			Seam.Rotation=FMath::Max(Seam.Rotation,R.Size());
			Seam.Linear=FMath::Max(Seam.Linear,(VB-VA).Size());
			Seam.Angular=FMath::Max(Seam.Angular,(WB-WA).Size());
			Vector(X);Vector(R);Vector(.05*(VB-VA));Vector(.05*(WB-WA));
			if (Tape) for (int I:Scene.Model.Links[Node].Axes)
			{
				const auto& Axis=Scene.Model.Axes[I];
				const auto& Column=Scene.Step.Columns[I];
				FVector DQ=Axis.Slide?Column.At(Scene.Step.World[Node].GetLocation()):Column.Angular;
				if (!Root && Parent>=0) DQ=Scene.Step.World[Parent].GetRotation().UnrotateVector(DQ);
				for (int Velocity=0;Velocity<2;++Velocity)
				{
					auto& Row=Tape->Terminal.AddDefaulted_GetRef();
					const auto Diff=Velocity?(Axis.Slide?VB-VA:WB-WA):(Axis.Slide?X:R);
					Row.Value=Diff|DQ;
					Row.J.Add({I+(Velocity?0:Scene.Model.Axes.Num()),DQ.SizeSquared()});
					Row.Weight=Velocity?.0025:1.;
				}
			}
		};
		Compare(Site.Base,true);
		for (const auto& Node:Site.Nodes)
			if (Node.Value!=Site.Base && !Scene.Model.Links[Node.Value].Axes.IsEmpty()) Compare(Node.Value,false);
	}
	TBitArray<> Used(false,Touch.History.Num());
	for (const auto& A:First)
	{
		int32 J=-1;double Best=DBL_MAX;
		for (int I=0;I<Touch.History.Num();++I)
		{
			const auto& B=Touch.History[I];
			if (Used[I] || A.A!=B.A || A.B!=B.B) continue;
			const double Dist=FMath::Max(FVector::Dist(A.LocalA,B.LocalA),FVector::Dist(A.LocalB,B.LocalB));
			if (Dist<Best) {Best=Dist;J=I;}
		}
		if (J<0) ++Seam.Changed;
		else
		{
			Used[J]=true;
			const auto& B=Touch.History[J];
			Seam.Material=FMath::Max(Seam.Material,Best);
			Seam.DepthChange=FMath::Max(Seam.DepthChange,FMath::Abs(A.Depth-B.Depth));
			Seam.ModeChanges+=A.Kinetic!=B.Kinetic || (A.Impact>0.)!=(B.Impact>0.) ||
				(A.Impulse>0.)!=(B.Impulse>0.);
			auto Load=[](const FLoadPatch& P)
			{return P.Dt>0.?FMath::Max(0.,P.Impulse-P.Impact)/P.Dt:0.;};
			Seam.ForceChange=FMath::Max(Seam.ForceChange,FMath::Abs(Load(A)-Load(B)));
			Seam.SurfaceTransitions+=A.Feature!=B.Feature;
			auto Slip=[](const FLoadPatch& P)
			{return (P.Relative-P.N*(P.Relative|P.N)).Size();};
			Seam.ContactSlip=FMath::Max(Seam.ContactSlip,FMath::Abs(Slip(A)-Slip(B)));
		}
	}
	for (int I=0;I<Used.Num();++I) if (!Used[I]) ++Seam.Changed;
	// Cold start and outgoing state are different witnesses. Do not
	// silently seed a load at time zero to make the seam look closed.
	TSet<FIntPoint> Pending;
	for (const auto& P:InitialContact) Pending.Add(FIntPoint(P.A,P.B));
	TSet<FIntPoint> Seen;
	for (const auto& P:Touch.History)
	{
		const FIntPoint Key(P.A,P.B);
		if (!Seen.Contains(Key)) { Seam.ColdChanges+=!Pending.Remove(Key);Seen.Add(Key); }
	}
	Seam.ColdChanges+=Pending.Num();
	Add(Seam.Material);
	Add(.1*Seam.Changed);
}

TSharedPtr<FJsonObject> FWindowFit::Describe() const
{
	auto R=MakeShared<FJsonObject>();
	R->SetStringField(TEXT("selection"),Reason);
	R->SetNumberField(TEXT("trials"),Probes);
	if (GuideTrials)
	{
		R->SetNumberField(TEXT("unaided_entry"),InitialIncoming);
		R->SetNumberField(TEXT("predictive_replays"),GuideTrials);
		R->SetNumberField(TEXT("predictive_horizon_s"),BestControl.LookAhead);
	}
	R->SetNumberField(TEXT("changed_branches"),Switched);
	R->SetNumberField(TEXT("discarded_trials"),Failed);
	R->SetNumberField(TEXT("linear_predictions"),Predictions);
	R->SetNumberField(TEXT("improvements"),Kept);
	TArray<TSharedPtr<FJsonValue>> Scales;
	for (double Value:AcceptedScales) Scales.Add(MakeShared<FJsonValueNumber>(Value));
	R->SetArrayField(TEXT("accepted_scales"),MoveTemp(Scales));
	R->SetNumberField(TEXT("measured_updates"),SecantUpdates);
	if (!RootHistory.IsEmpty())
	{
		TArray<TSharedPtr<FJsonValue>> Errors;
		for (double Error:RootHistory) Errors.Add(MakeShared<FJsonValueNumber>(Error));
		R->SetArrayField(TEXT("trial_anchor_residuals"),MoveTemp(Errors));
	}
	R->SetNumberField(TEXT("cost_before"),Before.Total);
	R->SetNumberField(TEXT("cost"),Best.Total);
	R->SetNumberField(TEXT("peak_before"),Before.Peak);
	R->SetNumberField(TEXT("peak"),Best.Peak);
	R->SetNumberField(TEXT("tracking_before"),Before.Tracking);
	R->SetNumberField(TEXT("tracking"),Best.Tracking);
	R->SetObjectField(TEXT("seam_before"),Before.Seam.Describe());
	R->SetObjectField(TEXT("seam"),Best.Seam.Describe());
	R->SetNumberField(TEXT("window_ms"),Elapsed);
	R->SetNumberField(TEXT("start_s"),BestControl.Begin);
	R->SetNumberField(TEXT("end_s"),BestControl.End);
	R->SetNumberField(TEXT("motor_knots"),BestControl.Nodes.Num());
	R->SetNumberField(TEXT("preserved_prefix_samples"),PrefixSamples);
	R->SetNumberField(TEXT("untouched_steps_across_trials"),double(SharedSteps));
	R->SetNumberField(TEXT("deferred_suffix_samples"),Deferred);
	R->SetNumberField(TEXT("support_expansions"),Expansions);
	R->SetNumberField(TEXT("linearization_ms"),BuildMS);
	R->SetNumberField(TEXT("substitution_ms"),SolveMS);
	R->SetNumberField(TEXT("replay_ms"),ReplayMS);
	R->SetNumberField(TEXT("projected_products"),Products);
	R->SetNumberField(TEXT("one_sided_trials"),OneSided);
	R->SetNumberField(TEXT("anchor_rows"),Best.Entries);
	R->SetNumberField(TEXT("incoming_before"),Before.PeakEntry);
	R->SetNumberField(TEXT("incoming_residual"),Best.PeakEntry);
	if (!Best.EntryKeys.IsEmpty())
	{
		R->SetNumberField(TEXT("incoming_position_mm"),Best.ArrivalDistance*1000.);
		R->SetNumberField(TEXT("incoming_orientation_deg"),FMath::RadiansToDegrees(Best.ArrivalAngle));
		R->SetBoolField(TEXT("incoming_acquired"),Best.Acquired());
	}
	R->SetNumberField(TEXT("command_penalty"),Best.Penalty);
	if (Best.Tape)
	{
		const auto& T=*Best.Tape;
		R->SetNumberField(TEXT("tangent_bytes"),T.Recorded);
		R->SetNumberField(TEXT("active_rank"),T.MaxRank);
		R->SetNumberField(TEXT("support_columns"),T.Support);
		R->SetNumberField(TEXT("saltations"),T.Timing);
		R->SetNumberField(TEXT("uncertain_branches"),T.OneSided);
		R->SetNumberField(TEXT("linearized_steps"),T.Compact?T.Compact->Stages:T.Samples.Num());
		if (T.Compact) R->SetNumberField(TEXT("direction_columns"),T.Compact->State.Num());
	}
	if (Avoiding)
	{
		R->SetNumberField(TEXT("avoidance_checks"),Best.Probes);
		R->SetNumberField(TEXT("clearance_rms_m"),FMath::Sqrt(Best.Clearance/FMath::Max(Best.Duration,1.e-12)));
		R->SetNumberField(TEXT("affected_coordinates"),Best.Axes.Num());
		R->SetNumberField(TEXT("residual_overlap_samples"),Best.Unconfirmed);
		R->SetNumberField(TEXT("peak_overlap_m"),Best.PeakOverlap);
		R->SetNumberField(TEXT("peak_crossing_segment_m"),Best.PeakSegment);
		R->SetNumberField(TEXT("peak_clearance_shortfall_m"),Best.PeakShortfall);
	}
	return R;
}
}
