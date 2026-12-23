#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationSkin.h"
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"

namespace UE::UAI::BoneAuthoring::Relations
{
void FBindingPoint::Accumulate(const FBindingPoint& Other,double Weight)
{
	if (FMath::Abs(Weight)<1.e-9) return;
	for (const auto& T:Other.Blend)
	{
		const double W=Weight*T.Weight;
		auto* Old=Blend.FindByPredicate([&](const FTerm& V){return V.Index==T.Index;});
		if (Old && Old->Weight+W>UE_SMALL_NUMBER)
		{
			Old->Offset=(Old->Offset*Old->Weight+T.Offset*W)/(Old->Weight+W);
			Old->Weight+=W;
		}
		else Blend.Add({T.Index,T.Offset,W});
	}
}

bool FRelationSkin::Build(const FPoseProblem& Job,int Index,bool UpstreamOnly)
{
	SupportOnly=UpstreamOnly;
	Relation=Index;
	const auto& G=Job.Geometry[Index];
	const auto& Mesh=*Job.Actor.Mesh;
	const auto& Def=Job.Tree;
	Scale=G.Thickness;
	TArray<int> Joints;
	Joints.Init(INDEX_NONE,Mesh.Names.Num());
	for (int j=0;j<Def.Bones.Num();++j)
		if (Joints.IsValidIndex(Def.Bones[j].MeshIndex)) Joints[Def.Bones[j].MeshIndex]=j;
	// For approach links measure the real skinned faces against the fixed
	// upstream support. Attachment at the shared pivot is a continuous joint,
	// not a pair of independent branches. The publication audit still checks it.
	FBundle Support[2];
	if (SupportOnly)
	{
		auto Parent=[&](int B){return Def.Bones[B].Parent;};
		TArray<int> Side;Side.Init(-1,Def.Bones.Num());
		for (int B=Parent(G.Common);B>=0;B=Parent(B)) Side[B]=0;
		TSet<int> Radial;
		for (const auto& S:G.Sides)
		{
			for (int B=Parent(S.Root);B>=0 && B!=G.Common;B=Parent(B))
				if (Parent(B)!=G.Common) Radial.Add(B);
		}
		for (int B=0;B<Side.Num();++B)
			for (int A=B;A>=0 && A!=G.Common;A=Parent(A))
			{
				if (A==G.Sides[0].Root || A==G.Sides[1].Root) break;
				if (Radial.Contains(A)) {Side[B]=1;break;}
			}
		TMap<int,TSet<int>> Used;
		for (int i=0;i<Mesh.Faces.Num();++i)
		{
			const auto& F=Mesh.Faces[i];
			if (!Joints.IsValidIndex(F.Bone)) continue;
			const int B=Joints[F.Bone];
			if (B<0 || Side[B]<0) continue;
			auto& Part=Support[Side[B]].Parts.FindOrAdd(B);
			Part.Faces.Add(i);
			auto& Seen=Used.FindOrAdd(B);
			for (int j=0;j<3;++j) if (!Seen.Contains(F.Vertices[j])) {Seen.Add(F.Vertices[j]);Part.Vertices.Add(F.Vertices[j]);}
		}
		if (Support[0].Parts.IsEmpty() || Support[1].Parts.IsEmpty()) return true;
	}
	TMap<int,int> Lookup;
	for (int k=0;k<2;++k)
	{
		const auto& S=SupportOnly?Support[k]:G.Sides[k];
		TArray<int> Keys;
		S.Parts.GetKeys(Keys);Keys.Sort();
		for (const int B:Keys)
		{
			const auto& Part=S.Parts[B];
			auto& P=Parts.AddDefaulted_GetRef();P.Side=k;P.Bone=B;
			for (int s=0;s<S.Strands.Num();++s)
			{
				const auto& Branch=S.Strands[s];
				const int Order=Branch.Bones.IndexOfByKey(B);
				if (Order<0) continue;
				P.Order=Order-Branch.Base;
				P.Strand=P.Order<0?-1:s;
				P.Terminal=Order+1==Branch.Bones.Num();
				P.Offset=Branch.Offset;
				break;
			}
			for (int V:Part.Vertices)
			{
				if (!Lookup.Contains(V))
				{
					auto& A=Anchors.AddDefaulted_GetRef();
					Weld.Add(Mesh.Topology.IsValidIndex(V)?Mesh.Topology[V]:INDEX_NONE);
					const auto& Skin=Mesh.Skin[V];
					if (!Skin.Sum) return false;
					for (const auto& W:Skin.Influences)
					{
						if (!W.Weight) continue;
						if (!Joints.IsValidIndex(W.Bone) || Joints[W.Bone]<0) return false;
						const auto Local=Mesh.InverseBind[W.Bone].TransformPosition(Mesh.Reference[V]);
						A.Blend.Add({Joints[W.Bone],FVector(FVector3f(Local)),double(W.Weight)/Skin.Sum});
					}
					Lookup.Add(V,Anchors.Num()-1);
				}
				P.Vertices.Add(Lookup[V]);
			}
			TArray<AnimationSurface::FFace> Faces;
			for (int Fi:Part.Faces) Faces.Add(Mesh.Faces[Fi]);
			for (int j:AnimationSurface::SpatialFaceOrder(Faces,Mesh.Reference))
			{
				const int i=Part.Faces[j];
				const auto V=Mesh.Faces[i].Vertices;
				const double Area=.5*((Mesh.Reference[V.Y]-Mesh.Reference[V.X])^(Mesh.Reference[V.Z]-Mesh.Reference[V.X])).Size();
				P.Faces.Add({FIntVector(Lookup[V.X],Lookup[V.Y],Lookup[V.Z]),Mesh.Outward.IsValidIndex(i)?int(Mesh.Outward[i]):0,i,Area});
			}
			int Size=1;
			while (Size<P.Faces.Num()) Size*=2;
			P.Nodes.SetNum(Size*2);
		}
	}
	Positions.SetNum(Anchors.Num());
	for (int i=0;i<Parts.Num();++i) for (int j=i+1;j<Parts.Num();++j)
	{
		auto& A=Parts[i];auto& B=Parts[j];
		if (A.Bone==B.Bone) continue;
		if (A.Side==B.Side)
		{
			// Continuous attachment is not the gap between two independent branches.
			if (A.Strand==B.Strand || (A.Strand<0 && B.Order<=0) || (B.Strand<0 && A.Order<=0)) continue;
		}
		Pairs.Add({i,j});
	}
	return true;
}

void FRelationSkin::Refit(TConstArrayView<FTransform> Pose)
{
	for (int v=0;v<Anchors.Num();++v) Positions[v]=Anchors[v].Evaluate(Pose);
	for (auto& Part:Parts)
	{
		Part.Box.Init();
		for (int V:Part.Vertices) Part.Box+=Positions[V];
		for (auto& F:Part.Faces)
		{
			const auto I=F.Index;
			const FVector A=Positions[I.X],B=Positions[I.Y],C=Positions[I.Z];
			F.Box.Init();F.Box+=A;F.Box+=B;F.Box+=C;
			F.Normal=((B-A)^(C-A)).GetSafeNormal()*F.Winding;
		}
		const int Root=Part.Nodes.Num()/2;
		for (int i=0;i<Root;++i)
			Part.Nodes[Root+i]=Part.Faces.IsValidIndex(i)?Part.Faces[i].Box:FBox(ForceInit);
		for (int i=Root-1;i>=1;--i)
			Part.Nodes[i]=Part.Nodes[i*2]+Part.Nodes[i*2+1];
	}
}
namespace
{
struct FWitness
{
	int FaceA=-1,FaceB=-1;
	FVector OnA=FVector::ZeroVector,OnB=FVector::ZeroVector,Normal=FVector::ZeroVector;
	double Dist=DBL_MAX;
};
struct FPush
{
	int V=-1,W=-1;
	double Gap=-DBL_MAX;
	FVector Axis=FVector::ZeroVector;
};

// Maximise the signed clearance of two local support sets. A negative gap
// keeps a direction during a deep crossing where closest-point distance is zero.
FPush Support(TConstArrayView<FVector> Points,const FRelationSkin::FPatch& A,const FRelationSkin::FPatch& B,
	FVector Hint,FVector Center,double Radius)
{
	TArray<int,TInlineAllocator<128>> VA,VB;
	for (const int v:A.Vertices) if (FVector::DistSquared(Center,Points[v])<FMath::Square(Radius)) VA.Add(v);
	for (const int v:B.Vertices) if (FVector::DistSquared(Center,Points[v])<FMath::Square(Radius)) VB.Add(v);
	if (VA.IsEmpty()) VA.Append(A.Vertices);
	if (VB.IsEmpty()) VB.Append(B.Vertices);
	FPush Best;
	auto Evaluate=[&](FVector Axis)
	{
		if (!Axis.Normalize()) return;
		double Min=DBL_MAX,Max=-DBL_MAX;
		int I=-1,J=-1;
		for (int v:VA) {const double T=Axis|(Points[v]-Center);if (T<Min) {Min=T;I=v;}}
		for (int v:VB) {const double T=Axis|(Points[v]-Center);if (T>Max) {Max=T;J=v;}}
		if (Min-Max>Best.Gap) Best={I,J,Min-Max,Axis};
	};
	const FVector Diff=A.Box.GetCenter()-B.Box.GetCenter();
	Evaluate(Diff); Evaluate(Hint);
	for (const auto& F:A.Faces) if ((F.Normal|Diff)<0.) Evaluate(-F.Normal);
	for (const auto& F:B.Faces) if ((F.Normal|Diff)>0.) Evaluate(F.Normal);
	if (Best.V<0) return Best;
	// Refine oblique edge-to-edge directions as well as face normals.
	for (double Step=.3;Step>.001;Step*=.5)
	{
		FVector X,Y;const auto N=Best.Axis;
		N.FindBestAxisVectors(X,Y);
		for (int k=0;k<8;++k)
		{
			const double Angle=k*UE_PI*.25;
			Evaluate(N+Step*(X*FMath::Cos(Angle)+Y*FMath::Sin(Angle)));
		}
	}
	return Best;
}
}

// For opposed regions the approach side is known before contact. Start from
// actual material supports on that side of a common tangent plane. Nearest
// pairs alone can pull a rim through a gap and keep the centres separated.
double FRelationSkin::FaceSupports(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Open) const
{
	const auto& G=Job.Geometry[Relation];
	double Miss=0.;
	// Build the exposed envelope of the shared support, independently
	// of how its weights happen to split it into owners. The back of
	// a buried section must not be pulled through the front surface.
	for (int k=0;k<2;++k)
	{
		const auto& Side=G.Sides[k];
		const FVector N=k ? -G.Normal:G.Normal;
		const double Plane=N|G.Center;
		const double Depth=FMath::Max(Scale,Side.Length);
		const double Width=FMath::Max(Scale,Side.Span);
		const double Gap=Scale*(2.*Open+.021);
		constexpr int Cells=9;
		struct FSite {double Gap=DBL_MAX; int Index=-1;};
		FSite Supports[Cells];
		auto Target=[&](const FSite& Site,double Weight)
		{
			if (Site.Index<0) return;
			if (Weight>0.)
			{
				Rows.Add({Anchors[Site.Index],{},N,Plane+Gap,Weight,true});
				Miss+=Weight*FMath::Max(0.,Site.Gap-.10*Scale);
			}
			if (Site.Gap<Gap+Scale*.5)
				Rows.Add({Anchors[Site.Index],{},N,Plane+Gap-.01*Scale,FMath::Lerp(155.,54.,Open),false});
		};
		for (const auto& P:Parts)
		{
			if (P.Side!=k) continue;
			double Low=DBL_MAX,High=-DBL_MAX;
			if (P.Strand>=0)
				for (int V:P.Vertices)
				{
					const double U=(Positions[V]-G.Center)|G.Forward;
					Low=FMath::Min(Low,U); High=FMath::Max(High,U);
				}
			FSite Ends[2];
			for (int V:P.Vertices)
			{
				const FVector D=Positions[V]-G.Center;
				const double U=D|G.Forward;
				const int I=FMath::Clamp(FMath::FloorToInt((U/Depth+1.)*3.),0,2);
				const int J=FMath::Clamp(FMath::FloorToInt(((D|G.Across)/Width+.5)*3.),0,2);
				auto& Site=P.Strand<0 ? Supports[3*I+J] : Ends[!P.Offset && U>.5*(Low+High) ? 1:0];
				const double Height=D|N;
				if (Height<Site.Gap) {Site.Gap=Height;Site.Index=V;}
			}
			for (auto& Site:Ends) Target(Site,P.Offset?.6:10.);
		}
		for (auto& Site:Supports) Target(Site,26.);
	}
	// Maintain lateral order within each ordered set as well. A nearest
	// feature in a common web can have no useful separating derivative.
	// Use the two sections, at matched fractions of length, to give the
	// optimizer a direction before they cross. Final gaps still use skin.
	for (int k=0;k<2;++k)
	{
		const auto& Side=G.Sides[k];
		if (!Side.Ordered) continue;
		const FStrand* Prev=nullptr;
		for (const auto& S:Side.Strands)
		{
			if (S.Offset) continue;
			if (Prev)
			{
				auto Point=[&](const FStrand& Strand,double U)
				{
					const int B=Strand.Bones[Strand.Base];
					const FVector End=Strand.Bones.IsValidIndex(Strand.Base+1)?
						Job.Ref[Strand.Bones[Strand.Base+1]].GetLocation():Strand.Tip;
					FBindingPoint P;
					P.Blend.Add({B,Job.Ref[B].InverseTransformPosition(End)*U,1.});
					return P;
				};
				const double Spread=FMath::Max(S.HalfWidth+Prev->HalfWidth,S.Station-Prev->Station);
				for (const double U:{.38,.9})
				{
					auto& R=Rows.AddDefaulted_GetRef();
					R.A=Point(S,U); R.B=Point(*Prev,U);
					R.Axis=G.Across*G.Layout.Sign[k];
					R.Weight=28.;
					R.Distance=Spread;
				}
			}
			Prev=&S;
		}
	}
	// Fit two ordered surfaces at matching lateral stations. Plane
	// supports supply normal motion only: without the two tangent rows
	// a terminal can slide into a gap on the other side. Mutual nearest
	// stations also work with unequal branch counts and unequal lengths.
	if (G.Sides[0].Ordered && G.Sides[1].Ordered)
	{
		auto Station=[&](int Side,const FStrand& S)
		{
			return G.Layout.Sign[Side]*S.Station/FMath::Max(G.Sides[Side].Span,Scale);
		};
		auto Closest=[&](int Side,double U)
		{
			const FStrand* Pick=nullptr;
			double Best=DBL_MAX;
			for (const auto& S:G.Sides[Side].Strands)
			{
				if (S.Offset) continue;
				const double D=FMath::Abs(Station(Side,S)-U);
				if (D<Best) {Pick=&S;Best=D;}
			}
			return Pick;
		};
		auto Site=[&](const FStrand& S,double U)
		{
			double Left=U*S.Reach;
			FBindingPoint P;
			for (int j=S.Base;j<S.Bones.Num();++j)
			{
				const auto& B=Job.Ref[S.Bones[j]];
				const bool Last=j+1==S.Bones.Num();
				const auto Ray=B.InverseTransformPosition(Last?S.Tip:Job.Ref[S.Bones[j+1]].GetLocation());
				const double Size=Ray.Size();
				if (Last || Left<=Size)
				{
					P.Blend.Add({S.Bones[j],Ray*FMath::Clamp(Left/FMath::Max(UE_DOUBLE_SMALL_NUMBER,Size),0.,1.),1.});
					break;
				}
				Left-=Size;
			}
			return P;
		};
		for (const auto& A:G.Sides[0].Strands)
		{
			if (A.Offset) continue;
			const auto* B=Closest(1,Station(0,A));
			if (!B || Closest(0,Station(1,*B))!=&A) continue;
			for (double U:{.14,.54,.91})
			{
				auto L=Site(A,U), R=Site(*B,U);
				const double W=(1.-.6*Open)*7.;
				Rows.Add({L,R,G.Across,0.,W,true});
				Rows.Add({L,R,G.Forward,U*(A.Reach-B->Reach),W*.6,true});
			}
		}
	}
	return Miss;
}

void FRelationSkin::Clearance(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Factor)
{
	const auto& G=Job.Geometry[Relation];
	if (!G.Layout.Options.IsValidIndex(Job.Option[Relation])) return;
	const auto& Slots=G.Layout.Options[Job.Option[Relation]].Slots;
	struct FSpan
	{
		int Side,Branch,Index,Order;
		FVector A,B;
		double Radius;
		bool Offset;
	};
	TArray<FSpan> Segments;
	for (int k=0;k<2;++k)
	{
		const auto& S=G.Sides[k];
		for (int i=0;i<S.Strands.Num();++i)
		{
			const auto& Strand=S.Strands[i];
			const int Order=Slots.IndexOfByPredicate([&](auto& X){return X.Side==k && X.Strand==i;});
			const double Width=FMath::Clamp(.5*(Strand.HalfWidth+Strand.HalfDepth),Scale*.65,Scale*1.1);
			for (int t=Strand.Base;t<Strand.Bones.Num();++t)
			{
				const int B=Strand.Bones[t];
				const FVector Start=Job.FK[B].GetLocation();
				const bool Tip=(t+1==Strand.Bones.Num());
				const FVector End=Tip?Job.FK[B].TransformPosition(Job.Ref[B].InverseTransformPosition(Strand.Tip)):
					Job.FK[Strand.Bones[t+1]].GetLocation();
				Segments.Add({k,i,B,Order,Start,FMath::Lerp(Start,End,Tip?.75:1.),Width*(Tip?.79:.94),Strand.Offset});
			}
		}
	}
	for (int i=0;i<Segments.Num();++i) for (int j=0;j<i;++j)
	{
		const auto& A=Segments[i];const auto& B=Segments[j];
		if (A.Side==B.Side) continue;
		const double Width=A.Radius+B.Radius;
		FVector X,Y;FMath::SegmentDistToSegmentSafe(A.A,A.B,B.A,B.B,X,Y);
		const FVector Delta=X-Y;
		if (Delta.SizeSquared()>FMath::Square(Width*1.35)) continue;
		FVector Axis=Delta.GetSafeNormal();
		if (A.Order>=0 && B.Order>=0)
		{
			const auto Lane=FMath::Sign(double(A.Order-B.Order))*G.Across;
			if (FMath::Abs(A.Order-B.Order)==1 && FMath::Abs(Delta|G.Normal)<Width*.65 && (Lane|Axis)<.5)
				Axis=(Lane+Axis*.38).GetSafeNormal();
		}
		if (Axis.IsNearlyZero()) Axis=G.Normal;
		auto& R=Rows.AddDefaulted_GetRef();
		R.A.Blend.Add({A.Index,Job.FK[A.Index].InverseTransformPosition(X),1.});
		R.B.Blend.Add({B.Index,Job.FK[B.Index].InverseTransformPosition(Y),1.});
		R.Distance=Width*Factor;
		R.Axis=Axis;
		R.Weight=7.;
	}
}

double FRelationSkin::Passages(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Strength,bool Report) const
{
	const auto& G=Job.Geometry[Relation];
	if (!G.Layout.Linear || !G.Layout.Options.IsValidIndex(Job.Option[Relation])) return 0.;
	const auto& Slots=G.Layout.Options[Job.Option[Relation]].Slots;
	FVector Centers[2]={FVector::ZeroVector,FVector::ZeroVector};
	FVector Tangent=FVector::ZeroVector;
	for (int s=0;s<2;++s)
	{
		const auto& Fan=G.Sides[s];
		int Count=0;
		for (const auto& Arm:Fan.Strands)
			if (!Arm.Offset) {Centers[s]+=Job.FK[Arm.Bones[Arm.Base]].GetLocation();++Count;}
		if (!Count) return 0.;
		Centers[s]/=Count;
		const auto Axis=Job.Ref[Fan.Root].InverseTransformVectorNoScale(Fan.Across*G.Layout.Sign[s]);
		Tangent+=Job.FK[Fan.Root].TransformVectorNoScale(Axis);
	}
	if (!Tangent.Normalize()) return 0.;
	const auto Origin=(Centers[0]+Centers[1])*.5;
	const auto Delta=Centers[0]-Centers[1];
	const auto N=(Delta-Tangent*(Tangent|Delta)).GetSafeNormal();
	double Shortfall=0.,LastHalf=0.;
	FBindingPoint Previous;
	FString Details;
	for (const auto& Slot:Slots)
	{
		const auto& B=G.Sides[Slot.Side].Strands[Slot.Strand];
		const double Sign=Slot.Side?-1.:1.;
		FBindingPoint Current;
		for (int j=B.Base;j<B.Bones.Num();++j)
		{
			const int Bone=B.Bones[j];
			const FVector X=Job.FK[Bone].GetLocation();
			const FVector Y=j+1<B.Bones.Num()?Job.FK[B.Bones[j+1]].GetLocation():
				Job.FK[Bone].TransformPosition(Job.Ref[Bone].InverseTransformPosition(B.Tip));
			const double Lo=Sign*(N|(X-Origin)),Hi=Sign*(N|(Y-Origin));
			if (Lo<0. || Hi>=0.) continue;
			const auto Intersection=FMath::Lerp(X,Y,Lo/(Lo-Hi));
			Current.Blend.Add({Bone,Job.FK[Bone].InverseTransformPosition(Intersection),1.});
			break;
		}
		if (Current.Blend.IsEmpty())
		{
			Previous.Blend.Reset();Shortfall+=Scale;
			if (Report) Details+=TEXT(" ?")+B.Id;
			continue;
		}
		if (Report) Details+=FString::Printf(TEXT(" %s=%.3f"),*B.Id,Tangent|(Current.Evaluate(Job.FK)-Origin));
		if (Previous.Blend.Num())
		{
			const double Separation=Tangent|(Current.Evaluate(Job.FK)-Previous.Evaluate(Job.FK));
			const double Need=(LastHalf+Slot.Radius)*.56;
			if (Separation<Need+.2*Scale && Strength>0.)
				Rows.Add({Current,Previous,Tangent,Need,Strength,false});
			Shortfall+=FMath::Max(0.,Need-Separation);
		}
		Previous=MoveTemp(Current);LastHalf=Slot.Radius;
	}
	if (Report) UE_LOG(LogTemp,Display,TEXT("Relation section shortfall=%.3f%s"),Shortfall,*Details);
	return Shortfall;
}

TArray<FRelationSkin::FArea> FRelationSkin::Coverage(double Band,const FPoseProblem* Job,TArray<FPairRow>* Rows,double Force) const
{
	TArray<FArea> Actual;Actual.SetNum(Parts.Num());
	for (int p=0;p<Parts.Num();++p)
	{
		const auto& A=Parts[p];auto& Info=Actual[p];
		const bool Mating=Job && Job->Actor.Relations[Relation].Pattern==EPattern::Fit;
		double Requested=Mating?.07:A.Terminal?.06:A.Strand<0?.018:0.;
		const FString Prefix=A.Side?TEXT("to."):TEXT("from.");
		if (Job) for (const auto& Member:Job->Actor.Relations[Relation].Sides[A.Side].Members.Members)
		{
			if (Member.Bone!=A.Bone) continue;
			const auto* Local=Job->Actor.Relations[Relation].Coverage.Find(Prefix+Member.Id);
			if (!Local) Local=Job->Actor.Relations[Relation].Coverage.Find(Prefix+Member.Region);
			if (Local) {Requested=*Local;break;}
		}
		const bool Drive=Rows && Requested>0. && Force>0.;
		const double Range=Drive?Scale*(Mating?1.4:.65):Band;
		struct FSite
		{
			double Gap,Cosine,Area;
			int Face,Other,Peer;
			FVector P,Q;
		};
		TArray<FSite> Candidates;
		TBitArray<> CoveredFace;
		if (!Rows) CoveredFace.Init(false,A.Faces.Num());
		for (int fi=0;fi<A.Faces.Num();++fi)
		{
			const auto& Face=A.Faces[fi];const auto I=Face.Index;
			const FVector U=Positions[I.X],V=Positions[I.Y],W=Positions[I.Z];
			const double Area=Face.ReferenceArea;
			Info.Total+=Area;
			if (Face.Normal.IsNearlyZero() || Area<=UE_SMALL_NUMBER) {Info.Unoriented+=Area;continue;}
			const FVector C=(U+V+W)/3.;
			double D2=Range*Range;
			FSite Pick={Range,0.,Area,fi,-1,-1,C,C};
			for (int j=0;j<Parts.Num();++j)
			{
				const auto& B=Parts[j];
				if (B.Side==A.Side || B.Box.ComputeSquaredDistanceToPoint(C)>D2) continue;
				const int Count=B.Nodes.Num()/2;
				auto Visit=[&](auto&& Self,int N)->void
				{
					const auto& Box=B.Nodes[N];
					if (!Box.IsValid || Box.ComputeSquaredDistanceToPoint(C)>D2) return;
					if (N<Count) {Self(Self,N*2);Self(Self,N*2+1);return;}
					const auto& F=B.Faces[N-Count];const auto J=F.Index;
					const double Facing=-(Face.Normal|F.Normal);
					if (Facing<=.35) return;
					const FVector X=FMath::ClosestPointOnTriangleToPoint(C,Positions[J.X],Positions[J.Y],Positions[J.Z]);
					const FVector D=X-C;
					if (D.SizeSquared()>D2 || (D|F.Normal)>0. || (D|Face.Normal)<0.) return;
					D2=D.SizeSquared();
					Pick={FMath::Sqrt(D2),Facing,Area,fi,j,N-Count,C,X};
				};
				Visit(Visit,1);
			}
			if (Pick.Other<0) continue;
			if (Pick.Gap<=Band)
			{
				if (!Rows)
				{
					CoveredFace[fi]=true;
					const double Score=Pick.Gap/Pick.Cosine;
					if (Score<Info.Marker.Rank)
					{
						const auto J=Parts[Pick.Other].Faces[Pick.Peer].Index;
						const auto Bary=FMath::ComputeBaryCentric2D(Pick.Q,Positions[J.X],Positions[J.Y],Positions[J.Z]);
						Info.Marker={p,fi,Pick.Other,Pick.Peer,Bary,Score};
					}
				}
				Info.Covered+=Area;
				if (Pick.Gap<=Band*.5) Info.InsideHalf+=Area;
				Info.Farthest=FMath::Max(Info.Farthest,Pick.Gap);
				Info.GapIntegral+=Area*Pick.Gap;
				Info.CoveredBy.FindOrAdd(Pick.Other)+=Area;
				Info.Alignment+=Area*Pick.Cosine;
			}
			if (Drive) Candidates.Add(Pick);
		}
		if (!Rows)
		{
			// Connected uncovered islands on this material region. A UV seam
			// with split vertices is not joined by a coincident-point guess.
			TArray<int> Root;
			TArray<double> Areas;
			TMap<uint64,int> First;
			for (int fi=0;fi<A.Faces.Num();++fi)
			{
				const auto& Face=A.Faces[fi];
				Root.Add(fi);Areas.Add(Face.ReferenceArea);
				if (CoveredFace[fi] || Face.Normal.IsNearlyZero()) continue;
				auto Group=[&](int Index){
					while (Root[Index]!=Index)
					{
						Root[Index]=Root[Root[Index]];Index=Root[Index];
					}
					return Index;
				};
				for (int e=0;e<3;++e)
				{
					const int I=Face.Index[e],J=Face.Index[(e+1)%3];
					const uint64 Key=(uint64(FMath::Min(I,J))<<32)|uint32(FMath::Max(I,J));
					const int* Other=First.Find(Key);
					if (!Other) {First.Add(Key,fi);continue;}
					int Left=Group(fi),Right=Group(*Other);
					if (Left==Right) continue;
					if (Areas[Left]<Areas[Right]) Swap(Left,Right);
					Root[Right]=Left;Areas[Left]+=Areas[Right];
				}
				Info.LargestHole=FMath::Max(Info.LargestHole,Areas[Group(fi)]);
			}
		}
		if (!Drive || Info.Covered>=Requested*Info.Total) continue;
		Candidates.Sort([](const FSite& X,const FSite& Y){return X.Gap/X.Cosine<Y.Gap/Y.Cosine;});
		double Covered=0.;
		TArray<const FSite*,TInlineAllocator<4>> Sites;
		for (const auto& F:Candidates)
		{
			if (Covered>=Requested*Info.Total || Sites.Num()>=4) break;
			Covered+=F.Area;
			if (F.Gap<=Band*.45 || Sites.ContainsByPredicate([&](const auto* Old){return FVector::DistSquared(Old->P,F.P)<FMath::Square(.3*Scale);})) continue;
			Sites.Add(&F);
		}
		for (const auto* F:Sites)
		{
			const auto I=A.Faces[F->Face].Index,J=Parts[F->Other].Faces[F->Peer].Index;
			const auto B=FMath::ComputeBaryCentric2D(F->Q,Positions[J.X],Positions[J.Y],Positions[J.Z]);
			auto& R=Rows->AddDefaulted_GetRef();
			for (int k=0;k<3;++k)
			{
				R.A.Accumulate(Anchors[I[k]],1./3.);
				R.B.Accumulate(Anchors[J[k]],FMath::Clamp(B[k],0.,1.));
			}
			R.Axis=(F->P-F->Q).GetSafeNormal();
			R.Distance=Band*.52;
			// Balance covered sections by area instead of letting the
			// number of narrow branches set the pressure on the base.
			const double Extent=Mating && !A.Offset ?
				FMath::Clamp(FMath::Sqrt(Info.Total)/(3.*Scale),1.,3.) : 1.;
			R.Weight=Force*Extent*F->Cosine/FMath::Sqrt(double(Sites.Num()));
			R.Contact=true;
		}
	}
	return Actual;
}

FRelationSkin::FSummary FRelationSkin::Sample(const FPoseProblem& Job,TArray<FPairRow>& Rows,double Weight,double Attraction,bool Report,bool PlaneGuide)
{
	FSummary Total;
	Refit(Job.FK);
	const double Margin=Scale*.032;
	const bool Weave=Job.Actor.Relations[Relation].Pattern==EPattern::Interleave;
	TArray<FWitness> Best;
	Best.SetNum(Parts.Num()+2);
	auto Bind=[&](const FFace& F,const FVector& P,FBindingPoint& Out)
	{
		const auto V=F.Index;
		const auto B=FMath::ComputeBaryCentric2D(P,Positions[V.X],Positions[V.Y],Positions[V.Z]);
		for (int k=0;k<3;++k) Out.Accumulate(Anchors[V[k]],FMath::Clamp(B[k],0.,1.));
	};
	struct FChoice {FBindingPoint A,B;FVector Axis=FVector::ZeroVector;};
	TArray<FChoice> Contacts;
	Contacts.SetNum(Best.Num());
	for (FPair& Pair:Pairs)
	{
		const auto& A=Parts[Pair.A];const auto& B=Parts[Pair.B];
		Pair.Hits=0;Pair.Minimum=DBL_MAX;Pair.Depth=Pair.Line=0.;
		const bool Different=A.Side!=B.Side;
		const bool BaseA=A.Strand<0, BaseB=B.Strand<0;
		const bool ToB=Different && Weave && A.Terminal && (BaseB || B.Order==0 || A.Offset);
		const bool ToA=Different && Weave && B.Terminal && (BaseA || A.Order==0 || B.Offset);
		const bool Fit=!SupportOnly && Different && ((BaseA && BaseB) || !Weave);
		double Limit=Scale*((Report || Attraction>0.)?3.15:1.4);
		if (ToA) Limit=FMath::Min(Limit,Best[Pair.B].Dist);
		if (ToB) Limit=FMath::Min(Limit,Best[Pair.A].Dist);
		if (Weave && Fit) Limit=FMath::Min(Limit,Best[Parts.Num()].Dist);
		if (!Weave && Fit)
			Limit=FMath::Min(Limit,FMath::Max(Best[Pair.A].Dist,Best[Pair.B].Dist));
		const bool NeedContact=(Report || Attraction>0.) && (ToA || ToB || Fit);
		const double Band=SupportOnly?0.:(NeedContact?FMath::Max(Limit,Margin*4.):Margin*4.);
		if (!A.Box.ExpandBy(Band).Intersect(B.Box)) continue;
		FVector Center=FVector::ZeroVector,Hint=FVector::ZeroVector;
		FWitness Nearest, Opposing;
		const int NA0=A.Nodes.Num()/2, NB0=B.Nodes.Num()/2;
		auto Lower=[](const FBox& X,const FBox& Y)
		{
			const FVector D=(X.Min-Y.Max).ComponentMax(Y.Min-X.Max);
			return D.ComponentMax(FVector::ZeroVector).SquaredLength();
		};
		auto Visit=[&](auto&& Self,int IA,int IB,double Sq)->void
		{
			if (IA>=A.Nodes.Num() || IB>=B.Nodes.Num() || !A.Nodes[IA].IsValid || !B.Nodes[IB].IsValid) return;
			if (Sq>0.)
			{
				if (SupportOnly) return;
				if (Pair.Hits) return;
				const double Cut=NeedContact?FMath::Min(Band,Opposing.Dist):Margin*4.;
				if (Sq>FMath::Square(FMath::Max(FMath::Min(Nearest.Dist,Margin*4.),Cut))) return;
			}
			if (IA<NA0 || IB<NB0)
			{
				const bool Left=(IB>=NB0) || (IA<NA0 && A.Nodes[IA].GetSize().SizeSquared()>B.Nodes[IB].GetSize().SizeSquared());
				const int I=Left?IA*2:IA,J=Left?IB:IB*2;
				const int K=Left?I+1:I,L=Left?J:J+1;
				const double Z=Lower(A.Nodes[I],B.Nodes[J]),W=Lower(A.Nodes[K],B.Nodes[L]);
				if (Z<W) {Self(Self,I,J,Z);Self(Self,K,L,W);}
				else {Self(Self,K,L,W);Self(Self,I,J,Z);}
				return;
			}
			const int i=IA-NA0,j=IB-NB0;
			const auto& U=A.Faces[i];const auto& V=B.Faces[j];
			const auto I=U.Index,J=V.Index;
			if (!Different && (I.X==J.X || I.Y==J.Y || I.Z==J.Z || I.X==J.Y || I.X==J.Z ||
				I.Y==J.X || I.Y==J.Z || I.Z==J.X || I.Z==J.Y)) return;
			const FVector P[3]={Positions[I.X],Positions[I.Y],Positions[I.Z]};
			const FVector T[3]={Positions[J.X],Positions[J.Y],Positions[J.Z]};
			// Clearance optimisation also uses material neighbours at split seams.
			// Count only topologically independent faces as crossings.
			if (Sq==0. && !Shared(I,J))
			{
				const FVector3f Points[2][3]={{FVector3f(P[0]),FVector3f(P[1]),FVector3f(P[2])},
					{FVector3f(T[0]),FVector3f(T[1]),FVector3f(T[2])}};
				const double Length=AnimationSurface::FSurface::InteriorCrossing(Points,1.e-5);
				if (Length>1.e-6)
				{
					++Pair.Hits;Pair.Line+=Length;
					Center+=(U.Box.GetCenter()+V.Box.GetCenter())*(.5*Length);
					Hint+=(V.Normal-U.Normal)*Length;
					return;
				}
			}
			if (SupportOnly || Pair.Hits || U.Normal.IsNearlyZero() || V.Normal.IsNearlyZero()) return;
			const bool Facing=NeedContact && (U.Normal|V.Normal)<-.18;
			if (Sq>=FMath::Square(FMath::Min(Nearest.Dist,Margin*4.)) && !Facing) return;
			if (Sq>FMath::Square(Margin*4.))
			{
				const FVector D=U.Box.GetCenter()-V.Box.GetCenter();
				if ((D|V.Normal)<-U.Box.GetExtent().Size() || (D|U.Normal)>V.Box.GetExtent().Size()) return;
			}
			FVector X,Y;
			if (!AnimationSurface::FSurface::ClosestPair(P,T,X,Y)) return;
			FVector Direction=X-Y;
			const double D=Direction.Size();
			if (D>Band) return;
			if (D<1.e-6) Direction=(V.Normal-U.Normal).GetSafeNormal();else Direction/=D;
			if (D<Nearest.Dist) Nearest={i,j,X,Y,Direction,D};
			if (D<Opposing.Dist && Facing && (Direction|V.Normal)>.22 && (Direction|U.Normal)<-.22)
				Opposing={i,j,X,Y,Direction,D};
		};
		Visit(Visit,1,1,Lower(A.Box,B.Box));
		const auto& NA=Job.Tree.Bones[A.Bone].Frame.Name;const auto& NB=Job.Tree.Bones[B.Bone].Frame.Name;
		if (Pair.Hits)
		{
			Total.Crossings+=Pair.Hits;Total.Length+=Pair.Line;
			if (SupportOnly && Weight<=0.) continue;
			const auto Correction=Support(Positions,A,B,Hint,Center/Pair.Line,Scale*1.85);
			Pair.Minimum=0.;Pair.Depth=FMath::Max(0.,-Correction.Gap);
			Total.Deficit+=Pair.Depth;
			// A plane fit already has a signed separation row for each
			// side in the approach solve. The shortest way out of an
			// existing crossing can point through the opposing surface.
			if (Correction.V>=0 && !(PlaneGuide && Different))
				Rows.Add({Anchors[Correction.V],Anchors[Correction.W],Correction.Axis,Margin,Weight,false});
			if (Report) UE_LOG(LogTemp,Display,TEXT("Relation crossing %s/%s edges=%d line=%.5f push=%.5f"),
				*NA.ToString(),*NB.ToString(),Pair.Hits,Pair.Line,Pair.Depth);
			continue;
		}
		Pair.Minimum=Nearest.Dist;
		if (Nearest.Dist<4.*Margin && !(PlaneGuide && Different))
		{
			auto& R=Rows.AddDefaulted_GetRef();R.Distance=Margin;R.Weight=Weight*.7;
			Bind(A.Faces[Nearest.FaceA],Nearest.OnA,R.A);Bind(B.Faces[Nearest.FaceB],Nearest.OnB,R.B);
			R.Axis=Nearest.Normal;
		}
		if (Opposing.FaceA<0) continue;
		auto Save=[&](int Slot){
			if (Opposing.Dist>=Best[Slot].Dist) return;
			Best[Slot]=Opposing;
			auto& R=Contacts[Slot];R=FChoice{};R.Axis=Opposing.Normal;
			Bind(A.Faces[Opposing.FaceA],Opposing.OnA,R.A);
			Bind(B.Faces[Opposing.FaceB],Opposing.OnB,R.B);
		};
		if (ToB) Save(Pair.A);
		if (ToA) Save(Pair.B);
		if (Fit)
		{
			if (Weave) Save(Parts.Num());
			else {Save(Pair.A); Save(Pair.B);}
		}
	}
	for (int i=0;i<Best.Num();++i)
	{
		const auto& B=Best[i];
		const auto& C=Contacts[i];
		if (B.Dist==DBL_MAX)
		{
			// A missing witness is outside this local search or obstructed. A
			// missing distance must never beat an actual small gap in the merit.
			if (Weave && (Report || Attraction>0.) &&
			    (i==Parts.Num() || (i<Parts.Num() && Parts[i].Terminal && Parts[i].Faces.Num())))
			{
				Total.Largest=FMath::Max(Total.Largest,Scale*3.15);
				Total.Distance+=Scale*3.15;
				if (Report) UE_LOG(LogTemp,Display,TEXT("Relation missing %d no facing surface"),i);
			}
			continue;
		}
		Total.Largest=FMath::Max(Total.Largest,B.Dist);
		Total.Distance+=B.Dist;
		if (Report) UE_LOG(LogTemp,Display,TEXT("Relation gap %s cm=%.5f"),i<Parts.Num()?*Job.Tree.Bones[Parts[i].Bone].Frame.Name.ToString():TEXT("base"),B.Dist);
		if (Attraction>0.) Rows.Add({C.A,C.B,C.Axis,Margin*1.3,Attraction*FMath::Clamp(.82+B.Dist/Scale,.82,1.6),true});
	}
	return Total;
}
}
