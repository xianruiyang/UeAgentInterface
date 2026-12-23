#include "UeAgentReferenceFolds.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/PlatformTime.h"
#include "PhysicsEngine/AggregateGeom.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"

namespace UE::UAI::AnimationSurface
{
namespace
{
int32 VerifiedTwistOwner(int32 Bone,TConstArrayView<int32> Parents,TConstArrayView<FName> Names)
{
    const FString Name=Names[Bone].ToString();
    const int32 Marker=Name.Find(TEXT("_twist_"),ESearchCase::IgnoreCase);
    if (Marker<=0) return Bone;
    FString Ordinal, Side;
    Name.Mid(Marker+7).Split(TEXT("_"),&Ordinal,&Side);
    if (Ordinal.IsEmpty() || !Ordinal.IsNumeric() || Side.IsEmpty()) return Bone;
    const FName Intended(*(Name.Left(Marker)+TEXT("_")+Side));
    for (int32 P=Parents[Bone]; P!=INDEX_NONE; P=Parents[P])
        if (Names[P]==Intended) return P;
    return Bone;
}
}

TSharedPtr<const FReferenceFoldShapes> FReferenceFoldShapes::Capture(USkeletalMesh& Mesh,const UPhysicsAsset* Physics,
    TConstArrayView<FTransform> ReferencePose,TFunctionRef<bool()> Cancelled)
{
    const double Start=FPlatformTime::Seconds();
    auto Result=MakeShared<FReferenceFoldShapes>();
    if (!Result->Read(Mesh,Physics,ReferencePose,Cancelled)) return {};
    Result->CaptureSeconds=FPlatformTime::Seconds()-Start;
    return Result;
}
bool FReferenceFoldShapes::Read(USkeletalMesh& Mesh,const UPhysicsAsset* Physics,TConstArrayView<FTransform> ReferencePose,TFunctionRef<bool()> Cancelled)
{
    const auto& Skeleton=Mesh.GetRefSkeleton();
    TArray<FTransform> Component;
    TArray<int32> Parents;
    TArray<FName> Names;
    ShapesByBone.SetNum(Skeleton.GetNum());
    for (int I=0;I<Skeleton.GetNum();++I)
    {
        const int Parent=Skeleton.GetParentIndex(I); const auto& Local=ReferencePose.Num()==Skeleton.GetNum()?ReferencePose[I]:Skeleton.GetRefBonePose()[I];
        Names.Add(Skeleton.GetBoneName(I)); Parents.Add(Parent);
        Component.Add(Parent==INDEX_NONE?Local:Local*Component[Parent]);
    }
    TSet<int32> Bound;
    if (Physics)
    {
        PhysicsAsset=Physics->GetPathName();
        for (const auto& Body:Physics->SkeletalBodySetups)
        {
            if (Cancelled()) return false;
            if (!Body) continue;
            const int Bone=Skeleton.FindBoneIndex(Body->BoneName);
            if (!Component.IsValidIndex(Bone)) continue;
            Bound.Add(Bone);
            const FTransform& BoneTM=Component[Bone];
            const FTransform Unit(BoneTM.GetRotation(),BoneTM.GetTranslation());
            const auto Scale=BoneTM.GetScale3D(); const auto& G=Body->AggGeom;
            if (BoneTM.ContainsNaN() || Scale.GetAbsMin()<=0. || Body->GetCollisionTraceFlag()==CTF_UseComplexAsSimple)
            { UnresolvedBodies.Add(Bone); continue; }
            auto Save=[&](FShape&& S,const TCHAR* Type,int Number)
            {
                if (!FMath::IsFinite(S.Radius) || S.Radius<=0. || S.A.ContainsNaN() || S.B.ContainsNaN())
                { UnresolvedBodies.Add(Bone); return; }
                S.Name=FString::Printf(TEXT("%s.%s[%d]"),*Body->BoneName.ToString(),Type,Number);
                ShapesByBone[Bone].Add(Shapes.Add(MoveTemp(S)));
            };
            for (int I=0;I<G.SphereElems.Num();++I)
            {
                const auto& E=G.SphereElems[I]; if (E.GetCollisionEnabled()==ECollisionEnabled::NoCollision) continue;
                const auto Native=E.GetFinalScaled(Scale,FTransform::Identity);
                FShape S; S.A=S.B=Unit.TransformPosition(Native.Center); S.Radius=Native.Radius;
                Save(MoveTemp(S),TEXT("sphere"),I);
            }
            for (int I=0;I<G.SphylElems.Num();++I)
            {
                const auto& E=G.SphylElems[I]; if (E.GetCollisionEnabled()==ECollisionEnabled::NoCollision) continue;
                const auto Native=E.GetFinalScaled(Scale,FTransform::Identity);
                const FTransform T=Native.GetTransform()*Unit;
                FShape S; S.Radius=Native.Radius;
                S.A=T.TransformPosition(FVector(0,0,-Native.Length*.5)); S.B=T.TransformPosition(FVector(0,0,Native.Length*.5));
                Save(MoveTemp(S),TEXT("capsule"),I);
            }
            for (int I=0;I<G.TaperedCapsuleElems.Num();++I)
            {
                const auto& E=G.TaperedCapsuleElems[I]; if (E.GetCollisionEnabled()==ECollisionEnabled::NoCollision) continue;
                if (E.bOneSidedCollision) {UnresolvedBodies.Add(Bone); continue;}
                const auto Native=E.GetFinalScaled(Scale,FTransform::Identity);
                const FTransform T=Native.GetTransform()*Unit;
                FShape S; S.Type=FShape::EType::Tapered;
                S.A=T.TransformPosition(FVector(0,0,Native.Length*.5)); S.B=T.TransformPosition(FVector(0,0,-Native.Length*.5));
                S.Radius=Native.Radius0; S.OtherRadius=Native.Radius1;
                if (!FMath::IsFinite(S.OtherRadius) || S.OtherRadius<0. || S.Radius<0.)
                { UnresolvedBodies.Add(Bone); continue; }
                if (FMath::Abs(S.Radius-S.OtherRadius)>=FVector::Dist(S.A,S.B))
                {
                    if (S.OtherRadius>S.Radius) { S.A=S.B; S.Radius=S.OtherRadius; }
                    S.B=S.A; S.Type=FShape::EType::Round;
                }
                if (S.Radius==0.) {Swap(S.A,S.B); Swap(S.Radius,S.OtherRadius);}
                Save(MoveTemp(S),TEXT("tapered_capsule"),I);
            }
            for (int I=0;I<G.BoxElems.Num();++I)
            {
                const auto& E=G.BoxElems[I]; if (E.GetCollisionEnabled()==ECollisionEnabled::NoCollision) continue;
                const auto Native=E.GetFinalScaled(Scale,FTransform::Identity);
                FShape S; S.Type=FShape::EType::Box; S.Pose=Native.GetTransform()*Unit;
                S.HalfBox=FVector(Native.X,Native.Y,Native.Z)*.5; S.Radius=S.HalfBox.GetMin();
                Save(MoveTemp(S),TEXT("box"),I);
            }
            for (int I=0;I<G.ConvexElems.Num();++I)
            {
                const auto& E=G.ConvexElems[I]; if (E.GetCollisionEnabled()==ECollisionEnabled::NoCollision) continue;
                FShape S; S.Type=FShape::EType::Convex; S.Indices=E.IndexData;
                for (const FVector& V:E.VertexData) S.Points.Add(BoneTM.TransformPosition(E.GetTransform().TransformPosition(V)));
                if (S.Points.Num()<4 || S.Indices.Num()<12 || S.Indices.Num()%3 ||
                    S.Points.ContainsByPredicate([](const auto& V){return V.ContainsNaN();}) ||
                    S.Indices.ContainsByPredicate([&](int V){return !S.Points.IsValidIndex(V);}))
                { UnresolvedBodies.Add(Bone); continue; }
                // Intrinsic longitudinal axis through the most distant pair of native hull vertices.
                double Longest=0.;
                for (int V=0;V<S.Points.Num();++V)
                {
                    if (Cancelled()) return false;
                    for (int W=V+1;W<S.Points.Num();++W)
                    {
                        const double D=FVector::DistSquared(S.Points[V],S.Points[W]);
                        if (D>Longest) {Longest=D; S.A=S.Points[V]; S.B=S.Points[W];}
                    }
                }
                S.Radius=.5*FMath::Sqrt(Longest);
                FVector Center=FVector::ZeroVector;
                for (const auto& V:S.Points) Center+=V;
                S.Pose.SetTranslation(Center/S.Points.Num());
                Save(MoveTemp(S),TEXT("convex"),I);
            }
            if (G.GetElementCount()>G.SphereElems.Num()+G.SphylElems.Num()+G.BoxElems.Num()+G.ConvexElems.Num()+G.TaperedCapsuleElems.Num())
                UnresolvedBodies.Add(Bone);
        }
    }
    for (int I=0;I<Names.Num();++I)
        Owners.Add(Bound.Contains(I)?I:VerifiedTwistOwner(I,Parents,Names));
    return !Cancelled();
}

bool FReferenceFoldShapes::MissingDirectScale(int32 Bone) const
{
    return Owners.IsValidIndex(Bone) && Owners[Bone]==Bone && ShapesByBone[Bone].IsEmpty() &&
           !UnresolvedBodies.Contains(Bone);
}

void FReferenceFoldShapes::AddMaterialScale(int32 Bone,const FString& Name,const FVector& Center,double RadiusCm)
{
    if (!MissingDirectScale(Bone) || !FMath::IsFinite(RadiusCm) || RadiusCm<=0. || Center.ContainsNaN()) return;
    // A directly owned material region has one certified transverse scale.
    // The round form is used only for its constant thickness (no shape ties).
    FShape S;
    S.Name=Name; S.A=S.B=Center; S.Radius=RadiusCm;
    ShapesByBone[Bone].Add(Shapes.Add(MoveTemp(S)));
}

double FReferenceFoldShapes::FShape::Distance(const FVector& P) const
{
    if (Type==EType::Round) return FMath::PointDistToSegment(P,A,B)-Radius;
    if (Type==EType::Tapered)
    {
        const double Length=FVector::Distance(A,B),Slope=(OtherRadius-Radius)/Length;
        const FVector Axis=(B-A)/Length;
        const double Z=(P-A).Dot(Axis),R=(P-A-Z*Axis).Size();
        const double T=FMath::Clamp(Z+Slope*R/FMath::Sqrt(1.-Slope*Slope),0.,Length);
        return FVector::Distance(P,A+T*Axis)-(Radius+T*Slope);
    }
    if (Type==EType::Box)
    {
        const auto D=Pose.InverseTransformPosition(P).GetAbs()-HalfBox;
        return D.ComponentMax(FVector::ZeroVector).Size()+FMath::Min(0.,D.GetMax());
    }
    double Best=MAX_dbl; bool Inside=true;
    for (int I=0;I<Indices.Num();I+=3)
    {
        const auto& X=Points[Indices[I]]; const auto& Y=Points[Indices[I+1]]; const auto& Z=Points[Indices[I+2]];
        const FVector Normal=(Y-X).Cross(Z-X);
        if (Normal.IsNearlyZero(UE_DOUBLE_SMALL_NUMBER)) continue;
        Inside&=Normal.Dot(P-X)*Normal.Dot(Pose.GetTranslation()-X)>=0.;
        Best=FMath::Min(Best,FVector::DistSquared(P,FMath::ClosestPointOnTriangleToPoint(P,X,Y,Z)));
    }
    return (Inside?-1.:1.)*FMath::Sqrt(Best);
}

namespace
{
double HalfProjectedWidth(TArray<FVector2D>& Points)
{
    if (Points.Num()<3) return 0.;
    Points.Sort([](const FVector2D& A,const FVector2D& B){return A.X==B.X?A.Y<B.Y:A.X<B.X;});
    TArray<FVector2D> Hull;
    auto Append=[&](const FVector2D& Q,int Base)
    {
        while (Hull.Num()>=Base+2 && FVector2D::CrossProduct(Hull.Last()-Hull.Last(1),Q-Hull.Last())<=0.)
            Hull.Pop(EAllowShrinking::No);
        Hull.Add(Q);
    };
    for (const auto& V:Points) Append(V,0);
    int Base=Hull.Num()-1;
    for (int I=Points.Num()-2;I>=0;--I) Append(Points[I],Base);
    Hull.Pop(EAllowShrinking::No);
    if (Hull.Num()<3) return 0.;
    double MinWidth=MAX_dbl;
    for (int I=0;I<Hull.Num();++I)
    {
        const FVector2D Edge=Hull[(I+1)%Hull.Num()]-Hull[I];
        const double Length=Edge.Size(); if (Length<=0.) continue;
        double Width=0.;
        for (const auto& V:Hull) Width=FMath::Max(Width,FVector2D::CrossProduct(Edge,V-Hull[I])/Length);
        MinWidth=FMath::Min(MinWidth,Width);
    }
    return .5*MinWidth;
}
}

double FReferenceFoldShapes::FShape::Thickness(const FVector& From,const FVector& To,double& Upper) const
{
    if (Type==EType::Tapered)
    {
        const double Length=FVector::Distance(A,B),Slope=(OtherRadius-Radius)/Length;
        const FVector Axis=(B-A)/Length;
        auto Width=[&](double Z)
        {
            if (Z < -Slope*Radius) return FMath::Sqrt(FMath::Max(0.,Radius*Radius-Z*Z));
            if (Z > Length-Slope*OtherRadius) return FMath::Sqrt(FMath::Max(0.,OtherRadius*OtherRadius-FMath::Square(Z-Length)));
            return (Radius+Slope*Z)/FMath::Sqrt(1.-Slope*Slope);
        };
        double L=(From-A).Dot(Axis),H=(To-A).Dot(Axis); if (L>H) Swap(L,H);
        const double WL=Width(L),WH=Width(H);
        Upper=FMath::Max3(WL,WH,Width(FMath::Clamp(Radius>=OtherRadius?0.:Length,L,H)));
        return FMath::Min(WL,WH);
    }
    if (Type!=EType::Convex) { Upper=Radius; return Radius; }
    const FVector Axis=(B-A).GetSafeNormal();
    FVector X,Y; Axis.FindBestAxisVectors(X,Y);
    double L=(From-A).Dot(Axis),H=(To-A).Dot(Axis); if (L>H) Swap(L,H);
    TArray<FVector2D> Section[2],Slab;
    auto Project=[&](const FVector& V){return FVector2D((V-A).Dot(X),(V-A).Dot(Y));};
    for (int I=0;I<Indices.Num();I+=3)
        for (int J=0;J<3;++J)
        {
            const FVector P=Points[Indices[I+J]],Q=Points[Indices[I+(J+1)%3]];
            const double U=(P-A).Dot(Axis),V=(Q-A).Dot(Axis);
            if (U>=L && U<=H) Slab.Add(Project(P));
            for (int K=0;K<2;++K)
            {
                const double Z=K?H:L;
                if (U==Z) Section[K].Add(Project(P));
                if (Z>FMath::Min(U,V) && Z<FMath::Max(U,V))
                {
                    const auto Cut=Project(FMath::Lerp(P,Q,(Z-U)/(V-U)));
                    Section[K].Add(Cut); Slab.Add(Cut);
                }
            }
        }
    // Width in any transverse direction is concave over parallel convex sections.
    // The endpoint minimum bounds the whole slab below, its projected union bounds it above.
    Upper=HalfProjectedWidth(Slab);
    return FMath::Min(HalfProjectedWidth(Section[0]),HalfProjectedWidth(Section[1]));
}
}
