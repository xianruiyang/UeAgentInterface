#include "Domains/Animation/BoneAuthoring/Preview/UeAgentRelationResponse.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentRelationBundle.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneRelations.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Use the physical source surface when it is declared by shapes. A link
// origin or a neighbouring skin section is not a witness on that body.
// Keep indices, not pointers into a scene that a rollout can replace.
static int MeasureShapes(const FScene& Scene, FIntentPort Port, TConstArrayView<int32> Indices,
	FSurfaceReading& Best)
{
	int Chosen=INDEX_NONE;
	for (const int I:Indices)
	{
		const auto& Proxy=Port.Geometry->Proxies[I];
		Port.From.Node=Proxy.Node;
		Port.From.Shape=&Scene.Model.Bodies[Proxy.Body].Shapes[Proxy.Id];
		FSurfaceReading Candidate;
		if (Candidate.Measure(Scene,Port,FTransform::Identity) && (Chosen<0 || Candidate.Gap<Best.Gap))
		{
			Best=MoveTemp(Candidate);
			Chosen=I;
		}
	}
	return Chosen;
}

// A single compliant translation models retreat of an already loaded
// surface. Gather moments during the existing contact pass and expand
// each contributing link's joint path only once.
struct FBaseLoad
{
	struct FLoad { FVector Force=FVector::ZeroVector,Moment=FVector::ZeroVector; int Node=INDEX_NONE; };
	TArray<FLoad,TInlineAllocator<16>> Loads;
	TArray<int,TInlineAllocator<128>> Lookup;
	double Area=0.,InvRadius2=0.;

	void Prepare(const FScene& Scene,double Span)
	{
		Lookup.Init(INDEX_NONE,Scene.Model.Links.Num());
		Area=FMath::Square(.1*Span);
		InvRadius2=1./FMath::Square(.5*Span);
	}

	void Add(int Node,FVector Point,FVector Force)
	{
		int& K=Lookup[Node];
		if (K<0) {K=Loads.AddDefaulted();Loads[K].Node=Node;}
		Loads[K].Force+=Force;
		Loads[K].Moment+=Point^Force;
	}

	void Observe(const FScene& Scene,const FTouch& C,int Node,bool Flip,FVector X,FVector N,
		FVector Anchor,FVector Normal)
	{
		const double Radius=1.-(X-Anchor).SizeSquared()*InvRadius2;
		const double Dot=Normal|N;
		if (Radius<=0. || Dot<=0.) return;
		const double W=(C.CoveredArea>0.?C.CoveredArea:C.Area-C.AreaSlope*C.Point.Gap)*Dot*Radius;
		if (W<=0.) return;
		Area+=W*Dot;
		const auto& Skin=C.On[Flip?1:0].Bones;
		if (Skin.IsEmpty()) Add(Node,X,W*N);
		else for (const auto& B:Skin)
			Add(B.Node,Scene.Step.World[B.Node].TransformPosition(B.Local),(W*B.Weight)*N);
	}

	void Project(const FScene& Scene,TArrayView<double> Retreat) const
	{
		for (const auto& Load:Loads)
		{
			auto Apply=[&](int J,const FTwist& Axis,double Gain)
			{
				Retreat[J]+=Gain*((Axis.Linear|Load.Force)+(Axis.Angular|Load.Moment))/Area;
			};
			for (int J:Scene.Model.Links[Load.Node].Path) Apply(J,Scene.Step.Columns[J],1.);
			Scene.Step.DependentColumns(Scene.Model,Load.Node,Apply);
		}
	}
};

