#include "UeAgentDraftBindings.h"
#include "Misc/PackageName.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "HAL/FileManager.h"

namespace UE::UAI::AssetEdit
{
namespace
{
	thread_local FDraftBindings* Active=nullptr;
	thread_local FDeferredDraftApply* ActiveRequest=nullptr;
	const TSet<FString> NoDependencies;
}
FDeferredDraftApply::FScope::FScope(FDeferredDraftApply& Request):Previous(ActiveRequest){ActiveRequest=&Request;}
FDeferredDraftApply::FScope::~FScope(){ActiveRequest=Previous;}
FDeferredDraftApply* FDeferredDraftApply::Current(){return ActiveRequest;}
struct FDeferredDraftApply::FObserved
{
	struct FFile {FString Name; FDateTime Modified; int64 Size;};
	TMap<UObject*,TStrongObjectPtr<UObject>> Objects;
	TMap<UPackage*,FFile> Packages;
	TMap<UObject*,FString> Paths;
	FString Changed;
	FDelegateHandle Modification,Property;
	FObserved()
	{
		auto Detect=[this](UObject* Object)
		{
			if(!IsInGameThread() || !Changed.IsEmpty())return;
			for(auto* P=Object;P;P=P->GetOuter())if(Paths.Contains(P)){Changed=Paths[P];break;}
		};
		Modification=FCoreUObjectDelegates::OnObjectModified.AddLambda(Detect);
		Property=FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([Detect](UObject* Object,FPropertyChangedEvent&){Detect(Object);});
	}
	~FObserved()
	{
		FCoreUObjectDelegates::OnObjectModified.Remove(Modification);
		FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(Property);
	}
	void Add(UObject* Object)
	{
		if(!Object || Objects.Contains(Object))return;
		Objects.Add(Object,TStrongObjectPtr<UObject>(Object));
		Paths.Add(Object,Object->GetPathName());
		auto* P=Object->GetOutermost();
		if(P==GetTransientPackage() || Packages.Contains(P))return;
		FString File;
		if(FPackageName::DoesPackageExist(P->GetName(),&File))
			Packages.Add(P,{File,IFileManager::Get().GetTimeStamp(*File),IFileManager::Get().FileSize(*File)});
	}
};
void FDeferredDraftApply::Observe(UObject* Object)
{
	check(IsInGameThread());
	if(!Observed)Observed=MakeShared<FObserved>();
	Observed->Add(Object);
}
bool FDeferredDraftApply::InputChanged() const{return Observed && !Observed->Changed.IsEmpty();}
void FDeferredDraftApply::ReleaseObservations(){check(IsInGameThread());Observed.Reset();}
bool FDeferredDraftApply::Validate(FIssue& Issue) const
{
	check(IsInGameThread());
	if(!Observed)return true;
	FString Changed=Observed->Changed;
	for(const auto& Entry:Observed->Paths)if(Changed.IsEmpty() && (!IsValid(Entry.Key) || Entry.Key->GetPathName()!=Entry.Value))Changed=Entry.Value;
	for(const auto& Entry:Observed->Packages)
	{
		const auto& File=Entry.Value;
		if(Changed.IsEmpty() && (IFileManager::Get().GetTimeStamp(*File.Name)!=File.Modified || IFileManager::Get().FileSize(*File.Name)!=File.Size))Changed=Entry.Key->GetName();
	}
	if(Changed.IsEmpty())return true;
	Issue={TEXT("target_changed"),TEXT("A selected native input changed during preparation: ")+Changed};return false;
}
void FDeferredDraftApply::Progress(const TCHAR* Phase,double Advanced,double Total,int64 Attempt,int64 Simulated)
{
	const double Now=FPlatformTime::Seconds();
	FScopeLock Lock(&ProgressGuard);
	const bool Restart=CurrentPhase!=Phase || (Advanced>=0. && Completed>=0. && Advanced<Completed);
	if (!Restart && Advanced<Total && Now-Reported<.075) return;
	if (Restart)
	{
		CurrentPhase=Phase;
		PhaseStart=LastAdvance=Now;
		RateSamples=0;
	}
	else if (Advanced>Completed && Completed>=0.)
	{
		SecondsPerUnit[RateSamples%5]=(Now-LastAdvance)/(Advanced-Completed);
		++RateSamples;
		LastAdvance=Now;
	}
	Reported=Now;
	Completed=Advanced;
	Duration=Total;
	Trials=Attempt;
	Steps=Simulated;
	++Revision;
}

TSharedPtr<FJsonObject> FDeferredDraftApply::ReadProgress(int64& Seen) const
{
	FScopeLock Lock(&ProgressGuard);
	if (!Revision) return {};
	const double Now=FPlatformTime::Seconds();
	const double Age=FMath::Max(0.,Now-Reported);
	// No worker callback while a single expensive trial or a synchronous
	// publication is running. One consumer heartbeat per second is enough;
	// do not extrapolate the last measured rate through such a pause.
	const int64 Token=Revision*1048576+FMath::Min<int64>(1048575,static_cast<int64>(Age));
	if (Seen==Token) return {};
	Seen=Token;
	auto Out=MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("phase"),CurrentPhase);
	Out->SetNumberField(TEXT("phase_ms"),1000.*(Now-PhaseStart));
	if (Age>.25) Out->SetNumberField(TEXT("since_report_ms"),1000.*Age);
	if (Completed>=0.)
	{
		Out->SetNumberField(TEXT("advanced_s"),Completed);
		Out->SetNumberField(TEXT("span_s"),Duration);
		Out->SetNumberField(TEXT("steps"),double(Steps));
		Out->SetNumberField(TEXT("trials"),double(Trials));
		Out->SetNumberField(TEXT("stalled_ms"),1000.*(Now-LastAdvance));
		if (RateSamples>=3 && Reported==LastAdvance && Completed<Duration && Age<=.25)
		{
			double Lo=DBL_MAX,Hi=0.;
			for(int I=0;I<FMath::Min(5,RateSamples);++I)
			{
				Lo=FMath::Min(Lo,SecondsPerUnit[I]);
				Hi=FMath::Max(Hi,SecondsPerUnit[I]);
			}
			if (Lo>0. && Hi<=Lo*4.)
			{
				Out->SetNumberField(TEXT("phase_left_low_s"),Lo*(Duration-Completed));
				Out->SetNumberField(TEXT("phase_left_high_s"),Hi*(Duration-Completed));
			}
		}
	}
	return Out;
}
void FDeferredDraftApply::Prepare(FWork Work){check(!Pending);Pending=MoveTemp(Work);}
void FDeferredDraftApply::ResumeWith(FResume Continuation){check(Pending && !Resume);Resume=MoveTemp(Continuation);}
FDeferredDraftApply::FResult FDeferredDraftApply::Then(FResult Result,FNext Next)
{
	if (!ActiveRequest || !ActiveRequest->ReadyToRun()) return Next(MoveTemp(Result));
	auto& Continue=ActiveRequest->Resume;
	Continue=[Previous=MoveTemp(Continue),Next=MoveTemp(Next)](FIssue Issue) mutable
	{
		auto Result=Previous(MoveTemp(Issue));
		return Then(MoveTemp(Result),MoveTemp(Next));
	};
	return Result;
}
void FDeferredDraftApply::Run(TFunction<bool()> Cancelled,TFunction<void(FResult)> Complete)
{
	check(IsInGameThread() && Pending && Resume);
	Cancellation=Cancelled;
	auto Work=MoveTemp(Pending);
	auto Next=MoveTemp(Resume);
	auto Self=AsShared();
	Work(Cancelled,[Self,Cancelled,Next=MoveTemp(Next),Complete=MoveTemp(Complete)](FIssue Issue) mutable
	{
		check(IsInGameThread());
		FResult Result=[&] { FScope Context(*Self);return Next(MoveTemp(Issue)); }();
		if(Self->ReadyToRun()) Self->Run(MoveTemp(Cancelled),MoveTemp(Complete));
		else Complete(MoveTemp(Result));
	});
}
FDraftBindings::FScope::FScope(FDraftBindings* Bindings):Previous(Active){Active=Bindings;}
FDraftBindings::FScope::~FScope(){Active=Previous;}
void FDraftBindings::Detach(){check(Active==this);Active=Prior;Prior=nullptr;}
FDraftBindings::FDraftBindings():Prior(Active){Active=this;}
FDraftBindings::~FDraftBindings(){if(Active==this)Active=Prior;}
void FDraftBindings::Add(const FTarget& T,const TSharedPtr<IRootProvider>& Provider)
{Entries.Add(T.Package,{T,Provider,{}});}
FDraftBindings* FDraftBindings::Current(){return Active;}
const FTarget* FDraftBindings::Selected(const FString& Package) const
{const auto* E=Entries.Find(Package);return E?&E->Target:nullptr;}
void FDraftBindings::Require(const FString& From,const FString& To)
{if(From!=To) Requires.FindOrAdd(From).Add(To);}
void FDraftBindings::RequestSavedProduct(const FString& Package)
{if(!Entries.Contains(Package)) SavedProducts.Add(Package);}
TSet<FString> FDraftBindings::TakeSavedProducts()
{TSet<FString> Products=MoveTemp(SavedProducts);SavedProducts.Reset();return Products;}
const TSet<FString>& FDraftBindings::Required(const FString& Package) const
{auto* Items=Requires.Find(Package);return Items ? *Items : NoDependencies;}
const TSet<FString>& FDraftBindings::Parents(const FString& Package) const
{auto* Items=ParentPackages.Find(Package);return Items ? *Items : NoDependencies;}
bool FDraftBindings::Resolve(const FString& Path,bool Class,bool Parent,FString& Resolved,FIssue& Issue)
{
	Resolved=Path;
	if (!Active || Path.IsEmpty() || !Path.StartsWith(TEXT("/")) || Path.StartsWith(TEXT("/Script/"))) return true;
	const bool Bare=!Path.Contains(TEXT("."));
	const FString Package=FPackageName::ObjectPathToPackageName(Path);
	const FString Short=FPackageName::GetShortName(Package);
	if (Bare) Resolved=Package+TEXT(".")+Short+(Class ? TEXT("_C") : TEXT(""));
	auto* Entry=Active->Entries.Find(Package);
	if (!Entry || !Entry->Target.Create) return true;
	const FString ObjectName=Resolved.Mid(Package.Len()+1);
	if (ObjectName!=Short && ObjectName!=Short+TEXT("_C")) return true;
	if (!Active->Owner.IsEmpty())
	{
		Active->Requires.FindOrAdd(Active->Owner).Add(Package);
		if (Parent) Active->ParentPackages.FindOrAdd(Active->Owner).Add(Package);
	}
	if (!Active->bPreview) return true;
	if (!Entry->Seed)
	{
		if (Active->Opening.Contains(Package))
		{Issue={TEXT("inheritance_cycle"),TEXT("The selected factory parents depend on each other.")};return false;}
		Active->Opening.Add(Package);
		{
			TGuardValue<FString> RestoreOwner(Active->Owner,Package);
			Entry->Seed=Entry->Provider->Declare(Entry->Target,Issue);
		}
		Active->Opening.Remove(Package);
		if (!Entry->Seed)
		{if (Issue.Code.IsEmpty()) Issue={TEXT("declaration_unavailable"),TEXT("The selected provider cannot declare this referenced asset before it is saved.")};return false;}
	}
	auto* Object=Entry->Seed->Object();
	if (ObjectName.EndsWith(TEXT("_C")))
	{
		Object=Entry->Seed->GeneratedClass();
	}
	if (!Object){Issue={TEXT("class_unavailable"),TEXT("The selected draft has no corresponding generated class.")};return false;}
	const FString PublicPath=Resolved;
	Resolved=Object->GetPathName();
	Active->PublicPaths.Add(Resolved,PublicPath);
	return true;
}
FString FDraftBindings::AuthoredPath(const FString& Path)
{
	if (Active && Active->bPreview)
		if (const auto* Public=Active->PublicPaths.Find(Path)) return *Public;
	return Path;
}
}
