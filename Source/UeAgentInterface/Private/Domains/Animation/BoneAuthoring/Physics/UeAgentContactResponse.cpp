#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactTransport.h"
#include "Chaos/Defines.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
TConstArrayView<int32> FContactLaw::VisitMaterial(const FScene& S,const FProxy& A,const FProxy& B,
	const FVector& P,const FMaterialSample (&Skin)[2],TFunctionRef<void(int,FVector,double,int)> Apply)
{
	// If a column rotates or translates every term of BOTH material
	// points, both velocities at P change identically. Its relative
	// Jacobian is zero. Find the common prefix once, before building
	// any of the normal and tangent rows (including the free base).
	TConstArrayView<int32> Common;
	bool First=true;
	auto Intersect=[&](int Node)
	{
		const TConstArrayView<int32> Path=S.Model.Links[Node].Path;
		if (First) { Common=Path; First=false; return; }
		int K=0;
		const int Count=FMath::Min(Common.Num(),Path.Num());
		while (K<Count && Common[K]==Path[K]) ++K;
		Common=Path.Left(K);
	};
	for (int Side=0;Side<2;++Side)
	{
		const auto& Terms=Skin[Side].Bones;
		if (Terms.IsEmpty()) Intersect(Side?B.Node:A.Node);
		else for (const auto& C:Terms) Intersect(C.Node);
	}
	for (int Side=0;Side<2;++Side)
	{
		const auto& Terms=Skin[Side];
		const double Sign=Side?1.:-1.;
		if (Terms.Bones.IsEmpty()){Apply(Side?B.Node:A.Node,P,Sign,Common.Num());continue;}
		const auto Shift=P-Terms.Position(S.Step.World);
		for (const auto& C:Terms.Bones)
			Apply(C.Node,S.Step.World[C.Node].TransformPosition(C.Local)+Shift,Sign*C.Weight,Common.Num());
	}
	return Common;
}

namespace Response
{
// One common physical application point preserves the two-sided moment, even
// when a residual gap in the material coordinates needs to be resolved.
static void MaterialRows(const FScene& S,const FProxy& A,const FProxy& B,const FVector& P,
	const FTouch& Contact,const FLoadSample& Sample,TArrayView<FRow> Lines,TArray<int32>& Slot,double& CommonError)
{
	const FVector Basis[]={Contact.Point.N,Sample.X,Sample.Y};
	const int Width=Lines.Num();
	Slot.Init(INDEX_NONE,S.Model.Axes.Num());
	struct FColumn { int32 Index; FVector Value; };
	TArray<FColumn,TInlineAllocator<32>> Columns;
	FVector U=FVector::ZeroVector;
	FVector Error=FVector::ZeroVector;
	double Net=0.;
	auto Apply=[&](int Node,FVector X,double Scale,int Prefix)
	{
		U+=S.Step.Velocity[Node].At(X)*Scale;
		Error+=(X-P)*Scale;
		Net+=Scale;
		const auto& Path=S.Model.Links[Node].Path;
		for (int K=Prefix;K<Path.Num();++K)
		{
			const int J=Path[K];
			int& Offset=Slot[J];
			const FVector C=S.Step.Columns[J].At(X)*Scale;
			if (Offset>=0) Columns[Offset].Value+=C;
			else Offset=Columns.Add({J,C});
		}
		S.Step.DependentColumns(S.Model,Node,[&](int J,const FTwist& Axis,double Gain)
		{
			const FVector C=Axis.At(X)*(Scale*Gain);
			int& Offset=Slot[J];
			if (Offset>=0) Columns[Offset].Value+=C;
			else Offset=Columns.Add({J,C});
		});
	};
	const auto Common=FContactLaw::VisitMaterial(S,A,B,P,Contact.On,Apply);
	// Independently measure the discarded resultant with the actual
	// weights and lever arms. A malformed material map must remain visible.
	for (int J:Common)
	{
		const auto& Axis=S.Step.Columns[J];
		const FVector Residual=Axis.At(P)*Net+(Axis.Angular^Error);
		CommonError=FMath::Max(CommonError,Residual.GetAbsMax());
	}
	for (int I=0;I<Width;++I)
	{
		auto& L=Lines[I];
		L.J.Reserve(Columns.Num());
		for (const auto& C:Columns)
		{
			const double Value=C.Value|Basis[I];
			if (FMath::Abs(Value)>=1.e-13) L.J.Add({C.Index,Value});
		}
		L.BoundarySpeed=L.Dot(S.State.V)-(U|Basis[I]);
		L.Target=L.BoundarySpeed;
	}
}

static void RigidRow(const FScene& S,const FProxy& A,const FProxy& B,const FVector& P,
	const FVector& Axis,FRow& L)
{
	S.Step.RelativeColumns(S.Model,B.Node,A.Node,[&](int I,const FTwist& C,double Gain)
	{
		L.Add(I,Gain*(C.At(P)|Axis));
	});
	const FVector U=S.Step.Velocity[B.Node].At(P)-S.Step.Velocity[A.Node].At(P);
	L.BoundarySpeed=L.Dot(S.State.V)-(U|Axis);
	L.Target=L.BoundarySpeed;
}

static double PatchSize(const FProxy& A,const FProxy& B)
{
	const double Extent=A.Plane?B.Radius:FMath::Min(A.Radius,B.Radius);
	return FMath::Max(FContactGeometry::DistanceEpsilon*10.,Extent*.035);
}
}

static double Combined(double U,double V,uint8 A,uint8 B,bool Friction)
{
	if (A==FMaterial::Authored || B==FMaterial::Authored)
		return Friction ? FMath::Sqrt(U*V) : FMath::Max(U,V);
	using M=Chaos::FChaosPhysicsMaterial;
	return M::CombineHelper(U,V,M::ChooseCombineMode(M::ECombineMode(A),M::ECombineMode(B)));
}

// Same material, possibly split between BVHs owned by different bones.
// Matching unloads and terminal arrivals here only affects restitution.
// A warm start still requires a one-to-one loaded witness.
// Midpoint distance is bounded by the two material distances. Use the
// longest projection only as a conservative cull. Never assume that a
// triangle (or a material owner) is stable when a contact rolls.
struct FMaterialOrder
{
	struct FKey { double X; int32 Id; };
	TArray<FKey> Keys;
	int Axis=0;
	int Count=0;

	template<class F>
	void Index(int N,int Queries,F Mid)
	{
		Count=N;
		if (N<32 || Queries<16) return;
		FBox Bounds(ForceInit);
		for (int I=0; I<N; ++I) Bounds+=Mid(I);
		const FVector D=Bounds.GetSize();
		Axis=D.X>D.Y?0:1;
		if (D.Z>D[Axis]) Axis=2;
		Keys.Reserve(N);
		for (int I=0; I<N; ++I) Keys.Add(FKey{Mid(I)[Axis],I});
		Keys.Sort([](const FKey& A,const FKey& B){ return A.X==B.X?A.Id<B.Id:A.X<B.X; });
	}
	int Lookup(int I) const { return Keys.IsEmpty()?I:Keys[I].Id; }
	template<class T>
	FIntPoint Range(const T& W,double Radius) const
	{
		if (Keys.IsEmpty()) return {0,Count};
		const double X=.5*(W.A[Axis]+W.B[Axis]);
		// Use R rather than R/sqrt(2), and keep the closed endpoints.
		const double R=Radius+16.*DBL_EPSILON*(1.+FMath::Abs(W.A[Axis])+FMath::Abs(W.B[Axis]));
		int A=0,B=Count;
		while (A<B) { const int M=(A+B)/2; if (Keys[M].X<X-R) A=M+1; else B=M; }
		const int First=A;
		B=Count;
		while (A<B) { const int M=(A+B)/2; if (Keys[M].X<=X+R) A=M+1; else B=M; }
		return {First,A};
	}
};

static const FSurfaceEpisode* Continuous(const FContactGeometry& G,const TArray<FSurfaceEpisode>& Episodes,const FTouch& C,const FMaterialOrder& Order)
{
	const FSurfaceEpisode* Found=nullptr;
	double Distance=DBL_MAX;
	int Best=MAX_int32;
	const auto Span=Order.Range(C.Point,FMath::Max(C.PatchWidth,4.*FContactGeometry::DistanceEpsilon));
	for (int J=Span.X;J<Span.Y;++J)
	{
		const int I=Order.Lookup(J);
		const auto& E=Episodes[I];
		const double Angle=E.N|C.Point.N;
		if (FMath::Abs(Angle)<.97) continue;
		const bool Reverse=Angle<0.;
		const double Width=FMath::Max(FMath::Min(C.PatchWidth,E.Width),4.*FContactGeometry::DistanceEpsilon);
		const double D=(C.Point.A-(Reverse?E.B:E.A)).SizeSquared()+(C.Point.B-(Reverse?E.A:E.B)).SizeSquared();
		if (D>Width*Width || D>Distance || (D==Distance && I>=Best)) continue;
		if (G.Contiguous(C.A,C.Face.X,Reverse?E.Owner.Y:E.Owner.X,Reverse?E.Face.Y:E.Face.X) &&
			G.Contiguous(C.B,C.Face.Y,Reverse?E.Owner.X:E.Owner.Y,Reverse?E.Face.X:E.Face.Y)) { Found=&E;Distance=D;Best=I; }
	}
	return Found;
}

// Shortening a rejected step changes its mass response and pressure,
// but not the incoming geometry or material Jacobians. Only transfer
// confirmed left witnesses. Terminal candidates can change or disappear.
void FContactLaw::Park(TArray<FRow>& Source)
{
	if (!Parked.IsEmpty()) return;
	while (!Points.IsEmpty() && Points.Last().Endpoint) Points.Pop(EAllowShrinking::No);
	if (Points.IsEmpty()) return;
	const auto& Last=Points.Last();
	const int Count=Last.Normal+(Source[First+Last.Normal].MuStatic>0.?3:1);
	Parked.Reserve(Count);
	for (int K=First;K<First+Count;++K)
	{
		auto& R=Source[K];
		R.Impulse=R.Seed=R.Impact=0.;
		R.Target=R.BoundarySpeed;
		R.Effective=-1.;
		R.Kinetic=false;
		R.ActiveAxes.Reset();
		Parked.Add(MoveTemp(R));
	}
}

