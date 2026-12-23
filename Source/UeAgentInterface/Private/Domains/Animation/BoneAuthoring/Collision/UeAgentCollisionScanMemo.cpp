#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScanMemo.h"
#include "Misc/ScopeLock.h"

namespace UE::UAI::BoneAuthoring::Collision
{
namespace
{
constexpr int64 MaxBytes = 2 * 1024 * 1024;
template <class T> bool Exact(const TArray<T> &A, const TArray<T> &B)
{
	return A.Num() == B.Num() && (A.IsEmpty() || FMemory::Memcmp(A.GetData(), B.GetData(), A.Num() * sizeof(T)) == 0);
}
struct FTopology
{
	TArray<FVector3f> Rest;
	TArray<AnimationSurface::FFace> Faces;
	TArray<int> Weld;
	bool SkipShared = false;
	int64 Bytes() const
	{
		return sizeof(*this) + Rest.GetAllocatedSize() + Faces.GetAllocatedSize() + Weld.GetAllocatedSize();
	}
};
struct FSample
{
	double Tol = 0.;
	bool Missing = false;
	TArray<FVector3f> Points;
	AnimationSurface::FPairFeatures Features;
};
struct FPair
{
	TSharedPtr<const FTopology> Shape;
	TMap<Input::FRational, FSample> Samples;
	int64 ArrayBytes = 0;
};
} // namespace
struct FScanMemo::FData
{
	TMap<FIntPoint, FPair> Pairs;
	int64 Bytes = 0;
};
struct FScanMemo::FState
{
	FString Owner;
	TSharedPtr<const FData> Previous;
	TSharedRef<FData> Next = MakeShared<FData>();
	TSet<FIntPoint> Compatible;
	struct FHistory
	{
		FCriticalSection Lock;
		TArray<TPair<FString, TSharedPtr<const FData>>> Last;
	};
	static FHistory &History()
	{
		static FHistory Data;
		return Data;
	}
};
FScanMemo::FScanMemo(FString InOwner) : State(MakeUnique<FState>())
{
	State->Owner = MoveTemp(InOwner);
	auto &History = FState::History();
	FScopeLock Lock(&History.Lock);
	if (auto *Entry = History.Last.FindByPredicate([&](const auto &R) { return R.Key == State->Owner; }))
		State->Previous = Entry->Value;
}
FScanMemo::~FScanMemo() = default;
bool FScanMemo::Bind(FIntPoint Key, const TArray<FVector3f> &Rest, const TArray<AnimationSurface::FFace> &Faces,
                     const TArray<int> &Weld, bool SkipShared)
{
	auto &Next = *State->Next;
	State->Compatible.Remove(Key);
	// A shape replacement within a single scene request gets a fresh comparison at its next publication.
	if (Next.Pairs.Contains(Key))
		return false;
	const int64 ShapeBytes = sizeof(FTopology) + Rest.Num() * sizeof(FVector3f) +
	                         Faces.Num() * sizeof(AnimationSurface::FFace) + Weld.Num() * sizeof(int);
	if (Next.Bytes + ShapeBytes + 1024 > MaxBytes)
		return false;
	const int64 PreviousMapBytes = Next.Pairs.GetAllocatedSize();
	TSharedPtr<const FTopology> Shape;
	if (const auto *Old = State->Previous ? State->Previous->Pairs.Find(Key) : nullptr)
	{
		const auto &S = *Old->Shape;
		const double Start = FPlatformTime::Seconds();
		if (S.SkipShared == SkipShared && Exact(S.Rest, Rest) && Exact(S.Faces, Faces) && Exact(S.Weld, Weld))
		{
			Shape = Old->Shape;
			State->Compatible.Add(Key);
		}
		CompareMs += (FPlatformTime::Seconds() - Start) * 1000.;
	}
	if (!Shape)
	{
		auto NewShape = MakeShared<FTopology>();
		NewShape->Rest = Rest;
		NewShape->Faces = Faces;
		NewShape->Weld = Weld;
		NewShape->SkipShared = SkipShared;
		Shape = NewShape;
	}
	auto &Pair = Next.Pairs.Add(Key);
	Pair.Shape = Shape;
	Next.Bytes += Shape->Bytes() + Next.Pairs.GetAllocatedSize() - PreviousMapBytes;
	return true;
}
bool FScanMemo::Find(FIntPoint Pair, Input::FRational At, const TArray<FVector3f> &Points, double Tol,
                     AnimationSurface::FPairFeatures &Features, bool &Missing)
{
	if (!State->Compatible.Contains(Pair))
		return false;
	const auto *S = State->Previous->Pairs.FindChecked(Pair).Samples.Find(At);
	if (!S || S->Tol != Tol || S->Points.Num() != Points.Num())
		return false;
	const double Start = FPlatformTime::Seconds();
	++Probes;
	const bool Match = Exact(Points, S->Points);
	ComparedBytes += int64(Points.Num()) * sizeof(FVector3f);
	CompareMs += (FPlatformTime::Seconds() - Start) * 1000.;
	if (!Match)
		return false;
	Features = S->Features;
	Missing = S->Missing;
	++Matches;
	return true;
}
void FScanMemo::Store(FIntPoint Key, Input::FRational At, const TArray<FVector3f> &Points, double Tol,
                      const AnimationSurface::FPairFeatures &Features, bool Missing)
{
	auto &Next = *State->Next;
	auto *Pair = Next.Pairs.Find(Key);
	if (!Pair || Pair->Samples.Contains(At))
		return;
	const int64 Size =
	    int64(Points.Num()) * sizeof(FVector3f) + int64(Features.Hits.Num()) * sizeof(AnimationSurface::FPairFeature);
	// Reserve the actual sample map capacity growth; never create a candidate entry that cannot be retained.
	const int64 PreviousMapBytes = Pair->Samples.GetAllocatedSize();
	if (Next.Bytes + Size + sizeof(FSample) + 1024 > MaxBytes)
		return;
	auto &Sample = Pair->Samples.Add(At);
	Sample.Tol = Tol;
	Sample.Points = Points;
	Sample.Features = Features;
	Sample.Missing = Missing;
	const int64 Payload = Sample.Points.GetAllocatedSize() + Sample.Features.Hits.GetAllocatedSize();
	Pair->ArrayBytes += Payload;
	Next.Bytes += Payload + Pair->Samples.GetAllocatedSize() - PreviousMapBytes;
	++Entries;
}
void FScanMemo::Publish()
{
	auto &Next = *State->Next;
	Bytes = sizeof(FData) + Next.Pairs.GetAllocatedSize();
	for (const auto &Pair : Next.Pairs)
		Bytes += Pair.Value.Shape->Bytes() + Pair.Value.Samples.GetAllocatedSize() + Pair.Value.ArrayBytes;
	if (!Entries || Bytes > MaxBytes)
		return;
	auto &History = FState::History();
	FScopeLock Lock(&History.Lock);
	History.Last.RemoveAll([&](const auto &X) { return X.Key == State->Owner; });
	if (History.Last.Num() >= 2)
		History.Last.RemoveAt(0);
	History.Last.Emplace(State->Owner, State->Next);
}
} // namespace UE::UAI::BoneAuthoring::Collision
