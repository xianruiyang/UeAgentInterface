#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Build a transient integration chart. Always interpolate the material
// functions, not the bind positions followed by interpolated weights.
// The latter introduces cross terms when the driving links disagree.
int FSkinPatch::ApplyCover(const FSurfaceLayers& Layer)
{
	if (!Region || Layer.Visible.IsEmpty() || !Region->Faces.ContainsByPredicate([&](const auto& F)
		{return Layer.Visible.Contains(F.RenderTriangle);})) return 0;
	auto Cut=MakeShared<Collision::FRegion>(*Region);
	Cut->Faces.Reset();
	Cut->SpatialOrder.Reset();
	TArray<int8> Signs;
	int Reduced=0;
	for (int I=0;I<Region->Faces.Num();++I)
	{
		const auto& Face=Region->Faces[I];
		const auto* Remainder=Layer.Visible.Find(Face.RenderTriangle);
		if (!Remainder)
		{
			Cut->Faces.Add(Face);
			Source.Add({{FVector::XAxisVector,FVector::YAxisVector,FVector::ZAxisVector}});
			if (Outward.IsValidIndex(I)) Signs.Add(Outward[I]);
			continue;
		}
		if (!Remainder->Num()) ++Reduced;
		for (const auto& T:*Remainder)
		{
			auto Clipped=Face;
			for (int K=0;K<3;++K)
			{
				FVector W=T.Bary[K].ComponentMax(FVector::ZeroVector);
				W/=W.X+W.Y+W.Z;
				if (W.GetMax()>=1.-1.e-15)
				{
					Clipped.Vertices[K]=Face.Vertices[W.X==W.GetMax()?0:W.Y==W.GetMax()?1:2];
					continue;
				}
				Clipped.Vertices[K]=Cut->Vertices.Num();
				auto& V=Cut->Vertices.AddDefaulted_GetRef();
				for (int J=0;J<3;++J)
				{
					if (!(W[J]>0.)) continue;
					const auto& Q=Region->Vertices[Face.Vertices[J]];
					V.Reference+=Q.Reference*W[J];
					for (const auto& A:Q.Anchors)
					{
						if (!(A.Weight>0.)) continue;
						const double H=W[J]*A.Weight;
						auto* B=V.Anchors.FindByPredicate([&](const auto& X){return X.Bone==A.Bone;});
						if (B) { B->Weight+=H;B->Local+=H*A.Local; }
						else V.Anchors.Add({A.Bone,H*A.Local,H});
					}
				}
				for (auto& A:V.Anchors)
				{
					A.Local/=A.Weight;
					Cut->VerticesByBone.FindOrAdd(A.Bone).Add(Clipped.Vertices[K]);
					auto& Bound=Cut->RadiusByBone.FindOrAdd(A.Bone);
					Bound=FMath::Max(Bound,A.Local.Size());
				}
			}
			Cut->Faces.Add(Clipped);
			Source.Add(T);
			if (Outward.IsValidIndex(I)) Signs.Add(Outward[I]);
		}
	}
	if (!Cut->Faces.IsEmpty())
	{
		TArray<FVector3f> Positions;
		Positions.Reserve(Cut->Vertices.Num());
		for (const auto& V:Cut->Vertices) Positions.Add(FVector3f(V.Reference));
		Cut->SpatialOrder=AnimationSurface::SpatialFaceOrder(Cut->Faces,Positions);
	}
	Region=MoveTemp(Cut);
	Outward=MoveTemp(Signs);
	return Reduced;
}
}
