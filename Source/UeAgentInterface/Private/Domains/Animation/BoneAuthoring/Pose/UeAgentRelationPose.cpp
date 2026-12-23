#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"

namespace UE::UAI::BoneAuthoring::Relations
{
bool FGeometry::Build(const FRequest& Request,const FCompiledSkeletonDefinition& Tree,
	TConstArrayView<FTransform> Ref,const Collision::FMeshLOD& Mesh)
{
	for (int s=0;s<2;++s) if (!Sides[s].Build(Tree,Request.Sides[s].Members,Ref,Mesh)) return false;
	Layout.Build(Request,Sides);
	for (int k=0;k<2;++k)
	{
		const int B=Sides[k].Root;
		int A=Tree.Bones[B].Parent;
		while (A>=0 && FVector::DistSquared(Ref[A].GetLocation(),Ref[B].GetLocation())<UE_KINDA_SMALL_NUMBER) A=Tree.Bones[A].Parent;
		Incoming[k]=A;
	}
	auto P=[&](int B){return Ref[B].GetLocation();};
	auto Parent=[&](int B){return Tree.Bones[B].Parent;};
	TSet<int> FirstPath;
	for (int i=Sides[0].Root;i!=INDEX_NONE;i=Parent(i)) FirstPath.Add(i);
	Common=Sides[1].Root;
	while (Common!=INDEX_NONE && !FirstPath.Contains(Common)) Common=Parent(Common);
	if (Common==INDEX_NONE) return false;
	// Transport the two reference chains into a common meeting frame.
	const FVector O=P(Common);
	const FVector A=P(Sides[0].Root), B=P(Sides[1].Root);
	Normal=(A-B).GetSafeNormal();
	const FVector Mid=(A+B)*.5;
	FVector Trunk=FVector::ZeroVector;
	for (int i=Parent(Common);i!=INDEX_NONE;i=Parent(i))
	{
		Trunk=O-P(i);
		if (Trunk.Size()>FVector::Distance(A,B)*.45) break;
	}
	auto Reject=[](FVector V,FVector N){return V-N*(V|N);};
	const FVector InPlane=Reject(Mid-O,Normal);
	FVector Axis=Reject(Trunk,Normal).GetSafeNormal();
	if (Axis.IsNearlyZero()) Axis=Reject(-InPlane,Normal).GetSafeNormal();
	FVector Reach=Reject(InPlane,Axis).GetSafeNormal();
	if (Reach.IsNearlyZero()) Reach=(Axis^Normal).GetSafeNormal();
	if (Axis.IsNearlyZero() || Normal.IsNearlyZero() || Reach.IsNearlyZero()) return false;
	double Chain=0.;
	for (const auto& Side:Sides)
		for (int i=Side.Root;i!=Common;i=Parent(i)) Chain+=.5*FVector::Distance(P(i),P(Parent(i)));
	const double Span=FMath::Max(.5*(Sides[0].Length+Sides[1].Length),Layout.Scale);
	Thickness=FMath::Max(Layout.Scale,Span*.08);
	if (Request.Pattern==EPattern::Fit)
	{
		for (int k=0;k<2;++k)
		{
			const FBundle& Side=Sides[k];
			// Fit a tangent to the material, not to the line between joint
			// origins. A tapered support needs a different attitude on approach
			// even when the axes in its bind pose are perfectly straight.
			TArray<FVector2D> Near,Far;
			for (const auto& Item:Side.Parts)
			{
				const int OwnerBone=Item.Key;
				if (OwnerBone!=Side.Root && Side.Strands.ContainsByPredicate([OwnerBone](const FStrand& S){
					const int Index=S.Bones.IndexOfByKey(OwnerBone);
					return Index>=0 && (Index>=S.Base || S.Offset);
				})) continue;
				for (int V:Item.Value.Vertices)
				{
					const FVector R=FVector(Mesh.Reference[V])-P(Side.Root);
					const double Along=R|Side.Forward;
					const FVector2D Section((R|Side.Across)*Layout.Sign[k],R|Side.Inward);
					if (Along>=0. && Along<=.45*Side.Length) Near.Add(Section);
					if (Along>=.64*Side.Length && Along<=Side.Length) Far.Add(Section);
				}
			}
			// Choose a common transverse slope by minimizing the two support
			// heights about the center line. The quantile rejects isolated
			// protrusions in this seed only. Sample() still uses the full mesh.
			TArray<double> Heights;
			auto Height=[&](const TArray<FVector2D>& Points,double Tilt,double Fallback)
			{
				if (Points.IsEmpty()) return Fallback;
				Heights.Reset(Points.Num());
				for (const FVector2D& V:Points) Heights.Add(V.Y-Tilt*V.X);
				Heights.Sort();
				return FMath::Max(Thickness,Heights[(Heights.Num()-1)*19/20]);
			};
			double Best=TNumericLimits<double>::Max();
			for (int I=-9;I<=9;++I)
			{
				const double Tilt=I*.05;
				const double H0=Height(Near,Tilt,Thickness);
				const double H1=Height(Far,Tilt,H0);
				const double Score=H0+H1+Thickness*Tilt*Tilt*.18;
				if (Score>=Best) continue;
				Best=Score;
				const double Norm=FMath::Sqrt(1.+Tilt*Tilt);
				RootDepth[k]=H0/Norm;
				RimDepth[k]=H1/Norm;
				CrossSlope[k]=Tilt;
			}
		}
	}
	const double Lean=FMath::Clamp(Span/FMath::Max(Chain*.35,Span),.12,.65);
	Forward=(Axis+Lean*Reach).GetSafeNormal();
	Across=(Forward^Normal).GetSafeNormal();
	// Opposed sections need the upstream pivots behind a common
	// working plane. Reserve room for extension before the arms meet.
	if (Request.Pattern==EPattern::Fit)
		Center=O+Reach*(.40*Chain)+Axis*(.68*Span);
	else Center=O+Reach*(.46*Chain)+Axis*(.605*Span);
	return true;
}

void FGeometry::Goals(const FRequest& Request,int Option,TConstArrayView<FTransform> Ref,TArray<FPointGoal>& Out,
	double Close,double Apart,double Drape) const
{
	auto P=[&](int B){return Ref[B].GetLocation();};
	auto Point=[&](int Bone,FVector Origin,FVector Target,double Weight){
		Out.Add({Bone,Ref[Bone].InverseTransformPosition(Origin),Target,Weight});
	};
	const auto* Selected=Layout.Options.IsValidIndex(Option)?&Layout.Options[Option]:nullptr;
	const bool Weave=Request.Pattern==EPattern::Interleave && Selected;
	const double W=Thickness;
	for (int k=0;k<2;++k)
	{
		const auto& Side=Sides[k];
		const double Sign=k?-1.:1.;
		const FVector Outward=Normal*Sign;
		const double L=FMath::Max(Side.Length,2.*W);
		if (Request.Pattern==EPattern::Fit)
		{
			// Both sections approach the same plane. No branch passes behind it.
			// Use the section extents in the reference mesh, not a nominal link count.
			const FVector T=Across;
			const FVector Bank=(T+Outward*CrossSlope[k]).GetSafeNormal();
			double Mean=0.;
			int Supports=0;
			for (const auto& S:Side.Strands)
				if (!S.Offset && S.HalfDepth>UE_SMALL_NUMBER) {Mean+=S.HalfDepth; ++Supports;}
			// The rim can include a bulky shared web. Let the seated row
			// contribute to the seed, then let the real surface stop approach.
			const double Rim=Supports?FMath::Lerp(RimDepth[k],Mean/Supports,.72):RimDepth[k];
			const FVector Row=Center+Outward*(Apart+Rim);
			const FVector Root=Center-Forward*L+Outward*(Apart+RootDepth[k]);
			const double Slope=FMath::Clamp((Rim-RootDepth[k])/L,-.45,.45);
			const auto ContactAxis=(Forward*Slope-Outward+T*CrossSlope[k]).GetSafeNormal();
			// The construction frame only seeds approach. Give actual facing
			// patches room to roll into support once the surfaces are close.
			const double Guide=FMath::Lerp(1.,.35,Drape);
			Point(Side.Root,P(Side.Root),Root,7.*Guide);
			Point(Side.Root,P(Side.Root)+Side.Forward*L,Row,18.*Guide);
			Point(Side.Root,P(Side.Root)+Side.Across*Layout.Sign[k]*L,Root+Bank*L,9.*Guide);
			// Separate orientation from translation. A translated point
			// alone can be satisfied by tipping the opposing base away.
			Out.Add({Side.Root,Ref[Side.Root].InverseTransformVectorNoScale(Side.Inward*L),ContactAxis*L,22.*Guide,true});
			if (Incoming[k]>=0 && Incoming[k]!=Common)
			{
				const FVector IncomingAxis=P(Side.Root)-P(Incoming[k]);
				// Approach the common plane along a direction that leaves the
				// upstream chain within reach. Forcing an entire incoming
				// link to follow the section can strand its pivot outside
				// that chain, and lever the other end off the surface.
				const FVector Approach=(Root-P(Common)).GetSafeNormal();
				const FVector Heading=(Approach+Forward*1.35-Outward*1.80).GetSafeNormal();
				Out.Add({Incoming[k],Ref[Incoming[k]].InverseTransformVectorNoScale(IncomingAxis),Heading*IncomingAxis.Size(),2.05,true});
			}
			for (const auto& Strand:Side.Strands)
			{
				const double U=Strand.Station*Layout.Sign[k];
				const int Base=Strand.Bones[Strand.Base];
				const double Height=(P(Base)-P(Side.Root))|Side.Forward;
				const double Depth=Strand.HalfDepth>UE_SMALL_NUMBER?Strand.HalfDepth:W;
				const double Edge=Strand.Offset?FMath::Sign(U)*FMath::Max(FMath::Abs(U)+.60*Strand.Reach,Side.Span*.5+W+Depth):1.035*U;
				// Center is the end of the shared section, not its root.
				const FVector Axis=Forward*(Height-L)+T*U;
				const FVector Pivot=Center+Axis+Outward*(Apart+(Strand.Offset?Depth+W:FMath::Max(Rim,Depth)));
				Point(Base,P(Base),Pivot,Strand.Offset?.35:3.5);
				double Distance=0.;
				for (int j=Strand.Base;j<Strand.Bones.Num();++j)
				{
					const bool Last=j+1==Strand.Bones.Num();
					const FVector End=Last?Strand.Tip:P(Strand.Bones[j+1]);
					const double Segment=FVector::Distance(P(Strand.Bones[j]),End);
					Distance+=Segment;
					const double Ratio=Distance/FMath::Max(Strand.Reach,UE_DOUBLE_SMALL_NUMBER);
					// Spread early enough to clear the rim of the receiving surface.
					// Delaying all transverse motion until the end drives the
					// first link through the outermost strand of the section.
					const double SideStep=FMath::Clamp((Edge-U)*(Strand.Offset?
						FMath::Min(1.,1.4*Ratio):FMath::SmoothStep(0.,.7,Ratio)),-.86*Distance,.86*Distance);
					const double Rise=FMath::Sqrt(FMath::Max(0.,Distance*Distance-SideStep*SideStep));
					// An off-row root may already be on the opposing side of
					// the support. Keep its distal section outside the common
					// plane until the main row has approached it.
					const FVector Target=Pivot+Forward*Rise+T*SideStep+(Strand.Offset?Outward*(W*.25):FVector::ZeroVector);
					Point(Strand.Bones[j],End,Target,Strand.Offset?(Last?1.85:3.65):(Last?3.4:2.));
				}
			}
			continue;
		}
		double Shift=0.,Count=0.;
		if (Weave)
		{
			for (const auto& Slot:Selected->Slots) if (Slot.Side==k)
			{
				Shift+=Slot.Lateral-Slot.Center;
				++Count;
			}
		}
		if (Count>0.) Shift/=Count;
		// Offset the receiving support and pitch the approach before turning the ends.
		const double Lift=FMath::Clamp(Shift/W,-1.,1.);
		const FVector Tangent=(Across-.01*Forward).GetSafeNormal();
		const FVector F=(Forward+.01*Across).GetSafeNormal();
		const FVector Row=Center+Outward*(W*(Weave?1.65:1.25)+Apart)+Tangent*Shift-Forward*(Lift*W*.45);
		const FVector Root=Row-F*L-Outward*(W*.68+.72*Apart);
		Point(Side.Root,P(Side.Root),Root,9.);
		if (Incoming[k]>=0 && Incoming[k]!=Common)
		{
			const auto IncomingAxis=P(Side.Root)-P(Incoming[k]);
			const auto Direction=(Forward-Outward*.39).GetSafeNormal();
			Out.Add({Incoming[k],Ref[Incoming[k]].InverseTransformVectorNoScale(IncomingAxis),Direction*IncomingAxis.Size(),.80,true});
		}
		Point(Side.Root,P(Side.Root)+Side.Forward*L,Row,3.0);
		Point(Side.Root,P(Side.Root)+Side.Across*Layout.Sign[k]*(.6*L),Root+Tangent*(.6*L),1.15);
		Point(Side.Root,P(Side.Root)+Side.Inward*(.6*L),Root-Outward*(.6*L),1.25);
		for (int i=0;i<Side.Strands.Num();++i)
		{
			const auto& S=Side.Strands[i];
			const int Bone=S.Bones[S.Base];
			const int Last=S.Bones.Last();
			const double U=S.Station*Layout.Sign[k];
			const auto* Slot=Weave?Selected->Slots.FindByPredicate([&](const FSlot& J){return J.Side==k && J.Strand==i;}):nullptr;
			if (S.Offset)
			{
				// The offset branch covers the outside of a neighboring fan; it is
				// not an extra member of the row of passages.
				const double Edge=(U<0.?-1.:1.)*(Side.Span*.62+W*1.38);
				const double Enter=FMath::Clamp(1.-Apart/(3.6*W),0.,1.);
				const FVector Outside=Row+Tangent*Edge-F*(.56*L);
				// The near-root branch must go around the rim before the longer
				// branches occlude it. Stagger passing heights by the chosen order.
				const FVector Joint=Outside+Outward*(.6-2.5*Enter)*W+F*(.27*L+Lift*W*2.2);
				const FVector End=Outside-Outward*W*(.25+4.2*Enter)+F*(.21*L+Lift*W*2.85);
				Point(Last,S.Tip,End,2.7);
				if (S.Bones.Num()>1) Point(Last,P(Last),Joint,1.4);
				if (S.Bones.Num()>2) Point(S.Bones[1],P(S.Bones[1]),Outside+Outward*W*(1.3-.85*Enter)+F*(.1*L+Lift*W),1.6);
				continue;
			}
			const double Lane=Slot?Slot->Lateral*(1.83-.44*Drape):U;
			const double Reach=S.Reach;
			const double Height=(P(Bone)-P(Side.Root))|Side.Forward;
			const FVector Pivot=Row+Tangent*U+F*(Height-L);
			Point(Bone,P(Bone),Pivot,2.0);
			// Arc-length coordinates along the actual branch. The meridian first
			// rises, passes to the opposite side, then turns back around it.
			double Distance=0.;
			for (int j=S.Base;j<S.Bones.Num();++j)
			{
				const int Current=S.Bones[j];
				const bool Tip=j+1==S.Bones.Num();
				const FVector End=Tip?S.Tip:P(S.Bones[j+1]);
				Distance+=FVector::Distance(P(Current),End);
				const double T=FMath::Clamp(Distance/FMath::Max(Reach,1.e-6),0.,1.);
				const double Fan=FMath::Clamp(T*2.55,0.,1.);
				const double Bend=Weave?Close:0.;
				const double Fall=FMath::Max(0.,T-.70);
				const double Crossover=FMath::Min(T,.40)*.75+FMath::Clamp(T-.4,0.,.30)+Fall*(.9-.80*Drape);
				const double Rise=.89*FMath::Min(T,.40)+.08*FMath::Clamp(T-.4,0.,.30)+(.08-1.29*Drape)*Fall;
				const FVector Aim=Pivot+Tangent*((Lane-U-Shift)*Fan*(1.18-.14*Close)-(Lane*.47*Drape*Fall/.3))
						+F*(Reach*FMath::Lerp(T,Rise,Bend))-Outward*(Reach*Crossover*Bend);
				Point(Current,End,Aim,Tip?2.65:j==S.Base?2.0:1.55);
				if (Weave && Tip && S.Bones.Num()>S.Base+1)
				{
					const FVector Local=Ref[Current].InverseTransformVectorNoScale(End-P(Current));
					const FVector Unfold=(-Outward+F*.46).GetSafeNormal();
					const FVector Return=(-F-Outward*.07-Tangent*(Lane/FMath::Max(W,Side.Span)*.63)).GetSafeNormal();
					const FVector AimDirection=FMath::Lerp(Unfold,Return,Drape).GetSafeNormal();
					Out.Add({Current,Local,AimDirection*Local.Size(),1.8+1.75*Drape,true});
				}
			}
		}
	}
}
}
