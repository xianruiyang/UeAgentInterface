#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Misc/FrameRate.h"

namespace UE::UAI::BoneAuthoring::Input
{
/** Reduced, signed rational. Seconds are the common coordinate; frame grids use the same arithmetic. */
struct FRational
{
	int64 Numerator = 0;
	int64 Denominator = 1;
	static bool Decimal(double Value, FRational& Out);
	bool Scale(int32 Multiply, int32 Divide, FRational& Out) const;
	bool Add(const FRational& Other, FRational& Out) const;
	bool operator==(const FRational&) const = default;
	bool operator<(const FRational& R) const;
	bool operator<=(const FRational& R) const { return !(R < *this); }
	bool operator>(const FRational& R) const { return R < *this; }
	bool operator>=(const FRational& R) const { return !(*this < R); }
	double AsDouble() const { return double(Numerator) / Denominator; }
	bool ToNativeFrame(FFrameTime& Out) const;
	friend uint32 GetTypeHash(const FRational& T)
	{
		return HashCombine(GetTypeHash(T.Numerator), GetTypeHash(T.Denominator));
	}
};
struct FTimeWindow
{
	FRational Begin, End;
	bool Contains(const FRational& T) const { return Begin <= T && T < End; }
	bool ContainsLeftLimit(const FRational& T) const { return Begin < T && T <= End; }
};
struct FSequenceClock
{
	FFrameRate Display, Tick;
	bool Read(const TSharedPtr<FJsonValue>& Value, const FJsonObject* Events, FRational& Seconds, FString& Error) const;
	bool AtRate(const FRational& Seconds, const FFrameRate& Rate, FRational& Frame) const;
	/** Nearest strictly earlier/later native ticks inside the playable window, for measured boundary inputs. */
	void AdjacentTicks(const FRational& Seconds, const TRange<FFrameNumber>& Playback, TOptional<FRational>& Before,
	                   TOptional<FRational>& After) const;
};
} // namespace UE::UAI::BoneAuthoring::Input
