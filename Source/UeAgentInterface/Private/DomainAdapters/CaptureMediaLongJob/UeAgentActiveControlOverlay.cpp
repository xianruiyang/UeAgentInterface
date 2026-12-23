#include "DomainAdapters/CaptureMediaLongJob/UeAgentActiveControlOverlay.h"

#include "Components/SceneCaptureComponent2D.h"
#include "Components/SkeletalMeshComponent.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Dom/JsonObject.h"
#include "CoreGlobals.h"
#include "LevelSequencePlayer.h"
#include "MovieSceneObjectBindingID.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
bool FActiveControlOverlay::Project(ULevelSequencePlayer& Player, const USceneCaptureComponent2D& Camera,
	FIntPoint Size, TConstArrayView<BoneAuthoring::Preview::FActiveControls> Bindings, int32 Sample,
	Contract::FDiagnostic& Error)
{
	// Same +X optical axis, horizontal field of view and overscan as the
	// SceneCapture2D render target, including portrait and rolled cameras.
	const auto Eye = Camera.GetComponentLocation();
	const auto Inverse = Camera.GetComponentQuat().Inverse();
	const double Aspect = double(Size.X) / Size.Y;
	const double Slope = (1. + Camera.Overscan) * FMath::Tan(FMath::DegreesToRadians(.5 * Camera.FOVAngle));
	const double Near = Camera.bOverride_CustomNearClippingPlane ? Camera.CustomNearClippingPlane : GNearClippingPlane;
	for (const auto& Binding : Bindings)
	{
		USkeletalMeshComponent* Mesh = nullptr;
		for (const auto& Anchor : Binding.Anchors)
		{
			if (!Anchor.Samples[Sample]) continue;
			if (!Mesh)
			{
				const auto Objects = Player.GetBoundObjects(FMovieSceneObjectBindingID(Binding.Binding));
				if (Objects.Num() == 1) Mesh = BoneAuthoring::Source::BoundMeshComponent(Objects[0]);
			}
			const int32 Index = IsValid(Mesh) && Mesh->IsRegistered() ? Mesh->GetBoneIndex(Anchor.Bone) : INDEX_NONE;
			if (Index == INDEX_NONE || !Mesh->GetComponentSpaceTransforms().IsValidIndex(Index))
			{
				Error = Contract::FDiagnostic::Failure(TEXT("active_control_unresolved"),
					FString::Printf(TEXT("Cannot locate %s.%s on the playing mesh at sample %d."),
					                *Binding.Alias, *Anchor.Bone.ToString(), Sample), TEXT("sequence_capture"));
				Error.PropertyPath = TEXT("/debug_active_controls");
				return false;
			}
			const auto World = Mesh->GetBoneTransform(Index).TransformPosition(Anchor.Offset);
			const FVector P = Inverse.RotateVector(World - Eye);
			FVector2D UV;
			if (Camera.bUseCustomProjectionMatrix)
			{
				const auto H = Camera.CustomProjectionMatrix.TransformFVector4(FVector4(P.Y, P.Z, P.X, 1.));
				if (H.W <= 0. || H.Z < 0. || H.Z > H.W) { ++Clipped; continue; }
				UV = FVector2D(.5 + .5 * H.X / H.W, .5 - .5 * H.Y / H.W);
			}
			else
			{
				const bool Ortho = Camera.ProjectionType == ECameraProjectionMode::Orthographic;
				const double Width = Ortho ? Camera.OrthoWidth : 2. * Slope * P.X;
				if (P.X < (Ortho ? 0. : Near) || Width <= 0.) { ++Clipped; continue; }
				UV = FVector2D(.5 + P.Y / Width, .5 - P.Z * Aspect / Width);
			}
			if (!(UV.X >= 0. && UV.Y >= 0. && UV.X < 1. && UV.Y < 1.)) { ++Clipped; continue; }
			Dots.Add({UV, Anchor.bLocal});
		}
	}
	return true;
}

void FActiveControlOverlay::Draw(TArray<FColor>& Pixels, FIntPoint Size, FJsonObject& Frame) const
{
	constexpr uint8 Absolute = 1, Local = 2;
	const FColor Yellow(255, 224, 18), Blue(26, 126, 255), Ink(6, 14, 28);
	const double Radius = FMath::Clamp(.0045 * FMath::Min(Size.X, Size.Y), 3., 8.);
	const double Stroke = FMath::Max(1.15, Radius * .28);
	int32 LocalCount = 0;
	TMap<FIntPoint, uint8> Marks;
	for (const auto& Dot : Dots)
	{
		const FIntPoint Center(FMath::FloorToInt(Dot.UV.X * Size.X), FMath::FloorToInt(Dot.UV.Y * Size.Y));
		Marks.FindOrAdd(Center) |= Dot.bLocal ? Local : Absolute;
		LocalCount += Dot.bLocal;
	}
	auto Disc = [&](FIntPoint Center, double R, FColor Color)
	{
		const int32 Reach = FMath::CeilToInt(R + .5);
		for (int32 Y = FMath::Max(0, Center.Y - Reach); Y <= FMath::Min(Size.Y - 1, Center.Y + Reach); ++Y)
			for (int32 X = FMath::Max(0, Center.X - Reach); X <= FMath::Min(Size.X - 1, Center.X + Reach); ++X)
			{
				const double Alpha = R + .5 - FMath::Sqrt(double(FMath::Square(X-Center.X) + FMath::Square(Y-Center.Y)));
				if (Alpha <= 0.) continue;
				auto& P = Pixels[Y * Size.X + X];
				if (Alpha >= 1.) { P = Color; continue; }
				auto Mix = [Alpha](int32 A, int32 B) { return uint8(FMath::RoundToInt(A + (B - A) * Alpha)); };
				P = FColor(Mix(P.R, Color.R), Mix(P.G, Color.G), Mix(P.B, Color.B));
			}
	};
	// A dark keyline survives light backgrounds. A coincident world/relative
	// pair gets a blue center and a yellow ring without displacing the anchor.
	for (const auto& Mark : Marks)
		Disc(Mark.Key, Radius + Stroke + (Mark.Value == (Absolute|Local) ? 2. : 0.), Ink);
	for (const auto& Mark : Marks)
		if (Mark.Value == Local) Disc(Mark.Key, Radius, Blue);
	for (const auto& Mark : Marks)
	{
		if (Mark.Value == Absolute) Disc(Mark.Key, Radius, Yellow);
		if (Mark.Value == (Absolute|Local))
		{
			Disc(Mark.Key, Radius + 2., Yellow);
			Disc(Mark.Key, Radius * .78 + .8, Ink);
			Disc(Mark.Key, Radius * .78, Blue);
		}
	}
	auto Counts = MakeShared<FJsonObject>();
	Counts->SetNumberField(TEXT("world"), Dots.Num() - LocalCount);
	Counts->SetNumberField(TEXT("local"), LocalCount);
	Counts->SetNumberField(TEXT("clipped"), Clipped);
	Frame.SetObjectField(TEXT("active_control_counts"), Counts);
}
}