// Compiled once per participant. These sites sense only the requested surface.
// They neither enter the contact set nor modify the material or collision radius.
void FRelationResponse::BindContact(const FParticipant& Part,const FScene& Scene,int Begin,
	const FContactGeometry& Geometry,const FDrive& Drive,TConstArrayView<int> Map)
{
	if (Part.Relations.IsEmpty()) return;
	const auto& Tree=Part.Program->Skeleton;
	const auto& Def=*Tree.Physical;
	TArray<FTransform> Local,Ref;
	FString Why;
	int ResponseSlot=0;
	for (const auto& R:Part.Relations)
	{
		const int Side=R.Sides[1].IsExternalObject()?0:1;
		const auto& Source=R.Sides[Side];
		const auto& Object=R.Sides[1-Side];
		if (!Object.IsExternalObject()) continue;
		if (Source.Binding!=Part.Clip->Alias || !Part.Mesh || R.Pattern==Relations::EPattern::Interleave)
		{ ++MissingSurface;continue; }
		if (Ref.IsEmpty())
		{
			for (const auto& B:Tree.Bones) Local.Add(B.Frame.ReferenceLocal);
			if (!Tree.BuildComponentPose(Local,Ref,Why)) { ++MissingSurface;continue; }
		}
		Relations::FBundle Group;
		const int Owner=Scene.Index.FindRef(Object.Binding,INDEX_NONE);
		if (Owner<0 || !Geometry.Proxies.ContainsByPredicate([&](const auto& P){return P.Site==Owner;}) ||
			!Group.Build(Tree,Source.Members,Ref,*Part.Mesh)) { ++MissingSurface;continue; }
		FEnvelope E;
		E.Name=R.Key.Last(); E.Object=Object.Binding;
		E.Range=R.Range;
		E.Hold=R.Hold;
		E.Port.Geometry=&Geometry;
		E.Port.From.Node=Begin+Group.Root;
		E.SurfaceSlots.Add(E.Port.From.Node,INDEX_NONE);
		E.Port.To.Owner=Owner;
		E.Port.To.Node=Scene.Resolve(Object.Binding);
		E.Port.To.Whole=true;
		const FTransform& Basis=Ref[Group.Root];
		E.Scale=.01*FMath::Max(Group.Length,Group.Span);
		if (Group.Ordered && R.Pattern==Relations::EPattern::Wrap)
		{
			E.Inward=Basis.InverseTransformVectorNoScale(Group.Inward);
			E.Across=Basis.InverseTransformVectorNoScale(Group.Across);
		}
		// Prefer an authored material anchor. Otherwise centre a supporting
		// strip of the actual reference section, in the inferred closing plane.
		FVector Center=Basis.GetLocation()+Group.Forward*(.62*Group.Length);
		if (const auto* Area=Group.Parts.Find(Group.Root))
		{
			double Best=DBL_MAX;
			for (int V:Area->Vertices)
			{
				const FVector P(Part.Mesh->Reference[V]);
				const FVector Delta=P-(Basis.GetLocation()+Group.Forward*(.62*Group.Length));
				const double Cost=Delta.SizeSquared()-.55*Group.Length*(Delta|Group.Inward);
				if (Cost<Best) {Best=Cost;Center=P;}
			}
		}
		E.Base=Basis.InverseTransformPosition(Center)*.01;
		for (int t=0;t<Part.Tracks.Num();++t)
		{
			const auto* T=Part.Tracks[t];
			const auto& G=T->Goal;
			if (G.Bone!=Group.Root) continue;
			if (G.Channel==Solve::EGoalChannel::Orientation || G.Spec.Mode==Input::EGoalMode::Direction)
			{
				E.AttitudeTracks.Add(t);
				continue;
			}
			if (G.Channel!=Solve::EGoalChannel::Position) continue;
			if (T->Reference.Binding==Object.Binding) E.SupportTracks.Add(t);
			if (G.ReferenceBone<0 && T->Reference.Binding.IsEmpty() && !G.Anchor.GetTranslation().IsNearlyZero())
				E.Base=G.Anchor.GetTranslation()*.01;
		}
		E.Scale=FMath::Max(E.Base.Size(),E.Scale);
		if (R.Pattern==Relations::EPattern::Wrap)
		{
			TSet<int> Added;
			for (const auto& S:Group.Strands)
			for (int i=0;i<S.Bones.Num();++i)
			{
				const int B=S.Bones[i];
				if (Added.Contains(B) || (Def.ByBone[B].IsEmpty() && !Group.Parts.Contains(B))) continue;
				const FVector Origin=Ref[B].GetLocation();
				const FVector End=S.Bones.IsValidIndex(i+1)?Ref[S.Bones[i+1]].GetLocation():S.Tip;
				FProbe P;
				P.Node=Begin+B;
				P.ResponseSlot=++ResponseSlot;
				P.InRow=Group.Ordered && !S.Offset;
				if (i>0) for (int k:Def.ByBone[S.Bones[i-1]])
					if (!Def.Coordinates[k].IsLinear()) P.Upstream.Add(Map[k]);
				// A local pad on each moving link, not a world-space endpoint.
				P.Local=Ref[B].InverseTransformPosition(FMath::Lerp(Origin,End,.68))*.01;
				P.Radius=S.HalfDepth*.01;
				// Estimate the support function in a transverse strip. A
				// nearest shaft inferred from the first section alone would
				// miss a tapered end or an oblique final link.
				const FVector Ray=End-Origin;
				const double Len2=Ray.SizeSquared();
				if (Len2>1.e-12)
					if (const auto* Patch=Group.Parts.Find(B))
						for (int V:Patch->Vertices)
						{
							const FVector Delta=FVector(Part.Mesh->Reference[V])-Origin;
							const double T=(Delta|Ray)/Len2;
							if (T>=.36 && T<=.96)
								P.Section.Add(Ref[B].InverseTransformVector(Delta-T*Ray)*.01);
						}
				// Passive children still have a surface and a lever on their
				// active ancestors. Their own coordinates receive no drive.
				// Equal importance per material section. A terminal is not
				// a proxy for the gaps under the rest of the branch.
				P.Priority=1.;
				for (const auto& M:Source.Members.Members)
					if (M.Bone==B)
						if (const auto* Coverage=R.Coverage.Find((Side?FString(TEXT("to.")):FString(TEXT("from.")))+M.Id))
							P.Priority*=2.*(*Coverage);
				for (int t=0;t<Part.Tracks.Num();++t)
				{
					const auto& G=Part.Tracks[t]->Goal;
					if (G.Bone==B && G.ReferenceBone==Tree.Bones[B].Parent) P.Overrides.Add(t);
				}
				for (int k:Def.ByBone[B])
				{
					const int J=Map[k];
					if (!Drive.HoldGains(J)) { ++Unpowered;continue; }
					const auto& Coord=Def.Coordinates[k];
					auto& A=P.Axes.AddDefaulted_GetRef();
					A.Id=J;A.Linear=Coord.IsLinear();
					for (const auto& Keep:Part.Retained)
						if (Keep.Bone==Tree.Bones[B].Frame.Name && Keep.Component==ComponentName(Coord.Component))
							A.Fixed.Add(Keep.Window);
				}
				Added.Add(B);
				E.SurfaceSlots.Add(P.Node,i<S.Base?INDEX_NONE:E.Links.Num());
				E.Links.Add(MoveTemp(P));
			}
		}
		if (E.Scale<=UE_DOUBLE_SMALL_NUMBER && E.Links.IsEmpty()) { ++MissingSurface;continue; }
		const int SourceOwner=Scene.Index.FindRef(Source.Binding,INDEX_NONE);
		for (int I=0;I<Geometry.Proxies.Num();++I)
		{
			const auto& Proxy=Geometry.Proxies[I];
			if (Proxy.Site!=SourceOwner || Proxy.Skin>=0 || Proxy.Plane) continue;
			if (Proxy.Node==E.Port.From.Node) E.BaseShapes.Add(I);
			else if (auto* Probe=E.Links.FindByPredicate([&](const FProbe& Link){return Link.Node==Proxy.Node;}))
				Probe->Shapes.Add(I);
		}
		// A rigid base marker cannot observe motion of a flexible supporting
		// surface. Find a material witness on the base strip once, including
		// faces whose dominant joint is not the root. Do not infer a sheet
		// from a set of separate rigid contact shapes.
		if (Group.Ordered && !E.Links.IsEmpty() && Geometry.Proxies.ContainsByPredicate(
			[&](const auto& Proxy){return Proxy.Site==SourceOwner && Proxy.Skin>=0 &&
				E.SurfaceSlots.FindRef(Proxy.Node,0)==INDEX_NONE;}))
		{
			const FVector Aim=Basis.TransformPosition(E.Base*100.);
			const FVector Foot=Aim-Group.Across*(Group.Across|(Aim-Basis.GetLocation()));
			double Best=DBL_MAX;
			FIntVector Chosen=FIntVector::ZeroValue;
			FVector Blend=FVector::ZeroVector;
			for (const auto& Item:Group.Parts)
			{
				if (E.SurfaceSlots.FindRef(Begin+Item.Key,0)!=INDEX_NONE) continue;
				for (int Face:Item.Value.Faces)
				{
					const FIntVector V=Part.Mesh->Faces[Face].Vertices;
					const FVector A(Part.Mesh->Reference[V.X]),B(Part.Mesh->Reference[V.Y]),C(Part.Mesh->Reference[V.Z]);
					if (((B-A)^(C-A)).IsNearlyZero()) continue;
					const FVector H=FMath::ClosestPointOnTriangleToPoint(Foot,A,B,C);
					const double Distance=(Foot-H).SizeSquared();
					if (Distance>=Best) continue;
					Best=Distance;
					Chosen=V;
					Blend=FMath::ComputeBaryCentric2D(H,A,B,C);
				}
			}
			if (Best<=FMath::Square(.25*Group.Length))
			{
				TArray<int> Nodes;
				Nodes.Init(INDEX_NONE,Part.Mesh->Names.Num());
				for (int j=0;j<Tree.Bones.Num();++j)
					if (Nodes.IsValidIndex(Tree.Bones[j].MeshIndex)) Nodes[Tree.Bones[j].MeshIndex]=Begin+j;
				double Mass=0.;
				for (int k=0;k<3;++k)
				{
					if (!(Blend[k]>0.)) continue;
					const int V=Chosen[k];
					const auto& Skin=Part.Mesh->Skin[V];
					for (const auto& W:Skin.Influences)
					{
						if (!Skin.Sum || !W.Weight || !Nodes.IsValidIndex(W.Bone) || Nodes[W.Bone]<0) continue;
						const double Alpha=Blend[k]*double(W.Weight)/Skin.Sum;
						const FVector Offset(Part.Mesh->InverseBind[W.Bone].TransformPosition(Part.Mesh->Reference[V]));
						// A weighted sum under one rigid transform is a single
						// local point. Fold repeated influences before playback.
						const int Node=Nodes[W.Bone];
						if (auto* Prior=E.Support.FindByPredicate([&](const auto& S){return S.Node==Node;}))
						{
							Prior->Local+=Offset*(.01*Alpha);
							Prior->Weight+=Alpha;
						}
						else E.Support.Add({Node,Offset*(.01*Alpha),Alpha});
						Mass+=Alpha;
					}
				}
				if (!FMath::IsNearlyEqual(Mass,1.,UE_KINDA_SMALL_NUMBER)) E.Support.Reset();
				else for (auto& S:E.Support) S.Local/=S.Weight;
			}
		}
		Envelopes.Add(MoveTemp(E));
	}
}

