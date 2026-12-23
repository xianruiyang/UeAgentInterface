#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneResponseCalibration.h"
#include <cmath>
#include "Misc/ScopeExit.h"
#include <limits>
namespace UE::UAI::BoneAuthoring::Solve::Follow
{
const FResponseRates &FResponseCache::Resolve(const FResponseKey &Key)
{
	if (const auto *Cached = Entries.Find(Key))
	{
		++Hits;
		return *Cached;
	}
	const double Started=FPlatformTime::Seconds();
	ON_SCOPE_EXIT {BuildMs+=(FPlatformTime::Seconds()-Started)*1000.;};
	auto &R = Entries.Add(Key);
	++Builds;
	const auto &Spec = Key.Spec;
	const double H = Key.Step, S = Key.Stiffness;
	if (S <= 0.)
	{
		R.Status = EResponseStatus::Inactive;
		return R;
	}
	const double Rate = S / Spec.Seconds;
	if (Spec.PeakRatio == 0.)
	{
		const double Omega = 5.83392170191739 * Rate;
		R.LinearK = Omega * Omega;
		R.LinearD = 2. * Omega;
		const double Steps = 1. / (H * Rate), Near = std::round(Steps);
		const double Roundoff = 4. * std::numeric_limits<double>::epsilon() * FMath::Max(1., Steps);
		const double N = FMath::Max(1., std::ceil(FMath::IsNearlyEqual(Steps, Near, Roundoff) ? Near : Steps));
		// Work in n*h*omega to retain precision for very small h. The maximum
		// bracket is the one-step critical 2% root, below 100.
		double A = 0., B = 100.;
		if (std::isfinite(N))
		{
			++Bisections;
			for (int J = 0; J < 52; ++J)
			{
				const double X = .5 * (A + B), U = X / N;
				const double LogError = -N * std::log1p(U) + std::log1p(X / (1. + U));
				if (LogError > std::log(.02))
					A = X;
				else
					B = X;
			}
			const double Adjusted = (B / N) / H;
			R.DiscreteK = Adjusted * Adjusted;
			R.DiscreteD = 2. * Adjusted;
		}
	}
	else
	{
		const double Decay = -std::log(Spec.PeakRatio) * Rate, Angular = 2. * UE_PI * Rate;
		R.LinearK = Decay * Decay + Angular * Angular;
		R.LinearD = 2. * Decay;
		const double Theta = H * Angular;
		if (Theta > 0. && Theta < UE_PI && H * Decay < 700.)
		{
			const double Growth = std::exp(H * Decay);
			const double Real = (std::expm1(H * Decay) - 2. * Growth * FMath::Square(std::sin(.5 * Theta))) / H;
			const double Imag = Growth * std::sin(Theta) / H;
			R.DiscreteK = Real * Real + Imag * Imag;
			R.DiscreteD = 2. * Real;
		}
		else
			R.Status = EResponseStatus::Phase;
	}
	if (!(R.LinearK > 0.) || !std::isfinite(R.LinearK) || !std::isfinite(R.LinearD))
		R.Status = EResponseStatus::Unrepresentable;
	else if (R.Status == EResponseStatus::Calibrated &&
	         (!(R.DiscreteK > 0.) || !std::isfinite(R.DiscreteK) || !std::isfinite(R.DiscreteD)))
		R.Status = EResponseStatus::Unrepresentable;
	return R;
}
FResponseAxis FitResponseAxis(const FResponseSetting &Setting, double Mass, double BaseDamping)
{
	FResponseAxis A;
	A.Setting = Setting;
	A.Mass = Mass;
	A.BaseDamping = BaseDamping;
	A.Status = Setting.Rates.Status;
	const auto &R = Setting.Rates;
	if (A.Status == EResponseStatus::Inactive || A.Status == EResponseStatus::Unrepresentable)
		return A;
	if (A.Status == EResponseStatus::Calibrated && Mass * R.DiscreteD < BaseDamping)
		A.Status = EResponseStatus::BaseDamping;
	const bool Exact = A.Status == EResponseStatus::Calibrated;
	A.K = Mass * (Exact ? R.DiscreteK : R.LinearK);
	A.AddedDamping = FMath::Max(0., Mass * (Exact ? R.DiscreteD : R.LinearD) - BaseDamping);
	if (!std::isfinite(A.K) || !std::isfinite(A.AddedDamping))
	{
		A.K = A.AddedDamping = 0.;
		A.Status = EResponseStatus::Unrepresentable;
	}
	if (A.Status != EResponseStatus::Unrepresentable && Mass > 0.)
	{
		const double H = Setting.Key.Step, Drag = H * (BaseDamping + A.AddedDamping) / Mass,
		             Spring = H * (H * A.K / Mass), Den = 1. + Drag + Spring;
		const double Center = (1. + .5 * Drag) / Den, Disc = (.25 * Drag * Drag - Spring) / (Den * Den);
		const double Delta = std::sqrt(std::abs(Disc));
		A.PoleRealA = Center;
		A.PoleRealB = Center;
		if (Disc < 0.)
			A.PoleImag = Delta;
		else
		{
			A.PoleRealA += Delta;
			A.PoleRealB -= Delta;
		}
	}
	return A;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Follow
