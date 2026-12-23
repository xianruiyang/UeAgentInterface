#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"
#include <charconv>
#include <numeric>

namespace UE::UAI::BoneAuthoring::Input
{
namespace
{
bool Times(int64 A, int64 B, int64& Out)
{
	if (B <= 0 || A > MAX_int64 / B || A < -MAX_int64 / B)
		return false;
	Out = A * B;
	return true;
}
// Euclid's quotients compare fractions without overflowing a cross product.
bool LessPositive(uint64 A, uint64 B, uint64 C, uint64 D)
{
	bool Reverse = false;
	for (;;)
	{
		const uint64 X = A / B, Y = C / D;
		if (X != Y)
			return Reverse ? X > Y : X < Y;
		const uint64 R = A % B, S = C % D;
		if (!R || !S)
			return R != S && (Reverse ? S == 0 : R == 0);
		A = B;
		B = R;
		C = D;
		D = S;
		Reverse = !Reverse;
	}
}
bool ReadInteger(const FString& S, int32& Out)
{
	if (S.IsEmpty())
		return false;
	const bool Negative = S[0] == '-';
	int32 I = Negative || S[0] == '+' ? 1 : 0;
	if (I == S.Len())
		return false;
	int64 Value = 0;
	const int64 Limit = Negative ? -int64(MIN_int32) : MAX_int32;
	for (; I < S.Len(); ++I)
	{
		if (S[I] < '0' || S[I] > '9')
			return false;
		Value = Value * 10 + (S[I] - '0');
		if (Value > Limit)
			return false;
	}
	Out = int32(Negative ? -Value : Value);
	return true;
}
} // namespace
bool FRational::Decimal(double Value, FRational& Out)
{
	if (!FMath::IsFinite(Value))
		return false;
	// Public HJSON numbers arrive as doubles. Use the shortest decimal that round-trips.
	char Buffer[64];
	auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value, std::chars_format::general);
	if (Result.ec != std::errc{})
		return false;
	const char* P = Buffer;
	const char* End = Result.ptr;
	const bool Negative = *P == '-';
	if (Negative)
		++P;
	int64 N = 0, D = 1;
	int Exp = 0;
	bool Fraction = false;
	while (P < End && *P != 'e' && *P != 'E')
	{
		if (*P == '.')
		{
			Fraction = true;
			++P;
			continue;
		}
		const int Digit = *P++ - '0';
		if (Digit < 0 || Digit > 9 || N > (MAX_int64 - Digit) / 10)
			return false;
		N = N * 10 + Digit;
		if (Fraction)
			--Exp;
	}
	if (P < End)
	{
		++P;
		if (P < End && *P == '+')
			++P;
		int E = 0;
		auto Parsed = std::from_chars(P, End, E);
		if (Parsed.ec != std::errc{} || Parsed.ptr != End)
			return false;
		Exp += E;
	}
	while (Exp < 0 && N && N % 10 == 0)
	{
		N /= 10;
		++Exp;
	}
	// Cancel decimal factors before forming the denominator.
	int Twos = FMath::Max(-Exp, 0), Fives = Twos;
	while (Twos && N % 2 == 0)
	{
		N /= 2;
		--Twos;
	}
	while (Fives && N % 5 == 0)
	{
		N /= 5;
		--Fives;
	}
	for (int I = 0; I < Twos; ++I)
		if (!Times(D, 2, D))
			return false;
	for (int I = 0; I < Fives; ++I)
		if (!Times(D, 5, D))
			return false;
	for (int I = 0; I < Exp; ++I)
		if (!Times(N, 10, N))
			return false;
	Out = {Negative ? -N : N, D};
	return true;
}
bool FRational::Scale(int32 Multiply, int32 Divide, FRational& Out) const
{
	if (Multiply <= 0 || Divide <= 0 || Denominator <= 0)
		return false;
	const int64 G = std::gcd(Multiply, Divide);
	int64 M = Multiply / G, V = Divide / G;
	const int64 A = std::gcd(Numerator, V), B = std::gcd(Denominator, M);
	int64 N, D;
	if (!Times(Numerator / A, M / B, N) || !Times(Denominator / B, V / A, D))
		return false;
	Out = {N, D};
	return true;
}
bool FRational::operator<(const FRational& R) const
{
	if ((Numerator < 0) != (R.Numerator < 0))
		return Numerator < 0;
	return Numerator < 0 ? LessPositive(-R.Numerator, R.Denominator, -Numerator, Denominator)
	                     : LessPositive(Numerator, Denominator, R.Numerator, R.Denominator);
}
bool FRational::Add(const FRational& R, FRational& Out) const
{
	const int64 G = std::gcd(Denominator, R.Denominator);
	int64 A, B, D;
	if (!Times(Numerator, R.Denominator / G, A) || !Times(R.Numerator, Denominator / G, B))
		return false;
	if ((B > 0 && A > MAX_int64 - B) || (B < 0 && A < -MAX_int64 - B))
		return false;
	const int64 N = A + B;
	const int64 Reduce = std::gcd(N, G);
	if (!Times(Denominator / G, R.Denominator / Reduce, D))
		return false;
	Out = {N / Reduce, D};
	return true;
}
bool FRational::ToNativeFrame(FFrameTime& Out) const
{
	int64 I = Numerator / Denominator, R = Numerator % Denominator;
	if (R < 0)
	{
		--I;
		R += Denominator;
	}
	if (I < MIN_int32 || I > MAX_int32 || (I == MAX_int32 && R))
		return false;
	Out = FFrameTime(FFrameNumber(int32(I)), FMath::Min(float(double(R) / Denominator), FFrameTime::MaxSubframe));
	return true;
}
bool FSequenceClock::AtRate(const FRational& Seconds, const FFrameRate& Rate, FRational& Frame) const
{
	return Seconds.Scale(Rate.Numerator, Rate.Denominator, Frame);
}
void FSequenceClock::AdjacentTicks(const FRational& Seconds, const TRange<FFrameNumber>& Playback,
                                   TOptional<FRational>& Before, TOptional<FRational>& After) const
{
	Before.Reset();
	After.Reset();
	FRational F;
	if (!AtRate(Seconds, Tick, F))
		return;
	int64 Whole = F.Numerator / F.Denominator;
	const int64 Remainder = F.Numerator % F.Denominator;
	if (Remainder < 0)
		--Whole;
	auto Convert = [&](int64 N, TOptional<FRational>& Out) {
		FRational T;
		if (N >= MIN_int32 && N <= MAX_int32 && Playback.Contains(FFrameNumber(int32(N))) &&
		    FRational{N, 1}.Scale(Tick.Denominator, Tick.Numerator, T))
			Out = T;
	};
	Convert(Remainder ? Whole : Whole - 1, Before);
	Convert(Whole + 1, After);
}
bool FSequenceClock::Read(const TSharedPtr<FJsonValue>& Value, const FJsonObject* Events, FRational& Seconds,
                          FString& Error) const
{
	if (!Value || !Display.IsValid() || !Tick.IsValid())
	{
		Error = TEXT("Missing time or invalid Sequence rate.");
		return false;
	}
	if (Value->Type == EJson::Object)
	{
		auto O = Value->AsObject();
		FString Name;
		if (O->Values.Num() == 1 && O->TryGetStringField(TEXT("event"), Name) && Events)
		{
			auto Event = Events->TryGetField(Name);
			if (!Event)
			{
				Error = TEXT("Shared event does not exist: ") + Name;
				return false;
			}
			return Read(Event, nullptr, Seconds, Error);
		}
		int32 K;
		if (O->Values.Num() == 1 && O->TryGetStringField(TEXT("tick"), Name) && ReadInteger(Name, K) &&
		    FRational{K, 1}.Scale(Tick.Denominator, Tick.Numerator, Seconds))
			return true;
	}
	if (Value->Type == EJson::Number)
	{
		FRational Frames, Ticks;
		FFrameTime Native;
		if (FRational::Decimal(Value->AsNumber(), Frames) && Frames.Scale(Display.Denominator, Display.Numerator, Seconds) &&
		    AtRate(Seconds, Tick, Ticks) && Ticks.ToNativeFrame(Native))
			return true;
	}
	Error = TEXT("Time must be a representable decimal frame, integer native tick, or known event.");
	return false;
}
} // namespace UE::UAI::BoneAuthoring::Input