void FRelationResponse::Guide(const FScene& Scene,Input::FRational At,TConstArrayView<int> Selected,FDrive& Drive) const
{
	auto Ease=[](double x){ x=FMath::Clamp(x,0.,1.);return x*x*(3.-2.*x); };
	const double Time=At.AsDouble();
	auto On=[&](int t){return Selected.Contains(t);};
	for (int i=0;i<Envelopes.Num();++i)
	{
		const auto& E=Envelopes[i];
		if (!E.Range.Contains(At)) continue;
		bool Repeated=false;
		for (int j=0;j<i;++j)
		{
			const auto& Prior=Envelopes[j];
			if (Prior.Port.From.Node!=E.Port.From.Node || Prior.Port.To.Owner!=E.Port.To.Owner ||
				Prior.Base!=E.Base || Prior.Links.Num()!=E.Links.Num() || !Prior.Range.Contains(At)) continue;
			Repeated=true;
			for (int k=0;k<E.Links.Num();++k)
				if (Prior.Links[k].Node!=E.Links[k].Node) {Repeated=false;break;}
			if (Repeated) break;
		}
		if (Repeated) continue;
		const double Span=FMath::Max(UE_DOUBLE_SMALL_NUMBER,E.Scale);
		const double Ramp=E.Hold.Begin.AsDouble()-E.Range.Begin.AsDouble();
		const double Fall=E.Range.End.AsDouble()-E.Hold.End.AsDouble();
		const double Exit=Fall>0.?FMath::Clamp((Time-E.Hold.End.AsDouble())/Fall,0.,1.):0.;
		const double Fade=1.-Ease(Exit);
		const double ExitRate=Fall>0.?6.*Exit*(1.-Exit)/Fall:0.;
		const double Phase=Ramp<=0.?1.:Ease((Time-E.Range.Begin.AsDouble())/Ramp);
		auto Port=E.Port;
		const FVector Center=Scene.Step.World[Port.From.Node].TransformPosition(E.Base);
		FSurfaceReading Root;
		if (!Root.Measure(Scene,Port,FTransform(Center))) continue;
		// Reuse this step's actual witnesses; a point on a taper is
		// not representative of its entire cross-section. In particular
		// a protruding branch is not evidence of support at the base.
		struct FSample {double Gap=DBL_MAX; FVector N=FVector::ZeroVector,At=FVector::ZeroVector; double Compression=0.;};
		TArray<FSample,TInlineAllocator<24>> Surface;
		Surface.SetNum(E.Links.Num());
		double Support=0.;
		const auto& Geo=*Port.Geometry;
		FSensedPoint BaseSample;
		FSurfaceReading BaseGap;
		FBaseLoad BaseLoad;
		if (Fade*Phase>0.) for (const auto& W:E.Support)
			BaseSample.Add(Scene,W.Node,Scene.Step.World[W.Node].TransformPosition(W.Local),W.Weight);
		const bool MeasureBase=!BaseSample.Columns.IsEmpty() && BaseGap.Measure(Scene,Port,FTransform(BaseSample.Position));
		if (MeasureBase) BaseLoad.Prepare(Scene,Span);
		auto Read=[&](const FTouch& C,bool LoadedSet)
		{
			const auto& L=Geo.Proxies[C.A];
			const auto& R=Geo.Proxies[C.B];
			const bool Flip=L.Site==Port.To.Owner;
			if (!Flip && R.Site!=Port.To.Owner) return;
			const auto* Slot=E.SurfaceSlots.Find(Flip?R.Node:L.Node);
			if (!Slot) return;
			const auto& W=C.Point;
			const FVector AtSite=Flip?W.B:W.A, N=Flip?W.N:-W.N;
			if (MeasureBase && LoadedSet && W.Gap<0.)
				BaseLoad.Observe(Scene,C,Flip?R.Node:L.Node,Flip,AtSite,N,BaseSample.Position,BaseGap.Normal);
			if (*Slot<0)
			{
				const double Near=Ease(1.-FMath::Max(0.,W.Gap)/(.06*Span));
				const double Inside=Ease((.58*Span-(AtSite-Center).Size())/(.35*Span));
				Support=FMath::Max(Support,Near*Inside*Ease((Root.Normal|N)/.65));
			}
			else
			{
				auto& Sample=Surface[*Slot];
				if (W.Gap<Sample.Gap)
				{
					Sample.Gap=W.Gap;
					Sample.N=N;
					Sample.At=AtSite;
				}
				// A vanishing contact sliver has a normal, but it cannot
				// support a whole link. Sum the current compressed patch,
				// never the number of triangles or prospective neighbours.
				if (LoadedSet && W.Gap<0.)
				{
					const double Area=C.CoveredArea>0.?C.CoveredArea:C.Area-C.AreaSlope*W.Gap;
					Sample.Compression+=Area*(-W.Gap);
				}
			}
		};
		for (const auto& C:Geo.Patches) Read(C,true);
		for (const auto& C:Geo.Adjacent) Read(C,false);
		const double Reach=Ease(1.-FMath::Max(0.,Root.Gap)/Span);
		const double Load=Fade*Phase*Reach;
		if (Load>0. && !E.SupportTracks.ContainsByPredicate(On))
		{
			TArray<FDrive::FColumn,TInlineAllocator<24>> Terms;
			for (const auto& Term:Root.P.Columns)
				Terms.Add({Term.Axis,FVector(Root.Normal|Term.J,0.,0.)});
			const auto Speed=Root.Normal|(Root.P.Velocity-Root.Q.Velocity);
			// Only the source owns a motor. The other body sees no extra
			// drive; every newton transferred must go through contact.
			Drive.Project(0,Scene.Model,Scene.Step,Terms,.8*Ease(1.-FMath::Max(0.,Root.Gap)/(.18*Span))*Fade,false,
				FVector(-Root.Gap-.14*Span*Phase,0.,0.),FVector(-Speed,0.,0.),nullptr,
				false,false,FVector(Speed,0.,0.),false,Drive.TaskResponse.Find(false));
		}
		// Fit current surface distances in the subspace of the powered
		// branches. Each downstream patch contributes to its ancestors.
		// Tikhonov regularization is in section lengths, so that a short
		// terminal link cannot curl up to compensate a large base error.
		// Keep the incidence of each movable axis on sensed patches.
		// Sharing a patch requires a coupled response: one hinge can
		// yield at the tip while another closes a gap nearer the base.
		struct FLever {int Patch; double Slope,Front;};
		struct FNormal
		{
			double Gradient=0.,Metric=0.,Motion=0.,Lateral=0.,Command=0.,Limit=0.,Carry=1.,Engagement=0.;
			TArray<FLever,TInlineAllocator<4>> Levers;
		};
		TArray<FVector2D,TInlineAllocator<24>> PatchMotion;
		PatchMotion.Init(FVector2D::ZeroVector,E.Links.Num());
		TArray<FNormal,TInlineAllocator<64>> System;
		System.SetNum(Scene.State.V.Num());
		for (const auto& P:E.Links)
			if (!P.Overrides.ContainsByPredicate(On))
				for (const auto& A:P.Axes)
					if (!A.Fixed.ContainsByPredicate([&](const auto& W){return W.Contains(At);}))
						System[A.Id].Limit=1.;
		// An arriving object can load a protruding branch long before the
		// supporting patch reaches it. Preserve a passage to the base during
		// approach. Let the actual support distance, not a clock alone,
		// bring in the closing effort. No inferred plane on disordered sets.
		const auto Inward=Scene.Step.World[Port.From.Node].TransformVectorNoScale(E.Inward);
		const double Facing=Ease(-(Inward|Root.Normal)/.5);
		const double Seat=FMath::Max(Support,Ease(1.-FMath::Max(0.,Root.Gap-.005*Span)/(.06*Span)));
		const double Take=Seat*Phase;
		const double Open=Facing*Reach*(1.-Take)*(1.-Seat);
		const auto Across=Scene.Step.World[Port.From.Node].TransformVectorNoScale(E.Across);
		// The material anchor moves with all of its skin influences. A
		// contact elsewhere is not sufficient to turn its motor request off.
		// Only movable columns inside the base strip get a local correction.
		// The common approach and the opposing body retain their own controls.
		if (MeasureBase && Take*Fade*Facing>0.)
		{
			TArray<double,TInlineAllocator<96>> Retreat;
			Retreat.Init(0.,Scene.State.V.Num());
			BaseLoad.Project(Scene,Retreat);
			TArray<int32,TInlineAllocator<4>> Ports;
			double LocalRate=0.;
			TArray<FDrive::FColumn,TInlineAllocator<12>> Terms;
			double Strength=0.,Damping=0.,Norm2=0.;
			const double Distance=FMath::Max(.06*Span,FMotionResolution::Distance);
			for (const auto& T:BaseSample.Columns)
			{
				if (!System[T.Axis].Limit) continue;
				const auto& Basis=Scene.Model.Axes[T.Axis];
				if (E.SurfaceSlots.FindRef(Basis.Node,0)!=INDEX_NONE) continue;
				// Request only the closing leverage shared by a fixed
				// base and a yielding one. An uncertain (reversing)
				// column otherwise consumes the available correction.
				const double Direct=BaseGap.Normal|T.J;
				const double Effective=Direct-Retreat[T.Axis];
				if (Direct*Effective<=0.) continue;
				const double Slope=FMath::Abs(Effective)<FMath::Abs(Direct)?Effective:Direct;
				const auto& Gain=*Drive.HoldGains(T.Axis);
				const double Scale=Basis.Slide?1.:Distance;
				const double A=FMath::Square(Slope/Scale);
				Strength+=A*Gain.K/(Scale*Scale);
				Damping+=A*Gain.D/(Scale*Scale);
				Norm2+=A;
				LocalRate+=Slope*Scene.State.V[T.Axis];
				Ports.AddUnique(Drive.HoldPort[T.Axis]);
				Terms.Add({T.Axis,FVector(Slope,0.,0.)});
			}
			if (Norm2>0.)
			{
				// Damped least-norm correction for the actual support gap.
				// The rest of the mechanism is a moving reference, not a
				// second actuator. Apply the physical motor caps as usual.
				const double Mix=Take*Fade*Facing/((1.+Norm2)*Norm2);
				const double Gap=FMath::Clamp(BaseGap.Gap,-Distance,Distance);
				// Dampen shape change, not the common incoming velocity:
				// a closing object is not a command to open the support.
				const FTaskResponse::FGains Law{Strength*Mix,Damping*Mix,{}};
				if (Law.K>0. || Law.D>0.) for (int P:Ports)
				{
					// All columns contribute to relative motion. Route work
					// only to the assigned motors of this transmission.
					for (auto& T:Terms) T.Authorized=Drive.HoldPort[T.Axis]==P;
					Drive.Project(P,Scene.Model,Scene.Step,Terms,1.,false,FVector(-Gap,0.,0.),
						FVector(-LocalRate,0.,0.),nullptr,false,false,FVector(LocalRate,0.,0.),false,&Law);
				}
			}
		}
		if (Load*Facing>0. && !E.SupportTracks.ContainsByPredicate(On))
		{
			// The offsets of a rolling object and a tilting support must not
			// reinforce one another. Translate the material patch towards the
			// contact, damp relative motion in its tangent plane, and leave
			// explicitly authored attitude to the active motion. Projecting
			// onto the patch works on a curved surface without an object COM.
			const auto Tangent=[&](const FVector& V){return V-Inward*(Inward|V);};
			TArray<FDrive::FColumn,TInlineAllocator<24>> Columns;
			for (const auto& Term:Root.P.Columns) Columns.Add({Term.Axis,Tangent(Term.J)});
			const FVector Slip=Tangent(Root.P.Velocity-Root.Q.Velocity);
			Drive.Project(0,Scene.Model,Scene.Step,Columns,Load*Facing,false,
				-Span*Tangent(Root.Normal),-Slip,nullptr,false,false,Slip,false,Drive.TaskResponse.Find(false));
		}
		if (Load*Seat*Facing>0. && !E.AttitudeTracks.ContainsByPredicate(On))
		{
			// Align the support with the actual local surface. The normal
			// constrains two directions only; free spin about it and do
			// not drive the object, even when it rolls under the support.
			const int Node=Port.From.Node;
			TArray<FDrive::FColumn,TInlineAllocator<24>> Terms;
			for (int J:Scene.Model.Links[Node].Path)
				Terms.Add({J,Scene.Step.Columns[J].Angular^Inward});
			Scene.Step.DependentColumns(Scene.Model,Node,[&](int J,const FTwist& Axis,double Gain)
			{
				Terms.Add({J,(Axis.Angular^Inward)*Gain});
			});
			const FVector Speed=Scene.Step.Velocity[Node].Angular^Inward;
			Drive.Project(0,Scene.Model,Scene.Step,Terms,Load*Seat*Facing,false,
				-Root.Normal-Inward,-Speed,nullptr,false,false,Speed,false,Drive.TaskResponse.Find(true));
		}
		for (const auto& P:E.Links)
		{
			Port.From.Node=P.Node;
			const auto Site=Scene.Step.World[P.Node].TransformPosition(P.Local);
			FSurfaceReading Sense;
			const int ShapeId=MeasureShapes(Scene,Port,P.Shapes,Sense);
			if (ShapeId<0 && !Sense.Measure(Scene,Port,FTransform(Site))) continue;
			const FVector Normal=Scene.Step.World[P.Node].InverseTransformVectorNoScale(Sense.Normal);
			auto SupportRadius=[&](const FVector& Direction)
			{
				double Projection=0.;
				for (const auto& V:P.Section) Projection=FMath::Max(Projection,-(V|Direction));
				return Projection>UE_DOUBLE_SMALL_NUMBER?Projection:P.Radius;
			};
			double Radius=SupportRadius(Normal);
			if (ShapeId>=0)
			{
				const auto& Proxy=Geo.Proxies[ShapeId];
				const auto& Body=Scene.Model.Bodies[Proxy.Body].Shapes[Proxy.Id];
				if (Body.Kind==EShape::Box) Radius=Body.Half.GetMin();
				else if (Body.Kind==EShape::Capsule || Body.Kind==EShape::Sphere) Radius=Body.Radius;
				else Radius=FMath::Min(Radius,Proxy.Radius);
			}
			const auto& Patch=Surface[&P-E.Links.GetData()];
			// Shape witnesses already measure surface-to-surface distance.
			const double Fit=ShapeId>=0?Sense.Gap:Sense.Gap-Radius;
			const double Firm=Ease(1.-FMath::Max(0.,Patch.Gap)/FMath::Max(.4*Radius,FMotionResolution::Distance));
			const double Gap=Firm>0.?FMath::Lerp(Fit,Patch.Gap,Firm):Fit;
			// Anticipate first support with the actual opposing surface. A
			// tangent plane extended across the entire section can drive
			// unobstructed branches into one another before the object arrives.
			// A distributed mechanism can surround an object without the
			// common ancestor touching it. A local surface within one section
			// radius may approach on its own. Do not attract remote links or
			// count near geometry as support, friction or an acquired contact.
			const double Nearby=ShapeId<0 ? 0. :
				Ease(1.-FMath::Max(0.,Gap)/FMath::Max(Radius,FMotionResolution::Distance));
			const double Engage=FMath::Max(Take,Phase*Nearby);
			// An exact pair supplies a scalar task in physical units. Applying
			// independent relative joint servos loses the reaction motion of
			// the common carrier, especially along coaxial axes. Measure the
			// whole path here and request only work on the source side.
			const auto* Law=Drive.TaskResponse.Find(false);
			if (ShapeId>=0 && Law && !Sense.P.Columns.ContainsByPredicate(
				[&](const auto& J){ return Drive.HoldPort[J.Axis]!=0; }))
			{
				// A distant link must not outvote an almost seated one merely
				// because its initial error is larger. Blend by the square of
				// the local approach amplitude before support is established.
				const double Weight=Fade*P.Priority*FMath::Max(Take,Phase*Nearby*Nearby);
				if (Weight>0.)
				{
					const bool CarrierFree=!E.SupportTracks.ContainsByPredicate(On) && !E.AttitudeTracks.ContainsByPredicate(On);
					TArray<FDrive::FColumn,TInlineAllocator<24>> Terms;
					for (const auto& J:Sense.P.Columns)
					{
						const bool Carrier=CarrierFree && Root.P.Columns.ContainsByPredicate([&](const auto& K){return J.Axis==K.Axis;});
						Terms.Add({J.Axis,FVector(Sense.Normal|J.J,0.,0.),FVector::ZeroVector,Carrier || System[J.Axis].Limit>0.});
					}
					const double Speed=Sense.Normal|(Sense.P.Velocity-Sense.Q.Velocity);
					// Turning off the squeeze alone can leave the same pair
					// loaded. Request clearance on the same smooth exit. When
					// already clear, never pull the surfaces back together.
					const double Stroke=.07*Radius;
					const double Offset=Stroke*(2.*(1.-Fade)-Phase*Fade);
					if (Offset>0. && Sense.Gap>=Offset) continue;
					const double Error=FMath::Clamp(Offset-Sense.Gap,-Span,Span);
					const double Opening=Stroke*(2.+Phase)*ExitRate;
					if (Drive.Project(0,Scene.Model,Scene.Step,Terms,Weight,false,FVector(Error,0.,0.),
						FVector(Opening-Speed,0.,0.),nullptr,false,false,FVector(Speed,0.,0.),false,Law))
					{
						auto& Signal=Drive.Signals.Last();
						// A wrap preference shares the implicit posture solve with
						// the returning joints. Protecting every sensed gap as a
						// principal task projects out their reaction damping.
						// The posture layer receives absolute source velocities.
						const double TargetSpeed=Sense.Normal|Sense.Q.Velocity;
						Signal.Secondary=true;
						Signal.Rate.X=TargetSpeed+Opening;
						Signal.Speed.X=-TargetSpeed;
						Signal.Part=P.ResponseSlot;
						Signal.Span=Ramp>0.?Ramp:E.Range.End.AsDouble()-E.Range.Begin.AsDouble();
					}
				}
				continue;
			}
			double Excess=0.;
			FVector Blocking=FVector::ZeroVector;
			if (ShapeId<0 && Open>0. && Root.Gap>0. && Fit<Root.Gap)
			{
				FSurfaceReading Future;
				if (Future.Measure(Scene,Port,FTransform(Site-Root.Normal*Root.Gap)))
				{
					const double Width=SupportRadius(Scene.Step.World[P.Node].InverseTransformVectorNoScale(Future.Normal));
					Excess=FMath::Clamp(Width-Future.Gap-.052*Span,0.,Span);
					Blocking=-Future.Normal;
				}
			}
			const double Push=FMath::Min(0.,Gap);
			const double GapError=FMath::Clamp(FMath::Lerp(Push,Gap+.07*Radius,Engage),-Span,Span);
			for (const auto& J:Sense.P.Columns)
			{
				auto& S=System[J.Axis];
				if (!S.Limit) continue;
				const double Actual=Patch.N|Scene.Step.Columns[J.Axis].At(Patch.At);
				const double Slope=FMath::Lerp(Sense.Normal|J.J,Actual,Firm);
				const double Front=Blocking|J.J;
				const double Approach=Open*Ease(Excess/(.055*Span));
				const double NormalWeight=FMath::Lerp(Engage,1.,Ease(-Gap/(.01*Span)));
				if (P.Priority>0.) S.Engagement=FMath::Max(S.Engagement,Engage);
				S.Levers.Add({int(&P-E.Links.GetData()),Slope*FMath::Sqrt(P.Priority*NormalWeight),
					Front*FMath::Sqrt(P.Priority*Approach)});
				S.Gradient+=P.Priority*(Slope*GapError+Approach*Front*Excess);
				S.Metric+=P.Priority*(NormalWeight*Slope*Slope+Approach*Front*Front);
				S.Motion+=P.Priority*(NormalWeight+Approach)*J.J.SizeSquared();
				// In an ordered set prefer closing within the current column.
				// Penalise unnecessary sideways reach, not independent motion
				// of an offset branch or an authored local override.
				if (P.InRow) S.Lateral+=P.Priority*FMath::Square(Across|J.J);
			}
		}
		TArray<int,TInlineAllocator<32>> Free;
		for (const auto& P:E.Links)
		for (const auto& A:P.Axes)
		{
			const int J=A.Id;
			auto& S=System[J];
			if (!S.Limit || (!P.Shapes.IsEmpty() && S.Levers.IsEmpty())) continue;
			Free.Add(J);
			// An engaged carrier can still exert pressure. A closing
			// branch must not spend its gap on unconstrained travel of
			// that carrier. Work relative to the supporting patch as it
			// seats, without changing the torque delivered to the scene.
			const int Slot=E.SurfaceSlots.FindRef(P.Node);
			if (Slot==INDEX_NONE) S.Carry=1.-Take*Support;
			else if (Surface[Slot].Compression>0. &&
				S.Levers.ContainsByPredicate([&](const FLever& L){return L.Patch!=Slot;}))
			{
				// The first supported link need not be part of the base.
				// Only a measured surface witness can take over this role.
				// Leave terminal-only columns and free branches unchanged.
				const double R=FMath::Max(P.Radius,FMotionResolution::Distance);
				// A region of order R^2 pressed through 4% of its
				// transverse radius. This only weighs the motion predictor.
				S.Carry=1.-Take*Ease(Surface[Slot].Compression/(.04*R*R*R));
			}
			// A twist or outward axis with negligible authority in the actual
			// closing direction should not wind up trying to erase the gap.
			const double Leverage=S.Metric/FMath::Max(S.Motion,1.e-20);
			const FVector Along=Scene.Step.World[P.Node].TransformVectorNoScale(P.Local).GetSafeNormal();
			const double Roll=Scene.Step.Columns[J].Angular|Along;
			const double D2=.55*S.Lateral+FMath::Square((A.Linear?1.:Span)*(.11+.43*Ease((.32-Leverage)/.32)+.74*Roll*Roll));
			// The high-gain lever goes first. The others stay compliant
			// instead of racing, independently, to the same object.
			const double Neutral=-Scene.State.Q[J];
			// A branch can make normal progress while its last link is
			// tangent to the object. Share smooth curvature about aligned
			// neighbouring axes instead of demanding a straight distal link.
			// Project the preceding rotation onto this motion axis so that
			// mirrored and anti-aligned coordinates keep their physical sign.
			double Bend=0.;
			if (!A.Linear) for (int K:P.Upstream)
				Bend+=Scene.State.Q[K]*(Scene.Step.Columns[J].Angular|Scene.Step.Columns[K].Angular);
			const double Closure=FMath::Max(S.Engagement,Take);
			const double Rest=.34*FMath::Clamp(Bend,-1.,1.)*Closure;
			// When seated, damp changes rather than drawing each loaded
			// link independently back towards its reference pose.
			S.Gradient-=D2*(1.-.85*Closure)*(Neutral+Rest);
			S.Metric+=D2;
			// Close on the timescale of the authored approach. An actuator
			// with large K/D otherwise tries to traverse the entire gap
			// on the first loaded sample. Limit the *request*, not motion,
			// and retain its damping and the full physical reaction.
			double Limit=A.Linear?Span:.72;
			const auto& Gain=*Drive.HoldGains(J);
			if (Gain.K>0. && Gain.D>0. && Ramp>0.)
			{
				const double Travel=A.Linear?Span:UE_DOUBLE_HALF_PI;
				Limit=FMath::Min(Limit,2.*Travel*Gain.D/(Ramp*Gain.K));
			}
			S.Limit=Limit;
		}
		// Symmetric projected coordinate descent on the regularized
		// least-squares request. Update predicted patch travel locally;
		// there is no all-pairs matrix over the skeleton. These are
		// requests only. Reaction, load and limits stay in the integrator.
		for (int Pass=0;Pass<8;++Pass)
		{
			double Change=0.;
			for (int J=0;J<Free.Num();++J)
			{
				auto& S=System[Free[(Pass&1)?Free.Num()-1-J:J]];
				double G=S.Gradient;
				for (const auto& L:S.Levers)
				{
					const auto& T=PatchMotion[L.Patch];
					const double Shared=S.Carry*S.Command;
					G+=L.Slope*(T.X-L.Slope*Shared)+L.Front*(T.Y-L.Front*Shared);
				}
				const double Next=FMath::Clamp(-G/S.Metric,-S.Limit,S.Limit);
				const double Delta=Next-S.Command;
				S.Command=Next;
				Change=FMath::Max(Change,FMath::Abs(Delta)/S.Limit);
				for (const auto& L:S.Levers)
					PatchMotion[L.Patch]+=FVector2D(L.Slope,L.Front)*(S.Carry*Delta);
			}
			if (Change<.002) break;
		}
		for (int J:Free)
		{
			const double Weight=Fade*FMath::Lerp(.18,1.,FMath::Max3(.8*Open,Take,System[J].Engagement));
			const double Error=System[J].Command;
			const double V=Scene.State.V[J];
			const FDrive::FColumn Term{J,FVector::XAxisVector};
			Drive.Project(Drive.HoldPort[J],Scene.Model,Scene.Step,MakeArrayView(&Term,1),Weight,!Scene.Model.Axes[J].Slide,
				FVector(Error,0.,0.),FVector(-V,0.,0.),nullptr,false,false,FVector(V,0.,0.));
		}
	}
}

