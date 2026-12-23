#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationSweep.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Relations
{
namespace
{
using FPatch=FRelationSkin::FPatch;
using FFace=FRelationSkin::FFace;
using FKey=TArray<FTransform>;
struct FEnvelope
{
	double Scale=1.,DScale=0.,DDScale=0.,W=0.,DW=0.,DDP=0.;
	double Expansion(double L,double DL=0.) const
	{
		return DDP+(DW+W*W)*Scale*L+2.*W*(DScale*L+Scale*DL)+DDScale*L+2.*DScale*DL;
	}
};

// On the unit interval shortest-arc normalised linear interpolation has
// maximum angular speed 4 tan(theta/4). Bounding its derivative by the
// speed squared also bounds the constant-rate geodesic. Carry the product
// rule through the component transform (including changing scale). A
// twice differentiable point deviates from its chord by <= sup|p''| h²/8.
void Envelope(TConstArrayView<int> Parent,const FKey& A,const FKey& B,TArray<FEnvelope>& Out)
{
	Out.SetNum(Parent.Num());
	for (int i=0;i<Parent.Num();++i)
	{
		const FEnvelope Anc=Parent[i]<0?FEnvelope{}:Out[Parent[i]];
		const auto& X=A[i]; const auto& Y=B[i];
		const double Dot=FMath::Clamp(FMath::Abs(X.GetRotation()|Y.GetRotation()),0.,1.);
		const double W=4.*FMath::Sqrt((1.-Dot)/(1.+Dot));
		const double Scale=FMath::Max(X.GetScale3D().GetAbsMax(),Y.GetScale3D().GetAbsMax());
		const double DScale=(X.GetScale3D()-Y.GetScale3D()).GetAbsMax();
		auto& P=Out[i];
		P.Scale=Scale*Anc.Scale;
		P.DScale=DScale*Anc.Scale+Scale*Anc.DScale;
		P.DDScale=Scale*Anc.DDScale+2.*DScale*Anc.DScale;
		P.W=Anc.W+W;
		P.DW=Anc.DW+W*(W+Anc.W);
		P.DDP=Anc.Expansion(FMath::Max(X.GetLocation().Size(),Y.GetLocation().Size()),
			FVector::Distance(X.GetLocation(),Y.GetLocation()));
	}
}

struct FTest
{
	int Pair=0,A=0,B=0;
};
struct FSheet
{
	TArray<FVector> Points;
	void Update(TConstArrayView<int> Parent,const FKey& A,const FKey& B,double U,const FRelationSkin& Skin,TConstArrayView<FTest> Sparse={})
	{
		TArray<FTransform,TInlineAllocator<192>> Frames;
		Frames.SetNumUninitialized(A.Num());
		for (int i=0;i<A.Num();++i)
		{
			auto& V=Frames[i];
			if (U==0.) V=A[i];
			else if (U==1.) V=B[i];
			else V.Blend(A[i],B[i],U);
			if (Parent[i]>=0) V=V*Frames[Parent[i]];
		}
		Points.SetNumUninitialized(Skin.Anchors.Num());
		if (Sparse.IsEmpty() || Sparse.Num()*6>Points.Num())
		{
			for (int i=0;i<Points.Num();++i) Points[i]=Skin.Anchors[i].Evaluate(Frames);
			return;
		}
		for (const auto& T:Sparse)
		{
			const auto& Pair=Skin.Pairs[T.Pair];
			const auto I=Skin.Parts[Pair.A].Faces[T.A].Index;
			const auto J=Skin.Parts[Pair.B].Faces[T.B].Index;
			for (int k=0;k<3;++k)
			{
				Points[I[k]]=Skin.Anchors[I[k]].Evaluate(Frames);
				Points[J[k]]=Skin.Anchors[J[k]].Evaluate(Frames);
			}
		}
	}
};

struct FChordBox
{
	FBox Early{ForceInit},Late{ForceInit};
	bool Overlaps(const FChordBox& R) const
	{
		if (!Early.IsValid || !R.Early.IsValid) return false;
		for (int k=0;k<3;++k)
			if ((Early.Min[k]>R.Early.Max[k] && Late.Min[k]>R.Late.Max[k]) ||
				(Early.Max[k]<R.Early.Min[k] && Late.Max[k]<R.Late.Min[k])) return false;
		return true;
	}
	double Size() const {return Early.GetExtent().SquaredLength()+Late.GetExtent().SquaredLength();}
};
struct FVisit
{
	const FRelationSkin& Skin;
	const FPassageSweep& Source;
	TArray<double> Sag;
	TArray<FEnvelope> Bounds;
	TArray<TArray<FChordBox>> BVH;
	TArray<FTest> Pairs;
	TArray<FSheet> Middle;
	int Interval=0;
	double MaxSag=0.;
	int Worst=-1;
	uint32 Visits=0;
	bool Stopped=false;
	FPassageSweep::FWindow* Window=nullptr;

	FVisit(const FRelationSkin& S,const FPassageSweep& Keys):Skin(S),Source(Keys)
	{
		BVH.SetNum(Skin.Parts.Num());
		Middle.SetNum(7);
		Sag.SetNumUninitialized(S.Anchors.Num());
	}
	bool Inspect(const FSheet& L,const FSheet& H)
	{
		double MaxDeviation=0.;
		Envelope(Source.Parents,Source.Keys[Interval],Source.Keys[Interval+1],Bounds);
		for (int j=0;j<Skin.Anchors.Num();++j)
		{
			double Acc=0.;
			for (const auto& V:Skin.Anchors[j].Blend) Acc+=V.Weight*Bounds[V.Index].Expansion(V.Offset.Size());
			Sag[j]=Acc*.125;
			MaxDeviation=FMath::Max(MaxDeviation,Sag[j]);
		}
		// Split BEFORE materialising face pairs if an upstream turn made
		// the whole-interval chord bound wider than local geometry. Both
		// endpoints still evaluate the original interpolant; a subinterval
		// of width w only needs w^2 times the same acceleration envelope.
		const double Patch=FMath::Max(.3*Skin.Scale,1.e-4);
		if (MaxDeviation>MaxSag) {MaxSag=MaxDeviation;Worst=Interval;}
		Visit(L,H,0.,1.,0,MaxDeviation/Patch);
		return !Stopped;
	}
	void Visit(const FSheet& L,const FSheet& H,double X0,double X1,int Depth,double Ratio)
	{
		if (Stopped || Input::FNativePhase::Cancelled()) {Stopped=true;return;}
		if (Ratio>1. && Depth<Middle.Num())
		{
			auto& Mid=Middle[Depth];
			const double U=.5*(X0+X1);
			Mid.Update(Source.Parents,Source.Keys[Interval],Source.Keys[Interval+1],U,Skin);
			++Window->Subdivisions;
			Visit(L,Mid,X0,U,Depth+1,Ratio*.25);
			Visit(Mid,H,U,X1,Depth+1,Ratio*.25);
			return;
		}
		Pairs.Reset();
		const double Factor=FMath::Square(X1-X0);
		for (int j=0;j<Skin.Parts.Num();++j)
		{
			const auto& P=Skin.Parts[j];
			auto& Nodes=BVH[j]; Nodes.SetNum(P.Nodes.Num());
			const int Offset=Nodes.Num()/2;
			for (int f=0;f<Offset;++f)
			{
				auto& Box=Nodes[Offset+f];
				Box.Early.Init();Box.Late.Init();
				if (f>=P.Faces.Num()) continue;
				const auto V=P.Faces[f].Index;
				double Extra=0.;
				for (int k=0;k<3;++k) {Box.Early+=L.Points[V[k]];Box.Late+=H.Points[V[k]];Extra=FMath::Max(Extra,Factor*Sag[V[k]]);}
				Box.Early=Box.Early.ExpandBy(Extra+1.e-5);
				Box.Late=Box.Late.ExpandBy(Extra+1.e-5);
			}
			for (int k=Offset-1;k>0;--k) {
				Nodes[k].Early=Nodes[k*2].Early+Nodes[k*2+1].Early;
				Nodes[k].Late=Nodes[k*2].Late+Nodes[k*2+1].Late;
			}
		}
		for (int t=0;t<Skin.Pairs.Num();++t)
		{
			const auto& Pair=Skin.Pairs[t];
			const auto& P=Skin.Parts[Pair.A]; const auto& Q=Skin.Parts[Pair.B];
			const auto& X=BVH[Pair.A];const auto& Y=BVH[Pair.B];
			const int NA=X.Num()/2,NB=Y.Num()/2;
			auto Traverse=[&](auto&& Self,int I,int J)->void
			{
				if (Stopped) return;
				if (!(++Visits&4095) && Input::FNativePhase::Cancelled()) {Stopped=true;return;}
				const auto& A=X[I];const auto& B=Y[J];
				if (!A.Overlaps(B)) return;
				if (I<NA || J<NB)
				{
					const bool First=J>=NB || (I<NA && A.Size()>B.Size());
					if (First) {Self(Self,I*2,J);Self(Self,I*2+1,J);}
					else {Self(Self,I,J*2);Self(Self,I,J*2+1);}
					return;
				}
				if (Skin.Shared(P.Faces[I-NA].Index,Q.Faces[J-NB].Index)) {++Window->Connected;return;}
				Pairs.Add({t,I-NA,J-NB});
			};
			Traverse(Traverse,1,1);
			if (Stopped) return;
		}
		Window->Candidates+=Pairs.Num();
		Narrow(L,H,X0,X1,Pairs,Depth);
	}

	// One common separating axis at both ends separates the entire pair of
	// linear chords. The acceleration envelope is per skinned vertex. If the
	// hulls overlap that fact alone never produces an intersection report.
	bool Separated(FIntVector I,FIntVector J,const FSheet& L,const FSheet& H,double Width) const
	{
		double U=0.,V=0.;
		for (int k=0;k<3;++k) {U=FMath::Max(U,Sag[I[k]]); V=FMath::Max(V,Sag[J[k]]);}
		const double Margin=(U+V)*Width*Width+1.e-6;
		auto Plane=[&](const FVector& N){
			const double N2=N.SizeSquared();
			if (N2<1.e-20) return false;
			const double E=Margin*FMath::Sqrt(N2);
			auto Span=[&](const FSheet& S)
			{
				const auto& F=S.Points;
				const double A=N|F[I.X],B=N|F[I.Y],C=N|F[I.Z];
				const double D=N|F[J.X],G=N|F[J.Y],K=N|F[J.Z];
				if (FMath::Min3(A,B,C)>FMath::Max3(D,G,K)+E) return 1;
				return FMath::Min3(D,G,K)>FMath::Max3(A,B,C)+E?-1:0;
			};
			const int Dir=Span(L);
			return Dir!=0 && Span(H)==Dir;
		};
		const auto& P=L.Points;
		if (Plane(FVector::XAxisVector) || Plane(FVector::YAxisVector) || Plane(FVector::ZAxisVector)) return true;
		const FVector Normal=(P[I.Y]-P[I.X])^(P[I.Z]-P[I.X]);
		if (Plane(Normal) || Plane((P[J.Y]-P[J.X])^(P[J.Z]-P[J.X]))) return true;
		for (int j=0;j<3;++j)
		{
			const auto A=P[I[(j+1)%3]]-P[I[j]];
			for (int k=0;k<3;++k) if (Plane(A^(P[J[(k+1)%3]]-P[J[k]]))) return true;
			if (Plane(Normal^A) || Plane(Normal^(P[J[(j+1)%3]]-P[J[j]]))) return true;
		}
		return false;
	}
	double Interior(const FSheet& S,FIntVector I,FIntVector J) const
	{
		const auto& X=S.Points;
		const FVector3f P[2][3]={{FVector3f(X[I.X]),FVector3f(X[I.Y]),FVector3f(X[I.Z])},
			{FVector3f(X[J.X]),FVector3f(X[J.Y]),FVector3f(X[J.Z])}};
		return AnimationSurface::FSurface::InteriorCrossing(P,1.e-5);
	}
	void Narrow(const FSheet& L,const FSheet& R,double X,double Y,TConstArrayView<FTest> Tests,int Depth)
	{
		if (Stopped) return;
		TArray<FTest,TInlineAllocator<24>> More;
		auto Mark=[&](const FTest& T,double H,double Dist)
		{
			const auto& Pair=Skin.Pairs[T.Pair];
			const FPassageSweep::FHit Event{Interval,Skin.Parts[Pair.A].Bone,Skin.Parts[Pair.B].Bone,T.Pair,H,Dist};
			if (!Window->First.Length || H<Window->First.Fraction) Window->First=Event;
			if (Dist>Window->Peak.Length) Window->Peak=Event;
		};
		for (const auto& T:Tests)
		{
			if (!(++Visits&2047) && Input::FNativePhase::Cancelled()) {Stopped=true;return;}
			const auto& Pair=Skin.Pairs[T.Pair];
			const auto I=Skin.Parts[Pair.A].Faces[T.A].Index;
			const auto J=Skin.Parts[Pair.B].Faces[T.B].Index;
			if (Separated(I,J,L,R,Y-X)) continue;
			const double Head=Interior(L,I,J),Tail=Interior(R,I,J);
			if (Head>1.e-6) Mark(T,X,Head);
			if (Tail>1.e-6) Mark(T,Y,Tail);
			if (Head>1.e-6 || Tail>1.e-6) continue;
			More.Add(T);
		}
		if (!More.Num()) return;
		if (Depth>=Middle.Num()) {Window->Unresolved+=More.Num();return;}
		++Window->Subdivisions;
		auto& Mid=Middle[Depth];
		const double U=(X+Y)*.5;
		Mid.Update(Source.Parents,Source.Keys[Interval],Source.Keys[Interval+1],U,Skin,More);
		Narrow(L,Mid,X,U,More,Depth+1);
		Narrow(Mid,R,U,Y,More,Depth+1);
	}
};
}

bool FPassageSweep::Prepare(const FPoseProblem& Job,TConstArrayView<FPose> Curve,AssetEdit::FIssue& Issue,int Start,int End)
{
	Parents.Reset();
	for (const auto& B:Job.Tree.Bones) Parents.Add(B.Parent);
	Keys.SetNum(Curve.Num());
	FString Reason;
	for (int i=Start;i<=End;++i)
	{
		auto& X=Keys[i];X.SetNum(Parents.Num());
		for (int j=0;j<Parents.Num();++j)
			if (!BuildLocalPose(Job.Tree.Bones[j].Frame,Curve[i][j],X[j],Reason))
			{
				Issue={TEXT("animation_relation_coordinates"),Reason,Job.Actor.Relations[0].Key};
				return false;
			}
	}
	return true;
}
bool FPassageSweep::Run(const FRelationSkin& Skin,int Start,int End,AssetEdit::FIssue& Issue)
{
	Connected=0;
	First=Last=-1;Unresolved=Checked=Splits=Candidates=0;Length=0.;
	Spans.Reset();Spans.SetNum(FMath::Max(Keys.Num()-1,0));
	if (Start>=End || Skin.Pairs.IsEmpty()) return true;
	FVisit Test(Skin,*this);
	FSheet L,R;
	L.Update(Parents,Keys[Start],Keys[Start+1],0.,Skin);
	const double Now=FPlatformTime::Seconds();
	for (int j=Start;j<End;++j)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		bool Same=j>Start;
		for (int k=0;Same && k<Parents.Num();++k) if (!Keys[j][k].Equals(Keys[j+1][k],0.)) Same=false;
		if (Same && Spans[j-1].Visited && !Spans[j-1].Peak.Length && !Spans[j-1].Unresolved)
		{
			Spans[j].Visited=true;
			continue;
		}
		R.Update(Parents,Keys[j],Keys[j+1],1.,Skin);
		auto& W=Spans[j];
		W.Visited=true;
		Test.Interval=j;Test.Window=&W;
		if (!Test.Inspect(L,R)) return false;
		Connected+=W.Connected;
		Unresolved+=W.Unresolved;
		++Checked;Splits+=W.Subdivisions;Candidates+=W.Candidates;
		if (W.Peak.Length>0.)
		{
			if (First<0) First=j;
			Last=j;
			Length+=W.Peak.Length;
		}
		Swap(L,R);
		if (End-Start>32 && (!(j%64) || j==End-1))
			UE_LOG(LogTemp,Display,TEXT("Relation trace support=%d span=%d broad=%d split=%d pending=%d shared=%d first=%d max_chord_cm=%.4f span_at=%d elapsed_ms=%.1f"),
				Skin.SupportOnly,j,Candidates,Splits,Unresolved,Connected,First,Test.MaxSag,Test.Worst,(FPlatformTime::Seconds()-Now)*1000.);
	}
	return true;
}
}
