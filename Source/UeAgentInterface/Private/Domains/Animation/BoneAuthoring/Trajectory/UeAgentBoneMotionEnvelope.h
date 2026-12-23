#pragma once
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMotionLimits.h"

namespace UE::UAI::BoneAuthoring::Motion
{
enum class ELimitStatus : uint8
{
	Within,
	Exceeded,
	Unconfirmed
};
struct FLimitReport
{
	FLimits Limits;
	ELimitStatus Status = ELimitStatus::Within;
	ELimit Field = ELimit::Speed;
	int Piece = INDEX_NONE, Intervals = 0, Adjustments = 0, GeometryBuilds = 0, GeometryReuses = 0;
	double Begin = 0., End = 0., Arc = 0., Actual = 0., Cap = 0.;
	double Peaks[int(ELimit::Count)]{};
	double PrepareMs = 0., CheckMs = 0., NormalUpper = 0.;
	FString Reason;
	bool Left = false, Corner = false;
};
struct FCurvatureCell
{
	double Center = 0., LowArc = 0., HighArc = 0., CurvatureUpper = 0.;
};
struct FCurvatureSpan
{
	const FPathPiece *Path = nullptr;
	FVector Second0 = FVector::ZeroVector, Third = FVector::ZeroVector;
	double DistanceScale = 1.;
	bool Angular = false, Straight = false;
	mutable TMap<TPair<double, double>, FCurvatureCell> Cells;
};
struct FTimingExtrema
{
	TArray<double, TInlineAllocator<6>> SpeedTimes;
};
struct FEnvelope
{
	const Models::FCandidate &Path;
	FLimits Limits;
	TArray<FCurvatureSpan> Geometry;
	TArray<double> Corners;
	double PrepareMs = 0.;
	FEnvelope(const Models::FCandidate &In, const FLimits &Settings);
	FLimitReport Check(const FTimeLaw &Law, int IntervalBudget = 512) const;
	void CheckCurvature(const FTimeLaw &Law, TConstArrayView<FTimingExtrema> Extrema, int Budget,
	                    FLimitReport &Report) const;
};
bool MotionLimits(const Models::FOperation &Op, TOptional<FLimits> &Out, AssetEdit::FIssue &Issue);
bool RestDistance(double Duration, double Distance, bool FixedRest, const FLimits &Limits, TOptional<double> Peak,
                  FLimitReport &Out);
void ReportValue(FLimitReport &Report, ELimit Field, int Piece, double T, double Arc, double Value, bool Left = false);
bool LimitIssue(const Models::FOperation &Op, const FLimitReport &Report, const FString &Detail,
                AssetEdit::FIssue &Issue);
bool VerifyProviderLimits(const Models::FOperation &Op, Models::FCandidate &Candidate, AssetEdit::FIssue &Issue);
// Constant scalar normal acceleration for a unit tangent changing by Curvature per arc unit.
inline double NormalAcceleration(double Curvature, double Speed)
{
	return Curvature * Speed * Speed;
}
} // namespace UE::UAI::BoneAuthoring::Motion