void FContactLaw::Build(FScene& S,const FContactGeometry& G,double H,double NominalStep)
{
	auto& Lines=S.Rows;
	First=Lines.Num();
	Lines.Reserve(First+3*G.Patches.Num()+G.Adjacent.Num());
	if (Parked.Num())
	{
		KeptColumns+=Parked.Num();
		Lines.Append(MoveTemp(Parked));
	}
	else
	{
		HasFiniteSupport=false;
		Points.Reset(G.Patches.Num());
		TBitArray<> Matched(false,History.Num());
		// All candidate matches use the same accepted pose. Reconstruct
		// the old material samples once, keeping history and tie order.
		struct FPrevious { FVector From,To; };
		TArray<FPrevious,TInlineAllocator<24>> Previous;
		Previous.SetNumUninitialized(History.Num());
		for (int I=0;I<History.Num();++I)
		{
			const auto& Old=History[I];
			const auto& A=G.Proxies[Old.A];
			const auto& B=G.Proxies[Old.B];
			Previous[I].From=A.Skin<0?S.Step.World[A.Node].TransformPosition(Old.LocalA):Old.Skin[0].Position(S.Step.World);
			Previous[I].To=B.Skin<0?S.Step.World[B.Node].TransformPosition(Old.LocalB):Old.Skin[1].Position(S.Step.World);
		}
		FMaterialOrder AcceptedOrder,EpisodeOrder;
		AcceptedOrder.Index(Previous.Num(),G.Patches.Num(),[&](int I){return .5*(Previous[I].From+Previous[I].To);});
		EpisodeOrder.Index(Episodes.Num(),G.Patches.Num(),[&](int I){return .5*(Episodes[I].A+Episodes[I].B);});
		for (const auto& Contact:G.Patches)
		{
			const auto& W=Contact.Point;
			const auto& A=G.Proxies[Contact.A];
			const auto& B=G.Proxies[Contact.B];
			// All supported moving primitives need a drift update too. Their
			// normal is only the derivative at the beginning of the step.
			HasFiniteSupport|=B.Skin>=0;
			const auto& MA=S.Model.Bodies[A.Body].Material;
			const auto& MB=S.Model.Bodies[B.Body].Material;
			auto& P=Points.AddDefaulted_GetRef();
			auto& K=P.State;
			K.A=Contact.A;
			K.B=Contact.B;
			K.N=W.N;
			K.Dt=H;
			K.Skin[0]=Contact.On[0];
			K.Skin[1]=Contact.On[1];
			K.Feature=Contact.Face;
			for (int Side=0;Side<2;++Side)
			{
				const auto& T=K.Skin[Side];
				MaxWeights=FMath::Max(MaxWeights,T.Bones.Num());
				if (T.Bones.Num()) SkinError=FMath::Max(SkinError,(T.Position(S.Step.World)-(Side?W.B:W.A)).Size());
			}
			K.LocalA=S.Step.World[A.Node].InverseTransformPosition(W.A);
			K.LocalB=S.Step.World[B.Node].InverseTransformPosition(W.B);
			P.Gap=W.Gap;
			P.Feature=&Contact;
			P.Normal=Lines.Num()-First;
			FVector Point=(W.A+W.B)*.5;
			const bool Soft=Contact.Area>0. || Contact.AreaSlope>0.;
			if (Soft)
			{
				FPressureLaw Law;
				Law.Bind(MA.Compression,MB.Compression);
				if (Law.Stroke>0.)
				{
					const auto Recess=Law.Sample((W.A-W.B)|W.N);
					Point=.5*(W.A+W.B+W.N*(Recess.Recession[1]-Recess.Recession[0]));
				}
			}
			K.Interface=Point;
			W.N.FindBestAxisVectors(P.X,P.Y);
			auto& Normal=Lines.AddDefaulted_GetRef();
			Normal.Category=FRow::ECategory::Contact;
			// A moving primitive changes the support relative to the
			// assembly. In this case try the actual incoming event
			// before committing to a smaller integration interval.
			Normal.MovingPrimitive=(A.Skin<0 && !A.FixedFrame(S)) || (B.Skin<0 && !B.FixedFrame(S));
			if (A.Skin>=0 && B.Skin>=0 && G.Patches.Num()>8) Normal.Footprint={K.A,K.B};
			if (Soft)
			{
				Normal.Pad.Law.Bind(MA.Compression,MB.Compression);
				Normal.Pad.Gap=P.Gap;
				Normal.Pad.Area=Contact.Area;
				Normal.Pad.AreaSlope=Contact.AreaSlope;
			}
			Normal.MuStatic=Combined(MA.Static,MB.Static,MA.FrictionMode,MB.FrictionMode,true);
			Normal.Mu=Combined(MA.Dynamic,MB.Dynamic,MA.FrictionMode,MB.FrictionMode,true);
			const bool Material=A.Skin>=0 || B.Skin>=0;
			if (Normal.MuStatic>0.)
			{
				const int FirstTangent=Lines.AddDefaulted(2);
				Lines[FirstTangent].Category=Lines[FirstTangent+1].Category=FRow::ECategory::Friction;
			}
			// Lines was reserved for three rows per witness before taking references.
			if (Material)
				Response::MaterialRows(S,A,B,Point,Contact,P,MakeArrayView(Lines).RightChop(First+P.Normal),Slot,CommonError);
			else Response::RigidRow(S,A,B,Point,W.N,Normal);
			P.Incident=Normal.Dot(S.State.V)-Normal.BoundarySpeed;
			const double Width=FMath::Max(Contact.PatchWidth,Response::PatchSize(A,B));
			double Match=Width*Width;
			int Prior=INDEX_NONE;
			bool SamePatch=false;
			const auto* Episode=Continuous(G,Episodes,Contact,EpisodeOrder);
			const bool Separated=Episode && !Episode->Closed;
			if (Episode && Episode->Closed) K.IncidentGeneration=Episode->Generation;
			const auto Span=AcceptedOrder.Range(W,Width);
			int SourceIndex=MAX_int32;
			for (int J=Span.X;J<Span.Y;++J)
			{
				const int I=AcceptedOrder.Lookup(J);
				const auto& Old=History[I];
				if (Separated || Old.Impulse<=0. || Old.Dt<=0. || (K.N|Old.N)<.97) continue;
				const auto& Last=Previous[I];
				if (((Last.To-Last.From)|Old.N)>FContactGeometry::DistanceEpsilon) continue;
				// The moving centroid of a pressure cell is not a material
				// point. Require a closed pair of the very same two faces,
				// and still check the width and both transported witnesses.
				const bool Cell=Old.Area>0. && Soft && W.Gap<=0. && K.A==Old.A && K.B==Old.B &&
					K.Feature==Old.Feature && (K.Feature.X>=0 || K.Feature.Y>=0);
				const double Reach=Cell?Width:FMath::Min(Width,Old.Reprojection+4.*FContactGeometry::DistanceEpsilon);
				const double D=(Last.From-W.A).SizeSquared()+(Last.To-W.B).SizeSquared();
				// A persistent patch may split into several witnesses. Only
				// one inherits its old impulse. None of the others represents
				// a second restitution event on the same material patch.
				if (D>=Reach*Reach) continue;
				if (!G.Contiguous(K.A,K.Feature.X,Old.A,Old.Feature.X) ||
					!G.Contiguous(K.B,K.Feature.Y,Old.B,Old.Feature.Y)) continue;
				SamePatch=true;
				if (!(Episode && Episode->Closed) && Old.IncidentGeneration && I<SourceIndex)
				{
					SourceIndex=I;
					K.IncidentGeneration=Old.IncidentGeneration;
				}
				// The identity may cross a material partition. The pressure seed
				// is transferable only inside the same pair of materials.
				if (!Matched[I] && (D<Match || (D==Match && I<Prior)) && Old.A==K.A && Old.B==K.B) { Match=D; Prior=I; }
			}
			P.Prior=Prior;
			if (Prior>=0)
			{
				Matched[Prior]=true;
				P.Persisted=true;
				K.Travel=History[Prior].Travel;
				K.Serial=History[Prior].Serial;
				K.Age=History[Prior].Age;
				K.IncidentGeneration=History[Prior].IncidentGeneration;
			}
			const double BounceSpeed=MA.Threshold(MB,S.RestitutionSpeed);
			P.Reentry=!SamePatch && Episode && Episode->Closed;
			P.NewImpact=!SamePatch && !P.Reentry;
			P.Restitution=!Normal.Compliant() && P.NewImpact && P.Incident< -BounceSpeed ?
				Combined(MA.Restitution,MB.Restitution,MA.RestitutionMode,MB.RestitutionMode,false) : 0.;
			if (Normal.MuStatic>0. && !Material)
			{
				Response::RigidRow(S,A,B,Point,P.X,Lines[First+P.Normal+1]);
				Response::RigidRow(S,A,B,Point,P.Y,Lines[First+P.Normal+2]);
			}
		}
		// Start with a cold row. An old load is a force density integrated
		// over its own dt, not a second impact or a geometric attraction.
		// Identical samples transfer directly. A changed triangulation gets
		// the same resultant and first moment or no warm start at all.
		for (auto& P:Points) { P.Warm=0.;P.Traction=FVector::ZeroVector; }
		TArray<int,TInlineAllocator<8>> Supported;
		TArray<FVector,TInlineAllocator<8>> Centres;
		TArray<double> Fractions;
		TArray<int,TInlineAllocator<64>> ByPrevious;
		ByPrevious.Init(INDEX_NONE,History.Num());
		for (int J=0;J<Points.Num();++J)
			if (Points[J].Prior>=0) ByPrevious[Points[J].Prior]=J;
		for (int I=0;I<History.Num();++I)
		{
			const auto& Old=History[I];
			if (!(Old.Dt>0.) || Old.Impulse<=Old.Impact) continue;
			const auto& D=Previous[I];
			if (((D.To-D.From)|Old.N)>FContactGeometry::DistanceEpsilon) continue;
			const double NormalForce=Old.Transmitted(H);
			const FVector Traction=Old.Shear*(NormalForce/Old.Impulse);
			const FVector Total=Old.N*NormalForce+Traction;
			const FVector Point=.5*(D.From+D.To);
			Supported.Reset();
			Centres.Reset();
			int Direct=ByPrevious[I];
			if (Direct>=0 && Points[Direct].Gap>0.) Direct=INDEX_NONE;
			const bool Same=Direct>=0 && Points[Direct].State.Feature==Old.Feature;
			if (Old.Area>0. && Direct<0) continue;
			double Radius=0.;
			if (!Same && Old.Area==0.) for (int J=0;J<Points.Num();++J)
			{
				const auto& P=Points[J];
				if (P.Gap>0. || P.NewImpact || P.Reentry || P.State.A!=Old.A || P.State.B!=Old.B) continue;
				const auto& T=*P.Feature;
				if ((Old.N|T.Point.N)<.99999999) continue;
				if (!G.Contiguous(Old.A,Old.Feature.X,T.A,T.Face.X) || !G.Contiguous(Old.B,Old.Feature.Y,T.B,T.Face.Y)) continue;
				const double Reach=FMath::Max(T.PatchWidth,Old.Reprojection+4.*FContactGeometry::DistanceEpsilon);
				const FVector C=.5*(T.Point.A+T.Point.B);
				if ((C-Point).SizeSquared()>Reach*Reach) continue;
				Radius=FMath::Max(Radius,Reach);
				Supported.Add(J);Centres.Add(C);
			}
			// A compressed area already has a measured material quadrature
			// cell. Retain that cell, never spread it onto uncompressed cells.
			if (!Same && Old.Area==0. && Supported.Num() &&
				Transport::Shares(Point,Centres,Total,Radius,FContactGeometry::DistanceEpsilon,Fractions))
			{
				for (int J=0;J<Supported.Num();++J)
				{
					auto& P=Points[Supported[J]];
					const double F=P.State.N|Total;
					P.Warm+=F*Fractions[J];
					P.Traction+=(Total-F*P.State.N)*Fractions[J];
				}
				++WrenchTransfers;
			}
			else if (Direct>=0)
			{
				auto& P=Points[Direct];
				P.Warm+=NormalForce;
				P.Traction+=FQuat::FindBetweenNormals(Old.N,P.State.N).RotateVector(Traction);
			}
		}
		RebuiltColumns+=Lines.Num()-First;
	}
	for (auto& P:Points)
	{
		auto& K=P.State;
		const auto& A=G.Proxies[K.A];
		const auto& B=G.Proxies[K.B];
		const auto& W=P.Feature->Point;
		auto& Normal=Lines[First+P.Normal];
		K.Dt=H;
		P.Compression=0.;
		// Identity may survive numerical contact-band jitter, pressure
		// may not cross an open gap. Parked rows never supply a new seed.
		K.Shear=FVector::ZeroVector;
		if (P.Warm>0. && W.Gap<=0. && !P.NewImpact && !P.Reentry)
		{
			Normal.Seed=P.Warm*H;
			K.Shear=P.Traction*H;
			K.Shear-=W.N*(K.Shear|W.N);
			const bool SlidingBefore=P.Prior>=0 && History[P.Prior].Kinetic;
			const double Cap=Normal.Seed*(SlidingBefore?Normal.Mu:Normal.MuStatic);
			const double Size=K.Shear.Size();
			if (Size>Cap && Size>0.) K.Shear*=Cap/Size;
		}
		// A crossing elsewhere can split an interval down to one clock tick.
		// The penetration at entry predates this interval. Dividing it by
		// that tick injects unbounded kinetic energy. Integrate its decay
		// implicitly over one nominal 240 Hz response period instead.
		// A positive clearance is never a source of separation or adhesion.
		constexpr double Relaxation=FPressureColumn::RecoveryTime;
		K.EntryGap=W.Gap;
		K.Separation=FMath::Max(0.,-W.Gap)/(Relaxation+H);
		P.Required=W.Gap>0.?-W.Gap/H:K.Separation;
		if (Normal.Compliant())
		{
			Normal.Pad.Begin(P.Gap);
			K.Separation=0.;
			P.Required=Normal.Pad.StopRate(H);
		}
		// On an already touching, fixed planar face let the finite search
		// band close. Requiring zero normal speed at its very outer edge
		// would make a rounding error start another impact.
		else if (A.Skin<0 && B.Skin>=0 && S.Sites[A.Site].Mode==EBase::Fixed &&
			(A.Plane || S.Model.Bodies[A.Body].Shapes[A.Id].Kind==EShape::Box))
		{
			constexpr double Tol=FContactGeometry::DistanceEpsilon;
			if (W.Gap>0.)
				P.Required=-FMath::Max(0.,W.Gap-.25*Tol)/H;
			else if (W.Gap<0.)
			{
				// If an already loaded point begins on the penetrating side of
				// the roundoff band, a curved step ending there can cross the
				// same plane again just before its endpoint. Aim for the clear
				// side. Cap the bias independently of a possibly tiny retry.
				const double Correction=FMath::Min((.25*Tol-W.Gap)/H,8.*Tol/NominalStep);
				P.Required=FMath::Max(P.Required,Correction);
			}
		}
		Normal.Target+=P.Required;
		if (Normal.MuStatic<=0.) continue;
		int Tangent=First+P.Normal+1;
		for (auto D:{P.X,P.Y})
		{
			auto& T=Lines[Tangent++];
			T.Seed=D|K.Shear;
		}
	}
	// Backward Euler endpoint normal on a slow skin arrival. It is eligible only within the *non-bouncing*
	// velocity range, and only when the actual end point reaches the
	// bounded face. A separated vertex never receives shear or restitution.
	// All other first impacts still go through the full TOI search.
	if (H<1.e-8 || S.DiscoverySpeed<=0.) return;
	for (const auto& Contact:G.Adjacent)
	{
		const auto& W=Contact.Point;
		const auto& A=G.Proxies[Contact.A];
		const auto& B=G.Proxies[Contact.B];
		const double Speed=S.Model.Bodies[A.Body].Material.Threshold(S.Model.Bodies[B.Body].Material,S.RestitutionSpeed);
		if (S.Model.Bodies[A.Body].Material.Compression.Active() ||
			S.Model.Bodies[B.Body].Material.Compression.Active()) continue;
		if (Speed<=0. || W.Gap>Speed*H) continue;
		auto& P=Points.AddDefaulted_GetRef();
		auto& K=P.State;
		K.A=Contact.A;
		K.B=Contact.B;
		K.N=W.N;
		K.Dt=H;
		K.Skin[1]=Contact.On[1];
		K.Feature=Contact.Face;
		K.LocalA=G.Start[K.A].InverseTransformPosition(W.A);
		P.Gap=W.Gap;
		P.Normal=Lines.Num()-First;
		P.Endpoint=true;
		P.Feature=&Contact;
		K.Skin[0]=Contact.On[0];
		HasFiniteSupport=true;
		auto& Normal=Lines.AddDefaulted_GetRef();
		Normal.Category=FRow::ECategory::Contact;
		Normal.Arrival=true;
		Response::MaterialRows(S,A,B,(W.A+W.B)*.5,Contact,P,MakeArrayView(Lines).RightChop(First+P.Normal),Slot,CommonError);
		P.Incident=Normal.Dot(S.State.V)-Normal.BoundarySpeed;
		if (P.Incident< -Speed)
		{
			Points.Pop(EAllowShrinking::No);
			Lines.Pop(EAllowShrinking::No);
			continue;
		}
		P.Required=-(W.Gap-.25*FContactGeometry::DistanceEpsilon)/H;
		Normal.Target+=P.Required;
	}
}

