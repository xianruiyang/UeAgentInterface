#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationPath.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedRelations.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentRelationReuse.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentRelationResponse.h"

namespace UE::UAI::BoneAuthoring::Relations
{
bool IsKinematic(const FJsonObject& Document,TConstArrayView<Dynamics::FParticipant> Actors)
{
	if (Actors.IsEmpty() || Document.HasField(TEXT("physics_scene"))) return false;
	for (const auto& A:Actors)
	{
		if (A.Relations.IsEmpty() || !A.Contacts.IsEmpty()) return false;
		for (const auto& R:A.Relations)
			if (R.Response || R.Sides[0].Binding!=A.Clip->Alias || R.Sides[1].Binding!=A.Clip->Alias) return false;
	}
	return true;
}

namespace
{
// The chosen arrangement must have a path, not just a plausible endpoint.
// Retry a different admissible ordering only if the primary path still
// actually crosses. A worse attempt never overwrites an accepted curve.
bool Plan(FPoseProblem& Job,FRelationPath& Path,const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue)
{
	ResumeRelease(Path,Snap);
	if (Path.PreserveThrough<0 && !Job.Refine(85,Issue)) return false;
	if (!Path.Build(Snap,Issue)) return false;
	if (Path.PreserveThrough>=0) return true;
	if (Job.Actor.Relations.Num()!=1 || Job.PathReview[0].TravelError()<=0.) return true;
	const auto& R=Job.Actor.Relations[0];
	const auto& Options=Job.Geometry[0].Layout.Options;
	if (R.Pattern!=EPattern::Interleave || Options.Num()<2 ||
		Options[1].Reversed>Options[0].Reversed || Options[1].Alternations<Options[0].Alternations) return true;
	auto Measure=[](FPoseProblem& J)
	{
		auto& S=J.Surfaces[0];
		int Lost=0;
		S.Refit(J.FK);
		const auto Areas=S.Coverage(S.Scale*.11);
		for (int j=0;j<S.Parts.Num();++j) if (S.Parts[j].Terminal && Areas[j].Total>0. && Areas[j].Covered==0.) ++Lost;
		return Lost;
	};
	FPoseProblem Other(Job.Actor);
	FRelationPath Trial(Other);
	AssetEdit::FIssue Diagnostic;
	if (!Other.Initialize(Snap,Diagnostic)) return !Input::FNativePhase::Cancelled();
	Other.Option[0]=1;
	Job.PathReview[0].Attempts=2;
	if (!Other.Refine(85,Diagnostic) || !Trial.Build(Snap,Diagnostic)) return !Input::FNativePhase::Cancelled();
	if (Other.PathReview[0].TravelError()>=Job.PathReview[0].TravelError()) return true;
	if (!Other.Pose(Other.Q,Diagnostic)) return !Input::FNativePhase::Cancelled();
	if (!Job.Pose(Job.Q,Issue)) return false;
	if (Measure(Other)>Measure(Job)) return true;
	Job.Ownership=MoveTemp(Other.Ownership);
	Job.Geometry=MoveTemp(Other.Geometry);Job.Surfaces=MoveTemp(Other.Surfaces);
	Job.Option=MoveTemp(Other.Option);Job.Q=MoveTemp(Other.Q);
	Job.PathReview=MoveTemp(Other.PathReview);Job.PathReview[0].Attempts=2;
	Job.Iterations+=Other.Iterations;
	Path.Curve=MoveTemp(Trial.Curve);Path.Rails=MoveTemp(Trial.Rails);
	return true;
}
}

bool GeneratePose(TArray<Dynamics::FParticipant>& Actors,const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue)
{
	for (auto& A:Actors)
	{
		const double Start=FPlatformTime::Seconds();
		FPoseProblem Job(A);
		if (!Job.Initialize(Snap,Issue)) return false;
		FRelationPath Path(Job);
		if (!Plan(Job,Path,Snap,Issue)) return false;
		auto& Clip=*A.Clip;
		if (!A.Preview)
		{
			Clip.PlayedRelations=MakeShared<Output::FPlayedRelations>();
			Clip.PlayedRelations->Prepare(Job,Path);
			Clip.PlayedRelations->Publish=OnPublished(Path,Snap);
		}
		if (!Path.Emit(Issue)) return false;
		Clip.SolvedSamples=A.Times.Num();
		Clip.NativeStart=A.Times[0];
		Clip.WindowFrames=Clip.SolvedSamples;
		Clip.MaxVariables=Job.Variables.Num();
		const double Ms=(FPlatformTime::Seconds()-Start)*1000.;
		Clip.SolveMs+=Ms;
		UE_LOG(LogTemp,Display,TEXT("Relation pose binding=%s variables=%d rows=%d iterations=%d cost=%.6f limit=%.9f time_ms=%.2f"),
			*Clip.Alias,Clip.MaxVariables,Job.Goals.Num(),Job.Iterations,Job.Cost,Job.HardError,Ms);
	}
	return true;
}
}

