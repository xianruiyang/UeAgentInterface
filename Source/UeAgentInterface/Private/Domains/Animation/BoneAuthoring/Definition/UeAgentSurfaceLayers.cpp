#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSurfaceLayers.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Algo/Sort.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace MaterialCut
{
using FPatch=FRegionSurface::FPatch;
using FPolygon=TArray<FVector,TInlineAllocator<10>>;
const FVector Basis[]={FVector(1,0,0),FVector(0,1,0),FVector(0,0,1)};
double Cross(const FVector& A,const FVector& B) { return A.Y*B.Z-A.Z*B.Y; }

void Split(const FPolygon& Source,FPolygon& In,FPolygon& Out,FVector A,FVector B,double Sign)
{
	if (Source.IsEmpty()) return;
	FVector P=Source.Last();
	double H=Sign*Cross(B-A,P-A);
	for (const auto& Q:Source)
	{
		const double G=Sign*Cross(B-A,Q-A);
		if ((G<0. && H>0.) || (G>0. && H<0.))
		{
			const FVector Intersection=P+(H/(H-G))*(Q-P);
			In.Add(Intersection);Out.Add(Intersection);
		}
		if (G>=0.) In.Add(Q);
		if (G<=0.) Out.Add(Q);
		P=Q;H=G;
	}
}
void Clip(FPolygon& Portion,const FMaterialTriangle& Region,TArray<FMaterialTriangle>* Remainder)
{
	const auto& B=Region.Bary;
	const double Direction=Cross(B[1]-B[0],B[2]-B[0]);
	for (int I=0;I<3 && !Portion.IsEmpty();++I)
	{
		FPolygon In,Out;
		Split(Portion,In,Out,B[I],B[(I+1)%3],Direction);
		if (Remainder) for (int K=2;K<Out.Num();++K)
		{
			FMaterialTriangle T={{Out[0],Out[K-1],Out[K]}};
			if (T.Fraction()>1.e-16) Remainder->Add(T);
		}
		Portion=MoveTemp(In);
	}
}

FVector Point(const FRegionSurface& S,const FPatch& P,FVector B)
{
	FVector X=FVector::ZeroVector;
	for (int I=0;I<3;++I) X+=S.Corners[P.Index[I]].ReferenceCM*B[I];
	return X;
}
FBox Bounds(const FRegionSurface& S,const FPatch& P)
{
	FBox Box(ForceInit);
	for (auto B:P.Bary) Box+=Point(S,P,B);
	return Box;
}

// Proof on an affine material triangle. For each bone compare both
// the coefficient multiplying translation and the local first moment
// multiplying the linear transform. A common dominant bone, identical
// reference positions or shared vertex normals alone prove nothing.
bool Same(const FRegionSurface& A,const FPatch& Left,FVector X,
	const FRegionSurface& B,const FPatch& Right,FVector Y)
{
	TArray<FRegionSurface::FInfluence,TInlineAllocator<12>> Difference;
	auto Sum=[&](const FRegionSurface& Chart,const FPatch& Patch,FVector U,double Sign)
	{
		for (int I=0;I<3;++I) for (const auto& Term:Chart.Corners[Patch.Index[I]].Weights)
		{
			const double W=Term.Weight*U[I]*Sign;
			if (W==0.) continue;
			auto* C=Difference.FindByPredicate([&](const auto& Item){return Item.Bone==Term.Bone;});
			if (C) { C->Weight+=W;C->PointM+=Term.PointM*W; }
			else Difference.Add({Term.Bone,Term.PointM*W,W});
		}
	};
	Sum(A,Left,X,1.);Sum(B,Right,Y,-1.);
	if (Difference.IsEmpty()) return false;
	for (const auto& D:Difference)
		if (FMath::Abs(D.Weight)>2.e-13 || D.PointM.GetAbsMax()>2.e-13) return false;
	return true;
}

struct FIndex
{
	struct FItem { FBox Box; int Id; };
	struct FNode {FBox Box{ForceInit}; int First,Count,End;};
	TArray<FItem> Items;
	TArray<FNode> Nodes;
	void Build(int Start,int Count)
	{
		const int I=Nodes.AddDefaulted();
		FBox Box(ForceInit);
		for (int K=Start;K<Start+Count;++K) Box+=Items[K].Box;
		Nodes[I].First=Start;Nodes[I].Box=Box;
		Nodes[I].Count=Count;
		if (Count>8)
		{
			const auto D=Box.GetExtent();
			const int A=D.X>D.Y?(D.X>D.Z?0:2):(D.Y>D.Z?1:2);
			Algo::Sort(MakeArrayView(Items).Slice(Start,Count),[A](const FItem& U,const FItem& V)
			{
				const double X=U.Box.GetCenter()[A],Y=V.Box.GetCenter()[A];
				return X==Y?U.Id<V.Id:X<Y;
			});
			Nodes[I].Count=0;
			const int Half=Count/2;
			Build(Start,Half);Build(Start+Half,Count-Half);
		}
		Nodes[I].End=Nodes.Num();
	}
	void Query(const FBox& Box,TFunctionRef<void(int)> Consider) const
	{
		for (int I=0;I<Nodes.Num();)
		{
			const auto& N=Nodes[I];
			if (!Box.Intersect(N.Box)) {I=N.End;continue;}
			for (int J=N.First;J<N.First+N.Count;++J)
				if (Box.Intersect(Items[J].Box)) Consider(Items[J].Id);
			++I;
		}
	}
};
}