void FContactLaw::PredictionLinks(const FScene& S,const FContactGeometry& G,TArray<int32>& Out) const
{
	Out.Reset();
	if (!HasFiniteSupport) return;
	TBitArray<TInlineAllocator<16>> Taken(false,S.Model.Links.Num());
	auto Include=[&](int32 Node)
	{
		for (; Node>=0 && !Taken[Node]; Node=S.Model.Links[Node].Parent) Taken[Node]=true;
	};
	for (const FLoadSample& P:Points)
	{
		const auto& K=P.State;
		for (int Side=0;Side<2;++Side)
		{
			const auto& Body=G.Proxies[Side?K.B:K.A];
			Include(Body.Node);
			for (const auto& B:K.Skin[Side].Bones) Include(B.Node);
			// A point may roll to another place on the same face. The
			// current barycentric weights alone would omit zero-weight
			// corners whose positions enter EndGap and FaceContact.
			const int Face=K.Feature[Side];
			if (Body.Skin<0 || Face<0) continue;
			const auto& Patch=G.Skins->Patches[Body.Skin];
			const auto& Vertices=Patch.Region->Faces[Face].Vertices;
			for (int I=0;I<3;++I)
				for (const auto& M:Patch.Skin[Vertices[I]]) Include(M.Node);
		}
	}
	for (TConstSetBitIterator<TInlineAllocator<16>> It(Taken);It;++It) Out.Add(It.GetIndex());
}

void FContactLaw::MoveContacts(TArray<FRow>& From,TArray<FRow>& To)
{
	// Only hard rows can change on relinearization. Transfer their
	// unchanged neighbours, including effective columns and drift RHS.
	const int Begin=First;
	First=To.Num();
	To.Reserve(First+From.Num()-Begin);
	for (int I=Begin;I<From.Num();++I)
	{
		auto& R=From[I];
		R.Seed=R.Impulse;
		To.Add(MoveTemp(R));
	}
}