namespace UE::UAI::BoneAuthoring::Dynamics
{
bool FRelationResponse::Prepare(const FParticipant& Part,const Input::FInputSnapshot& Snap,
	const FDrive& Drive,TConstArrayView<int> Map,AssetEdit::FIssue& Issue)
{
	for (int J:Map) if (Drive.HoldGains(J)) ++Driven;
	if (Part.Relations.IsEmpty()) return true;
	const auto Start=FPlatformTime::Seconds();
	TArray<Relations::FRequest> Requests;
	for (const auto& R:Part.Relations)
		if (R.Sides[0].Binding==Part.Clip->Alias && R.Sides[1].Binding==Part.Clip->Alias &&
			!R.Sides[0].IsExternalObject() && !R.Sides[1].IsExternalObject())
		{
			Requests.Add(R);
			if (!R.Response) ++Preferences;
		}
	if (Requests.IsEmpty()) return true;
	FParticipant Actor=Part;
	Actor.Relations=Requests;
	Relations::FPoseProblem Job(Actor);
	if (!Job.Initialize(Snap,Issue)) return false;
	Relations::FRelationPath Path(Job);
	// The physical solver will evaluate the actual surfaces under load.
	// Do not run the kinematic publication sweep against an unplayed reference.
	if (!Job.Refine(85,Issue) || !Path.Build(Snap,Issue,false)) return false;
	const auto& Def=*Job.Tree.Physical;
	for (const auto& V:Job.Variables)
	{
		const auto& K=V.Key;
		const auto B=K.Bone;
		const bool Quat=K.Component==EJointComponent::Orientation;
		const int* Id=Def.ByBone[B].FindByPredicate([&](int i){
			const auto& Axis=Def.Coordinates[i];
			return Quat?(!Axis.IsLinear() && Axis.Dimension==V.Axis):Axis.Component==K.Component;
		});
		if (!Id) {++NotModeled;continue;}
		const int J=Map[*Id];
		if (!Drive.HoldGains(J)) {++Unpowered;continue;}
		const auto& Axis=Def.Coordinates[*Id];
		auto& Curve=Channels.AddDefaulted_GetRef();
		Curve.Local=*Id;
		for (int i=0;i<Requests.Num();++i)
		{
			const auto& G=Job.Geometry[i];
			for (const auto& Side:Requests[i].Sides)
			{
				if (B!=G.Common && Side.Members.Members.ContainsByPredicate([&](const auto& Member){
					for (int P=Member.Bone;P>=0 && P!=G.Common;P=Job.Tree.Bones[P].Parent)
						if (P==B) return true;
					return false;
				})) {Curve.Active.Add(Requests[i].Range);break;}
			}
		}
		for (const auto& Keep:Part.Retained)
			if (Keep.Bone==Job.Tree.Bones[B].Frame.Name && Keep.Component==ComponentName(K.Component))
				Curve.Prescribed.Add(Keep.Window);
		auto Key=[&](const FJointCoordinates& X)
		{
			if (Quat) Curve.Rotation.Add(X.Orientation);
			else Curve.Value.Add((Axis.IsLinear()?X.Slide:X.Rotation)[Axis.Dimension]*Axis.ToSI());
		};
		if (Path.Curve.IsEmpty()) Key(Job.Q[B]);
		else for (const auto& Sample:Path.Curve) Key(Sample[B]);
	}
	if (!Part.Preview)
	{
		auto& Review=Part.Clip->PlayedRelations;
		Review=MakeShared<Output::FPlayedRelations>();
		Review->Physical=true;
		Review->Prepare(Job,Path);
	}
	PrepareMs=(FPlatformTime::Seconds()-Start)*1000.;
	return true;
}

void FRelationResponse::Sample(const FParticipant& Part,TConstArrayView<int> Map,
	const FModel& Model,const FState& State,const FStep& Step,TConstArrayView<FJointCoordinates> Local,
	Input::FRational At,FDrive& Drive) const
{
	if (Channels.IsEmpty()) return;
	const auto& Def=*Part.Program->Skeleton.Physical;
	const int Left=FMath::Max(0,Algo::UpperBound(Part.Times,At)-1);
	const int Right=FMath::Min(Part.Times.Num()-1,Left+1);
	const double Span=Part.Times[Right].AsDouble()-Part.Times[Left].AsDouble();
	const double W=Span>0.?FMath::Clamp((At.AsDouble()-Part.Times[Left].AsDouble())/Span,0.,1.):0.;
	const auto Active=[&](const auto& Window){return Window.Contains(At);};
	for (const auto& C:Channels)
	{
		if (!C.Active.ContainsByPredicate(Active) || C.Prescribed.ContainsByPredicate(Active)) continue;
		const auto& Axis=Def.Coordinates[C.Local];
		const int J=Map[C.Local];
		double Error,Rate=0.;
		if (C.Rotation.Num())
		{
			const auto& A=C.Rotation[C.Rotation.Num()==1?0:Left];
			const auto& B=C.Rotation[C.Rotation.Num()==1?0:Right];
			Error=RotationLog(FQuat::Slerp(A,B,W)*Local[Axis.Bone].Orientation.Inverse())[Axis.Dimension];
			if (Span>0.) Rate=RotationLog(B*A.Inverse())[Axis.Dimension]/Span;
		}
		else
		{
			const auto A=C.Value[C.Value.Num()==1?0:Left],B=C.Value[C.Value.Num()==1?0:Right];
			Error=FMath::Lerp(A,B,W)-State.Q[J];
			if (Span>0.) Rate=(B-A)/Span;
		}
		const FDrive::FColumn Column{J,FVector::XAxisVector};
		Drive.Project(Drive.HoldPort[J],Model,Step,MakeArrayView(&Column,1),1.,!Axis.IsLinear(),
			FVector(Error,0.,0.),FVector(Rate-State.V[J],0.,0.),nullptr,false,false,FVector(State.V[J],0.,0.));
	}
}

void FRelationResponse::Describe(FJsonObject& Report,const FParticipant& Part,const FDrive& Drive,
	TConstArrayView<int> Map) const
{
	if (Part.Relations.IsEmpty() && Part.Retained.IsEmpty()) return;
	auto Role=MakeShared<FJsonObject>();
	Role->SetStringField(TEXT("result"),TEXT("response"));
	Role->SetStringField(TEXT("feedback"),TEXT("coupled_articulated_system"));
	Role->SetNumberField(TEXT("axes"),Map.Num());
	Role->SetNumberField(TEXT("actuated_axes"),Driven);
	Role->SetNumberField(TEXT("reference_channels"),Channels.Num());
	Role->SetNumberField(TEXT("surface_guides"),Envelopes.Num());
	int DrivenLinks=0;
	for (const auto& E:Envelopes) DrivenLinks+=E.Links.Num();
	Role->SetNumberField(TEXT("guided_links"),DrivenLinks);
	Role->SetNumberField(TEXT("unresolved_surfaces"),MissingSurface);
	Role->SetNumberField(TEXT("pose_preferences"),Preferences);
	Role->SetNumberField(TEXT("no_joint"),NotModeled);
	Role->SetNumberField(TEXT("no_authorized_motor"),Unpowered);
	Role->SetNumberField(TEXT("prepare_ms"),PrepareMs);
	Role->SetStringField(TEXT("authorization"),TEXT("existing_motors_only"));
	const auto& Tree=Part.Program->Skeleton;
	TArray<TSharedPtr<FJsonValue>> Ids;
	for (const auto& C:Channels)
	{
		const auto& Axis=Tree.Physical->Coordinates[C.Local];
		Ids.Add(MakeShared<FJsonValueString>(Tree.Bones[Axis.Bone].Frame.Name.ToString()+TEXT(".")+ComponentName(Axis.Component).ToString()));
	}
	Role->SetArrayField(TEXT("references"),MoveTemp(Ids));
	Report.SetObjectField(TEXT("relation_response"),Role);
}
}
