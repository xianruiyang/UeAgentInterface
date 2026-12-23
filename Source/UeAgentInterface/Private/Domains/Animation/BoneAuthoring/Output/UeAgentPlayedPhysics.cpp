#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedPhysics.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlaybackMeasures.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentNativeCertification.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalAttachments.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPhysicalRules.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "UeAgentAssetEdit.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPhysicalObjectTracks.h"
#include "Dom/JsonObject.h"
#include "Algo/Count.h"

namespace UE::UAI::BoneAuthoring::Output
{
using namespace Input;

namespace Played
{
static FTransform Between(const FTransform& A,const FTransform& B)
{
	const FQuat R=B.GetRotation().Inverse();
	return FTransform((R*A.GetRotation()).GetNormalized(),R.RotateVector(A.GetLocation()-B.GetLocation()));
}
static FTransform Blend(const FTransform& A,const FTransform& B,double Alpha)
{
	FTransform T;
	T.Blend(A,B,Alpha);
	return T;
}
static FRational Midpoint(FRational A,FRational B)
{
	FRational Sum,Half;
	if (A.Add(B,Sum) && Sum.Scale(1,2,Half)) return Half;
	FRational::Decimal(.5*(A.AsDouble()+B.AsDouble()),Half);
	return Half;
}
}

void FPlayedPhysics::BeginClip(const Dynamics::FParticipant& Part,const Dynamics::FAttachments& Joints,int32 First)
{
	Program=*Part.Program;
	Begin=First;
	End=First+Program.Skeleton.Bones.Num();
	Keys.Append(Part.Times);
	Signals=Part.Signals;
	Groups=Part.Groups;
	Bones.Append(Part.ToTrack);
	Frames.Reserve(Keys.Num());
	for (int32 I=0; I<Joints.Links.Num(); ++I)
	{
		const auto& L=Joints.Links[I];
		if (!L.Input.ExplicitLock) continue;
		auto& Out=Locks.AddDefaulted_GetRef();
		Out.Input=I;
		Out.Range=L.Input.Window;
		if (L.Group>=0)
		{
			Out.Range.Begin=FMath::Max(Out.Range.Begin,Groups[L.Group].Begin);
			Out.Range.End=FMath::Min(Out.Range.End,Groups[L.Group].End);
		}
		Out.From=L.From-Begin;
		if (L.To>=Begin && L.To<End) Out.To=L.To-Begin;
		Out.OnA=L.OnA;
		Out.OnB=L.OnB;
		Out.Axes=L.Input.Axes;
		Out.Orientation=L.Input.Orientation;
		Out.Keep=L.Input.Keep;
		Out.Offset=L.Rest;
		Out.Ready=!Out.Keep;
	}
	for (const auto Edge:Part.Edges) if (Edge>=Keys[0] && Edge<=Keys.Last()) Events.Add(Edge);
}

void FPlayedPhysics::Capture(const Dynamics::FScene& Scene,const Dynamics::FAttachments& Joints,
	const Dynamics::FContactGeometry& Geometry,TConstArrayView<Dynamics::FLoadPatch> Loads,
	FRational At,const FTransform& Component)
{
	const auto& World=Scene.Step.World;
	if (Frames.IsEmpty())
	{
		// Native derived helpers do not automatically define physical
		// joints. Mark the subset that actually affects a body or skin.
		Used.Init(false,Bones.Num());
		Derived.Init(false,Bones.Num());
		auto Include=[&](int Node)
		{
			for (int Id=Node-Begin;Id>=0 && Id<Bones.Num() && !Used[Id];Id=Program.Skeleton.Bones[Id].Parent) Used[Id]=true;
		};
		for (const auto& Body:Scene.Model.Bodies) Include(Body.Bone);
		if (Geometry.Skins)
			for (const auto& Proxy:Geometry.Proxies)
				if (Proxy.Skin>=0 && Proxy.Site==Joints.Owner)
					for (const auto& Vertex:Geometry.Skins->Patches[Proxy.Skin].Skin)
						for (const auto& W:Vertex) Include(W.Node);
		for (const auto& D:Program.Derived) Derived[D.Target.Bone]=true;
		for (int J=0;J<Bones.Num();++J)
			if (const int K=Program.Skeleton.Bones[J].Parent; K>=0 && Derived[K]) Derived[J]=true;
		if (Geometry.Skins && Derived.Contains(true))
		for (const auto& Proxy:Geometry.Proxies)
		if (Proxy.Skin>=0 && Proxy.Site==Joints.Owner)
		for (const auto& Vertex:Geometry.Skins->Patches[Proxy.Skin].Skin)
		{
			bool Affects=false,Native=true;
			for (const auto& W:Vertex)
			{
				if (W.Node<Begin || W.Node>=End) {Native=false;break;}
				Affects|=Derived[W.Node-Begin] && W.Weight>0.;
			}
			if (Native && Affects) AuxiliaryVertices.AddDefaulted_GetRef().Bones=Vertex;
		}
	}
	Frames.Add({World[Joints.Base],Component});
	for (auto& L:Locks)
	{
		const auto& Anchor=Joints.Links[L.Input];
		FTransform T;
		Dynamics::FTwist Motion;
		Anchor.Target(Scene,At,T,Motion);
		if (L.To==INDEX_NONE) L.External.Add(T);
		if (!L.Ready && L.Range.Contains(At))
		{
			L.Offset=Anchor.Captured ? Anchor.Rest : Played::Between(L.OnA*World[Begin+L.From],T);
			L.Ready=true;
		}
	}
	FirstLoad=Pairs.Num();
	for (const auto& Load:Loads) Remember(Scene,Joints,Geometry,Load,At,nullptr);
}

void FPlayedPhysics::Transitions(const Dynamics::FScene& Scene,const Dynamics::FAttachments& Joints,
	const Dynamics::FContactGeometry& Geometry,TConstArrayView<Dynamics::FLoadTransition> Edges)
{
	for (const auto& E:Edges)
		if (E.Time>=Keys[0] && E.Time<=Keys.Last()) Remember(Scene,Joints,Geometry,E.Patch,E.Time,&E);
}

// Accumulate the error of the time-indexed source before the animation
// writer can transform it. Keep no duplicate dense clip or per-frame FK.
void FPlayedPhysics::CompareSample(const Preview::FNativeClip& Clip,TConstArrayView<FTransform> World,FRational At)
{
	if (Frames.IsEmpty()) return;
	Composed.SetNumUninitialized(Bones.Num());
	Observed.Init(false,Bones.Num());
	for (int B=0;B<Bones.Num();++B)
	{
		const int Parent=Program.Skeleton.Bones[B].Parent;
		if (Bones[B]<0 || (Parent>=0 && !Observed[Parent])) continue;
		const auto& Track=Clip.Tracks[Bones[B]];
		if (Track.Owned.IsEmpty() || !Track.Owned.Last()) continue;
		const FTransform X(FQuat(Track.Rotations.Last()).GetNormalized(),
			.01*FVector(Track.Positions.Last()),FVector(Track.Scales.Last()));
		const FTransform Native=X*(Parent<0?Frames.Last().Component:Composed[Parent]);
		Composed[B]=Native;
		Observed[B]=true;
		const auto& Source=World[Begin+B];
		const double D=FVector::Dist(Native.GetTranslation(),Source.GetTranslation());
		const FQuat Delta=Native.GetRotation().Inverse()*Source.GetRotation();
		const double Angle=2.*FMath::Atan2(FVector(Delta.X,Delta.Y,Delta.Z).Size(),FMath::Abs(Delta.W));
		auto Add=[&](FCompared& Metrics)
		{
			if (D>Metrics.KeyPosition.Metres) Metrics.KeyPosition={D,Angle,B,At};
			if (Angle>Metrics.KeyAngle.Radians) Metrics.KeyAngle={D,Angle,B,At};
			++Metrics.Count;
		};
		Add(KeyTotals[Derived[B]?1:0]);
		if (Used[B]) Add(KeyTotals[2]);
	}
	// Score actual surface displacement, not a lever bound inferred from
	// helper angle. A small blend on a long lever still moves a real vertex.
	auto Compare=[&](FSurfaceEffect& Peak,const Dynamics::FMaterialSample& Vertex)
	{
		FVector Error=FVector::ZeroVector;
		double Weight=0.;
		for (const auto& W:Vertex.Bones)
		{
			const int B=(&Peak==&Loaded)?W.Node:W.Node-Begin;
			if (B<0 || B>=Bones.Num() || !Observed[B]) {++Peak.Missing;return;}
			if (Derived[B]) Weight+=W.Weight;
			Error+=(Composed[B].TransformPosition(W.Local)-World[Begin+B].TransformPosition(W.Local))*W.Weight;
		}
		if (Weight<=0.) return;
		++Peak.Seen;
		Peak.Weight=FMath::Max(Peak.Weight,Weight);
		if (Error.SizeSquared()>Peak.Metres*Peak.Metres) { Peak.Metres=Error.Size();Peak.At=At; }
	};
	for (const auto& V:AuxiliaryVertices) Compare(Surface,V);
	for (int K=FirstLoad;K<Pairs.Num();++K)
	for (const auto& V:Pairs[K].Local) Compare(Loaded,V);
}

void FPlayedPhysics::Remember(const Dynamics::FScene& Scene,const Dynamics::FAttachments& Joints,
	const Dynamics::FContactGeometry& Geometry,const Dynamics::FLoadPatch& Load,
	FRational Time,const Dynamics::FLoadTransition* Event)
{
	const auto& A=Geometry.Proxies[Load.A];
	const auto& B=Geometry.Proxies[Load.B];
	if (A.Site!=Joints.Owner && B.Site!=Joints.Owner) return;
	auto& Pair=Pairs.AddDefaulted_GetRef();
	Pair.Normal=Load.N;
	Pair.Time=Time;
	if (Event)
	{
		Pair.Edge=true;
		Pair.Release=Event->Released;
		Events.Add(Time);
	}
	for (int Side=0;Side<2;++Side)
	{
		const auto& Body=Side?B:A;
		const auto& Point=Side?Load.LocalB:Load.LocalA;
		auto& Patch=Pair.Local[Side];
		if (Body.Skin>=0) Patch=Load.Skin[Side];
		else Patch.Bones.Add({Body.Node,Point,1.});
		Pair.Other[Side]=Event ? Event->Start[Side] : Patch.Position(Scene.Step.World);
		if (Body.Site!=Joints.Owner || Patch.Bones.ContainsByPredicate([&](const auto& P){return P.Node<Begin || P.Node>=End;}))
		{
			Patch.Bones.Reset();
			if (Body.Skin<0 && Scene.Sites[Body.Site].Base==Body.Node)
			{
				Pair.OtherSite[Side]=Body.Site;
				Pair.OtherLocal[Side]=Point;
			}
		}
		else for (auto& Term:Patch.Bones) Term.Node-=Begin;
	}
	Pair.Separation=(Pair.Other[1]-Pair.Other[0])|Pair.Normal;
}

void FPlayedPhysics::Finish()
{
	auto Unique=[](TArray<FRational>& Times)
	{
		Times.Sort();
		int Num=0;
		for (const auto T:Times) if (!Num || T!=Times[Num-1]) Times[Num++]=T;
		Times.SetNum(Num);
	};
	Unique(Events);
	Checks=Keys;
	Checks.Append(Events);
	Unique(Checks);
	// Cover both sides of a switch even when multiple impacts lie in one output interval.
	for (int I=Checks.Num()-1;I>0;--I) Checks.Add(Played::Midpoint(Checks[I-1],Checks[I]));
	for (int I=1;I<Keys.Num();++I) Checks.Add(Played::Midpoint(Keys[I-1],Keys[I]));
	Unique(Checks);
	Pairs.Sort([](const auto& A,const auto& B){return A.Time<B.Time;});
}

// Measurement primitives are shared with articulated relation playback.

bool FPlayedPhysics::Review(const Preview::FNativeClip& Clip,const FSampleGrid::FPlayedLocals& Playback,
	bool Reopened,bool StepInterpolation,AssetEdit::FIssue& Issue,
	TFunctionRef<bool(TConstArrayView<FRational>)> DecodeMore) const
{
	const auto Start=FPlatformTime::Seconds();
	if (Keys.Num()!=Frames.Num() || Keys.IsEmpty())
	{
		Issue={TEXT("animation_playback_clock"),TEXT("The physical placements do not match the selected playback times.")};
		return false;
	}
	FRuleCandidate Raw(Program),PlayedPose(Program);
	NativeSpan::FBranches RawBranch(Program,Keys.Num()),DecodedBranch(Program,Keys.Num());
	NativeSpan::FEnvelope Envelope;
	TArray<FTransform> Native,Reference,World,RawWorld;
	Reference.SetNum(Clip.Tracks.Num());
	World.SetNum(Bones.Num());
	RawWorld.SetNum(Bones.Num());
	Played::FPeaks Sampled[2],Decoded[2];
	Played::FTurns RawTurns,DecodedTurns;
	double MaxRotation=0.,MaxTranslation=0.,MaxScale=0.,MaxSeparation=0.,MinSeparation=0.,MaxChange=0.;
	double MaxSampleGap=0.,MaxSlip=0.;
	int32 Between=0,PairIndex=0,EventPairs=0,Released=0;
	const int32 Written=Algo::CountIf(Clip.Tracks,[](const auto& T){return T.Owned.ContainsByPredicate([](uint16 M){return M!=0;});});
	auto Evaluate=[&](FRational At)->bool
	{
		const auto* Actual=Playback.Find(At);
		if (!Actual || Actual->Num()!=Reference.Num())
		{
			Issue={TEXT("animation_playback_sample"),FString::Printf(TEXT("Native playback did not return the mesh pose at %.10g seconds."),At.AsDouble())};
			return false;
		}
		Native=*Actual;
		const int Right=FMath::Min(Keys.Num()-1,Algo::LowerBound(Keys,At));
		const int Left=Right==0 || Keys[Right]==At ? Right : Right-1;
		const double Alpha=Right==Left ? 0. :
			(At.AsDouble()-Keys[Left].AsDouble())/(Keys[Right].AsDouble()-Keys[Left].AsDouble());
		Between+=Left!=Right;
		auto& RawPeaks=Sampled[Left!=Right];
		auto& DecodedPeaks=Decoded[Left!=Right];
		const auto Base=Played::Blend(Frames[Left].Base,Frames[Right].Base,Alpha);
		const auto Parent=Played::Blend(Frames[Left].Component,Frames[Right].Component,Alpha);
		for (int I=0;I<Reference.Num();++I)
		{
			const auto& T=Clip.Tracks[I];
			if (!T.Owned.IsValidIndex(Right) || !(T.Owned[Right] || T.Owned[Left]) || !T.Rotations.IsValidIndex(Right) || !T.Positions.IsValidIndex(Right) || !T.Scales.IsValidIndex(Right))
			{
				Reference[I]=Native[I];
				continue;
			}
			auto Key=[&](int J)
			{
				return FTransform(FQuat(T.Rotations[J]).GetNormalized(),FVector(T.Positions[J]),FVector(T.Scales[J]));
			};
			auto& Ref=Reference[I];
			Ref=Played::Blend(Key(Left),Key(Right),StepInterpolation?0.:Alpha);
			MaxTranslation=FMath::Max(MaxTranslation,FVector::Dist(Ref.GetLocation(),Native[I].GetLocation()));
			MaxRotation=FMath::Max(MaxRotation,FMath::RadiansToDegrees(Ref.GetRotation().AngularDistance(Native[I].GetRotation().GetNormalized())));
			MaxScale=FMath::Max(MaxScale,(Native[I].GetScale3D()-Ref.GetScale3D()).GetAbsMax());
		}
		auto WorldPose=[&](const TArray<FTransform>& Values,TArray<FTransform>& Result,Played::FPeaks& Peak)
		{
			for (int B=0; B<Bones.Num(); ++B)
			{
				const auto& Bone=Program.Skeleton.Bones[B];
				auto Local=Bones[B]<0 ? Bone.Frame.ReferenceLocal : Values[Bones[B]];
				Local.ScaleTranslation(.01);
				Result[B]=Local*(Bone.Parent<0?Parent:Result[Bone.Parent]);
			}
			for (const auto& L:Locks)
			{
				if (!L.Ready || (!L.Range.Contains(At) && !L.Range.ContainsLeftLimit(At))) continue;
				const auto Target=L.To<0 ? Played::Blend(L.External[Left],L.External[Right],Alpha) : L.OnB*Result[L.To];
				const auto Relative=Played::Between(L.OnA*Result[L.From],Target);
				auto Error=Relative.GetTranslation()-L.Offset.GetTranslation();
				for (int Axis=0;Axis<3;++Axis) if (!(L.Axes&(1<<Axis))) Error[Axis]=0.;
				const double Cm=Error.Size()*100.;
				if (Cm>Peak.LockCm) { Peak.LockCm=Cm; Peak.LockTimeCm=At; }
				if (L.Orientation)
				{
					const double Deg=FMath::RadiansToDegrees(Relative.GetRotation().AngularDistance(L.Offset.GetRotation()));
					if (Deg>Peak.LockDeg) { Peak.LockDeg=Deg; Peak.LockTimeDeg=At; }
				}
				++Peak.Locks;
			}
		};
		WorldPose(Reference,RawWorld,RawPeaks);
		WorldPose(Native,World,DecodedPeaks);
		if (Left==Right || At==Played::Midpoint(Keys[Left],Keys[Right]))
		{
			RawTurns.Observe(RawWorld,Bones,At.AsDouble());
			DecodedTurns.Observe(World,Bones,At.AsDouble());
		}
		while (PairIndex<Pairs.Num() && Pairs[PairIndex].Time==At)
		{
			const auto& Pair=Pairs[PairIndex++];
			auto Point=[&](int I,const TArray<FTransform>& Pose)
			{
				if (!Pair.Local[I].Bones.IsEmpty()) return Pair.Local[I].Position(Pose);
				if (Pair.OtherSite[I]>=0 && Objects)
				{
					for (const auto& Track:Objects->Items)
						if (Track.Site==Pair.OtherSite[I] && !Track.Ticks.IsEmpty())
						{
							const auto Tick=Objects->Rate.AsFrameTime(At.AsDouble());
							auto T=Track.SampleWorld(Tick);
							T.ScaleTranslation(.01);
							return T.TransformPosition(Pair.OtherLocal[I]);
						}
				}
				return Pair.Other[I];
			};
			const FVector D=Point(1,World)-Point(0,World);
			const FVector Original=Point(1,RawWorld)-Point(0,RawWorld);
			const double Distance=D|Pair.Normal;
			MaxSeparation=FMath::Max(MaxSeparation,Distance);
			MinSeparation=FMath::Min(MinSeparation,Distance);
			MaxSampleGap=FMath::Max(MaxSampleGap,FMath::Abs((Original|Pair.Normal)-Pair.Separation));
			MaxChange=FMath::Max(MaxChange,FMath::Abs((D-Original)|Pair.Normal));
			MaxSlip=FMath::Max(MaxSlip,FVector::VectorPlaneProject(D-(Pair.Other[1]-Pair.Other[0]),Pair.Normal).Size());
			EventPairs+=Pair.Edge;
			Released+=Pair.Release;
		}
		for (int B=0; B<Bones.Num(); ++B)
		{
			const auto& Bone=Program.Skeleton.Bones[B];
			const int T=Bones[B];
			// The free base is carried once in the root track. Its transport
			// isn't a slide or rotation of that root relative to its own base.
			if (Bone.Parent<0 && T>=0)
			{
				for (FTransform* Value:{&Native[T],&Reference[T]})
				{
					Value->ScaleTranslation(.01);
					*Value=(*Value*Parent).GetRelativeTransform(Base);
					Value->ScaleTranslation(100.);
				}
			}
		}
		auto Inspect=[&](FRuleCandidate& Candidate,const TArray<FTransform>& Locals,Played::FPeaks& Peaks)
		{
			for (const auto& Signal:Signals)
			{
				const int Id=Program.SignalNames.IndexOfByKey(Signal.Name);
				if (Id>=0) Candidate.SetSignal(Id,Signal.Value(At));
			}
			for (int J=0;J<Groups.Num();++J)
				Candidate.SetGroup(J,Groups[J].Contains(At) || (At==Keys.Last() && Groups[J].ContainsLeftLimit(At)));
			auto& Branch=(&Candidate==&Raw)?RawBranch:DecodedBranch;
			if (!Candidate.ReadPlayback(Bones,Locals,Issue,Branch.Before(Left,Right,Candidate))) return false;
			if (Left==Right) Branch.Observe(Left,Candidate);
			Peaks.Observe(Program,Candidate,At,Left!=Right);
			return true;
		};
		if (!Inspect(Raw,Reference,RawPeaks) || !Inspect(PlayedPose,Native,DecodedPeaks)) return false;
		if (Left!=Right && At==Played::Midpoint(Keys[Left],Keys[Right]))
			Envelope.Check(*this,Clip,Raw,RawWorld,Left,StepInterpolation);
		return true;
	};
	for (auto T:Checks) if (!Evaluate(T)) return false;
	// Probe both sides of each measured extreme on the same decoder. Never
	// replay the solver or count these irregular probes as velocity samples.
	int Refined=0;
	if (!StepInterpolation && Keys.Num()>1)
	{
		for (int Level=1; Level<=3; ++Level)
		{
			TArray<FRational> More;
			auto Around=[&](FRational T)
			{
				const int R=Algo::LowerBound(Keys,T);
				auto Side=[&](int L)
				{
					if (L<0 || L>=Keys.Num()-1) return;
					const double Length=Keys[L+1].AsDouble()-Keys[L].AsDouble();
					if (!(Length>0.)) return;
					const int Div=1<<(Level+1);
					const double X=(T.AsDouble()-Keys[L].AsDouble())/Length*Div;
					for (int I=FMath::CeilToInt(X)-1; I<=FMath::FloorToInt(X)+1;++I)
					{
						if (I<=0 || I>=Div) continue;
						FRational A=Keys[L],B=Keys[L+1];
						for (int Bit=Div>>1;Bit;Bit>>=1)
						{
							const auto Mid=Played::Midpoint(A,B);
							if (I&Bit) A=Mid; else B=Mid;
						}
						if (!Playback.Contains(A)) More.AddUnique(A);
					}
				};
				Side(R-1);
				if (Keys.IsValidIndex(R) && Keys[R]==T) Side(R);
			};
			for (const auto& P:Sampled) P.VisitRisks(Around);
			for (const auto& P:Decoded) P.VisitRisks(Around);
			if (More.IsEmpty()) continue;
			More.Sort();
			if (!DecodeMore(More)) return false;
			for (auto T:More) if (!Evaluate(T)) return false;
			Refined+=More.Num();
		}
	}
	auto RawPeaks=Sampled[0],DecodedPeaks=Decoded[0];
	RawPeaks.Merge(Sampled[1]);
	DecodedPeaks.Merge(Decoded[1]);
	auto Report=MakeShared<FJsonObject>();
	Report->SetObjectField(TEXT("continuous"),Envelope.Describe(*this));
	Report->SetNumberField(TEXT("keys"),Keys.Num());
	Report->SetNumberField(TEXT("sample_hz"),Clip.Rate.AsDecimal());
	Report->SetStringField(TEXT("interpolation"),StepInterpolation?TEXT("step"):TEXT("linear"));
	Report->SetStringField(TEXT("coverage"),TEXT("decoded_binding_vs_sampled_peers"));
	Report->SetNumberField(TEXT("extreme_probes"),Refined);
	const bool BetweenSources=Sampled[1].Exceeds(Sampled[0]);
	const bool Codec=DecodedPeaks.Exceeds(RawPeaks);
	Report->SetBoolField(TEXT("higher_between_source_keys"),BetweenSources);
	Report->SetBoolField(TEXT("higher_after_decode"),Codec);
	if (BetweenSources)
	{
		Report->SetStringField(TEXT("resample"),TEXT("Check the denser uniform grid against the original solve. Changing codec cannot repair an excess already in local interpolation."));
	}
	else if (Codec)
	{
		Report->SetStringField(TEXT("resample"),TEXT("Inspect native codec and playback settings first. Changing the source sample rate alone does not bound decoder error."));
	}
	Report->SetNumberField(TEXT("between"),Between);
	Report->SetNumberField(TEXT("events"),Events.Num());
	Report->SetNumberField(TEXT("physical_tracks"),Written);
	Report->SetNumberField(TEXT("preserved_tracks"),Clip.Tracks.Num()-Written);
	Report->SetNumberField(TEXT("position_cm"),MaxTranslation);
	Report->SetNumberField(TEXT("rotation_deg"),MaxRotation);
	Report->SetNumberField(TEXT("scale"),MaxScale);
	for (int Id=0;Id<3;++Id)
	{
		const auto& [KeyPosition,KeyAngle,ComparedKeys]=KeyTotals[Id];
		if (!ComparedKeys) continue;
		auto O=MakeShared<FJsonObject>();
		O->SetNumberField(TEXT("written_fk_pairs"),ComparedKeys);
		auto Peak=[&](const FKeyError& P,const TCHAR* Key,double Value)
		{
			O->SetNumberField(Key,Value);
			if (P.Bone<0) return;
			O->SetNumberField(FString(Key)+TEXT("_s"),P.At.AsDouble());
			O->SetStringField(FString(Key)+TEXT("_bone"),Program.Skeleton.Bones[P.Bone].Frame.Name.ToString());
		};
		Peak(KeyPosition,TEXT("point_mm"),1000.*KeyPosition.Metres);
		Peak(KeyAngle,TEXT("angle_deg"),FMath::RadiansToDegrees(KeyAngle.Radians));
		Report->SetObjectField(Id==0?TEXT("physical_to_source_keys"):Id==1?TEXT("derived_vs_inertial_parent"):TEXT("mass_or_surface_paths"),O);
	}
	if (!AuxiliaryVertices.IsEmpty() || Loaded.Seen || Loaded.Missing)
	{
		for (const auto* Effect:{&Surface,&Loaded})
		{
			auto H=MakeShared<FJsonObject>();
			H->SetNumberField(TEXT("compared"),Effect->Seen);
			H->SetNumberField(TEXT("not_comparable"),Effect->Missing);
			H->SetNumberField(TEXT("max_weight"),Effect->Weight);
			H->SetNumberField(TEXT("mm"),1000.*Effect->Metres);
			if (Effect->Metres>0.) H->SetNumberField(TEXT("peak_s"),Effect->At.AsDouble());
			Report->SetObjectField(Effect==&Surface?TEXT("derived_vertices"):TEXT("derived_contact_points"),H);
		}
	}
	Report->SetObjectField(TEXT("sampled"),RawPeaks.Describe(Program));
	Report->SetObjectField(TEXT("key_sampled"),Sampled[0].Describe(Program));
	Report->SetObjectField(TEXT("key_decoded"),Decoded[0].Describe(Program));
	Report->SetObjectField(TEXT("between_sampled"),Sampled[1].Describe(Program));
	Report->SetObjectField(TEXT("between_decoded"),Decoded[1].Describe(Program));
	Report->SetStringField(TEXT("motion_basis"),TEXT("World key and midpoint finite differences. Peaks include deliberate reversals and impacts. Speeds are magnitudes in mm/s or deg/s, not proof of jitter."));
	Report->SetObjectField(TEXT("raw_motion"),RawTurns.Describe(Program));
	Report->SetObjectField(TEXT("decoded_motion"),DecodedTurns.Describe(Program));
	Report->SetObjectField(TEXT("decoded"),DecodedPeaks.Describe(Program));
	if (PairIndex>0)
	{
		Report->SetNumberField(TEXT("material_pairs"),PairIndex);
		Report->SetNumberField(TEXT("load_edges"),EventPairs);
		Report->SetNumberField(TEXT("release_edges"),Released);
		Report->SetNumberField(TEXT("sample_gap_mm"),1000.*MaxSampleGap);
		Report->SetNumberField(TEXT("tangent_delta_mm"),1000.*MaxSlip);
		Report->SetNumberField(TEXT("outward_mm"),1000.*MaxSeparation);
		Report->SetNumberField(TEXT("inward_mm"),-1000.*MinSeparation);
		Report->SetNumberField(TEXT("local_codec_gap_mm"),1000.*MaxChange);
	}
	Report->SetNumberField(TEXT("check_ms"),1000.*(FPlatformTime::Seconds()-Start));
	Clip.PhysicalReport->SetObjectField(Reopened?TEXT("reopened"):TEXT("proposal"),Report);
	return true;
}
}