// Resolve simultaneous compression before returning the stored normal
// impulse. A separating speed imposed independently on every triangle is
// generally inconsistent on a curved material patch. For a single contact
// this gives exactly (1+e)*(-v_n)/W_nn. For a cluster, a face which took
// no part in compression cannot demand a rebound from its neighbours.
// The following step solves additional nonnegative pressure, all joint
// constraints and both friction components against the total reaction.
void FContactLaw::Impact(FScene& S,double H,TFunctionRef<bool()> Cancelled)
{
	if (!Points.ContainsByPredicate([](const FLoadSample& P){return P.Restitution>0.;})) return;
	TArray<int32,TInlineAllocator<96>> Group;
	for (int I=0;I<First;++I)
	{
		const auto& R=S.Rows[I];
		if (R.Category==FRow::ECategory::Limit && (R.Bilateral || R.Target*H>=-FMotionResolution::Distance)) Group.Add(I);
	}
	for (const auto& P:Points) if (!P.Endpoint && !S.Rows[First+P.Normal].Compliant()) Group.Add(First+P.Normal);
	if (S.Step.DrivenAxes.IsEmpty() && S.Step.Anchors.IsEmpty()) Compression=S.State.V;
	else
	{
		Compression.Init(0.,S.State.V.Num());
		S.Step.PrescribedVelocity(S.Model,S.State,S.Rows,Compression,true);
	}
	const TArray<double> IncomingVelocity=Compression;
	for (int Iter=0;Iter<32;++Iter)
	{
		if (Cancelled()) return;
		double Change=0.;
		for (int I:Group)
		{
			auto& R=S.Rows[I];
			const double Error=R.BoundarySpeed-R.Dot(Compression);
			if (Error<=0. && !R.Bilateral && R.Impulse==0.) continue;
			Projection::Activate(S.Model,S.Step,R);
			if (!(R.Effective>0.)) continue;
			double Next=R.Impulse+Error/R.Effective;
			if (!R.Bilateral) Next=FMath::Max(0.,Next);
			Change=FMath::Max(Change,FMath::Abs(Next-R.Impulse)*R.Effective);
			Projection::Apply(R,Next,Compression);
		}
		if (Change<=1.e-10) break;
	}
	// Compute the quadratic work of *one* coupled return. Boundary
	// velocities are subtracted in both terms. Equal and opposite
	// impulses on prescribed supports do not create free kinetic energy.
	double W=0.,Linear=0.,Quadratic=0.;
	for (int I:Group)
	{
		const auto& R=S.Rows[I];
		if (!R.Impulse) continue;
		W+=.5*R.Impulse*(R.Dot(IncomingVelocity)+R.Dot(Compression)-2.*R.BoundarySpeed);
	}
	TArray<double> Kick;
	Kick.Init(0.,Compression.Num());
	for (auto& P:Points) if (P.Restitution>0.)
	{
		auto& R=S.Rows[First+P.Normal];
		P.Compression=R.Impulse;
		const double DP=P.Restitution*P.Compression;
		if (DP<=0.) continue;
		Linear+=DP*(R.Dot(Compression)-R.BoundarySpeed);
		if (R.ActiveAxes.Num()) for (int J:R.ActiveAxes) Kick[J]+=R.Response[J]*DP;
		else for (int J=0;J<Kick.Num();++J) Kick[J]+=R.Response[J]*DP;
	}
	for (const auto& P:Points) if (P.Restitution>0. && P.Compression>0.)
		Quadratic+=.5*P.Restitution*P.Compression*S.Rows[First+P.Normal].Dot(Kick);
	const double Scale=Transport::Recovery(W,Linear,Quadratic);
	ReturnScale=FMath::Min(ReturnScale,Scale);
	ExcessWork=FMath::Max(ExcessWork,W+Scale*(Linear+Scale*Quadratic));
	for (auto& P:Points) if (P.Restitution>0.)
		S.Rows[First+P.Normal].Impact=(1.+Scale*P.Restitution)*P.Compression;
	for (int I:Group) S.Rows[I].Impulse=0.;
}

// For a loaded material point on a plane the left Jacobian predicts zero
// normal drift only to first order. A curved trajectory can leave the face
// after a single step, manufacturing another impact almost immediately.
// Reintegrate with a consistent displacement row. Never pull on a departing
// point, and never seed friction or restitution on a speculative contact.
bool FContactLaw::Refit(FScene& S,const FContactGeometry& G,double H,int32 Round)
{
	const bool Changed=Update(S,G,H,Round,S.Step.World,S.Step.Predicted,S.Rows);
	if (Changed) ++RefitPasses;
	return Changed;
}

