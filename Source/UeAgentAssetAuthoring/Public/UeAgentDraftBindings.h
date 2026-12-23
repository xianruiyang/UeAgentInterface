#pragma once

#include "UeAgentAssetEdit.h"

namespace UE::UAI::AssetEdit
{
class IDraftBatchData { public: virtual ~IDraftBatchData()=default; };
/** Only an actual prepared job suspends a command. All continuations and publication run on the game thread. */
class UEAGENTASSETAUTHORING_API FDeferredDraftApply : public TSharedFromThis<FDeferredDraftApply>
{
public:
	using FResult=TSharedRef<FJsonObject>;
	using FNext=TFunction<FResult(FResult)>;
	using FResume=TFunction<FResult(FIssue)>;
	using FWork=TFunction<void(TFunction<bool()>,TFunction<void(FIssue)>)>;
	class UEAGENTASSETAUTHORING_API FScope
	{
	public:
		explicit FScope(FDeferredDraftApply& Request);
		~FScope();
	private:
		FDeferredDraftApply* Previous;
	};
	static FDeferredDraftApply* Current();
	/** The same per-operation token used by the worker remains valid in its
	 * game-thread continuation until the transaction starts publishing. */
	bool IsCancellationRequested() const { return Cancellation && Cancellation(); }
	void Progress(const TCHAR* Phase,double Advanced=-1.,double Total=0.,int64 Attempt=0,int64 Simulated=0);
	TSharedPtr<FJsonObject> ReadProgress(int64& Seen) const;
	void Observe(UObject* Object);
	bool InputChanged() const;
	bool Validate(FIssue& Issue) const;
	void ReleaseObservations();
	void Prepare(FWork Work);
	bool HasWork() const { return bool(Pending); }
	bool ReadyToRun() const { return bool(Pending) && bool(Resume); }
	void ResumeWith(FResume Continuation);
	static FResult Then(FResult Result,FNext Next);
	void Run(TFunction<bool()> Cancelled,TFunction<void(FResult)> Complete);
private:
	struct FObserved;
	TSharedPtr<FObserved> Observed;
	TFunction<bool()> Cancellation;
	mutable FCriticalSection ProgressGuard;
	FString CurrentPhase;
	int64 Revision=0,Trials=0,Steps=0;
	double Completed=-1.,Duration=0.,Reported=0.,PhaseStart=0.,LastAdvance=0.;
	double SecondsPerUnit[5]{};
	int32 RateSamples=0;
	FWork Pending;
	FResume Resume;
};

/** Active during the native preflight of the explicitly selected draft roots. */
class UEAGENTASSETAUTHORING_API FDraftBindings
{
public:
	class UEAGENTASSETAUTHORING_API FScope
	{
	public:
		explicit FScope(FDraftBindings* Bindings);
		~FScope();
	private:
		FDraftBindings* Previous;
	};
	FDraftBindings();
	void Detach();
	~FDraftBindings();
	void Add(const FTarget&,const TSharedPtr<IRootProvider>&);
	static FDraftBindings* Current();
	const FTarget* Selected(const FString& Package) const;
	void Require(const FString& From,const FString& Package);
	void RequestSavedProduct(const FString& Package);
	TSet<FString> TakeSavedProducts();
	TSharedPtr<IDraftBatchData>& Data(FName Domain){return BatchData.FindOrAdd(Domain);}
	// A domain can publish a dependency-ordered subset as one recoverable product.
	TSet<FString> Joined;
	TFunction<void(TConstArrayView<FString>,TMap<FString,FWriteResult>&)> JointCommit;
	void Select(const FString& Package){Owner=Package;}
	void BeginCommit(){bPreview=false;}
	const TSet<FString>& Required(const FString& Package) const;
	const TSet<FString>& Parents(const FString& Package) const;
	/** Resolves object and generated-class references only in the selected native value context. */
	static bool Resolve(const FString& Path,bool Class,bool Parent,FString& Resolved,FIssue& Issue);
	static FString AuthoredPath(const FString& NativePath);
private:
	struct FEntry
	{
		FTarget Target;
		TSharedPtr<IRootProvider> Provider;
		TSharedPtr<IDraftDeclaration> Seed;
	};
	FDraftBindings* Prior=nullptr;
	FString Owner;
	bool bPreview=true;
	TMap<FString,FEntry> Entries;
	TMap<FString,FString> PublicPaths;
	TMap<FString,TSet<FString>> Requires,ParentPackages;
	TSet<FString> Opening, SavedProducts;
	TMap<FName,TSharedPtr<IDraftBatchData>> BatchData;
};
}
