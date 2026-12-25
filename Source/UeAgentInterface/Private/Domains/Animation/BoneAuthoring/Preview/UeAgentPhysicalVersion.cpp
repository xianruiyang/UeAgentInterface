#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalVersion.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentAssistedMotion.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/Analysis/UeAgentReferenceFolds.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace HistoryInput
{
using namespace Input;
struct FEncode
{
	TArray<uint8>& B;
	template<class T> void Number(T X)
	{
		static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
		B.Append(reinterpret_cast<const uint8*>(&X),sizeof(T));
	}
	void Text(const FString& K)
	{
		Number(K.Len());
		if (K.Len()) B.Append(reinterpret_cast<const uint8*>(*K),K.Len()*sizeof(TCHAR));
	}
	void Vec(FVector X) { Number(X.X);Number(X.Y);Number(X.Z); }
	void Rotation(FQuat X) { Number(X.X);Number(X.Y);Number(X.Z);Number(X.W); }
	void Frame(const FTransform& X) {Vec(X.GetTranslation());Rotation(X.GetRotation());Vec(X.GetScale3D());}
	void Time(FRational X) {Number(X.Numerator);Number(X.Denominator);}
	void Pose(TConstArrayView<FTransform> X) {Number(X.Num());for (const auto& T:X) Frame(T);}
	void Raw(TConstArrayView<double> X) {Number(X.Num());for (double V:X) Number(V);}
	void Field(const TSharedPtr<FJsonValue>& V)
	{
		Number(V ? V->Type : EJson::None);
		if (!V) return;
		switch (V->Type)
		{
		case EJson::Boolean: Number(V->AsBool());break;
		case EJson::String: Text(V->AsString());break;
		case EJson::Number: Number(V->AsNumber());break;
		case EJson::Object: Object(*V->AsObject());break;
		case EJson::Array:
			Number(V->AsArray().Num());
			for (const auto& Item:V->AsArray()) Field(Item);
			break;
		default:break;
		}
	}
	void Object(const FJsonObject& O)
	{
		// Preserve contribution order. In particular, overlapping gravity
		// replacements may deliberately be declared in a different order.
		Number(O.Values.Num());
		for (const auto& KV:O.Values) {Text(UaiJson::Name(KV.Key));Field(KV.Value);}
	}
	void Body(const FBody& X)
	{
		Text(X.Id);Text(X.Source);Number(X.Bone);
		Number(X.Mass);Vec(X.Center);Vec(X.Inertia.Diagonal);Vec(X.Inertia.Products);
		Number(X.Material.Static);Number(X.Material.Dynamic);Number(X.Material.Restitution);Number(X.Material.FrictionMode);Number(X.Material.RestitutionMode);
		Number(X.Material.ImpactSpeed);
		const auto& Layer=X.Material.Compression;
		Number(Layer.Depth);Number(Layer.Pressure);Number(Layer.Exponent);Number(Layer.Dissipation);Number(Layer.Area);
		Number(X.MeshSurface);Number(X.Shapes.Num());
		for (const auto& S:X.Shapes)
		{
			Text(S.Id);Number(S.Kind);Frame(S.Pose);Vec(S.Half);Number(S.Radius);Number(S.HalfLength);
			Number(S.Points.Num());for (const auto& P:S.Points) Vec(P);
			Number(S.Faces.Num());for (int I:S.Faces) Number(I);
		}
	}
	// Use the exact coefficients sampled by the physical step. Raw key
	// offsets do not suffice: re-fitting a tangent or a speed law can
	// change a preceding action, even when its source was not edited.
	void Track(const Trajectory::FTargetTrack& T,const FString& Group,FPhysicalVersion::FSection& Index)
	{
		const auto& Goal=T.Goal;
		const auto& Ref=T.Reference;
		const auto& S=Goal.Spec;
		Text(Group);Number(Goal.Bone);Number(Goal.ReferenceBone);
		Number(Goal.Channel);Number(Goal.Axes);Number(Goal.Weight);
		Frame(Goal.Anchor);Frame(Goal.ReferenceAnchor);
		Number(Ref.Kind);Text(Ref.Binding);Text(Ref.Bone.ToString());Frame(Ref.Anchor);
		Number(S.Mode);Vec(S.Axis);Vec(S.DirectionAxis);Number(S.Min);Number(S.Max);
		Number(S.CameraHFovDegrees);Number(S.CameraAspect);Number(S.Confidence);
		Number(S.bHasMin);Number(S.bHasMax);Number(S.bOccluded);Number(S.bMissing);
		Number(S.Physical.IsValid());
		if (S.Physical)
		{
			const auto& P=*S.Physical;
			Number(P.Kind);Number(P.Basis);
			Text(P.Name);Text(P.Member);Text(P.Region);Text(P.OtherRegion);
			Text(P.Actuator);Text(P.Coordinate);Text(P.Site);Text(P.OtherSite);
			Vec(P.Axis);Vec(P.Min);Vec(P.Max);Number(P.Radius);Number(P.Sign);Number(P.Share);
			Number(P.Linear);Number(P.ShareByArea);
		}
		const auto Points=[&](const TArray<Models::FPoint>& List)
		{
			Number(List.Num());
			for (const auto& P:List)
			{
				Number(P.Arc);Time(P.Time);Number(P.Stop);
				Number(P.Value.X);Number(P.Value.Y);Number(P.Value.Z);Number(P.Value.W);
			}
		};
		for (const auto* C:{T.Path,T.Timing})
		{
			Text(C->Id);Text(C->Version);Text(C->Interpolation);
			Text(C->Use.Role);Text(C->Use.Bone.ToString());Text(C->Use.Channel.ToString());
			Time(C->Use.Range.Begin);Time(C->Use.Range.End);
			Number(C->Axes);Number(C->Dimensions);
		}
		const auto* Geometry=T.Path->Geometry.Get();
		const auto* Law=T.Timing->Timing.Get();
		Number(Geometry!=nullptr);Number(Law!=nullptr);
		if (Law)
		{
			Time(Law->Window.Begin);Time(Law->Window.End);Number(Law->Beta);Number(Law->BrakePower);
			Number(Law->Accel.A);Number(Law->Accel.B);Number(Law->Brake.A);Number(Law->Brake.B);
		}
		TArray<int32,TInlineAllocator<12>> PathEnds;
		if (Geometry)
		{
			const auto& G=*Geometry;
			Number(G.Rotation);Number(G.Scale);Number(G.CheckArcResidual);Number(G.Axes);
			for (const auto& P:G.Pieces)
			{
				Vec(P.Start);Vec(P.End);Vec(P.T0);Vec(P.T1);Rotation(P.Base);
				Number(P.ArcBegin);Number(P.ArcEnd);Number(P.Leaves.Num());
				for (const auto& L:P.Leaves)
				{
					Number(L.Begin);Number(L.End);Number(L.ArcBegin);Number(L.ArcEnd);
				}
				PathEnds.Add(B.Num());
			}
			Number(G.Pieces.Num());Points(G.Knots);
		}
		else Points(T.Path->Points);
		Index.TimingBegin=B.Num();
		if (Law)
		{
			// The driver samples the left limit. FTimePiece clamps the arc to
			// [S0,S1]. Certify all path pieces it can reach, not just its end
			// value. Include a nonzero piece when sampling the initial zero arc.
			int32 Last=0;
			double MaxArc=0.;
			bool Proven=Geometry && !PathEnds.IsEmpty() && !Geometry->Knots.IsEmpty() && Geometry->Knots.Last().Arc>0.
				&& Law->Window.Begin==Index.Begin;
			for (const auto& P:Law->Pieces)
			{
				Number(P.Begin);Number(P.End);Number(P.S0);Number(P.S1);
				Number(P.V0);Number(P.V1);Number(P.Peak);
				Number(P.AccelTime);Number(P.BrakeTime);Number(P.AccelArea);
				for (const double C:P.Coeff) Number(C);
				Proven=Proven && P.S1>=P.S0 && P.S0>=0.;
				if (!Proven) continue;
				MaxArc=FMath::Max(MaxArc,P.S1);
				while (Last<PathEnds.Num() && (Geometry->Pieces[Last].ArcEnd<MaxArc ||
					Geometry->Pieces[Last].ArcEnd<=0.)) ++Last;
				if (Last<PathEnds.Num())
					Index.Cuts.Add({P.End,PathEnds[Last],B.Num()-Index.TimingBegin});
			}
			Number(Law->Pieces.Num());
		}
		else Points(T.Timing->Points);
	}
};

static void Earliest(FScene& Scene,const FJsonObject& O,TOptional<FRational>& Result)
{
	for (const auto& KV:O.Values)
	{
		const auto& Value=KV.Value;
		if (KV.Key==TEXT("range") && Value->Type==EJson::Array && Value->AsArray().Num()==2)
		{
			FRational T;
			if (Scene.ReadTime(Value->AsArray()[0],T) && (!Result || T<*Result)) Result=T;
		}
		else if (Value->Type==EJson::Object) Earliest(Scene,*Value->AsObject(),Result);
	}
}
}