bool FContactLaw::Update(const FScene& S,const FContactGeometry& G,double H,int32 Round,
	TConstArrayView<FTransform> Pose,TArray<double>& Velocity,TArray<FRow>& Rows,TConstArrayView<int32> Batch)
{
	if (H<1.e-8) return false;
	TBitArray<TInlineAllocator<16>> Members;
	if (Batch.Num() && Batch.Num()<Rows.Num())
	{
		Members.Init(false,Rows.Num());
		for (int32 I:Batch) Members[I]=true;
	}
	// All linearization defects in a pass refer to the same pose and
	// velocity. Retracting one provisional load here would change the
	// velocity seen by later rows without changing their measured pose.
	TArray<FRow*,TInlineAllocator<12>> Retract;
	// Vertex transforms are shared by neighboring faces for this immutable pose only.
	uint64 Keys[256]{};
	FVector Positions[256];
	bool Changed=false;
	for (auto& P:Points)
	{
		if (!P.Endpoint && Round>=4) continue;
		if (Members.Num() && !Members[First+P.Normal]) continue;
		const auto& K=P.State;
		const auto& A=G.Proxies[K.A];
		const auto& B=G.Proxies[K.B];
		auto& Normal=Rows[First+P.Normal];
		const bool RoundFace=A.Skin<0 && B.Skin>=0 && !A.Plane &&
			(S.Model.Bodies[A.Body].Shapes[A.Id].Kind==EShape::Sphere ||
			 S.Model.Bodies[A.Body].Shapes[A.Id].Kind==EShape::Capsule);
		auto MeasureFace=[&]()
		{
			const auto& Mesh=G.Skins->Patches[B.Skin];
			const auto Indices=Mesh.Region->Faces[K.Feature.Y].Vertices;
			FVector V[3]{FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
			for (int I=0;I<3;++I)
			{
				const int Vertex=Indices[I], Slot=Vertex&255;
				const uint64 Key=((uint64(uint32(B.Skin))<<32)|uint32(Vertex))+1;
				if (Keys[Slot]!=Key)
				{
					for (const auto& M:Mesh.Skin[Vertex])
						V[I]+=Pose[M.Node].TransformPosition(M.Local)*M.Weight;
					Keys[Slot]=Key;
					Positions[Slot]=V[I];
				}
				else V[I]=Positions[Slot];
			}
			return FaceContact(S,A,Pose[A.Node],V);
		};
		if (Normal.Compliant())
		{
			// The pressure resultant follows the material, but the depth
			// variable is the extremal gap. A rolling primitive changes the
			// closest material point, even on a flat, motionless patch.
			double Drift=0.;
			if (RoundFace)
			{
				const auto End=MeasureFace();
				if (!FMath::IsFinite(End.Gap) || (End.N|K.N)<.5) continue;
				Drift=End.Gap-P.Gap;
			}
			else
			{
				const FVector U=A.Skin>=0?K.Skin[0].Position(Pose):Pose[A.Node].TransformPosition(K.LocalA);
				const FVector V=B.Skin>=0?K.Skin[1].Position(Pose):Pose[B.Node].TransformPosition(K.LocalB);
				Drift=((V-U)-(P.Feature->Point.B-P.Feature->Point.A))|K.N;
			}
			const double Shift=Drift-H*(Normal.Dot(Velocity)-Normal.BoundarySpeed);
			if (FMath::Abs(P.Gap+Shift-Normal.Pad.Gap)>FRow::RefitDistance)
			{
				Normal.Pad.Gap=P.Gap+Shift;
				Changed=true;
			}
			continue;
		}
		if (P.Endpoint && Normal.J.IsEmpty()) continue;
		// Even a free endpoint can cross after the nonlinear joint
		// correction. At a bounded face include that displacement defect
		// before ruling out a reaction. Never make a separated point stick.
		if (Normal.J.IsEmpty() || (!(Normal.Impulse>0.) && A.Skin>=0)) continue;
		// A speculative terminal constraint has no physical authority.
		// If the actual surface still misses after repeated drift fits,
		// remove its WHOLE impulse while the island is still iterating.
		// The remaining sweeps redistribute load. The mandatory swept
		// geometry test will then locate a genuine earlier impact.
		const bool Decline=Round>=1 || Round<=-66;
		auto Withdraw=[&]()
		{
			if (Round<0 && !Decline) return;
			Retract.Add(&Normal);
			if (Round>=0) ++RefitWithdrawal;
			Changed=true;
		};
		if (A.Skin>=0)
		{
			// Only non-bouncing, slow arrivals qualify. Resolve a change
			// of supporting feature in the same step, without accepting
			// an impulse on triangles that never meet.
			if (!P.Endpoint)
			{
				// A loaded patch can separate or interpenetrate merely because
				// the material trajectory is curved. Fit its signed drift in
				// the same impulse iteration, using BOTH material velocities.
				// A tangentially moving nearby vertex remains a separate CCD
				// witness. Never turn this estimate into a sticking constraint.
				if (Normal.Impulse<=Normal.Impact || Normal.J.IsEmpty()) continue;
				const double Actual=(K.Skin[1].Position(Pose)-K.Skin[0].Position(Pose))|K.N;
				const double Linear=P.Gap+H*(Normal.Dot(Velocity)-Normal.BoundarySpeed);
				const double Next=Normal.BoundarySpeed+P.Required+(Linear-Actual)/H;
				if (FMath::Abs(Next-Normal.Target)*H>FRow::RefitDistance)
				{
					Normal.Target=Next;
					Changed=true;
				}
				continue;
			}
			constexpr double Tol=FContactGeometry::DistanceEpsilon;
			double Gap=0.;
			const bool Aligned=G.EndGap(Pose,*P.Feature,Gap,Round>=0 || Decline);
			if (Aligned && Gap>=0. && Gap<=Tol) { if (Round>=0) P.EndGap=Gap; continue; }
			if (Aligned && !Decline)
			{
				Normal.Target=Normal.Dot(Velocity)+(.25*Tol-Gap)/H;
				if (Round>=0) ++RefitMaterial;
				Changed=true;
				continue;
			}
			Withdraw();
			continue;
		}
		if (RoundFace)
		{
			// A rolling, freely moving support has two moving surfaces.
			// Test the actual deformed triangle against the actual primitive,
			// including motion of the nearest point within the triangle.
			const auto End=MeasureFace();
			const double Alignment=End.N|K.N;
			constexpr double Tol=FContactGeometry::DistanceEpsilon;
			if (!P.Endpoint)
			{
				// Curvature changes the signed gap in BOTH directions. When
				// pressure is present, a positive separation defect must be
				// allowed to unload the contact. Dropping that half of the
				// defect creates a train of artificial takeoffs and impacts.
				if (!FMath::IsFinite(End.Gap) || Alignment<.5) continue;
				const bool Loaded=Normal.Impulse>Normal.Impact;
				if (!Loaded && End.Gap>=0.) continue;
				const double Rate=Normal.Dot(Velocity);
				const double Projected=P.Gap+H*(Rate-Normal.BoundarySpeed);
				const double Drift=(Projected-End.Gap)/(H*Alignment);
				// This changes only the unilateral lower bound. A negative
				// drift can reduce pressure to zero, never pull a body back.
				const double Next=Normal.BoundarySpeed+P.Required+(Loaded ? Drift : FMath::Max(0.,Drift));
				if (H*FMath::Abs(Normal.Target-Next)>FRow::RefitDistance)
				{
					Normal.Target=Next;
					if (Round>=0) ++RefitMaterial;
					Changed=true;
				}
				continue;
			}
			if (Alignment<.999 || !FMath::IsFinite(End.Gap)) { Withdraw(); continue; }
			if (End.Gap>=0. && End.Gap<=Tol) { P.EndGap=End.Gap; continue; }
			if (Normal.Impulse<=0. && End.Gap>0.) continue;
			if (Decline) { Withdraw(); continue; }
			Normal.Target=Normal.Dot(Velocity)+(.25*Tol-End.Gap)/(H*Alignment);
			if (Round>=0) ++RefitMaterial;
			Changed=true;
			continue;
		}
		if (B.Skin<0 || S.Sites[A.Site].Mode!=EBase::Fixed) continue;
		if (!A.Plane && S.Model.Bodies[A.Body].Shapes[A.Id].Kind!=EShape::Box) continue;
		const auto Point=K.Skin[1].Position(Pose);
		const auto Support=G.Start[K.A].TransformPosition(K.LocalA);
		const double Speed=Normal.Dot(Velocity)-Normal.BoundarySpeed;
		const double Actual=(Point-Support)|K.N;
		if (Normal.Impulse<=0. && Actual>=0.) continue;
		if (P.Endpoint)
		{
			constexpr double Tol=FContactGeometry::DistanceEpsilon;
			if ((Round>=0 || Decline) && (!G.FacesPoint(S,K.A,Point-K.N*Actual,K.N) || (Decline && (Actual<0. || Actual>Tol))))
			{
				Withdraw();
				continue;
			}
			if (Actual>=0. && Actual<=Tol) continue;
		}
		// A separating impact already satisfies the surface inequality.
		// A curvature correction cannot call for a second rebound.
		if (!P.Endpoint && Normal.Impact>0. && Normal.Impulse==Normal.Impact && Actual>=0.) continue;
		const double Defect=Actual-(P.Gap+H*Speed);
		// Correct physical drift against this support. A speculative
		// landing still needs the actual surface before applying a load.
		const double Next=Normal.BoundarySpeed+P.Required-Defect/H;
		if (FMath::Abs(Next-Normal.Target)*H<=FRow::RefitDistance &&
			(!P.Endpoint || (Actual>=0. && Actual<=FContactGeometry::DistanceEpsilon))) continue;
		Normal.Target=Next;
		if (Round>=0)
		{
			if (P.Endpoint) ++RefitLanding;
			else ++RefitPlane;
		}
		Changed=true;
	}
	for (FRow* R:Retract)
	{
		if (Round<0) Projection::Apply(*R,0.,Velocity);
		*R=FRow{};
		R->Category=FRow::ECategory::Contact;
	}
	return Changed;
}

void FContactLaw::Commit(const FScene& S,const FContactGeometry& G,double H,Input::FRational At)
{
	++Committed;
	const int Before=History.Num();
	int Retained=0;
	auto Event=[&](const FLoadPatch& Patch,bool WasReleased)
	{
		auto& E=Transitions.AddDefaulted_GetRef();
		E.Patch=Patch;
		E.Time=At;
		E.Released=WasReleased;
		for (int I=0;I<2;++I)
		{
			const int K=I?Patch.B:Patch.A;
			E.Start[I]=G.Proxies[K].Skin>=0 ? Patch.Skin[I].Position(G.MaterialStart) :
				G.Start[K].TransformPosition(I?Patch.LocalB:Patch.LocalA);
		}
	};
	// Contact topology changes are measured at the accepted left state.
	// Changes of supporting vertex within one manifold are not a release.
	Outgoing.Reset();
	Incoming.Reset();
	for (int I=0; I<History.Num(); ++I)
		Outgoing.FindOrAdd(FIntPoint(History[I].A,History[I].B),I);
	for (int I=0;I<Points.Num();++I)
	{
		const auto& P=Points[I];
		if (!P.Endpoint && S.Rows[First+P.Normal].Impulse>0.)
			Incoming.FindOrAdd(FIntPoint(P.State.A,P.State.B),I);
	}
	for (const auto& Pair:Outgoing) if (!Incoming.Contains(Pair.Key)) Event(History[Pair.Value],true);
	for (const auto& Pair:Incoming) if (!Outgoing.Contains(Pair.Key)) Event(Points[Pair.Value].State,false);
	// History stays immutable through all rejected trials. Allocate identities
	// only to a witness which actually carried a positive load on acceptance.
	for (auto& P:Points)
	{
		if (!P.State.IncidentGeneration && (!P.Endpoint || S.Rows[First+P.Normal].Impulse>0.))
			P.State.IncidentGeneration=++Generation;
		if (P.Endpoint || S.Rows[First+P.Normal].Impulse<=0.) continue;
		if (P.Prior<0)
		{
			P.State.Serial=++NextMaterialId;
			FreshAfterSeparation+=P.NewImpact;
			ThinTransfers+=P.Reentry;
		}
		else
		{
			const auto& Prior=History[P.Prior];
			const auto& Line=S.Rows[First+P.Normal];
			if (H>0. && Line.Impact==0. && Prior.Dt>0. && Prior.Impulse>Prior.Impact)
			{
				P.State.ConfirmedForce=FMath::Min((Prior.Impulse-Prior.Impact)/Prior.Dt,Line.Impulse/H);
				const double Raw=(Prior.Impulse-Prior.Impact)*H/Prior.Dt;
				if (P.Warm>0.)
				{
					PeakRaw=FMath::Max(PeakRaw,Raw);
					PeakWarm=FMath::Max(PeakWarm,P.Warm*H);
					if (Raw>Prior.Transmitted(H)*H+1.e-10) ++BoundedTransfer;
				}
			}
			FaceChanges+=P.State.Feature!=Prior.Feature;
			NormalTransports+=(P.State.N|Prior.N)<1.-1.e-10;
			if (S.Rows[First+P.Normal].Seed>0.) ++Carried;
			else ++ColdStarts;
		}
	}
	History.Reset();
	Episodes.Reset();
	const double PreviousEnergy=ElasticEnergy;
	double Measured=0.,StartTrial=0.,StepWork=0.,Dissipated=0.;
	ElasticEnergy=0.;
	for (const auto& P:Points)
	{
		auto K=P.State;
		const auto& Normal=S.Rows[First+P.Normal];
		const double N=Normal.Impulse;
		MaxGap=FMath::Max(MaxGap,-P.Gap);
		PeakRecovery=FMath::Max(PeakRecovery,K.Separation);
		const double U=Normal.Dot(S.Step.Predicted)-Normal.BoundarySpeed;
		const double Defect=-Normal.Error(S.State,H,S.Step.Predicted);
		WorstResidual=FMath::Max(WorstResidual,-Defect);
		// The restitution impulse is a prescribed lower bound; only
		// the incremental supporting impulse is complementary to speed.
		const double Support=FMath::Max(0.,N-Normal.Impact);
		if (Normal.Impact>0.) RestitutionSpeed=FMath::Max(RestitutionSpeed,FMath::Abs(Defect));
		const double Violation=Normal.SupportError(-Defect);
		if (Violation>MaxComplementarity)
		{
			MaxComplementarity=Violation;
			WorstSupport={K.A,K.B,S.Step.AtSeconds,H,P.Gap,Support,Normal.Impact,U,Defect,
				Normal.Seed,P.Endpoint,Normal.Compliant()};
		}
		const auto& A=G.Proxies[K.A];
		const auto& B=G.Proxies[K.B];
		if ((!P.Endpoint && (!Normal.Compliant() || P.Gap<=FContactGeometry::DistanceEpsilon)) || N>0.)
		{
			const FVector Left=A.Skin<0 ? S.Step.World[A.Node].TransformPosition(K.LocalA) : K.Skin[0].Position(S.Step.World);
			const FVector Right=B.Skin<0 ? S.Step.World[B.Node].TransformPosition(K.LocalB) : K.Skin[1].Position(S.Step.World);
			const double Gap=(Right-Left)|K.N;
			const double Epsilon=FContactGeometry::DistanceEpsilon;
			const double Reach=FMath::Max(8.*Epsilon,Response::PatchSize(A,B)*.05);
			if (Gap<=Reach)
			{
				const bool Closed=Gap<=Epsilon;
				Episodes.Add({{K.A,K.B},P.Feature->Face,Left,Right,K.N,
					FMath::Max(P.Feature->PatchWidth,Response::PatchSize(A,B)),K.IncidentGeneration,Closed});
				MemoryOnly+=!Closed;
				ClosedUnloaded+=Closed && N<=0.;
			}
		}
		if (Normal.Compliant())
		{
			const auto& Pad=Normal.Pad;
			const auto Value=Pad.Evaluate(U,H);
			K.Depth=FMath::Max(0.,-Pad.Gap-U*H);
			K.Area=P.Feature->CoveredArea>0.?P.Feature->CoveredArea:Value.Area;
			K.Elastic=FMath::Min(Value.Impulse,N);
			K.Stored=Value.Stored;
			// Separate the measured footprint from the affine column
			// used during this implicit step. A change of parametrization
			// must never silently be treated as damping or free energy.
			const double LeftPotential=Pad.Potential(-P.Gap);
			StartTrial+=LeftPotential;
			Measured+=P.Gap<0. && P.Feature->Stored>0.?P.Feature->Stored:LeftPotential;
			StepWork+=K.Elastic*U;
			StopWork+=K.Stop*U;
			Dissipated+=Value.Dissipated;
			PairedSoftSamples+=A.Skin>=0 && B.Skin>=0;
			if (K.Depth>=Pad.Law.Stroke-FContactGeometry::DistanceEpsilon) K.Stop=FMath::Max(0.,N-K.Elastic);
			MaxLayerDefect=FMath::Max(MaxLayerDefect,FMath::Abs(N-Value.Impulse-K.Stop));
			MaxDepth=FMath::Max(MaxDepth,K.Depth);
			ExcessDepth=FMath::Max(ExcessDepth,K.Depth-Pad.Law.Stroke);
			LargestAreaError=FMath::Max(LargestAreaError,P.Feature->IntegrationError);
			ElasticEnergy+=K.Stored;
			LayerLoss+=Value.Dissipated;
			PressureImpulse+=K.Elastic;
			++SoftSamples;
			HardStops+=K.Stop>0.;
		}
		else if (S.Model.Bodies[A.Body].Material.Compression.Active() ||
			S.Model.Bodies[B.Body].Material.Compression.Active()) ++MissingArea;
		if (N<=0.) continue;
		if (P.Reentry) ++ContinuousLoads;
		auto& Pair=Totals.FindOrAdd(FIntPoint(K.A,K.B));
		Pair.Compression+=P.Compression;
		Pair.Rebound+=P.Compression*P.Restitution;
		if (N>Pair.Peak)
		{
			Pair.Peak=N;
			Pair.PeakImpact=Normal.Impact;
			Pair.PeakSeed=Normal.Seed;
			Pair.AtPeak=At.AsDouble();
			Pair.StepSeconds=H;
			Pair.Mobility=Normal.Effective;
			Pair.Before=P.Incident;
			Pair.After=U;
			Pair.Requested=Normal.Target-Normal.BoundarySpeed;
			Pair.ArrivalPeak=P.Endpoint;
			using ESupport=FPairLoads::ESupport;
			const bool Material=S.Model.Bodies[A.Body].Material.Compression.Active() ||
				S.Model.Bodies[B.Body].Material.Compression.Active();
			Pair.PeakSupport=Normal.Compliant() ? (K.Stop>0.?ESupport::Bottom:ESupport::Pressure)
				: (Material?ESupport::NoPatch:ESupport::Rigid);
			Pair.PeakFaces=P.Feature->Face;
			Pair.PeakGap=P.Gap;
			Pair.PeakDepth=Normal.Compliant()?K.Depth:0.;
			Pair.PeakStroke=Normal.Compliant()?Normal.Pad.Law.Stroke:0.;
			Pair.PeakPressure=Normal.Compliant()?K.Elastic:0.;
			Pair.PeakStop=Normal.Compliant()?K.Stop:0.;
		}
		if (P.Endpoint)
		{
			// Record the reaction without inventing any time in contact.
			// No shear, restitution or load duration on a terminal arrival.
			auto& Edge=Pair;
			const auto Final=K.Skin[1].Position(S.Step.World);
			const auto Foot=G.Start[K.A].TransformPosition(K.LocalA);
			ArrivalError=FMath::Max(ArrivalError,(A.Skin>=0 || (!A.Plane && S.Model.Bodies[A.Body].Shapes[A.Id].Kind!=EShape::Box))?P.EndGap:FMath::Abs((Final-Foot)|K.N));
			EntryClearance=FMath::Max(EntryClearance,P.Gap);
			++Rolling;
			++Edge.Rolling;
			Edge.EndpointNormal+=N;
			Edge.MuStatic=Combined(S.Model.Bodies[A.Body].Material.Static,S.Model.Bodies[B.Body].Material.Static,
				S.Model.Bodies[A.Body].Material.FrictionMode,S.Model.Bodies[B.Body].Material.FrictionMode,true);
			Edge.Mu=Combined(S.Model.Bodies[A.Body].Material.Dynamic,S.Model.Bodies[B.Body].Material.Dynamic,
				S.Model.Bodies[A.Body].Material.FrictionMode,S.Model.Bodies[B.Body].Material.FrictionMode,true);
			if (Edge.Rolling==1 || At.AsDouble()+H<Edge.FirstArrival) Edge.FirstArrival=At.AsDouble()+H;
			Edge.LastArrival=At.AsDouble()+H;
			Work+=N*Normal.BoundarySpeed;
			Edge.NormalOnB+=K.N*N;
			Edge.Normal+=N;
			NormalTotal+=N;
			continue;
		}
		if (FirstTime<0.) FirstTime=At.AsDouble();
		if (-P.Incident>Inward)
		{
			Inward=-P.Incident;
			CollisionResponse=U;
		}
		if (P.Persisted) {++Reused;++Retained;} else
		{
			++Fresh;
			if (P.NewImpact && P.Incident<-FContactGeometry::DistanceEpsilon/H)
			{
				if (Normal.Compliant()) ++CompressionEntries;
				else ++Impacts;
			}
		}
		K.Impulse=N;
		K.Impact=Normal.Impact;
		K.MuStatic=Normal.MuStatic;
		K.Mu=Normal.Mu;
		K.Kinetic=Normal.Kinetic;
		if (Normal.MuStatic>0.)
		{
			const auto& X=S.Rows[First+P.Normal+1];
			const auto& Y=S.Rows[First+P.Normal+2];
			K.Shear=P.X*X.Impulse+P.Y*Y.Impulse;
			// This is the duality gap of the tangential disk at the
			// final velocity, not a second estimate from closest points.
			// Zero is exact stick, or a kinetic impulse opposed to slip.
			// A positive dot product instead adds relative kinetic energy.
			const double Vx=X.Dot(S.Step.Predicted)-X.BoundarySpeed;
			const double Vy=Y.Dot(S.Step.Predicted)-Y.BoundarySpeed;
			const double EndProduct=X.Impulse*Vx+Y.Impulse*Vy;
			const double Speed=FMath::Sqrt(Vx*Vx+Vy*Vy);
			const double Gap=EndProduct+Speed*N*(Normal.Kinetic?Normal.Mu:Normal.MuStatic);
			MaxShearResidual=FMath::Max(MaxShearResidual,Gap);
			PositiveShear+=FMath::Max(0.,EndProduct);
			NegativeShear+=FMath::Max(0.,-EndProduct);
			Pair.PeakShearResidual=FMath::Max(Pair.PeakShearResidual,Gap);
		}
		else K.Shear=FVector::ZeroVector;
		const double Tangent=K.Shear.Size();
		PeakTangentImpulse=FMath::Max(PeakTangentImpulse,Tangent);
		MaxExcess=FMath::Max(MaxExcess,Tangent-Normal.MuStatic*N);
		NormalTotal+=N;
		TangentTotal+=Tangent;
		// Compare the same material pair across the substep, never the
		// two freshly projected closest points from successive evaluations.
		const auto& PrevA=G.Start[K.A]; const auto& PrevB=G.Start[K.B];
		const auto& NowA=S.Step.World[A.Node]; const auto& NowB=S.Step.World[B.Node];
		const FVector U1=A.Skin>=0 ? K.Skin[0].Position(S.Step.World)-K.Skin[0].Position(G.MaterialStart)
			: NowA.TransformPosition(K.LocalA)-PrevA.TransformPosition(K.LocalA);
		const FVector U2=B.Skin>=0 ? K.Skin[1].Position(S.Step.World)-K.Skin[1].Position(G.MaterialStart)
			: NowB.TransformPosition(K.LocalB)-PrevB.TransformPosition(K.LocalB);
		FVector M=U2-U1;
		if (Normal.Compliant())
		{
			auto OffsetMotion=[&](int Side,const FProxy& Proxy)
			{
				const FVector Arm=K.Interface-(Side?P.Feature->Point.B:P.Feature->Point.A);
				auto Delta=[&](int Node)
				{
					const FQuat R=S.Step.World[Node].GetRotation()*G.MaterialStart[Node].GetRotation().Inverse();
					return R.RotateVector(Arm)-Arm;
				};
				if (Proxy.Skin<0) return Delta(Proxy.Node);
				FVector Result=FVector::ZeroVector;
				for (const auto& Bone:K.Skin[Side].Bones) Result+=Bone.Weight*Delta(Bone.Node);
				return Result;
			};
			M+=OffsetMotion(1,B)-OffsetMotion(0,A);
		}
		K.Relative=M/H;
		const double D=(M-K.N*(M|K.N)).Size();
		K.Age+=H;
		K.NormalSpeed=U;
		// Both sides may roll. Use the sum of their actual material
		// travel as a conservative warm-start radius, not as a CCD bound.
		K.Reprojection=2.*(U1.Size()+U2.Size()+D);
		LongestPressure=FMath::Max(LongestPressure,K.Age);
		LargestTransfer=FMath::Max(LargestTransfer,K.Reprojection);
		K.Travel+=D;
		// Contact coverage counts time once even when a patch has many
		// witnesses. Each reaction acts on B, with the opposite on A.
		if (Pair.Step!=Committed)
		{
			if (!Pair.Step) Pair.First=At.AsDouble();
			if (Pair.Step+1!=Committed) Pair.Span=0.;
			Pair.Last=At.AsDouble()+H;
			Pair.Span+=H;
			Pair.Duration+=H;
			Pair.Longest=FMath::Max(Pair.Longest,Pair.Span);
			Pair.Step=Committed;
		}
		Pair.Normal+=N;
		Pair.Friction+=Tangent;
		Pair.NormalOnB+=K.N*N;
		Pair.ShearOnB+=K.Shear;
		Pair.MuStatic=K.MuStatic;
		Pair.Mu=K.Mu;
		Pair.MinGap=FMath::Min(Pair.MinGap,K.EntryGap);
		Pair.MaxGap=FMath::Max(Pair.MaxGap,K.EntryGap);
		Pair.PeakSlip=FMath::Max(Pair.PeakSlip,D/H);
		if (K.MuStatic<=0.) ++Pair.Unresisted;
		else if (K.Kinetic) ++Pair.Sliding;
		else ++Pair.Sticking;
		// A short impact step can move less than the geometry tolerance
		// while sliding at high speed. Report the actual Coulomb branch,
		// separately from the measured material displacement and speed.
		if (K.MuStatic<=0.) ++Frictionless;
		else if (K.Kinetic)
		{
			++Sliding;
			DynamicExcess=FMath::Max(DynamicExcess,Tangent-K.Mu*N);
		}
		else ++Static;
		PeakSlip=FMath::Max(PeakSlip,D/H);
		Travel=FMath::Max(Travel,K.Travel);
		if (PeakA<0 || D/H>=PeakSlip){PeakA=K.A;PeakB=K.B;}
		Work+=N*Normal.BoundarySpeed;
		if (Normal.MuStatic>0.)
			for (int I=1;I<=2;++I)
			{
				const auto& T=S.Rows[First+P.Normal+I];
				Work+=T.Impulse*T.BoundarySpeed;
			}
		History.Add(K);
	}
	if (Committed==1) InitialElastic=Measured;
	else Redistribution+=Measured-PreviousEnergy;
	Redistribution+=StartTrial-Measured;
	LayerWork+=StepWork;
	const double Change=ElasticEnergy-StartTrial+StepWork+Dissipated;
	IntegrationBalance+=Change;
	PeakLayerGain=FMath::Max(PeakLayerGain,Change);
	Released+=Before-Retained;
}
void FContactLaw::Classify(const FScene& S,const FContactGeometry& G,const FCrossing& Hit,double H,double Resting,bool Retry)
{
	if (Hit.Uncertain || G.Proxies[Hit.B].Skin<0) return;
	const auto& Rigid=G.Proxies[Hit.A];
	const double Offset=Hit.Fraction*Hit.Advance+Hit.Offset+.55*FContactGeometry::DistanceEpsilon;
	const double Speed=Resting;
	auto& Arrival=Cuts[int(Rigid.Skin>=0)];
	++Arrival.Total;
	Arrival.Initial+=!Retry;
	const bool Near=Offset<=H*Speed;
	Arrival.Near+=Near;
	Arrival.Slow+=Near && FMath::Abs(Hit.Initial)<=Speed;
	Arrival.Same+=G.Patches.ContainsByPredicate([&](const auto& P){
		return P.A==Hit.A && P.B==Hit.B && (P.Point.N|Hit.Direction)>.95;});
	const auto* Terminal=Points.FindByPredicate([&](const FLoadSample& P){
		return P.Endpoint && Hit.A==P.State.A && Hit.B==P.State.B && (P.State.N|Hit.Direction)>.95 &&
			(P.State.Skin[1].Position(G.MaterialStart)-Hit.OnSecond).SizeSquared()<1.e-12;});
	if (Terminal)
	{
		++Arrival.Found;
		const auto& Row=S.Rows[First+Terminal->Normal];
		Arrival.Withdrawn+=Row.J.IsEmpty();
		Arrival.Loaded+=Row.Impulse>0.;
	}
}

TSharedPtr<FJsonObject> FContactLaw::Describe(const FScene& Scene,const FContactGeometry& Geo) const
{
	auto Out=MakeShared<FJsonObject>();
	Out->SetNumberField(TEXT("accepted_material_ids"),double(NextMaterialId));
	Out->SetNumberField(TEXT("material_face_transfers"),double(FaceChanges));
	Out->SetNumberField(TEXT("normal_transports"),double(NormalTransports));
	Out->SetNumberField(TEXT("limited_carry_steps"),double(BoundedTransfer));
	Out->SetNumberField(TEXT("unverified_peak_ns"),PeakRaw);
	Out->SetNumberField(TEXT("transferred_peak_ns"),PeakWarm);
	Out->SetNumberField(TEXT("unseeded_reentries"),double(FreshAfterSeparation));
	Out->SetNumberField(TEXT("normal_complementarity_m_s"),MaxComplementarity);
	Out->SetNumberField(TEXT("impact_release_speed_m_s"),RestitutionSpeed);
	Out->SetNumberField(TEXT("sustained_seed_steps"),double(Carried));
	Out->SetNumberField(TEXT("sustained_unseeded_steps"),double(ColdStarts));
	Out->SetNumberField(TEXT("longest_material_load_s"),LongestPressure);
	Out->SetNumberField(TEXT("max_transfer_search_m"),LargestTransfer);
	Out->SetNumberField(TEXT("peak_tangent_ns"),PeakTangentImpulse);
	for (int Index=0;Index<2;++Index)
	{
		const auto& A=Cuts[Index];
		if (!A.Total) continue;
		auto Stats=MakeShared<FJsonObject>();
		Stats->SetNumberField(TEXT("total"),double(A.Total));
		Stats->SetNumberField(TEXT("first_attempt"),double(A.Initial));
		Stats->SetNumberField(TEXT("near"),double(A.Near));
		Stats->SetNumberField(TEXT("slow_near"),double(A.Slow));
		Stats->SetNumberField(TEXT("loaded_plane"),double(A.Same));
		Stats->SetNumberField(TEXT("same_vertex"),double(A.Found));
		Stats->SetNumberField(TEXT("withdrawn"),double(A.Withdrawn));
		Stats->SetNumberField(TEXT("loaded"),double(A.Loaded));
		Out->SetObjectField(Index?TEXT("material_cuts"):TEXT("support_cuts"),Stats);
	}
	Out->SetNumberField(TEXT("max_material_weights"),MaxWeights);
	Out->SetNumberField(TEXT("separated_witnesses"),double(MemoryOnly));
	Out->SetNumberField(TEXT("closed_unloaded"),double(ClosedUnloaded));
	Out->SetNumberField(TEXT("material_continuations"),double(ThinTransfers));
	Out->SetNumberField(TEXT("wrench_transfers"),double(WrenchTransfers));
	Out->SetNumberField(TEXT("min_energy_scale"),ReturnScale);
	Out->SetNumberField(TEXT("impact_work_excess_j"),ExcessWork);
	if (SoftSamples || MissingArea)
	{
		auto Layer=MakeShared<FJsonObject>();
		Layer->SetNumberField(TEXT("samples"),double(SoftSamples));
		Layer->SetNumberField(TEXT("rigid_without_area"),double(MissingArea));
		Layer->SetNumberField(TEXT("peak_depth_mm"),1000.*MaxDepth);
		Layer->SetNumberField(TEXT("excess_mm"),1000.*ExcessDepth);
		Layer->SetNumberField(TEXT("stop_samples"),double(HardStops));
		Layer->SetNumberField(TEXT("stored_j"),ElasticEnergy);
		Layer->SetNumberField(TEXT("initial_j"),InitialElastic);
		Layer->SetNumberField(TEXT("transport_j"),Redistribution);
		Layer->SetNumberField(TEXT("work_j"),LayerWork);
		Layer->SetNumberField(TEXT("hard_stop_work_j"),StopWork);
		Layer->SetNumberField(TEXT("integrator_balance_j"),IntegrationBalance);
		Layer->SetNumberField(TEXT("peak_step_gain_j"),PeakLayerGain);
		Layer->SetNumberField(TEXT("paired_skin_samples"),double(PairedSoftSamples));
		Layer->SetNumberField(TEXT("loss_j"),LayerLoss);
		Layer->SetNumberField(TEXT("elastic_ns"),PressureImpulse);
		Layer->SetNumberField(TEXT("force_estimate_error_n"),LargestAreaError);
		Layer->SetNumberField(TEXT("peak_defect_ns"),MaxLayerDefect);
		Out->SetObjectField(TEXT("compression"),Layer);
	}
	Out->SetNumberField(TEXT("shared_root_error"),CommonError);
	Out->SetNumberField(TEXT("material_reconstruction_m"),SkinError);
	Out->SetNumberField(TEXT("material_rows_assembled"),double(RebuiltColumns));
	Out->SetNumberField(TEXT("material_rows_retained"),double(KeptColumns));
	Out->SetNumberField(TEXT("new"),Fresh);
	Out->SetNumberField(TEXT("reused"),Reused);
	Out->SetNumberField(TEXT("released"),Released);
	Out->SetNumberField(TEXT("same_patch_loads"),double(ContinuousLoads));
	Out->SetNumberField(TEXT("loaded_at_end"),History.Num());
	Out->SetNumberField(TEXT("impacts"),Impacts);
	Out->SetNumberField(TEXT("compression_entries"),CompressionEntries);
	Out->SetNumberField(TEXT("sticking"),Static);
	Out->SetNumberField(TEXT("sliding"),Sliding);
	Out->SetNumberField(TEXT("restitution_threshold_m_s2"),Scene.RestitutionAcceleration);
	Out->SetNumberField(TEXT("legacy_impact_speed_m_s"),Scene.RestitutionSpeed);
	Out->SetNumberField(TEXT("legacy_reference_step_s"),Scene.LegacyStep);
	Out->SetNumberField(TEXT("discovery_speed_m_s"),Scene.DiscoverySpeed);
	Out->SetNumberField(TEXT("material_refit_passes"),double(RefitPasses));
	Out->SetNumberField(TEXT("plane_refits"),double(RefitPlane));
	Out->SetNumberField(TEXT("landing_refits"),double(RefitLanding));
	Out->SetNumberField(TEXT("withdrawal_refits"),double(RefitWithdrawal));
	Out->SetNumberField(TEXT("material_refits"),double(RefitMaterial));
	Out->SetNumberField(TEXT("rolling_arrivals"),double(Rolling));
	Out->SetNumberField(TEXT("rolling_start_mm"),1000.*EntryClearance);
	Out->SetNumberField(TEXT("rolling_end_mm"),1000.*ArrivalError);
	Out->SetNumberField(TEXT("frictionless"),Frictionless);
	Out->SetNumberField(TEXT("sliding_cone_excess_ns"),DynamicExcess);
	if (FirstTime>=0.) Out->SetNumberField(TEXT("first_s"),FirstTime);
	Out->SetNumberField(TEXT("normal_ns"),NormalTotal);
	Out->SetNumberField(TEXT("friction_ns"),TangentTotal);
	Out->SetNumberField(TEXT("cone_excess_ns"),MaxExcess);
	Out->SetNumberField(TEXT("friction_dual_gap_j"),MaxShearResidual);
	Out->SetNumberField(TEXT("positive_shear_end_product_j"),PositiveShear);
	Out->SetNumberField(TEXT("negative_shear_end_product_j"),NegativeShear);
	Out->SetNumberField(TEXT("slip_m_s"),PeakSlip);
	Out->SetNumberField(TEXT("travel_m"),Travel);
	Out->SetNumberField(TEXT("approach_m_s"),Inward);
	Out->SetNumberField(TEXT("response_m_s"),CollisionResponse);
	Out->SetNumberField(TEXT("boundary_work_j"),Work);
	Out->SetNumberField(TEXT("max_overlap_m"),MaxGap);
	Out->SetNumberField(TEXT("max_recovery_m_s"),PeakRecovery);
	Out->SetNumberField(TEXT("residual_m_s"),WorstResidual);
	if (!Totals.IsEmpty())
	{
		auto Name=[&](int I)
		{
			const auto& P=Geo.Proxies[I];
			const auto& Body=Scene.Model.Bodies[P.Body];
			return Scene.Sites[P.Site].Alias+TEXT(".")+Body.Id+TEXT(".")+P.SurfaceName(Scene);
		};
		if (PeakA>=0)
		{
			Out->SetStringField(TEXT("peak_a"),Name(PeakA));
			Out->SetStringField(TEXT("peak_b"),Name(PeakB));
		}
		if (WorstSupport.A>=0)
		{
			const auto& W=WorstSupport;
			auto Peak=MakeShared<FJsonObject>();
			Peak->SetStringField(TEXT("a"),Name(W.A));
			Peak->SetStringField(TEXT("b"),Name(W.B));
			Peak->SetNumberField(TEXT("at_s"),W.Time);
			Peak->SetNumberField(TEXT("step_s"),W.Step);
			Peak->SetNumberField(TEXT("gap_mm"),1000.*W.Gap);
			Peak->SetNumberField(TEXT("support_ns"),W.Support);
			Peak->SetNumberField(TEXT("impact_ns"),W.Floor);
			Peak->SetNumberField(TEXT("seed_ns"),W.Seed);
			Peak->SetNumberField(TEXT("rate_m_s"),W.Rate);
			Peak->SetNumberField(TEXT("signed_error_m_s"),W.Defect);
			Peak->SetBoolField(TEXT("arrival"),W.Speculative);
			Peak->SetBoolField(TEXT("compressible"),W.Compressed);
			Out->SetObjectField(TEXT("normal_peak"),Peak);
		}
		TArray<TSharedPtr<FJsonValue>> Pairs;
		for (const auto& Item:Totals)
		{
			const auto& Pair=Item.Value;
			auto R=MakeShared<FJsonObject>();
			const auto& A=Geo.Proxies[Item.Key.X];
			const auto& B=Geo.Proxies[Item.Key.Y];
			R->SetStringField(TEXT("a"),Name(Item.Key.X));
			R->SetStringField(TEXT("b"),Name(Item.Key.Y));
			R->SetStringField(TEXT("binding_a"),Scene.Sites[A.Site].Alias);
			R->SetStringField(TEXT("binding_b"),Scene.Sites[B.Site].Alias);
			R->SetNumberField(TEXT("first_s"),Pair.Step?Pair.First:Pair.FirstArrival);
			R->SetNumberField(TEXT("last_s"),Pair.Step?Pair.Last:Pair.LastArrival);
			R->SetNumberField(TEXT("loaded_s"),Pair.Duration);
			R->SetNumberField(TEXT("longest_s"),Pair.Longest);
			R->SetNumberField(TEXT("normal_ns"),Pair.Normal);
			auto Peak=MakeShared<FJsonObject>();
			Peak->SetNumberField(TEXT("impulse_ns"),Pair.Peak);
			Peak->SetNumberField(TEXT("seed_ns"),Pair.PeakSeed);
			Peak->SetNumberField(TEXT("impact_ns"),Pair.PeakImpact);
			if (Pair.Compression>0.)
			{
				R->SetNumberField(TEXT("impact_compression_ns"),Pair.Compression);
				R->SetNumberField(TEXT("restitution_ns"),Pair.Rebound);
			}
			Peak->SetNumberField(TEXT("at_s"),Pair.AtPeak);
			Peak->SetNumberField(TEXT("step_s"),Pair.StepSeconds);
			Peak->SetNumberField(TEXT("mobility_per_kg"),Pair.Mobility);
			Peak->SetNumberField(TEXT("before_m_s"),Pair.Before);
			Peak->SetNumberField(TEXT("after_m_s"),Pair.After);
			Peak->SetNumberField(TEXT("target_m_s"),Pair.Requested);
			Peak->SetBoolField(TEXT("arrival"),Pair.ArrivalPeak);
			using ESupport=FPairLoads::ESupport;
			Peak->SetStringField(TEXT("support"),Pair.PeakSupport==ESupport::Pressure?TEXT("pressure"):
				Pair.PeakSupport==ESupport::Bottom?TEXT("stroke_stop"):
				Pair.PeakSupport==ESupport::NoPatch?TEXT("rigid_without_patch"):TEXT("rigid"));
			Peak->SetNumberField(TEXT("start_gap_mm"),1000.*Pair.PeakGap);
			if (Pair.PeakFaces.X>=0) Peak->SetNumberField(TEXT("face_a"),Pair.PeakFaces.X);
			if (Pair.PeakFaces.Y>=0) Peak->SetNumberField(TEXT("face_b"),Pair.PeakFaces.Y);
			if (Pair.PeakStroke>0.)
			{
				Peak->SetNumberField(TEXT("depth_mm"),1000.*Pair.PeakDepth);
				Peak->SetNumberField(TEXT("stroke_mm"),1000.*Pair.PeakStroke);
				Peak->SetNumberField(TEXT("pressure_ns"),Pair.PeakPressure);
				Peak->SetNumberField(TEXT("stop_ns"),Pair.PeakStop);
			}
			R->SetObjectField(TEXT("peak_reaction"),Peak);
			if (Pair.Rolling)
			{
				R->SetNumberField(TEXT("rolling_normal_ns"),Pair.EndpointNormal);
				R->SetNumberField(TEXT("rolling_arrivals"),double(Pair.Rolling));
				R->SetNumberField(TEXT("first_arrival_s"),Pair.FirstArrival);
				R->SetNumberField(TEXT("last_arrival_s"),Pair.LastArrival);
			}
			R->SetNumberField(TEXT("friction_ns"),Pair.Friction);
			auto Vector=[&](const TCHAR* Key,const FVector& Value)
			{
				R->SetArrayField(Key,{MakeShared<FJsonValueNumber>(Value.X),MakeShared<FJsonValueNumber>(Value.Y),MakeShared<FJsonValueNumber>(Value.Z)});
			};
			Vector(TEXT("normal_on_b_ns"),Pair.NormalOnB);
			Vector(TEXT("friction_on_b_ns"),Pair.ShearOnB);
			R->SetNumberField(TEXT("slip_m_s"),Pair.PeakSlip);
			R->SetNumberField(TEXT("friction_dual_gap_j"),Pair.PeakShearResidual);
			if (Pair.Step)
			{
				R->SetNumberField(TEXT("min_entry_mm"),1000.*Pair.MinGap);
				R->SetNumberField(TEXT("max_entry_mm"),1000.*Pair.MaxGap);
			}
			R->SetNumberField(TEXT("static_friction"),Pair.MuStatic);
			R->SetNumberField(TEXT("friction"),Pair.Mu);
			R->SetNumberField(TEXT("sticking"),Pair.Sticking);
			R->SetNumberField(TEXT("sliding"),Pair.Sliding);
			R->SetNumberField(TEXT("frictionless"),Pair.Unresisted);
			Pairs.Add(MakeShared<FJsonValueObject>(R));
		}
		Out->SetArrayField(TEXT("pairs"),MoveTemp(Pairs));
	}
	return Out;
}
}
