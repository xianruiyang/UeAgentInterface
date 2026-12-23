#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentVelocityTime.h"
#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
namespace UE::UAI::BoneAuthoring::Preview
{
using FMovieReader = Readback::FReader;
void MeasureNativeWindows(FCapture &Data, const TMap<FString, UAnimSequence *> &Movies)
{
	if (!Data.Clips.ContainsByPredicate(
	        [](const auto &Clip) { return !Clip.PlaybackSamples.IsEmpty() || !Clip.CollisionPlayback.IsEmpty(); }))
		return;
	TMap<FString, FMovieReader> Readers;
	for (auto &Clip : Data.Clips)
		if (auto *A = Movies.Find(Clip.Alias))
		{
			auto &R = Readers.Add(Clip.Alias);
			R.SourceBegin = Clip.NativeStart;
			R.Movie = *A;
		}
	for (auto &Clip : Data.Clips)
	{
		if (!Clip.CollisionPlayback.IsEmpty())
		{
			const double Begin = FPlatformTime::Seconds();
			auto *Reader = Readers.Find(Clip.Alias);
			TMap<Collision::FRegionRef, Collision::FRegionPose> Poses;
			TMap<TPair<Collision::FRegionRef, Collision::FRegionRef>, TUniquePtr<Collision::FSurfacePair>> Pairs;
			for (auto &R : Clip.CollisionPlayback)
			{
				// Install retained this very decoder, and the selected surface
				// page was measured on its decoded locals at NativeAt (including
				// the corresponding contact side). A partial read, a recook or
				// a different consumer still needs the native query below.
				if (Reader && Clip.PreviewCoverage && Clip.PreviewCoverage->Compressed && R.CandidateMeasured)
				{
					R.Native=R.Candidate;
					R.Measured=true;
					++Clip.PreviewCoverage->ReusedPairs;
					continue;
				}
				if (!Reader)
				{
					R.Issue = TEXT("Native playback participant is unavailable.");
					continue;
				}
				bool Valid = true;
				for (int S = 0; S < 2 && Valid; ++S)
				{
					auto &Pose = Poses.FindOrAdd(R.Side[S]);
					Valid = R.Skinned[S]
					            ? Pose.Skin(
					                  R.Side[S], R.World[S],
					                  [&](FName Bone, FTransform &CS) { return Reader->Body(Bone, R.NativeAt.Get(R.At), CS); }, R.Issue)
					            : Pose.Rigid(R.Side[S], R.World[S], R.Issue);
				}
				if (!Valid)
					continue;
				auto &Pair = Pairs.FindOrAdd({R.Side[0], R.Side[1]});
				if (!Pair)
					Pair = MakeUnique<Collision::FSurfacePair>(R.Skinned[0] && R.Skinned[1]);
				Collision::FPairSample Measured;
				const auto &A = Poses[R.Side[0]];
				const auto &B = Poses[R.Side[1]];
				const double Tol = FMath::Max(UE_DOUBLE_KINDA_SMALL_NUMBER,
				                              FMath::Max(A.Bounds.GetExtent().GetMax(), B.Bounds.GetExtent().GetMax()) *
				                                  std::numeric_limits<float>::epsilon());
				if (Pair->Sample(A, B, R.At, Tol, false, R.Contacts, Measured, R.Issue))
				{
					R.Native = Collision::Penetration(Measured);
					R.Measured = Measured.Complete;
					if (!R.Measured)
						R.Issue = Measured.Coverage;
				}
			}
			Clip.CollisionReadbackMs += (FPlatformTime::Seconds() - Begin) * 1000.;
		}
		if (Clip.PlaybackSamples.IsEmpty())
			continue;
		const double Start = FPlatformTime::Seconds();
		auto *Local = Readers.Find(Clip.Alias);
		for (const auto &P : Clip.PlaybackSamples)
		{
			auto &W = Clip.Windows[P.Window].Witnesses[P.Witness];
			auto &G = W.Actual.Goals[P.Goal];
			G.Playback.Reset();
			const auto &Def = Clip.PlaybackGoals.FindChecked(G.Source);
			FTransform B0, B1, R0 = P.Reference, R1 = P.OtherReference;
			if (!Local || !Local->Body(Def.Bone, W.At, B0) || !Local->Body(Def.Bone, P.Neighbor, B1))
			{
				G.PlaybackIssue = TEXT("Outside the written native track interval.");
				continue;
			}
			B0 = Def.Anchor * (B0 * P.Component);
			B1 = Def.Anchor * (B1 * P.OtherComponent);
			if (!Def.ReferenceBone.IsNone() && (Def.AuthoredReference.IsEmpty() || P.AuthoredReferenceActive))
			{
				auto *Ref = Def.AuthoredReference.IsEmpty() ? Local : Readers.Find(Def.AuthoredReference);
				FTransform A0, A1;
				if (!Ref || !Ref->Body(Def.ReferenceBone, W.At, A0) || !Ref->Body(Def.ReferenceBone, P.Neighbor, A1))
				{
					G.PlaybackIssue = TEXT("Authored reference playback is unavailable in this interval.");
					continue;
				}
				R0 = Def.ReferenceAnchor * (A0 * (Def.AuthoredReference.IsEmpty() ? P.Component : P.Reference));
				R1 = Def.ReferenceAnchor *
				     (A1 * (Def.AuthoredReference.IsEmpty() ? P.OtherComponent : P.OtherReference));
			}
			const double Dt = P.Neighbor.AsDouble() - W.At.AsDouble();
			if (!Dt)
				continue;
			Motion::FEntryState Entry;
			Entry.Anchor = Solve::Velocity::Body(B0, B1, Dt);
			Entry.NextReference = Solve::Velocity::Body(R0, R1, Dt);
			Models::FUse Use;
			Use.Channel = Def.Channel;
			auto &X = G.Playback.Emplace();
			X.SampleSeconds = Dt;
			X.Velocity = Motion::RelativeRate(Entry, Use, Def.Axes);
			X.SpeedError = (X.Velocity - G.DesiredVelocity).Size();
			X.SpeedDifference = (X.Velocity - G.ActualVelocity).Size();
			const auto Q = (R0.GetRotation().Inverse() * B0.GetRotation()).GetNormalized();
			auto Difference = [&](const FVector4d &Value) {
				if (Def.Channel == TEXT("orientation"))
					return FMath::RadiansToDegrees(
					    Q.AngularDistance(FQuat(Value.X, Value.Y, Value.Z, Value.W).GetNormalized()));
				const bool Scale = Def.Channel == TEXT("scale");
				const auto A = Scale ? B0.GetScale3D() / R0.GetScale3D()
				                     : R0.GetRotation().UnrotateVector(B0.GetTranslation() - R0.GetTranslation());
				FVector E = FVector::ZeroVector;
				for (int J = 0; J < 3; ++J)
					if (Def.Axes & (1 << J))
						E[J] = Scale ? FMath::Loge(A[J] / Value[J]) : A[J] - Value[J];
				return E.Size();
			};
			X.PositionError = Difference(G.DesiredValue);
			X.PositionDifference = Difference(G.ActualValue);
			if (X.Velocity.ContainsNaN() || !FMath::IsFinite(X.PositionError) || !FMath::IsFinite(X.PositionDifference))
			{
				G.Playback.Reset();
				G.PlaybackIssue = TEXT("Native playback has a nonpositive scale or a nonfinite derivative.");
			}
			else
				G.PlaybackIssue.Reset();
		}
		Clip.PlaybackMeasureMs += (FPlatformTime::Seconds() - Start) * 1000.;
	}
	for(auto& Clip : Data.Clips) if(auto* Reader = Readers.Find(Clip.Alias)) Clip.PlaybackLocalReads += Reader->NativeReads;
}
} // namespace UE::UAI::BoneAuthoring::Preview