FString FPhysicalVersion::ActionId(const FParticipant& P,int32 Index)
{
	auto Token=[](const FString& K){return FString::FromInt(K.Len())+TEXT(":")+K;};
	const auto* T=P.Tracks[Index];
	FString Key=Token(P.Clip->Alias)+TEXT("A");
	for (const auto& Name:T->Goal.Source) Key+=Token(Name);
	Key+=Token(T->Path->Use.Bone.ToString())+Token(T->Path->Use.Channel.ToString());
	if (const auto& Physical=T->Goal.Spec.Physical) Key+=Token(Physical->Member);
	return Key;
}

bool FPhysicalVersion::Capture(FScene& Scene,TConstArrayView<FParticipant> Participants,bool Independent,double MaterialStep,double Discovery)
{
	using namespace HistoryInput;
	auto No=[&](FString Why){ Bypass=MoveTemp(Why);return false; };
	Clock=Scene.Clock;
	FEncode Out{Constant};
	const auto& Snap=Scene.Snap;
	Out.Number(6);
	Out.Number(Independent);
	Out.Number(MaterialStep);
	Out.Number(Discovery);
	Out.Number(Snap.Clock.Display.Numerator);Out.Number(Snap.Clock.Display.Denominator);
	Out.Number(Snap.Clock.Tick.Numerator);Out.Number(Snap.Clock.Tick.Denominator);
	Out.Vec(Scene.Gravity);Out.Number(Scene.RestitutionAcceleration);
	Out.Number(Scene.Uncovered.Num());
	for (const auto& Name:Scene.Uncovered) Out.Text(Name);
	Out.Number(Scene.Settings.IsValid());
	if (Scene.Settings)
	{
		// Field sources are sampled in stable name order, and never before
		// onset. Splitting them out allows edits after a previous impulse.
		for (const auto& Pair:Scene.Settings->Values)
		{
			if (Pair.Key!=TEXT("fields") || Pair.Value->Type!=EJson::Object)
			{
				Out.Text(UaiJson::Name(Pair.Key));Out.Field(Pair.Value);continue;
			}
			for (const auto& Item:Pair.Value->AsObject()->Values)
			{
				if (Item.Value->Type!=EJson::Object) return No(TEXT("unknown_field"));
				const auto Source=Item.Value->AsObject();
				auto& Section=Sections.Add(TEXT("field/")+UaiJson::Name(Item.Key));
				TOptional<FRational> First;
				FRational At;
				if (const auto Time=Source->TryGetField(TEXT("at"));Time && Scene.ReadTime(Time,At)) First=At;
				else Earliest(Scene,*Source,First);
				Section.Begin=First.Get(Clock[0]);
				if (First)
				{
					if (Source->HasField(TEXT("at"))) Section.LastEffect=First;
					else if (const TArray<TSharedPtr<FJsonValue>>* Span=nullptr;Source->TryGetArrayField(TEXT("range"),Span) &&
						Span->Num()==2 && Scene.ReadTime((*Span)[1],At)) Section.LastEffect=At;
				}
				FEncode{Section.Values}.Field(Item.Value);
			}
		}
		Out.Text(FString());
	}
	Out.Number(Scene.Events.IsValid());
	if (Scene.Events) Out.Object(*Scene.Events);
	Out.Raw(Scene.State.Q);Out.Raw(Scene.State.V);
	Out.Number(Scene.Model.Bodies.Num());
	for (const auto& B:Scene.Model.Bodies) Out.Body(B);
	Out.Number(Scene.Model.Links.Num());
	for (const auto& L:Scene.Model.Links)
	{
		Out.Number(L.Parent);Out.Number(L.Map);Out.Number(L.Rotation);Out.Frame(L.Rest);Out.Rotation(L.Basis);
		Out.Vec(L.FixedTurn);Out.Vec(L.FixedSlide);
	}
	Out.Number(Scene.Model.Dependent.Num());
	for (const auto& D:Scene.Model.Dependent)
	{
		Out.Number(D.Parent);Out.Number(D.Slide);Out.Number(D.Offset);Out.Number(D.Terms.Num());
		for (const auto& T:D.Terms) { Out.Number(T.Index);Out.Number(T.Gain); }
	}
	Out.Number(Scene.Sites.Num());
	for (const auto& Site:Scene.Sites)
	{
		Out.Text(Site.Alias);Out.Text(Site.Id.ToString());Out.Number(Site.Mode);Out.Frame(Site.Component);Out.Frame(Site.Original);
		Out.Text(Site.PoseSource);Out.Text(Site.SpeedSource);
		Out.Number(Site.Times.Num());
		for (const auto T:Site.Times) Out.Time(T);
		Out.Pose(Site.Frames);
	}
	Out.Number(Participants.Num());
	for (const auto& P:Participants)
	{
		if (!P.Definition || !P.Source) return No(TEXT("uncaptured_definition"));
		if (P.Unversioned || P.Follow->Spans.ContainsByPredicate([](const auto& S){return S.External;}))
			return No(TEXT("external_prediction"));
		Assisted|=P.Assistance.Requested();
		Out.Text(P.Clip->Alias);
		// Only the physical schedule and any retained or prescribed samples
		// affect integration. A destination's encoding frequency is not a load.
		Out.Number(P.Clip->AutoAvoidance);
		Out.Object(*P.Definition);
		if (!P.Relations.IsEmpty())
		{
			// A future key can alter the jointly planned reference on the
			// incoming side. Include the complete upstream controls and grid.
			Out.Number(P.Times.Num());
			for (const auto T:P.Times) Out.Time(T);
			for (const auto& Name:{TEXT("targets"),TEXT("bones")})
				if (const auto* Field=UaiJson::Find(P.Source->Values, Name)) {Out.Text(Name);Out.Field(*Field);}
			Out.Text(FString());
		}
		if (P.Mesh)
		{
			if (P.Mesh->RenderVersion.IsEmpty()) return No(TEXT("unversioned_surface"));
			Out.Text(P.Mesh->Asset);Out.Text(P.Mesh->RenderVersion);Out.Number(P.Mesh->Lod);
		}
		else Out.Text(FString());
		Folds.Add(P.FoldShapes);
		for (const auto& C:P.Contacts)
			if (C.Material && C.Material->Surface) return No(TEXT("external_surface"));
		// Keep source identities independent of their ordinal. Deleting a
		// late member must not invalidate an earlier unrelated member.
		auto Token=[](const FString& K){return FString::FromInt(K.Len())+TEXT(":")+K;};
		const FString Prefix=Token(P.Clip->Alias);
		for (int32 I=0;I<P.Tracks.Num();++I)
		{
			const auto* T=P.Tracks[I];
			if (!T || !T->Path || !T->Timing || !P.DriveGroups.IsValidIndex(I))
				return No(TEXT("uncaptured_action"));
			FString Key=ActionId(P,I);
			if (Sections.Contains(Key)) return No(TEXT("ambiguous_action"));
			auto& E=Sections.Add(MoveTemp(Key));
			E.Order=Sections.Num();E.Begin=T->Path->Use.Range.Begin;
			E.LastEffect=T->Path->Use.Range.End;
			FEncode{E.Values}.Track(*T,P.DriveGroups[I],E);
		}
		for (const auto& KV:P.Source->Values)
		{
			const FString& KVName = UaiJson::Name(KV.Key);
			// The target set is fully resolved above. Output routing and
			// compression are downstream of the physical clock. Base inputs,
			// native/prescribed movement, rates and all clocks remain keyed.
			if (KV.Key==TEXT("targets") || KV.Key==TEXT("output")) continue;
			if ((KV.Key==TEXT("bones") || KV.Key==TEXT("effort")) &&
				KV.Value->Type==EJson::Object)
			{
				for (const auto& It:KV.Value->AsObject()->Values)
				{
					if (It.Value->Type!=EJson::Object || It.Value->AsObject()->Values.IsEmpty()) continue;
					TOptional<FRational> First;
					Earliest(Scene,*It.Value->AsObject(),First);
					auto& Section=Sections.Add(Prefix+TEXT("S")+Token(KVName)+Token(UaiJson::Name(It.Key)));
					Section.Begin=First.Get(Clock[0]);
					FEncode{Section.Values}.Field(It.Value);
				}
			}
			else { Out.Text(KVName);Out.Field(KV.Value); }
		}
		Out.Text(FString());
		Out.Number(P.Retained.Num());
		const bool ReadsNative=!P.Retained.IsEmpty() || (!P.Relations.IsEmpty() && !Snap.Bindings.FindChecked(P.Clip->Alias).bReferenceBase);
		if (ReadsNative) Out.Number(P.Times.Num());
		if (ReadsNative)
			for (const auto T:P.Times)
			{
				Out.Time(T);
				Out.Pose(Snap.Times.FindChecked(T).Poses.FindChecked(P.Clip->Alias).NativeLocal);
			}
	}
	// Unrelated actors in a snapshot do not affect a lane's physics. In
	// this mode all references have been proven local and all geometry
	// owned by other moving actors is verified by the outer sweep join.
	TArray<FString> Names;
	if (!Independent) Snap.Bindings.GetKeys(Names);
	Names.Sort();
	Out.Number(Names.Num());
	for (const auto& Name:Names)
	{
		if (Scene.Index.Contains(Name)) continue;
		Out.Text(Name);Out.Number(Clock.Num());
		for (auto T:Clock)
		{
			const auto* Time=Snap.Times.Find(T);
			const auto* Pose=Time?Time->Poses.Find(Name):nullptr;
			Out.Number(Pose!=nullptr);
			if (!Pose) continue;
			Out.Time(T);Out.Frame(Pose->BindingWorld);Out.Frame(Pose->ComponentWorld);Out.Pose(Pose->NativeComponent);
		}
	}
	return true;
}

