#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneContactReadback.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Async/ParallelFor.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
namespace
{
using namespace Collision;

FRegionRef RigidRegion(const FString& Binding,const FMeshLOD& LOD)
{
	auto Shape=MakeShared<FRegion>();
	Shape->Id.Instance=Binding;
	Shape->Id.Asset=LOD.Asset;
	Shape->Id.Lod=LOD.Lod;
	Shape->Kind=ESurface::RigidTriangles;
	Shape->Faces=LOD.Faces;
	Shape->Vertices.Reserve(LOD.Reference.Num());
	// Index splits at UV seams share topology, never identity with
	// the character. Only weld identical local render positions.
	TMap<FVector3f,int32> Weld;
	for (const FVector3f P : LOD.Reference)
	{
		const int32 Index=Shape->Vertices.AddDefaulted();
		auto& V=Shape->Vertices[Index];
		V.Id=Index;
		V.Reference=FVector(P);
		V.Weld=Weld.FindOrAdd(P,Index);
	}
	return Shape;
}

struct FPeakLine
{
	FName Bone;
	double Length=0., Time=0., Share=0.;
	FVector From=FVector::ZeroVector,Target=FVector::ZeroVector;
	int32 SkinFace=INDEX_NONE,RigidFace=INDEX_NONE;
	void Keep(const FWitness& W,const FAnchor& Owner,FRational At,const FMeshLOD& Mesh,const FTransform& World)
	{
		if (W.Measure<=Length) return;
		const auto& S=W.Point[0];
		const int32 Id=Mesh.Names.IndexOfByKey(Owner.Bone);
		if (!Mesh.InverseBind.IsValidIndex(Id)) return;
		FVector Reference=FVector::ZeroVector;
		for (int32 K=0; K<3; ++K) Reference+=FVector(Mesh.Reference[S.Vertices[K]])*S.Barycentric[K];
		Bone=Owner.Bone;
		Length=W.Measure;
		Time=At.AsDouble();
		Share=Owner.Weight;
		From=FVector(FVector3f(Mesh.InverseBind[Id].TransformPosition(FVector3f(Reference))));
		Target=World.InverseTransformPosition(W.Point[1].World);
		SkinFace=S.Triangle;
		RigidFace=W.Point[1].Triangle;
	}
	TSharedPtr<FJsonValue> Describe() const
	{
		const auto J=MakeShared<FJsonObject>();
		auto Point=[&](const TCHAR* Name,FVector V)
		{
			TArray<TSharedPtr<FJsonValue>> XYZ;
			for (int32 K=0; K<3; ++K) XYZ.Add(MakeShared<FJsonValueNumber>(V[K]));
			J->SetArrayField(Name,MoveTemp(XYZ));
		};
		J->SetNumberField(TEXT("at_s"),Time);
		J->SetNumberField(TEXT("segment_cm"),Length);
		J->SetStringField(TEXT("from_bone"),Bone.ToString());
		J->SetNumberField(TEXT("from_skin_share"),Share);
		J->SetNumberField(TEXT("from_face"),SkinFace);
		J->SetNumberField(TEXT("target_face"),RigidFace);
		Point(TEXT("from_cm"),From);
		Point(TEXT("target_cm"),Target);
		return MakeShared<FJsonValueObject>(J);
	}
};

// This review runs after the native product exists. It cannot create a
// constraint, accept a candidate or erase a hit on the basis of contact intent.
void MeasureMeshPair(const Readback::FContext& Context,const Readback::FRigidReview& Request,
                     Readback::FReader& Reader,USkeletalMesh* Mesh,FJsonObject& Report)
{
	constexpr double Tol=AnimationSurface::FReferenceFolds::ReferenceToleranceCm;
	Report.SetStringField(TEXT("binding"),Request.Binding);
	Report.SetNumberField(TEXT("from_lod"),Request.FromLOD);
	Report.SetNumberField(TEXT("target_lod"),Request.TargetLOD);
	Report.SetNumberField(TEXT("scheduled"),Request.World.Num());
	Report.SetNumberField(TEXT("measured"),0);
	Report.SetNumberField(TEXT("complete"),0);
	Report.SetNumberField(TEXT("tolerance_cm"),Tol);
	if (!Reader.Movie || !Mesh || !Request.Source || !Request.Target || Request.Target->Faces.IsEmpty())
	{
		Report.SetStringField(TEXT("unobserved_reason"),
			TEXT("Select from_lod on the animated mesh and target_lod on a rigid binding. Use the sequence surface inspection for self-contact."));
		return;
	}
	const auto& Source=*Request.Source;
	TArray<int32> Faces;
	Faces.Reserve(Source.Faces.Num());
	for (int32 I=0; I<Source.Faces.Num(); ++I) Faces.Add(I);
	const auto Skin=Source.Select({},Faces);
	if (!Skin)
	{
		Report.SetStringField(TEXT("unobserved_reason"),TEXT("No skin surface on this render LOD."));
		return;
	}
	const auto Rigid=RigidRegion(Request.Binding,*Request.Target);
	Report.SetStringField(TEXT("from_mesh"),Source.Asset);
	Report.SetStringField(TEXT("target_mesh"),Request.Target->Asset);
	Report.SetNumberField(TEXT("from_triangles"),Skin->Faces.Num());
	Report.SetNumberField(TEXT("target_triangles"),Rigid->Faces.Num());
	// Decode native poses on this thread. Geometry workers only receive
	// immutable region data and their own transform palette. Keep one
	// pair tree per lane, then consume each batch in source-time order.
	Reader.BindMesh(*Mesh,Source.Names);
	const FRegionPose::FSkinLayout Layout(*Skin);
	TArray<FRational> Times;
	Request.World.GenerateKeyArray(Times);
	Times.Sort();
	int32 Measures=0,Complete=0,Crossed=0,Coplanar=0,Touch=0,Inside=0;
	double First=0.,Last=0.,PeakSum=0.,PeakAt=0.,MaxError=0.;
	TMap<FName,FPeakLine> Lines;
	auto Cancelled=[] { return Input::FNativePhase::Cancelled(); };
	FString Missing;
	struct FReviewLane
	{
		FRegionPose A,B;
		FSurfacePair Query;
		TMap<FName,FTransform> Palette;
		FTransform Component,World;
		FString Why;
		const FPairSample* Sample=nullptr;
	};
	const int64 FacesCount=int64(Skin->Faces.Num())+Rigid->Faces.Num();
	const int64 VertexCount=int64(Skin->Vertices.Num())+Rigid->Vertices.Num();
	const int64 Estimate=(2LL<<20)+FacesCount*512+VertexCount*128;
	const int Budget=int(FMath::Clamp<int64>((224LL<<20)/Estimate,1,4));
	const int Width=FMath::Min3(Budget,1+FTaskGraphInterface::Get().GetNumWorkerThreads(),
		FMath::Max(1,Times.Num()/12));
	TArray<FReviewLane> Lanes;
	Lanes.SetNum(Width);
	for (int Begin=0; Begin<Times.Num(); Begin+=Width)
	{
		if (Cancelled()) { Missing=TEXT("Review interrupted."); break; }
		const int Count=FMath::Min(Width,Times.Num()-Begin);
		for (int I=0; I<Count; ++I)
		{
			auto& Lane=Lanes[I];
			Lane.Sample=nullptr;
			Lane.Why.Reset();
			Lane.Palette.Reset();
			const auto At=Times[Begin+I];
			const auto* Frame=Context.Frames.Find(At);
			const auto& World=Request.World.FindChecked(At);
			if (!Frame || !World)
			{
				Lane.Why=TEXT("Missing a sampled render component transform.");
				continue;
			}
			Lane.Component=Frame->Component;
			Lane.World=*World;
			Reader.Locals.Reset();
			Reader.Frames.Reset();
			for (const auto& Entry : Skin->VerticesByBone)
			{
				FTransform T;
				if (!Reader.Body(Entry.Key,At,T))
				{
					Lane.Why=TEXT("Missing current skin influence ")+Entry.Key.ToString();
					break;
				}
				Lane.Palette.Add(Entry.Key,T);
			}
		}
		auto Evaluate=[&](int I)
		{
			auto& Lane=Lanes[I];
			if (!Lane.Why.IsEmpty() || Cancelled()) return;
			auto Body=[&](FName N,FTransform& T)
			{
				const auto* Bone=Lane.Palette.Find(N);
				if (Bone) T=*Bone;
				return Bone!=nullptr;
			};
			if (Lane.A.Skin(Skin,Lane.Component,Body,Lane.Why,&Layout) &&
			    Lane.B.Rigid(Rigid,Lane.World,Lane.Why))
				Lane.Sample=Lane.Query.Measure(Lane.A,Lane.B,Times[Begin+I],Tol,false,Lane.Why,Cancelled);
		};
		if (Count==1) Evaluate(0);
		else ParallelFor(TEXT("UaiSurfaceReadback"),Count,1,Evaluate,EParallelForFlags::Unbalanced);
		for (int I=0; I<Count; ++I)
		{
			const auto At=Times[Begin+I];
			const auto& Witness=Lanes[I];
			const auto* Sample=Witness.Sample;
			if (!Sample) { Missing=Cancelled()?TEXT("Review interrupted."):Witness.Why; continue; }
			++Measures;
			MaxError=FMath::Max(MaxError,Sample->ErrorCm);
			if (Sample->Complete) ++Complete;
			else Missing=Sample->Coverage;
			double Sum=0.;
			bool Area=false,Tangent=false,Contained=false;
			for (const auto& W : Sample->Witnesses)
			{
				Area|=W.Kind==EFeature::Coplanar;
				Tangent|=W.Kind==EFeature::Touch;
				Contained|=W.Kind==EFeature::Containment;
				if (W.Kind!=EFeature::Crossing) continue;
				Sum+=W.Measure;
				const FAnchor* Owner=nullptr;
				for (const auto& Part : W.Point[0].Anchors)
					if (!Owner || Part.Weight>Owner->Weight) Owner=&Part;
				if (Owner) Lines.FindOrAdd(Owner->Bone).Keep(W,*Owner,At,Source,Witness.World);
			}
			Inside+=Contained;
			Coplanar+=Area;
			Touch+=Tangent;
			if (Sum>0.)
			{
				if (!Crossed++) First=At.AsDouble();
				Last=At.AsDouble();
				if (Sum>PeakSum) { PeakSum=Sum; PeakAt=Last; }
			}
		}
	}
	Report.SetNumberField(TEXT("measured"),Measures);
	Report.SetNumberField(TEXT("complete"),Complete);
	Report.SetNumberField(TEXT("max_error_cm"),MaxError);
	Report.SetNumberField(TEXT("crossing_samples"),Crossed);
	Report.SetNumberField(TEXT("coplanar_samples"),Coplanar);
	Report.SetNumberField(TEXT("touch_samples"),Touch);
	Report.SetNumberField(TEXT("containment_samples"),Inside);
	if (Complete!=Times.Num()) Report.SetStringField(TEXT("unobserved_reason"),Missing.IsEmpty()?TEXT("Incomplete surface measurement."):Missing);
	if (!Crossed) return;
	Report.SetNumberField(TEXT("first_crossing_s"),First);
	Report.SetNumberField(TEXT("last_crossing_s"),Last);
	Report.SetNumberField(TEXT("peak_sum_length_cm"),PeakSum);
	Report.SetNumberField(TEXT("peak_at_s"),PeakAt);
	Lines.ValueSort([](const FPeakLine& X,const FPeakLine& Y) { return X.Length>Y.Length; });
	TArray<TSharedPtr<FJsonValue>> Witnesses;
	for (const auto& Entry : Lines) if (Entry.Value.Length>0.) Witnesses.Add(Entry.Value.Describe());
	Report.SetArrayField(TEXT("peak_by_bone"),MoveTemp(Witnesses));
}
} // namespace

void PublishMeshReviews(const Readback::FContext& Context,const Readback::FReader& Saved,USkeletalMesh* Mesh,FJsonObject& Result)
{
	if (Context.RigidReviews.IsEmpty()) return;
	TArray<TSharedPtr<FJsonValue>> Reports;
	for (const auto& Request : Context.RigidReviews)
	{
		const double Start=FPlatformTime::Seconds();
		Readback::FReader Reader;
		Reader.Movie=Saved.Movie;
		Reader.SourceBegin=Saved.SourceBegin;
		Reader.StartFrame=Saved.StartFrame;
		const auto Row=MakeShared<FJsonObject>();
		MeasureMeshPair(Context,Request,Reader,Mesh,*Row);
		Row->SetNumberField(TEXT("mesh_evaluations"),Reader.MeshEvaluations);
		Row->SetNumberField(TEXT("elapsed_ms"),1000.*(FPlatformTime::Seconds()-Start));
		Reports.Add(MakeShared<FJsonValueObject>(Row));
	}
	Result.SetArrayField(TEXT("native_mesh_reviews"),MoveTemp(Reports));
}
} // namespace UE::UAI::BoneAuthoring::Diagnostics
