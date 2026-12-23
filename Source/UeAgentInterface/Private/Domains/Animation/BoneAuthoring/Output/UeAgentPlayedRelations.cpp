#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedRelations.h"
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationPath.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentRelationStages.h"

namespace UE::UAI::BoneAuthoring::Output
{
using Input::FRational;
void FPlayedRelations::Prepare(const Relations::FPoseProblem& Job,const Relations::FRelationPath& Path)
{
	Tracks.Append(Job.Actor.ToTrack.GetData(),Job.Actor.ToTrack.Num());
	for (const auto& Bone:Job.Tree.Bones)
	{
		Parents.Add(Bone.Parent);
		Names.Add(Bone.Frame.Name);
		BindPose.Add(Bone.Frame.ReferenceLocal);
	}
	for (int i=0;i<Job.Geometry.Num();++i)
	{
		const auto& G=Job.Geometry[i];
		auto& E=Entries.AddDefaulted_GetRef();
		const auto& Spec=Job.Actor.Relations[i];E.Key=Spec.Key.Last();E.Hold=Spec.Hold;E.Range=Spec.Range;
		E.Skin=Job.Surfaces[i];
		E.Path=Job.PathReview[i];
		for (int k=0;k<2;++k)
		{
			const auto& S=G.Sides[k];
			E.Roots[k]=S.Root;
			E.LocalAcross[k]=Job.Ref[S.Root].InverseTransformVectorNoScale(S.Across*G.Layout.Sign[k]);
			for (const auto& Strand:S.Strands)
			{
				FBranch& B=E.Branches.AddDefaulted_GetRef();
				B.Side=k;B.Member=Strand.Id;B.Offset=Strand.Offset;
				for (int j=Strand.Base;j<Strand.Bones.Num();++j) B.Chain.Add(Strand.Bones[j]);
				const auto Last=B.Chain.Last();
				const auto* Part=E.Skin.Parts.FindByPredicate([&](auto& P){return P.Bone==Last && P.Side==k;});
				if (!Part) continue;
				double Min=DBL_MAX;
				for (int V:Part->Vertices)
				{
					const double D=FVector::DistSquared(E.Skin.Anchors[V].Evaluate(Job.Ref),Strand.Tip);
					if (D<Min) {Min=D;B.Tip=V;}
				}
			}
		}
		Times.AddUnique(E.Hold.Begin);
		Times.AddUnique(E.Hold.End);
	}
	if (Physical || Entries.ContainsByPredicate([](const auto& V){return V.Hold.Begin>V.Range.Begin || V.Hold.End<V.Range.End;}))
	{
		Times.Append(Job.Actor.Times.GetData(),Job.Actor.Times.Num());
		for (int j=1;j<Job.Actor.Times.Num();++j)
		{
			FRational Sum,Half;
			if (Job.Actor.Times[j-1].Add(Job.Actor.Times[j],Sum) && Sum.Scale(1,2,Half)) Times.Add(Half);
		}
	}
	Times.Sort();
	int Count=0;
	for (int j=0;j<Times.Num();++j) if (!Count || !(Times[Count-1]==Times[j])) Times[Count++]=Times[j];
	Times.SetNum(Count);
	Stages=MakeShared<Played::FRelationStages>();
	Stages->Begin(Job,Path);
	Preserved=Path.PreserveThrough+1;
	PreviousModel=Path.PreviousModel;
}

void FPlayedRelations::Inspect(const FPrepared& Plan,const Preview::FNativeClip& Clip,UAnimSequence& Movie)
{
	if (Report) return;
	const double Start=FPlatformTime::Seconds();
	Report=MakeShared<FJsonObject>();
	Report->SetStringField(TEXT("source"),TEXT("reopened"));
	Report->SetStringField(TEXT("result"),Physical?TEXT("response"):TEXT("pose"));
	Report->SetStringField(TEXT("planned_native_role"),Physical?TEXT("reference_only"):TEXT("authored_motion"));
	Report->SetNumberField(TEXT("solve_ms"),Clip.SolveMs);
	Report->SetNumberField(TEXT("variables"),Clip.MaxVariables);
	Report->SetNumberField(TEXT("samples"),Clip.SolvedSamples);
	FSampleGrid::FPlayedLocals Samples;
	Samples.Decoder=MakeShared<TStrongObjectPtr<UAnimSequence>>(&Movie);
	Samples.SourceBegin=Plan.Grid.Window.Begin;
	Samples.StartFrame=Plan.Start;
	AssetEdit::FIssue Diagnostic;
	Movie.WaitOnExistingCompression();
	if (!Movie.IsCompressedDataValid() || Movie.IsCompressedDataOutOfDate() ||
		!ReadCandidate(Plan,Clip,Times,Samples,Diagnostic))
	{
		Report->SetStringField(TEXT("coverage"),TEXT("unavailable_decoded_track"));
		return;
	}
	TArray<TSharedPtr<FJsonValue>> Results;
	TArray<FTransform> FK,Raw,OutputLocal;
	FK.SetNum(Parents.Num());Raw.SetNum(Parents.Num());
	double PositionGap=0.,AngleGap=0.;
	int SampleCount=0;
	for (const auto At:Times)
	{
		const auto* Pose=Samples.Find(At);
		if (!Pose) continue;
		++SampleCount;
		OutputLocal=*Pose;
		const double Key=(At.AsDouble()-Clip.NativeStart.AsDouble())*Clip.Rate.AsDecimal();
		for (int j=0;j<Parents.Num();++j)
		{
			FK[j]=Pose->IsValidIndex(Tracks[j])?(*Pose)[Tracks[j]]:BindPose[j];
			Raw[j]=BindPose[j];
			if (Clip.Tracks.IsValidIndex(Tracks[j]))
			{
				const auto& T=Clip.Tracks[Tracks[j]];
				const int Count=FMath::Min3(T.Rotations.Num(),T.Positions.Num(),T.Scales.Num());
				if (Count>0)
				{
					const int Lower=FMath::Clamp(FMath::FloorToInt(Key),0,Count-1),Upper=FMath::Min(Lower+1,Count-1);
					const double H=FMath::Clamp(Key-Lower,0.,1.);
					Raw[j]=FTransform(FQuat::Slerp(FQuat(T.Rotations[Lower]),FQuat(T.Rotations[Upper]),H),
						FMath::Lerp(FVector(T.Positions[Lower]),FVector(T.Positions[Upper]),H),
						FMath::Lerp(FVector(T.Scales[Lower]),FVector(T.Scales[Upper]),H));
				}
			}
			if (OutputLocal.IsValidIndex(Tracks[j])) OutputLocal[Tracks[j]]=Raw[j];
			if (Parents[j]>=0)
			{
				FK[j]=FK[j]*FK[Parents[j]];
				Raw[j]=Raw[j]*Raw[Parents[j]];
			}
			PositionGap=FMath::Max(PositionGap,FVector::Distance(Raw[j].GetLocation(),FK[j].GetLocation()));
			AngleGap=FMath::Max(AngleGap,FMath::RadiansToDegrees(Raw[j].GetRotation().AngularDistance(FK[j].GetRotation())));
		}
		const bool Half=FMath::Abs(Key-FMath::RoundToDouble(Key))>1.e-5;
		const bool Regular=FMath::Abs(Key*2.-FMath::RoundToDouble(Key*2.))<1.e-5;
		Stages->Add(At,Half,Regular,Tracks,OutputLocal,*Pose,Raw,FK);
		for (auto& E:Entries)
		{
			if (At<E.Hold.Begin || E.Range.End<At) continue;
			auto& Surface=E.Skin;
			Surface.Refit(FK);
			if (!(At==E.Hold.Begin) && !(At==E.Hold.End))
			{
				E.Trace.Sample(Surface,At.AsDouble());
				continue;
			}
			const double Band=Surface.Scale*.11;
			const auto Measurements=Surface.Coverage(Band);
			if (At==E.Hold.Begin) E.Trace.Begin(Surface,Measurements,E.Hold.Begin.AsDouble(),E.Hold.End.AsDouble());
			E.Trace.Sample(Surface,At.AsDouble());
			auto R=MakeShared<FJsonObject>();
			R->SetStringField(TEXT("name"),E.Key);
			if (Physical) R->SetStringField(TEXT("sweep_basis"),TEXT("reference_only"));
			{
				const auto& D=E.Path;
				auto Scope=[&](const Relations::FPathReview::FElement& Part,const TCHAR* Label)
				{
					if (!Part.Intervals) return;
					auto Info=MakeShared<FJsonObject>();
					Info->SetNumberField(TEXT("intervals"),Part.Intervals);
					Info->SetNumberField(TEXT("subdivisions"),Part.Splits);
					Info->SetNumberField(TEXT("unseparated_face_windows"),Part.Open);
					Info->SetNumberField(TEXT("adjustments"),Part.Fixed);
					Info->SetNumberField(TEXT("rechecked"),Part.Rechecked);
					Info->SetNumberField(TEXT("intersecting_intervals"),Part.Hits);
					auto Hit=[&](const Relations::FPathReview::FBlock& H,const TCHAR* Name){
						if (!H.Valid) return;
						auto Spot=MakeShared<FJsonObject>();
						Spot->SetStringField(TEXT("a"),Names[H.A].ToString());
						Spot->SetStringField(TEXT("b"),Names[H.B].ToString());
						Spot->SetNumberField(TEXT("witness_s"),H.At);
						Spot->SetNumberField(TEXT("face_chord_cm"),H.Length);
						Info->SetObjectField(Name,Spot);
					};
					Hit(Part.Initial,TEXT("initial"));
					Hit(Part.Residual,TEXT("remaining"));
					R->SetObjectField(Label,Info);
				};
				if (At==E.Hold.Begin)
				{
					R->SetNumberField(TEXT("considered_paths"),D.Attempts);
					R->SetNumberField(TEXT("selected_path"),D.Selection);
					Scope(D.Surface,TEXT("planned_passage"));
					Scope(D.Support,TEXT("planned_approach"));
				}
			}
			R->SetNumberField(TEXT("time_s"),At.AsDouble());
			R->SetNumberField(TEXT("band_cm"),Band);
			const auto& A=FK[E.Roots[0]];const auto& B=FK[E.Roots[1]];
			const auto Delta=A.GetLocation()-B.GetLocation();
			FVector Centers[2]={FVector::ZeroVector,FVector::ZeroVector};
			int CountPer[2]={};
			for (const auto& Branch:E.Branches)
				if (!Branch.Offset && !Branch.Chain.IsEmpty())
				{
					Centers[Branch.Side]+=FK[Branch.Chain[0]].GetLocation();
					++CountPer[Branch.Side];
				}
			for (int i=0;i<2;++i)
				Centers[i]=CountPer[i]?Centers[i]/CountPer[i]:FK[E.Roots[i]].GetLocation();
			const auto Origin=(Centers[0]+Centers[1])*.5;
			const FVector Axis=(A.TransformVectorNoScale(E.LocalAcross[0])+B.TransformVectorNoScale(E.LocalAcross[1])).GetSafeNormal();
			const FVector Difference=Centers[0]-Centers[1];
			const auto N=(Difference-Axis*(Axis|Difference)).GetSafeNormal();
			R->SetNumberField(TEXT("base_plane_separation_cm"),N|Difference);
			R->SetNumberField(TEXT("root_distance_cm"),Delta.Size());
			auto Regions=MakeShared<FJsonObject>();
			for (int k=0;k<2;++k)
			{
				double Area=0.,Covered=0.,Unknown=0.,Gap=0.;
				for (int j=0;j<Surface.Parts.Num();++j)
				{
					const auto& P=Surface.Parts[j];const auto& M=Measurements[j];
					if (P.Side!=k || P.Strand>=0) continue;
					Area+=M.Total;Covered+=M.Covered;Unknown+=M.Unoriented;Gap+=M.GapIntegral;
				}
				auto Base=MakeShared<FJsonObject>();
				Base->SetNumberField(TEXT("area_cm2"),Area);
				Base->SetNumberField(TEXT("covered_cm2"),Covered);
				Base->SetNumberField(TEXT("unknown_cm2"),Unknown);
				if (Area>0.) Base->SetNumberField(TEXT("ratio"),Covered/Area);
				if (Covered>0.) Base->SetNumberField(TEXT("mean_gap_cm"),Gap/Covered);
				Regions->SetObjectField(Names[E.Roots[k]].ToString(),Base);
			}
			TArray<TPair<double,int>> Cut;
			for (const auto& Branch:E.Branches)
			{
				if (!Branch.Chain.Num() || Branch.Tip<0) continue;
				const FVector Tip=Surface.Positions[Branch.Tip];
				double Area=0.,Covered=0.,CoveredEnd=0.,Unknown=0.,Gap=0.,Dot=0.,Hole=0.,Near=0.,Far=0.;
				for (int j=0;j<Surface.Parts.Num();++j)
				{
					const auto& P=Surface.Parts[j];const auto& M=Measurements[j];
					if (P.Side!=Branch.Side || !Branch.Chain.Contains(P.Bone)) continue;
					Area+=M.Total;Covered+=M.Covered;Gap+=M.GapIntegral;Unknown+=M.Unoriented;Dot+=M.Alignment;
					Hole=FMath::Max(Hole,M.LargestHole);
					Near+=M.InsideHalf;Far=FMath::Max(Far,M.Farthest);
					if (P.Terminal) CoveredEnd+=M.Covered;
				}
				auto Info=MakeShared<FJsonObject>();
				Info->SetNumberField(TEXT("area_cm2"),Area);
				Info->SetNumberField(TEXT("covered_cm2"),Covered);
				Info->SetNumberField(TEXT("end_cm2"),CoveredEnd);
				Info->SetNumberField(TEXT("inner_half_band_cm2"),Near);
				Info->SetNumberField(TEXT("largest_uncovered_patch_cm2"),Hole);
				if (Covered>0.) Info->SetNumberField(TEXT("max_covered_gap_cm"),Far);
				Info->SetNumberField(TEXT("unknown_cm2"),Unknown);
				if (Area>0.) Info->SetNumberField(TEXT("ratio"),Covered/Area);
				if (Covered>0.)
				{
					Info->SetNumberField(TEXT("mean_gap_cm"),Gap/Covered);
					Info->SetNumberField(TEXT("opposition"),Dot/Covered);
				}
				const double Sign=Branch.Side?-1.:1.;
				Info->SetNumberField(TEXT("reach_across_cm"),Sign*(N|(Origin-Tip)));
				Regions->SetObjectField((Branch.Side?FString(TEXT("to.")):FString(TEXT("from.")))+Branch.Member,Info);
				if (Branch.Offset || Axis.IsNearlyZero()) continue;
				for (int j=0;j<Branch.Chain.Num();++j)
				{
					const auto X=FK[Branch.Chain[j]].GetLocation();
					const auto Y=j+1<Branch.Chain.Num()?FK[Branch.Chain[j+1]].GetLocation():Tip;
					const double L=(N|(X-Origin))*Sign,H=(N|(Y-Origin))*Sign;
					if (L>=0. && H<0.)
					{
						Cut.Emplace(Axis|(FMath::Lerp(X,Y,L/(L-H))-Origin),Branch.Side);
						Info->SetNumberField(TEXT("station_cm"),Cut.Last().Key);
						break;
					}
				}
			}
			Cut.Sort([](const auto& L,const auto& H){return L.Key<H.Key;});
			int Count=0;FString Order;
			for (int j=0;j<Cut.Num();++j)
			{
				if (j && Cut[j].Value!=Cut[j-1].Value) ++Count;
				Order+=Cut[j].Value?TEXT("B"):TEXT("A");
			}
			R->SetNumberField(TEXT("alternations"),Count);
			R->SetStringField(TEXT("cross_section"),Order);
			R->SetObjectField(TEXT("regions"),Regions);
			Results.Add(MakeShared<FJsonValueObject>(R));
		}
	}
	Report->SetNumberField(TEXT("observed_times"),SampleCount);
	Report->SetNumberField(TEXT("retained_prefix_keys"),Preserved);
	Report->SetNumberField(TEXT("solved_keys"),Clip.SolvedSamples-Preserved);
	if (Publish && SampleCount==Times.Num() && Movie.GetDataModel()) Publish(Movie.GetDataModel()->GenerateGuid());
	Publish=nullptr;
	Report->SetObjectField(TEXT("motion_checks"),Stages->Finish());
	Stages.Reset();
	Report->SetNumberField(TEXT("component_gap_cm"),PositionGap);
	Report->SetNumberField(TEXT("component_gap_deg"),AngleGap);
	Report->SetStringField(TEXT("coverage"),SampleCount==Times.Num()?TEXT("hold_bounds_lod0_facing_centroids"):TEXT("partial"));
	auto Material=MakeShared<FJsonObject>();
	for (const auto& E:Entries) Material->SetObjectField(E.Key,E.Trace.Describe(E.Skin,Names));
	Report->SetObjectField(TEXT("material_motion"),Material);
	Report->SetArrayField(TEXT("relations"),MoveTemp(Results));
	Report->SetNumberField(TEXT("readback_ms"),(FPlatformTime::Seconds()-Start)*1000.);
}
}