double FMaterialTriangle::Fraction() const
{
	return FMath::Abs(MaterialCut::Cross(Bary[1]-Bary[0],Bary[2]-Bary[0]));
}

void FSurfaceLayers::Merge(const FRegionSurface& Outer,const FRegionSurface& Under,int8 Side)
{
	using namespace MaterialCut;
	if (Outer.Version!=Under.Version || Outer.Pieces.IsEmpty() || Under.Pieces.IsEmpty()) return;
	FIndex Tree;
	Tree.Items.Reserve(Outer.Pieces.Num());
	for (int I=0;I<Outer.Pieces.Num();++I)
		Tree.Items.Add({Bounds(Outer,Outer.Pieces[I]),I});
	Tree.Build(0,Tree.Items.Num());
	for (const auto& Face:Under.Pieces)
	{
		if (Input::FNativePhase::Cancelled()) return;
		const FVector X=Point(Under,Face,Basis[0]), E=Point(Under,Face,Basis[1])-X,F=Point(Under,Face,Basis[2])-X;
		const auto N=E^F;
		const double Area=.5*N.Size();
		if (!(Area>1.e-17)) continue;
		const FMaterialTriangle Lower={{Face.Bary[0],Face.Bary[1],Face.Bary[2]}};
		Tree.Query(Bounds(Under,Face),[&](int J)
		{
			++BroadPairs;
			const auto& Top=Outer.Pieces[J];
			FMaterialTriangle Upper;
			for (int K=0;K<3;++K)
			{
				const FVector P=Point(Outer,Top,Top.Bary[K]);
				const auto B=FMath::ComputeBaryCentric2D(P,X,X+E,X+F);
				if (B.ContainsNaN() || !Point(Under,Face,B).Equals(P,1.e-9)) return;
				Upper.Bary[K]=B;
			}
			if (Upper.Fraction()<=1.e-16) return;
			FPolygon Domain{Lower.Bary[0],Lower.Bary[1],Lower.Bary[2]};
			Clip(Domain,Upper,nullptr);
			double Overlap=0.;
			for (int K=2;K<Domain.Num();++K)
				Overlap+=FMath::Abs(Cross(Domain[K-1]-Domain[0],Domain[K]-Domain[0]));
			if (Overlap<=1.e-15) return;
			if (Top.SurfaceFace==Face.SurfaceFace) { SharedCM2+=Area*Overlap;return; }
			// Both witnesses must describe the same oriented material.
			// One surviving two-sided element retains the original interior.
			// If opposite sides have different laws they are not merged.
			if (Side && (!Top.Outside || !Face.Outside)) { ++Separate;return; }
			const auto U=Outer.Corners[Top.Index[0]].ReferenceCM;
			const auto M=(Outer.Corners[Top.Index[1]].ReferenceCM-U)^(Outer.Corners[Top.Index[2]].ReferenceCM-U);
			if (Side && ((N|M)*Face.Outside*Top.Outside<=0.)) {++Separate;return;}
			for (int K=0;K<3;++K)
				if (!Same(Outer,Top,Top.Bary[K],Under,Face,Upper.Bary[K])) {++Separate;return;}
			++Comparable;
			auto* Existing=Visible.Find(Face.SurfaceFace);
			if (!Existing)
			{
				Existing=&Visible.Add(Face.SurfaceFace);
				Existing->Add({{Basis[0],Basis[1],Basis[2]}});
			}
			TArray<FMaterialTriangle> Result;
			double Removed=0.;
			for (const auto& Part:*Existing)
			{
				FPolygon Poly{Part.Bary[0],Part.Bary[1],Part.Bary[2]};
				const int Base=Result.Num();
				Clip(Poly,Lower,&Result);Clip(Poly,Upper,&Result);
				double Remaining=0.;
				for (int K=Base;K<Result.Num();++K) Remaining+=Result[K].Fraction();
				if (Part.Fraction()<=Remaining+1.e-15)
				{
					Result.SetNum(Base,EAllowShrinking::No);
					Result.Add(Part);
				}
				else Removed+=Part.Fraction()-Remaining;
			}
			if (Removed>0.)
			{
				MergedCM2+=Area*Removed;
				++Masked;
				*Existing=MoveTemp(Result);
			}
		});
	}
}
// Ownership moves to a real material trajectory on these domains.
// Never keep both the LBS copy and the prescribed or dynamic surface.
void FSurfaceLayers::Withdraw(const FRegionSurface& Source)
{
	using namespace MaterialCut;
	for (const auto& F:Source.Pieces)
	{
		auto* Current=Visible.Find(F.SurfaceFace);
		if (!Current)
		{
			Current=&Visible.Add(F.SurfaceFace);
			Current->Add({{Basis[0],Basis[1],Basis[2]}});
		}
		TArray<FMaterialTriangle> Remaining;
		FMaterialTriangle Mask{{F.Bary[0],F.Bary[1],F.Bary[2]}};
		for (const auto& Piece:*Current)
		{
			FPolygon Domain{Piece.Bary[0],Piece.Bary[1],Piece.Bary[2]};
			const int Count=Remaining.Num();
			Clip(Domain,Mask,&Remaining);
			double Fraction=0.;
			for (int I=Count;I<Remaining.Num();++I) Fraction+=Remaining[I].Fraction();
			if (Fraction>=Piece.Fraction()-1.e-15)
			{
				Remaining.SetNum(Count,EAllowShrinking::No);
				Remaining.Add(Piece);
			}
		}
		*Current=MoveTemp(Remaining);
	}
}

void FSurfaceLayers::Compile(const FDefinition& Def)
{
	*this=FSurfaceLayers{};
	for (const auto& L:Def.Layers)
	{
		if (L.Mode==FSurfaceLayer::EMode::Boundary || L.Mode==FSurfaceLayer::EMode::Deformable)
		{
			const auto& Dynamic=Def.Regions.FindChecked(L.Surface);
			if (Dynamic.Mesh && Dynamic.Surface) Withdraw(*Dynamic.Surface);
			continue;
		}
		if (L.Mode!=FSurfaceLayer::EMode::Cover) continue;
		const auto& Layer=Def.Regions.FindChecked(L.Surface);
		if (!Layer.Surface || !Layer.Mesh) continue;
		for (const auto& Entry:L.Covers)
		{
			const auto& Bottom=Def.Regions.FindChecked(Entry.Region);
			// A different body can have a different mass frame, pressure
			// law, collision filter or release behaviour. Keep its actual faces.
			if (Bottom.Lod!=Layer.Lod || Bottom.Body!=Layer.Body || !Bottom.Surface || !Bottom.Mesh)
			{ ++Separate;continue; }
			Merge(*Layer.Surface,*Bottom.Surface,Entry.Side);
		}
	}
}
}