void FRelationResponse::FinalSurfaces(const FScene& Scene,int Begin,const FParticipant& Part,FJsonObject& Report) const
{
	if (Envelopes.IsEmpty() || !Report.HasField(TEXT("relation_response"))) return;
	TArray<TSharedPtr<FJsonValue>> Observed;
	for (const auto& E:Envelopes)
	{
		if (!E.Port.Geometry || E.Port.To.Node<0) continue;
		const auto& Geo=*E.Port.Geometry;
		// The analytic witness query is valid on a single object node.
		// Do not label one child of an articulated object the whole surface.
		if (Geo.Proxies.ContainsByPredicate([&](const auto& P)
			{return P.Site==E.Port.To.Owner && (P.Node!=E.Port.To.Node || P.Skin>=0 || P.Plane);})) continue;
		auto Distances=MakeShared<FJsonObject>();
		auto Read=[&](int Node,TConstArrayView<int32> Shapes)
		{
			if (!Scene.Step.World.IsValidIndex(Node)) return;
			FTouchPoint Closest;
			const bool HasSkin=Geo.SkinGap(Scene,Node,E.Port.To.Node,Closest)>=0;
			FSurfaceReading Bound;
			const bool HasShape=MeasureShapes(Scene,E.Port,Shapes,Bound)>=0;
			if (!HasShape && !HasSkin) return;
			const double Gap=HasSkin && (!HasShape || Closest.Gap<Bound.Gap) ? Closest.Gap : Bound.Gap;
			Distances->SetNumberField(Part.Program->Skeleton.Bones[Node-Begin].Frame.Name.ToString(),1000.*Gap);
		};
		Read(E.Port.From.Node,E.BaseShapes);
		for (const auto& P:E.Links) Read(P.Node,P.Shapes);
		auto Row=MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("relation"),E.Name);
		Row->SetStringField(TEXT("to"),E.Object);
		Row->SetObjectField(TEXT("surface_gap_mm"),Distances);
		if (!E.Support.IsEmpty())
		{
			FVector Point=FVector::ZeroVector;
			for (const auto& W:E.Support) Point+=Scene.Step.World[W.Node].TransformPosition(W.Local)*W.Weight;
			FSurfaceReading Support;
			if (Support.Measure(Scene,E.Port,FTransform(Point)))
				Row->SetNumberField(TEXT("support_sample_gap_mm"),1000.*Support.Gap);
		}
		Observed.Add(MakeShared<FJsonValueObject>(Row));
	}
	Report.GetObjectField(TEXT("relation_response"))->SetArrayField(TEXT("last_physical_sample"),MoveTemp(Observed));
}
}
