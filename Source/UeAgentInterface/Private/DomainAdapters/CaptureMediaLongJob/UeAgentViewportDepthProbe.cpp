#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportDepthProbe.h"

#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportCapture.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageProcessing.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportTemporalObservation.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentWorldViewportCaptureMechanics.h"
#include "Core/EditorViewport/UeAgentViewportViewMode.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentViewportGeometry.h"
#include "Async/Async.h"
#include "Containers/BitArray.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/PlatformTime.h"
#include "LevelEditorViewport.h"
#include "Engine/World.h"
#include "CoreGlobals.h"
#include "Misc/Paths.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    class FViewportDepthProbe::FImpl
    {
    public:
        FLevelEditorViewportClient& Client;
        TWeakObjectPtr<UWorld> World;
        FVector Eye;
        FRotator Rotation,Expected;
        float FOV;
        FViewportTemporalView Base;
        FIntPoint Size;
        TArray<TArray<FColor>> Frames;
        TArray<FViewportTemporalView> Views;
        TArray<TSharedPtr<FJsonValue>> Records;
        TSharedRef<TAtomic<bool>,ESPMode::ThreadSafe> Stop=MakeShared<TAtomic<bool>,ESPMode::ThreadSafe>(false);
        TFuture<SceneAnalysis::FViewportGeometryResult> Future;
        SceneAnalysis::FViewportGeometryResult Geometry;
        TSharedPtr<FJsonObject> Report=MakeShared<FJsonObject>(),Compact=MakeShared<FJsonObject>();
        double Started=FPlatformTime::Seconds(),ReadSeconds=0,AnalysisSeconds=0,YawDegrees=0;
        uint64 LastFrame=GFrameCounter;
        int32 Pose=0,Warmup=0;
        bool bDone=false,bAborted=false,bOwnCamera=true,bPixelComparable=true;
        FString AbortReason;

        FImpl(FLevelEditorViewportClient& InClient,const FViewportTemporalView& InBase,const TArray<FColor>& Pixels,FIntPoint InSize,bool bStationaryComparable)
            :Client(InClient),World(InClient.GetWorld()),Eye(Client.GetViewLocation()),Rotation(Client.GetViewRotation()),Expected(Rotation),FOV(Client.ViewFOV),Base(InBase),Size(InSize)
        {
            Frames.Add(Pixels);Views.Add(Base);
            bPixelComparable=bStationaryComparable;Report->SetBoolField(TEXT("stationary_window_comparable"),bStationaryComparable);
            Report->SetBoolField(TEXT("primary_return_A"),false);
            auto BaseRecord=Base.ToJson();BaseRecord->SetStringField(TEXT("pose"),TEXT("A0"));Records.Add(MakeShared<FJsonValueObject>(BaseRecord));
            const double Focal=Base.OutputRect.Width()*.5*FMath::Abs(Base.ProjectionNoJitter.M[0][0]);
            YawDegrees=FMath::RadiansToDegrees(FMath::Atan(1.0/FMath::Max(1.0,Focal)));
            if(!Base.IsBound() || !Client.IsPerspective() || Size.X<=0 || Size.Y<=0)
            {bAborted=true;AbortReason=TEXT("actual_perspective_view_unavailable");return;}
            if(!FVector(Base.ViewMatrix.Inverse().GetOrigin()).Equals(Eye,1e-3))
            {bAborted=true;AbortReason=TEXT("actual_view_eye_does_not_match_controllable_viewport");return;}
            auto Snapshot=SceneAnalysis::CaptureViewportGeometry(*Client.GetWorld(),Eye,Base.ViewMatrix*Base.ProjectionNoJitter,Client.IsInGameView());
            Future=Async(EAsyncExecution::ThreadPool,[Snapshot=MoveTemp(Snapshot),Flag=Stop]() mutable
            {return SceneAnalysis::AnalyzeViewportGeometry(MoveTemp(Snapshot),[Flag](){return Flag->Load();});});
            if(int64(Pixels.Num())*sizeof(FColor)*6>128ll*1024*1024
                || !UeAgentViewportViewMode::IsFinalLitCompositionViewMode(Client.GetViewMode()))
            {
                Pose=5;bPixelComparable=false;AbortReason=TEXT("camera_sampling_skipped_nonlit_or_128MiB_pixel_budget");
            }
        }

        bool CameraMatches() const
        {
            return WorldViewportMechanics::GetPreferredLevelViewportClient()==&Client
                && World.IsValid() && Client.GetWorld()==World.Get()
                && Client.GetViewLocation().Equals(Eye,1e-6) && Client.GetViewRotation().Equals(Expected,1e-6)
                && FMath::IsNearlyEqual(Client.ViewFOV,FOV,1e-6f);
        }
        void RestoreCamera()
        {
            if(!bOwnCamera)return;
            if(CameraMatches()){Client.SetViewRotation(Rotation);Client.Invalidate();Expected=Rotation;}
            else {AbortReason=TEXT("user_camera_changed_not_restored");bAborted=true;}
            bOwnCamera=false;
        }
        void Abort(const FString& Reason)
        {
            bAborted=true;AbortReason=Reason;Stop->Store(true);RestoreCamera();
        }
        void SetPose(int32 Next)
        {
            Pose=Next;Warmup=0;
            const double Angle=Pose==1?YawDegrees:Pose==3?-YawDegrees:0;
            Expected=(Rotation.Quaternion()*FQuat(FVector::UpVector,FMath::DegreesToRadians(Angle))).Rotator();
            Client.SetViewRotation(Expected);Client.Invalidate();
        }
        bool Comparable(const FViewportTemporalView& View) const
        {
            auto AtBase=View;AtBase.ViewMatrix=Base.ViewMatrix;
            return AtBase.IsComparableTo(Base) && View.Jitter.IsNearlyZero()
                && Base.Jitter.IsNearlyZero() && !View.bExternalTemporalUpscaler && View.AntiAliasingMethod<=1;
        }

        void AnalyzePixels()
        {
            const double Start=FPlatformTime::Seconds();
            Report->SetBoolField(TEXT("pixel_comparable"),bPixelComparable && Frames.Num()==6 && !bAborted);
            if(!bPixelComparable || Frames.Num()!=6 || bAborted || !Geometry.Details)return;
            const auto Rect=Base.OutputRect;
            TBitArray<> GeometryMask(false,Size.X*Size.Y);
            const TArray<TSharedPtr<FJsonValue>>* Facts=nullptr;
            if(Geometry.Details->TryGetArrayField(TEXT("facts"),Facts))for(const auto& FV:*Facts)
            {
                const auto Fact=FV->AsObject();
                bool Reliable=false;Fact->TryGetBoolField(TEXT("reliable_static_surface"),Reliable);
                if(Fact->GetStringField(TEXT("assessment"))!=TEXT("exterior_mesh_overlap_confirmed_not_pixel_cause")
                    && !(Reliable && Fact->GetStringField(TEXT("kind"))==TEXT("near_coplanar_overlap")))continue;
                for(const auto& RV:Fact->GetArrayField(TEXT("regions")))
                {
                    auto Region=RV->AsObject();TArray<TArray<FVector2d>> Polygons;
                    auto Project=[&](const TArray<TSharedPtr<FJsonValue>>& Points)
                    {
                        TArray<FVector2d> P;
                        for(const auto& V:Points)
                        {
                            const auto& C=V->AsArray();const FVector4d W(C[0]->AsNumber(),C[1]->AsNumber(),C[2]->AsNumber(),1);
                            const auto Clip=(Base.ViewMatrix*Base.ProjectionNoJitter).TransformFVector4(W);
                            if(Clip.W<=0)return TArray<FVector2d>();
                            P.Add(FVector2d(Rect.Min.X+(Clip.X/Clip.W+1)*.5*Rect.Width(),Rect.Min.Y+(1-Clip.Y/Clip.W)*.5*Rect.Height()));
                        }
                        return P;
                    };
                    Polygons.Add(Project(Region->GetArrayField(TEXT("outer_world_cm"))));
                    for(const auto& H:Region->GetArrayField(TEXT("holes_world_cm")))Polygons.Add(Project(H->AsArray()));
                    if(Polygons[0].Num()<3)continue;
                    FBox2d Box(ForceInit);for(const auto& P:Polygons[0])Box+=P;
                    auto Inside=[](const TArray<FVector2d>& P,const FVector2d& V)
                    {
                        bool In=false;for(int32 I=0,J=P.Num()-1;I<P.Num();J=I++)if((P[I].Y>V.Y)!=(P[J].Y>V.Y)
                            && V.X<(P[J].X-P[I].X)*(V.Y-P[I].Y)/(P[J].Y-P[I].Y)+P[I].X)In=!In;return In;
                    };
                    for(int32 Y=FMath::Max(Rect.Min.Y,int32(FMath::FloorToDouble(Box.Min.Y)));Y<FMath::Min(Rect.Max.Y,int32(FMath::CeilToDouble(Box.Max.Y)));++Y)
                        for(int32 X=FMath::Max(Rect.Min.X,int32(FMath::FloorToDouble(Box.Min.X)));X<FMath::Min(Rect.Max.X,int32(FMath::CeilToDouble(Box.Max.X)));++X)
                        {
                            const FVector2d P(X+.5,Y+.5);bool In=Inside(Polygons[0],P);
                            for(int32 H=1;H<Polygons.Num() && In;++H)if(Inside(Polygons[H],P))In=false;
                            if(In)GeometryMask[Y*Size.X+X]=true;
                        }
                }
            }
            // Fixed-eye rotation admits a depth-independent ray mapping. No motion
            // residual is called a z-fight classifier; stationary/return-A changes
            // form a per-pixel noise envelope and normal projection is registered.
            const auto Inverse=(Base.ViewMatrix*Base.ProjectionNoJitter).Inverse();
            auto Difference=[](const FColor& A,const FVector3d& B){return FMath::Max3(FMath::Abs(A.R-B.X),FMath::Abs(A.G-B.Y),FMath::Abs(A.B-B.Z));};
            auto RGB=[](const FColor& C){return FVector3d(C.R,C.G,C.B);};
            int32 Witness=0,Valid=0;
            int32 PoseHits[2]={0,0};
            for(int32 Y=Rect.Min.Y;Y<Rect.Max.Y;++Y)for(int32 X=Rect.Min.X;X<Rect.Max.X;++X)
            {
                const int32 I=Y*Size.X+X;if(!GeometryMask[I])continue;
                FVector4d W=Inverse.TransformFVector4(FVector4d(2*(X+.5-Rect.Min.X)/Rect.Width()-1,1-2*(Y+.5-Rect.Min.Y)/Rect.Height(),1,1));
                if(FMath::Abs(W.W)<1e-12)continue;W/=W.W;
                const double Envelope=FMath::Max3(Difference(Frames[0][I],RGB(Frames[1][I])),Difference(Frames[0][I],RGB(Frames[3][I])),Difference(Frames[0][I],RGB(Frames[5][I])));
                bool Hit=false,AllValid=true,Hits[2]={false,false};
                for(int32 K=0;K<2;++K)
                {
                    const int32 F=K==0?2:4;const auto Clip=(Views[F].ViewMatrix*Views[F].ProjectionNoJitter).TransformFVector4(W);
                    if(!FMath::IsFinite(Clip.W) || Clip.W<=0){AllValid=false;continue;}
                    const double U=Rect.Min.X+(Clip.X/Clip.W+1)*.5*Rect.Width()-.5,V=Rect.Min.Y+(1-Clip.Y/Clip.W)*.5*Rect.Height()-.5;
                    const int32 SX=FMath::FloorToInt(U),SY=FMath::FloorToInt(V);
                    if(SX<Rect.Min.X || SY<Rect.Min.Y || SX+1>=Rect.Max.X || SY+1>=Rect.Max.Y){AllValid=false;continue;}
                    const double DX=U-SX,DY=V-SY;
                    const FVector3d Sample=FMath::Lerp(FMath::Lerp(RGB(Frames[F][SY*Size.X+SX]),RGB(Frames[F][SY*Size.X+SX+1]),DX),
                        FMath::Lerp(RGB(Frames[F][(SY+1)*Size.X+SX]),RGB(Frames[F][(SY+1)*Size.X+SX+1]),DX),DY);
                    if(Difference(Frames[0][I],Sample)>FMath::Max(8.0,Envelope+4.0)){Hit=true;Hits[K]=true;}
                }
                if(AllValid){++Valid;if(Hit)++Witness;for(int32 K=0;K<2;++K)if(Hits[K])++PoseHits[K];}
            }
            if(Valid==0)
            {
                Report->SetBoolField(TEXT("pixel_comparable"),false);
                Report->SetStringField(TEXT("pixel_skip_reason"),TEXT("no_comparable_reliable_overlap_or_near_candidate_pixels"));
                AnalysisSeconds=FPlatformTime::Seconds()-Start;return;
            }
            const double Area=100.0*Witness/FMath::Max(1,Rect.Area());
            Report->SetNumberField(TEXT("witness_pixels"),Witness);Report->SetNumberField(TEXT("registered_overlap_pixels"),Valid);
            Report->SetNumberField(TEXT("witness_area_pct"),Area);
            Report->SetNumberField(TEXT("positive_pose_pixels"),PoseHits[0]);Report->SetNumberField(TEXT("negative_pose_pixels"),PoseHits[1]);
            Report->SetStringField(TEXT("pixel_interpretation"),TEXT("registered_pose_response_above_return_A_envelope_within_reliable_mesh_overlap_or_near_candidate; RGB8_max_channel_gt_max(8,envelope+4); not_total_overlap_or_flicker_area_or_proof_of_depth_cause"));
            if(Witness>0)Compact->SetNumberField(TEXT("witness_area_pct"),FMath::RoundToDouble(Area*1000)/1000);
            AnalysisSeconds=FPlatformTime::Seconds()-Start;
        }

        void Finish()
        {
            RestoreCamera();
            if(Future.IsValid())Geometry=Future.Get();
            Compact->SetStringField(TEXT("status"),!Geometry.Details?TEXT("未测"):Geometry.ConfirmedRegions>0?TEXT("网格重叠已证"):Geometry.SuspectedRegions>0?TEXT("疑似"):TEXT("未证实"));
            Compact->SetNumberField(TEXT("regions"),Geometry.ConfirmedRegions);
            const int32 Total=Geometry.Details?int32(Geometry.Details->GetNumberField(TEXT("in_scope_shapes"))):0;
            Compact->SetStringField(TEXT("coverage"),FString::Printf(TEXT("%d/%d局部"),Geometry.AnalyzedShapes,Total)
                +(Geometry.bComplete?TEXT(""):TEXT("·部分未证")));
            Report->SetStringField(TEXT("schema"),TEXT("uai.capture.depth_probe.v1"));
            if(Geometry.Details)Report->SetObjectField(TEXT("geometry"),Geometry.Details);
            Report->SetBoolField(TEXT("camera_restored"),!bAborted && WorldViewportMechanics::GetPreferredLevelViewportClient()==&Client && Client.GetViewRotation().Equals(Rotation,1e-6));
            Report->SetStringField(TEXT("abort_reason"),AbortReason);Report->SetNumberField(TEXT("center_yaw_pixels"),1);
            Report->SetNumberField(TEXT("yaw_degrees"),YawDegrees);Report->SetArrayField(TEXT("frames"),Records);
            AnalyzePixels();
            Report->SetNumberField(TEXT("readback_seconds"),ReadSeconds);Report->SetNumberField(TEXT("pixel_analysis_seconds"),AnalysisSeconds);
            Report->SetNumberField(TEXT("total_seconds"),FPlatformTime::Seconds()-Started);
            int64 Bytes=0;for(const auto& F:Frames)Bytes+=F.GetAllocatedSize();Report->SetNumberField(TEXT("retained_native_pixel_bytes"),double(Bytes));
            Report->SetStringField(TEXT("memory_scope"),TEXT("retained CPU RGB8 inputs only; excludes geometry acceleration, JSON, renderer, GPU and process peak"));
            bDone=true;
        }
    };

    FViewportDepthProbe::FViewportDepthProbe(FLevelEditorViewportClient& Client,const FViewportTemporalView& View,const TArray<FColor>& Pixels,FIntPoint Size,bool bStationaryComparable)
        :Impl(MakeUnique<FImpl>(Client,View,Pixels,Size,bStationaryComparable)){}
    FViewportDepthProbe::~FViewportDepthProbe(){Cancel();}
    void FViewportDepthProbe::Cancel()
    {
        if(!Impl || Impl->bDone)return;
        Impl->Stop->Store(true);Impl->RestoreCamera();
        // Only immutable CPU geometry is in flight. Join before the existing native
        // session reports cleanup complete; cancellation is checked in its inner loops.
        if(Impl->Future.IsValid())Impl->Future.Wait();
    }
    bool FViewportDepthProbe::Tick(FPreparedViewportImage& Prepared,FViewportTemporalObservation& Observation,
        TArray<FColor>& Primary,FIntPoint& Size,TSharedPtr<FJsonObject>& Info)
    {
        auto& S=*Impl;if(S.bDone)return true;
        if(!S.CameraMatches())S.Abort(TEXT("user_camera_changed_not_restored"));
        if(FPlatformTime::Seconds()-S.Started>12)S.Abort(TEXT("probe_time_budget_exceeded"));
        if(S.bAborted || S.Pose>=5)
        {
            if(S.Future.IsValid() && !S.Future.IsReady())return false;
            S.Finish();return true;
        }
        if(S.LastFrame==GFrameCounter)return false;S.LastFrame=GFrameCounter;
        if(S.Warmup++<1){S.Client.Invalidate();return false;}
        Observation.Arm(GFrameCounter);TArray<FColor> Pixels;FIntPoint FrameSize;TSharedPtr<FJsonObject> Capture;
        UE::UAI::Contract::FDiagnostic Error;const double Start=FPlatformTime::Seconds();
        const bool Read=Prepared.ReadFrame(0,Pixels,FrameSize,Capture,Error);S.ReadSeconds+=FPlatformTime::Seconds()-Start;
        const auto View=Observation.CompleteReadback();
        if(!Read || FrameSize!=S.Size){S.Abort(TEXT("probe_readback_failed_or_extent_changed"));return false;}
        const auto InverseView=View.ViewMatrix.Inverse();
        const FVector ActualForward=FVector(InverseView.TransformVector(FVector(0,0,1))).GetSafeNormal();
        if(!View.IsBound() || !FVector(InverseView.GetOrigin()).Equals(S.Eye,1e-3)
            || FVector::DotProduct(ActualForward,S.Expected.Vector())<1-1e-8)
        {S.Abort(TEXT("actual_view_pose_did_not_consume_requested_fixed_eye_rotation"));return false;}
        S.bPixelComparable&=S.Comparable(View);S.Frames.Add(MoveTemp(Pixels));S.Views.Add(View);
        auto Record=View.ToJson();Record->SetNumberField(TEXT("pose"),S.Pose);Record->SetObjectField(TEXT("capture"),Capture);S.Records.Add(MakeShared<FJsonValueObject>(Record));
        if(S.Pose==4)
        {
            Primary=S.Frames.Last();Size=FrameSize;Info=Capture;
            S.Report->SetBoolField(TEXT("primary_return_A"),true);S.Report->SetNumberField(TEXT("primary_frame_index"),S.Frames.Num()-1);
        }
        S.SetPose(S.Pose+1);
        return false;
    }
    TSharedPtr<FJsonObject> FViewportDepthProbe::CompactResult() const{return Impl->Compact;}
    TSharedPtr<FJsonObject> FViewportDepthProbe::Details() const{return Impl->Report;}
    void FViewportDepthProbe::WriteFrameEvidence(const FString& PrimaryPath,int32 FirstAdditionalIndex,TArray<FString>& OutPaths)
    {
        const double Started=FPlatformTime::Seconds();TArray<TSharedPtr<FJsonValue>> Index;
        for(int32 I=0;I<Impl->Frames.Num();++I)
        {
            const FString Path=FPaths::GetBaseFilename(PrimaryPath,false)+FString::Printf(TEXT("_depth_probe_%d.png"),I);
            UE::UAI::Contract::FDiagnostic Error;
            if(!FCaptureImageProcessing::WriteCompressedImage(Impl->Frames[I],Impl->Size,TEXT("png"),100,Path,Error))
            {
                Impl->Report->SetObjectField(TEXT("frame_evidence_error"),Error.ToPublicJson());
                Impl->Compact->RemoveField(TEXT("witness_area_pct"));break;
            }
            auto Row=MakeShared<FJsonObject>();Row->SetNumberField(TEXT("frame_index"),I);
            Row->SetNumberField(TEXT("raw_artifact_index"),FirstAdditionalIndex+OutPaths.Num());
            Row->SetStringField(TEXT("encoding"),TEXT("native_RGB8_lossless_png"));Index.Add(MakeShared<FJsonValueObject>(Row));OutPaths.Add(Path);
        }
        Impl->Report->SetArrayField(TEXT("raw_frames"),Index);
        Impl->Report->SetNumberField(TEXT("frame_encoding_seconds"),FPlatformTime::Seconds()-Started);
        Impl->Report->SetNumberField(TEXT("total_through_evidence_seconds"),FPlatformTime::Seconds()-Impl->Started);
    }
}