double FPhysicalVersion::FSection::UnchangedSeconds(const FSection& Other) const
{
	double Through=0.;
	int32 Path=0,Law=0;
	const int32 Count=FMath::Min(Cuts.Num(),Other.Cuts.Num());
	for (int32 I=0;I<Count;++I)
	{
		const auto& A=Cuts[I];
		const auto& B=Other.Cuts[I];
		if (A.PathEnd!=B.PathEnd || A.TimingEnd!=B.TimingEnd || A.Through!=B.Through) break;
		if ((A.PathEnd>Path && FMemory::Memcmp(Values.GetData()+Path,Other.Values.GetData()+Path,A.PathEnd-Path)) ||
			FMemory::Memcmp(Values.GetData()+TimingBegin+Law,Other.Values.GetData()+Other.TimingBegin+Law,A.TimingEnd-Law)) break;
		Through=A.Through;
		Path=A.PathEnd;
		Law=A.TimingEnd;
	}
	return Through;
}

int32 FPhysicalVersion::Common(const FPhysicalVersion& Previous,FString& Reason,int32& PossibleTail) const
{
	PossibleTail=INDEX_NONE;
	if (Constant!=Previous.Constant || Folds.Num()!=Previous.Folds.Num()) { Reason=TEXT("source_or_boundary");return -1; }
	for (int I=0;I<Folds.Num();++I)
		if (Folds[I]!=Previous.Folds[I] && (!Folds[I] || !Previous.Folds[I] || !Folds[I]->SameGeometry(*Previous.Folds[I])))
		{ Reason=TEXT("reference_shapes");return -1; }
	int32 Shared=-1;
	while (Shared+1<Clock.Num() && Shared+1<Previous.Clock.Num() && Clock[Shared+1]==Previous.Clock[Shared+1]) ++Shared;
	if (Shared<0) {Reason=TEXT("clock");return Shared;}
	if (Steps!=Previous.Steps)
	{
		int K=0;
		while (K<Steps.Num() && K<Previous.Steps.Num() && Steps[K]==Previous.Steps[K]) ++K;
		if (!K) {Reason=TEXT("changed_boundaries");return -1;}
		while (Shared>0 && Clock[Shared]>Steps[K-1]) --Shared;
	}
	// Only a bounded edit on the same clock can rejoin. An inserted action
	// may renumber a solver row even after ending, so require stable identity.
	bool CanRejoin=Steps==Previous.Steps && Clock==Previous.Clock && Sections.Num()==Previous.Sections.Num();
	TOptional<Input::FRational> Until;
	auto Compare=[&](const auto& From,const auto& To)
	{
		int32 PrevOrder=INDEX_NONE;
		for (const auto& KV:From)
		{
			const auto* Old=To.Find(KV.Key);
			bool Reordered=false;
			if (Old && Old->Order>=0)
			{
				Reordered=Old->Order<PrevOrder;
				PrevOrder=FMath::Max(PrevOrder,Old->Order);
			}
			if (Old && !Reordered && Old->Begin==KV.Value.Begin && Old->TimingBegin==KV.Value.TimingBegin && Old->Values==KV.Value.Values) continue;
			if (Reordered || !Old || !KV.Value.LastEffect) CanRejoin=false;
			else if (!Until || *Until<*KV.Value.LastEffect) Until=KV.Value.LastEffect;
			// Do not retain an entering impulse, latch or other right-side
			// event in a snapshot taken on its changed boundary.
			const double Prefix=Old && !Reordered && Old->Begin==KV.Value.Begin ? KV.Value.UnchangedSeconds(*Old) : 0.;
			while (Shared>=0 && Clock[Shared]>=KV.Value.Begin)
			{
				const double Elapsed=Clock[Shared].AsDouble()-KV.Value.Begin.AsDouble();
				if (Prefix>0. && Elapsed<Prefix-1.e-9) break;
				--Shared;
			}
			Reason=Reordered?TEXT("contribution_order"):TEXT("motion_edit");
		}
	};
	Compare(Sections,Previous.Sections);
	Compare(Previous.Sections,Sections);
	// The controller has actually read future reference samples. A
	// longer request changes the truncated lookahead at the old tail.
	if (Shared>=0 && (Assisted || Previous.Assisted) &&
		(Shared+1<Clock.Num() || Shared+1<Previous.Clock.Num()))
	{
		const double Last=Clock[Shared].AsDouble()-Guidance::Horizon;
		while (Shared>=0 && Clock[Shared].AsDouble()>Last) --Shared;
	}
	if (CanRejoin && Until)
	{
		int32 Next=Clock.Num();
		while (Next>0 && Clock[Next-1]>*Until) --Next;
		if (Next+1<Clock.Num()) PossibleTail=Next;
	}
	if (Reason.IsEmpty()) Reason=Shared==Clock.Num()-1?TEXT("exact"):TEXT("clock_prefix");
	return Shared;
}
int64 FPhysicalVersion::Bytes() const
{
	int64 Total=Constant.GetAllocatedSize()+Clock.GetAllocatedSize()+Steps.GetAllocatedSize()+Sections.GetAllocatedSize();
	for (const auto& KV:Sections) Total+=KV.Key.GetAllocatedSize()+KV.Value.Values.GetAllocatedSize()+KV.Value.Cuts.GetAllocatedSize();
	return Total;
}
}
