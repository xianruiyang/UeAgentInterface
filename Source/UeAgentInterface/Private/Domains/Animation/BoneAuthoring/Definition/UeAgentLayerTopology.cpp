#include "Domains/Animation/BoneAuthoring/Definition/UeAgentLayerTopology.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FLayerTopology::Build(const FDefinition& Definition,const FSurfaceLayer& Layer)
{
	*this=FLayerTopology{};
	const auto& Base=Definition.Regions.FindChecked(Layer.Surface);
	if (!Base.Surface || Base.Surface->Pieces.IsEmpty()) { Problem=TEXT("missing_surface");return; }
	const auto& A=*Base.Surface;
	Version=A.Version;
	if (!A.Problem.IsEmpty()) {Problem=A.Problem;return;}
	TMultiMap<int,const FRegionSurface::FPatch*> Support;
	for (const auto& Name:Layer.Support)
	{
		const auto& Region=Definition.Regions.FindChecked(Name);
		if (!Region.Surface || Region.Surface->Version!=Version || Region.Mesh!=Base.Mesh ||
			Region.Lod!=Base.Lod || (!Base.Mesh && (Region.Shape!=Base.Shape || Region.Body!=Base.Body)))
		{
			Problem=TEXT("support_domain_mismatch");
			return;
		}
		for (const auto& P:Region.Surface->Pieces) Support.Add(P.SurfaceFace,&P);
	}
	// Material adjacency is computed in the source mesh, never from a
	// distance between posed vertices. This also preserves stacked sheets.
	TMultiMap<int,int> Incidence;
	struct FLocation {FIntVector Corners; FVector B;};
	TArray<FLocation> Originals;
	auto Index=[&](const FRegionSurface::FPatch& F,FVector B)
	{
		const int Pivot=F.Index[B.X>=B.Y && B.X>=B.Z?0:B.Y>=B.Z?1:2];
		for (auto It=Incidence.CreateConstKeyIterator(Pivot);It;++It)
		{
			const auto& P=Originals[It.Value()];
			double Miss=0.;
			for (int I=0;I<3;++I)
			{
				double Residual=B[I];
				for (int K=0;K<3;++K) if (P.Corners[K]==F.Index[I]) Residual-=P.B[K];
				Miss+=FMath::Abs(Residual);
			}
			if (Miss<1.e-12) return It.Value();
		}
		const int Id=Nodes.AddDefaulted();
		auto& V=Nodes[Id];
		Originals.Add({F.Index,B});
		for (int K=0;K<3;++K)
		{
			if (B[K]<=0.) continue;
			Incidence.Add(F.Index[K],Id);
			const auto& Q=A.Corners[F.Index[K]];
			V.RestCM+=B[K]*Q.ReferenceCM;
			for (const auto& E:Q.Weights)
			{
				const double W=B[K]*E.Weight;
				auto* T=V.Weights.FindByPredicate([&](const auto& X){return X.Bone==E.Bone;});
				if (T) {T->Weight+=W;T->PointM+=W*E.PointM;}
				else V.Weights.Add({E.Bone,W*E.PointM,W});
			}
		}
		for (auto& E:V.Weights) E.PointM/=E.Weight;
		return Id;
	};
	TMap<int,int> CellOf,CornerOf;
	for (const auto& F:A.Pieces)
	{
		if (Input::FNativePhase::Cancelled()) {Problem=TEXT("interrupted");return;}
		FFace T;
		T.Original=F.SurfaceFace;
		T.Side=F.Outside;
		FCell* Cell=nullptr;
		if (Layer.Mode==FSurfaceLayer::EMode::Deformable)
		{
			if (auto* Old=CellOf.Find(T.Original)) Cell=&Cells[*Old];
			else
			{
				CellOf.Add(T.Original,Cells.Num());
				Cell=&Cells.AddDefaulted_GetRef();
				for (int Q=0;Q<3;++Q)
				{
					const int K=F.Index[Q];
					if (!CornerOf.Contains(K)) CornerOf.Add(K,Controls.Add(A.Corners[K]));
					Cell->Nodes[Q]=CornerOf.FindChecked(K);
				}
			}
		}
		for (int K=0;K<3;++K)
		{
			const auto B=F.Bary[K];
			T.Pullback.Bary[K]=B;
			T.Nodes[K]=Index(F,B);
			auto& Node=Nodes[T.Nodes[K]];
			if (Cell && Node.Parents.X<0) {Node.Parents=Cell->Nodes;Node.Bary=B;}
			for (auto It=Support.CreateConstKeyIterator(T.Original);It && !Node.Supported;++It)
			{
				const FVector* S=It.Value()->Bary;
				auto W=FMath::ComputeBaryCentric2D(B,S[0],S[1],S[2]);
				Node.Supported=!W.ContainsNaN() && W.GetMin()>=-1.e-10 &&
					(S[0]*W.X+S[1]*W.Y+S[2]*W.Z).Equals(B,1.e-10);
			}
		}
		const FVector E=Nodes[T.Nodes.Y].RestCM-Nodes[T.Nodes.X].RestCM;
		const FVector G=Nodes[T.Nodes.Z].RestCM-Nodes[T.Nodes.X].RestCM;
		if ((E^G).Size()<=1.e-14*FMath::Max(E.SizeSquared(),G.SizeSquared()))
		{ Problem=TEXT("degenerate_reference_triangle");return; }
		// Integral of each linear basis over the clipped portion, as
		// a fraction of original area. This preserves mass and first moment.
		if (Cell) Cell->Integral+=(F.Bary[0]+F.Bary[1]+F.Bary[2])*(T.Pullback.Fraction()/3.);
		Faces.Add(T);
	}
	if (!Layer.Support.IsEmpty() && !Nodes.ContainsByPredicate([](const auto& V){return V.Supported;}))
		Problem=TEXT("empty_support_intersection");
}

void FLayerTopology::Describe(FJsonObject& Out,bool WithNodes) const
{
	Out.SetStringField(TEXT("render_version"),Version);
	Out.SetNumberField(TEXT("nodes"),Nodes.Num());
	Out.SetNumberField(TEXT("patches"),Faces.Num());
	if (!Controls.IsEmpty()) Out.SetNumberField(TEXT("material_nodes"),Controls.Num());
	if (!Problem.IsEmpty()) Out.SetStringField(TEXT("uncovered"),Problem);
	int Count=0;
	TArray<TSharedPtr<FJsonValue>> Locations;
	for (const auto& Node:Nodes)
	{
		Count+=int(Node.Supported);
		if (!WithNodes) continue;
		TArray<TSharedPtr<FJsonValue>> Row;
		for (int K=0;K<3;++K) Row.Add(MakeShared<FJsonValueNumber>(Node.RestCM[K]));
		Locations.Add(MakeShared<FJsonValueArray>(MoveTemp(Row)));
	}
	Out.SetNumberField(TEXT("supported_nodes"),Count);
	if (WithNodes) Out.SetArrayField(TEXT("reference_cm"),MoveTemp(Locations));
}
}
